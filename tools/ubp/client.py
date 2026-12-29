"""UBP 串口客户端 (依赖 pyserial)。

特性:
- 在 BL 模式下直接通信; 在演示 APP 下通过发送唤醒序列 UBPENTER 自动重入 BL
- 波特率在线切换, 失败自动回退到 115200 (设备端也有 3s 无帧自动回退)
- DATA 采用滑动窗口 + 设备累积确认 (ACK 携带下一个期望偏移), 允许乱序/丢帧重传
- 会话内断点续传: 重发 BEGIN 时设备返回已写入偏移, 从该偏移继续发送
"""

import re
import socket
import struct
import time
from collections import deque

from . import protocol as p
from .crypto import HEADER_SIZE, MAGIC, format_version, parse_manifest


class TcpSerial:
    """与 pyserial Serial 兼容的最小 TCP 客户端封装。

    用于连接串口转 TCP 服务器, 或 PC 端硬件仿真测试器。
    """

    def __init__(self, host, port, baudrate=115200, timeout=0.05):
        self.sock = socket.create_connection((host, port), timeout=3.0)
        self.sock.settimeout(0.02)
        self.baudrate = baudrate
        self.timeout = timeout
        self.is_open = True
        self._pending = bytearray()

    @property
    def in_waiting(self):
        if not self._pending:
            old_to = self.sock.gettimeout()
            self.sock.settimeout(0.0)
            try:
                chunk = self.sock.recv(4096)
                if not chunk:
                    raise ConnectionError("TCP 串口连接已断开")
                self._pending.extend(chunk)
            except (BlockingIOError, socket.timeout):
                pass
            finally:
                self.sock.settimeout(old_to)
        return len(self._pending)

    def read(self, size=1):
        deadline = time.monotonic() + (self.timeout or 0.0)
        while not self._pending:
            rem = deadline - time.monotonic()
            if rem <= 0:
                return b""
            try:
                self.sock.settimeout(min(0.02, max(0.001, rem)))
                chunk = self.sock.recv(4096)
                if not chunk:
                    raise ConnectionError("TCP 串口连接已断开")
                self._pending.extend(chunk)
            except socket.timeout:
                continue
        n = min(size, len(self._pending))
        out = bytes(self._pending[:n])
        del self._pending[:n]
        return out

    def write(self, data):
        self.sock.sendall(data)
        return len(data)

    def flush(self):
        pass

    def reset_input_buffer(self):
        self._pending.clear()
        self.sock.settimeout(0.0)
        try:
            while True:
                chunk = self.sock.recv(4096)
                if not chunk:
                    break
        except (BlockingIOError, socket.timeout, OSError):
            pass
        finally:
            self.sock.settimeout(0.02)

    def close(self):
        if self.is_open:
            try:
                self.sock.close()
            finally:
                self.is_open = False


class BootError(Exception):
    """升级/通信错误 (带可读原因)。"""


class DeviceInfo:
    def __init__(self, data):
        if len(data) < 14:
            raise BootError("PING 响应长度不足 (%d)" % len(data))
        proto_ver, flags = data[0], data[1]
        app_ver_u16, bl_ver_u16 = struct.unpack("<HH", data[2:6])
        max_app_size = struct.unpack("<I", data[6:10])[0]
        max_window = struct.unpack("<H", data[10:12])[0]
        fault_cnt = data[12]

        self.proto_ver = proto_ver
        self.app_valid = bool(flags & 0x01)
        self.backup_valid = bool(flags & 0x02)
        self.in_session = bool(flags & 0x04)
        self.app_version = format_version(app_ver_u16) if app_ver_u16 else "未知"
        self.bl_version = format_version(bl_ver_u16)
        self.max_app_size = max_app_size
        self.max_window = max_window
        self.fault_count = fault_cnt

    def as_dict(self):
        return {
            "protocol_version": self.proto_ver,
            "bl_version": self.bl_version,
            "app_version": self.app_version if self.app_valid else None,
            "app_valid": self.app_valid,
            "backup_valid": self.backup_valid,
            "in_session": self.in_session,
            "max_app_size": self.max_app_size,
            "max_window": self.max_window,
            "fault_resets": self.fault_count,
        }


class BootClient:
    def __init__(self, port, baud=115200, log=print):
        self.port = port
        self.baud = int(baud)
        self.log = log or (lambda *_: None)
        self.ser = None
        self._parser = p.ResponseParser()
        self._rxq = deque()
        self._logbuf = bytearray()
        self._seq = 0

    # ---------------- 生命周期 ----------------

    def open(self):
        if self.ser is None or not self.ser.is_open:
            if str(self.port).startswith("tcp:") or str(self.port).startswith("tcp://"):
                addr = str(self.port).split(":", 1)[1].lstrip("/")
                host, _, port_s = addr.rpartition(":")
                try:
                    self.ser = TcpSerial(host, int(port_s), self.baud)
                except OSError as exc:
                    raise BootError("连接 TCP 串口 %s 失败: %s" % (addr, exc)) from exc
            else:
                try:
                    import serial  # type: ignore
                except ImportError as exc:
                    raise BootError("缺少 pyserial, 请先执行: pip install pyserial") from exc
                try:
                    self.ser = serial.Serial(
                        port=self.port, baudrate=self.baud, bytesize=8,
                        parity="N", stopbits=1, timeout=0.05,
                    )
                except Exception as exc:
                    raise BootError("打开串口 %s 失败: %s" % (self.port, exc)) from exc
                self.ser.dtr = True
                self.ser.rts = False
            self._reset_rx_state()

    def close(self):
        if self.ser is not None:
            try:
                self.ser.close()
            except Exception:
                pass
            self.ser = None

    def __enter__(self):
        self.open()
        return self

    def __exit__(self, exc_type, exc, tb):
        self.close()

    def _reset_rx_state(self):
        self._parser.reset()
        self._rxq.clear()
        self._logbuf.clear()
        if self.ser is not None:
            self.ser.reset_input_buffer()

    def _next_seq(self):
        self._seq = (self._seq + 1) & 0xFFFF
        return self._seq

    # ---------------- 底层收发 ----------------

    def _pump(self, duration=0.02):
        """读取串口并分发响应帧与日志, 返回读取到的字节数。"""
        deadline = time.monotonic() + duration
        got = 0
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            waiting = self.ser.in_waiting
            if waiting:
                chunk = self.ser.read(min(waiting, 4096))
            else:
                self.ser.timeout = min(0.02, max(0.001, remaining))
                chunk = self.ser.read(1)
                self.ser.timeout = 0.05
            if chunk:
                got += len(chunk)
                self._logbuf.extend(chunk)
                if len(self._logbuf) > 65536:
                    del self._logbuf[:len(self._logbuf) - 65536]
                for frame in self._parser.feed(chunk):
                    self._rxq.append(frame)
            elif got > 0:
                break
        return got

    def get_log_text(self):
        """获取自上次 clear_log 以来收到的可打印文本 (去除协议帧字节)。"""
        data = bytes(self._logbuf)
        out = bytearray()
        i = 0
        n = len(data)
        while i < n:
            if i + 1 < n and data[i] == p.RSP_SOF0 and data[i + 1] == p.RSP_SOF1 and i + 8 <= n:
                length = struct.unpack("<H", data[i + 6:i + 8])[0]
                end = min(n, i + 8 + length + 2)
                i = end
                continue
            b = data[i]
            if b in (0x0A, 0x0D, 0x09) or 0x20 <= b <= 0x7E or b >= 0x80:
                out.append(b)
            i += 1
        return out.decode("utf-8", "replace")

    def clear_log(self):
        self._logbuf.clear()

    def raw_request(self, cmd, payload=b"", timeout=1.0, retries=2):
        """发送一帧并等待匹配响应, 返回 (status, payload)。

        retries 表示超时/CRC 错误时的额外重发次数; status != ST_OK 且非 BAD_CRC
        时立即返回结果由上层判断 (不盲目重发会改 Flash 的命令)。
        """
        last_err = "等待 0x%02X 响应超时" % cmd

        for attempt in range(retries + 1):
            seq = self._next_seq()
            frame = p.pack_request(cmd, seq, payload)
            self.ser.write(frame)
            self.ser.flush()

            deadline = time.monotonic() + timeout
            retry_now = False
            while time.monotonic() < deadline:
                self._pump(min(0.03, max(0.001, deadline - time.monotonic())))
                while self._rxq:
                    rcmd, status, rseq, rpayload = self._rxq.popleft()
                    if rseq != seq or rcmd != cmd:
                        continue
                    if status == p.ST_BAD_CRC:
                        if attempt < retries:
                            last_err = "设备报告帧 CRC 错误"
                            retry_now = True
                        else:
                            return status, rpayload
                        break
                    return status, rpayload
                if retry_now:
                    break
        raise BootError("与设备通信失败 (%s)" % last_err)

    def ping(self, timeout=0.5, retries=1):
        status, payload = self.raw_request(p.CMD_PING, b"", timeout=timeout, retries=retries)
        if status != p.ST_OK:
            raise BootError("PING 失败: " + p.status_text(status))
        return DeviceInfo(payload)

    # ---------------- 模式切换 ----------------

    def try_ping_bl(self, duration=1.0):
        """在 duration 秒内探测是否已处于 BL (不发送唤醒序列)。"""
        deadline = time.monotonic() + duration
        while time.monotonic() < deadline:
            try:
                return self.ping(timeout=0.4, retries=0)
            except BootError:
                continue
        return None

    def enter_bootloader(self, timeout=10.0):
        """确保设备进入 Bootloader。

        1. 先 ping: 已在 BL 则立即返回 (若 APP 占线不会被误伤, APP 不实现 PING 响应)。
        2. 发送唤醒序列 UBPENTER (先尝试 115200, 再尝试当前波特率), 等待 APP 软复位。
        3. 持续轮询 PING 直到 BL 应答。
        """
        self.open()
        # 先按当前波特率探测, 再按默认 115200 探测 (防止设备已回退默认波特率)
        bauds_probe = []
        for b in (self.baud, 115200):
            if b not in bauds_probe:
                bauds_probe.append(b)
        for index, b in enumerate(bauds_probe):
            if self.ser.baudrate != b:
                self.ser.baudrate = b
            self.baud = b
            info = self.try_ping_bl(duration=0.6 if index == 0 else 0.8)
            if info is not None:
                self.log("设备已在 Bootloader 模式 (BL %s, %d baud)" % (info.bl_version, b))
                return info

        deadline = time.monotonic() + timeout
        attempt = 0
        while time.monotonic() < deadline:
            b = bauds_probe[attempt % len(bauds_probe)]
            attempt += 1
            try:
                if self.ser.baudrate != b:
                    self.ser.baudrate = b
                self.baud = b
                self._reset_rx_state()
                self.ser.write(p.WAKEUP_SEQ)
                self.ser.flush()
                self.log("已发送升级唤醒序列 (%d baud), 等待设备重启..." % b)
            except Exception as exc:
                raise BootError("串口发送失败: %s" % exc) from exc

            # 给 APP 留出接收 8 字节 + 复位的时间 (约 0.3~0.6s)
            wake_deadline = min(deadline, time.monotonic() + 1.2)
            while time.monotonic() < wake_deadline:
                self._pump(0.05)
                try:
                    info = self.ping(timeout=0.2, retries=0)
                    self.log("已进入 Bootloader 模式 (BL %s)" % info.bl_version)
                    return info
                except BootError:
                    pass
            # 连续两轮都没成功时打印提示一次
            if attempt == 4:
                self.log("仍未收到 BL 应答, 持续重试 (也可按住 PC13 复位或检查接线)...")
        raise BootError("进入 Bootloader 超时: 请确认串口连接, 或按住 PC13 后复位开发板")

    def switch_baud(self, target_baud):
        """在 BL 模式下切换串口波特率。成功返回 True, 失败自动回退 115200 并返回 False。"""
        target_baud = int(target_baud)
        if target_baud == self.baud:
            return True

        status, _ = self.raw_request(
            p.CMD_SET_BAUD, struct.pack("<I", target_baud), timeout=1.5, retries=1)
        if status != p.ST_OK:
            self.log("设置波特率被拒 (%s), 保持 %d" % (p.status_text(status), self.baud))
            return False

        time.sleep(0.08)
        self.ser.baudrate = target_baud
        self.baud = target_baud
        self._reset_rx_state()

        # 3 秒内发 PING 确认新波特率链路可用 (设备 3s 无合法帧会自动回退 115200)
        ok = False
        deadline = time.monotonic() + 1.8
        while time.monotonic() < deadline:
            try:
                self.ping(timeout=0.3, retries=0)
                ok = True
                break
            except BootError:
                continue

        if ok:
            self.log("波特率已切换至 %d" % target_baud)
            return True

        # 回退 115200, 等待设备端超时退回 115200
        self.log("切换 %d 无应答, 自动回退 115200..." % target_baud)
        self.ser.baudrate = 115200
        self.baud = 115200
        self._reset_rx_state()
        time.sleep(3.2)
        info = self.try_ping_bl(duration=3.0)
        if info is None:
            raise BootError("波特率回退后仍无法通信, 请手动复位开发板")
        self.log("已回退至 115200, 本次升级将使用 115200")
        return False

    # ---------------- 升级 / 回滚 / 重启 ----------------

    def _send_begin(self, header300, allow_downgrade, window):
        flags = p.BEGIN_FLAG_DOWNGRADE if allow_downgrade else 0
        payload = header300 + struct.pack("<HH", flags, window)
        # 备份+擦除可能需要数秒, 此处绝不因超时而盲目重发 BEGIN (避免二次擦除)
        status, rpayload = self.raw_request(
            p.CMD_BEGIN, payload, timeout=60.0, retries=0)
        if status != p.ST_OK:
            raise BootError("BEGIN 被拒绝: " + p.status_text(status))
        if len(rpayload) < 4:
            raise BootError("BEGIN 响应缺少续传偏移")
        return struct.unpack("<I", rpayload[:4])[0]

    def _stream_data(self, package, start_off, window, chunk, progress_cb=None, confirmed=None):
        """从 start_off 起按窗口连续发送直到设备确认收齐 package。返回确认偏移。"""
        pkg_len = len(package)
        ack_off = start_off
        sent_off = start_off
        # 重传时发送位置可能回退，仍可接收之前在途帧和 BEGIN 已确认的偏移。
        high_water = confirmed if confirmed is not None else start_off
        last_progress = time.monotonic()
        last_retx = 0.0
        last_report = 0.0
        stalls = 0
        reported_done = False

        while ack_off < pkg_len:
            # 1. 非阻塞收取 ACK (累积确认偏移)
            retry_crc = False
            self._pump(0.004)
            while self._rxq:
                rcmd, status, _seq, rpayload = self._rxq.popleft()
                if rcmd != p.CMD_DATA:
                    continue
                if status == p.ST_BAD_CRC:
                    retry_crc = True
                    continue
                if status != p.ST_OK:
                    raise BootError("DATA 阶段写入异常: " + p.status_text(status))
                if len(rpayload) != 4:
                    raise BootError("DATA 响应缺少确认偏移")
                new_off = struct.unpack("<I", rpayload)[0]
                if not HEADER_SIZE <= new_off <= high_water or (new_off != pkg_len and new_off % 4):
                    raise BootError("DATA 确认偏移异常: %d" % new_off)
                if new_off > ack_off:
                    ack_off = new_off
                    last_progress = time.monotonic()
                    stalls = 0
                    if sent_off < ack_off:
                        sent_off = ack_off

            # 2. 窗口未满则继续填充发送
            sent_now = False
            while sent_off < pkg_len:
                end = min(sent_off + chunk, pkg_len)
                if end - ack_off > window:
                    break
                payload = struct.pack("<I", sent_off) + package[sent_off:end]
                seq = self._next_seq()
                self.ser.write(p.pack_request(p.CMD_DATA, seq, payload))
                sent_off = end
                high_water = max(high_water, end)
                sent_now = True
            if sent_now:
                self.ser.flush()

            now = time.monotonic()
            if progress_cb and (now - last_report >= 0.1 or ack_off >= pkg_len):
                progress_cb(ack_off - HEADER_SIZE, pkg_len - HEADER_SIZE)
                reported_done = ack_off >= pkg_len
                last_report = now

            # CRC 错帧不带偏移。与 ACK 超时共用重试上限，持续噪声也能退出。
            # 低波特率时至少留出一帧实际传输的时间。
            stall_limit = max(0.5, (chunk + 14) * 10 / self.baud + 0.1)
            if (ack_off < pkg_len and (retry_crc or now - last_progress > stall_limit)
                    and now - last_retx > 0.2):
                stalls += 1
                sent_off = ack_off
                last_retx = now
                self.log("\n从确认偏移 %d 重传未确认数据 (第 %d 次)..." % (ack_off, stalls))
                if stalls >= 40:
                    raise BootError("数据传输多次重传仍无进展, 设备可能已断开或正在回滚")

        if progress_cb and not reported_done:
            progress_cb(pkg_len - HEADER_SIZE, pkg_len - HEADER_SIZE)
        return ack_off

    def upgrade(self, package, baud=None, window=4096, chunk=1024,
                allow_downgrade=False, auto_reboot=True, resume=True,
                progress_cb=None, verify_boot=True):
        """完整升级流程。package 为带 300B 包头的签名包字节。"""
        magic, size, _, _, _, _ = parse_manifest(package)
        if magic != MAGIC or size != len(package) - HEADER_SIZE:
            raise BootError("签名包格式或长度不符，已取消发送")
        info = self.enter_bootloader()
        if info.proto_ver != p.UBP_VERSION or info.max_window < 1024:
            raise BootError("设备的 UBP 版本或传输窗口不兼容")
        if size > info.max_app_size:
            raise BootError("固件超过设备 APP 分区上限")

        if baud and int(baud) != self.baud:
            self.switch_baud(baud)

        window = max(1024, min(int(window), info.max_window, 4096))
        # 除最后一帧外，按 4 字节对齐以匹配设备的 Flash 写入偏移。
        chunk = max(64, min((int(chunk) // 4) * 4, p.MAX_PAYLOAD - 4))

        header300 = bytes(package[:HEADER_SIZE])
        confirmed = self._send_begin(header300, allow_downgrade, window)

        if not HEADER_SIZE <= confirmed <= len(package) or (confirmed != len(package) and confirmed % 4):
            raise BootError("BEGIN 续传偏移异常: %d" % confirmed)
        start_off = confirmed if resume else HEADER_SIZE
        if start_off > HEADER_SIZE:
            self.log("断点续传: 设备已确认 %d / %d 字节固件" % (start_off - HEADER_SIZE, len(package) - HEADER_SIZE))

        for attempt in range(3):
            self._stream_data(package, start_off, window, chunk, progress_cb, confirmed)
            # 复位日志可能和命令应答同时到达，发命令之前清空旧日志。
            self.clear_log()
            end_payload = b"\x00" if auto_reboot else b"\x01"
            status, rpayload = self.raw_request(
                p.CMD_END, end_payload, timeout=15.0, retries=2)

            if status == p.ST_OK:
                break

            # END 返回未收齐偏移时, 从该偏移补齐尾部数据后重新 END
            if status == p.ST_BAD_STATE and len(rpayload) >= 4:
                next_off = struct.unpack("<I", rpayload[:4])[0]
                if attempt < 2 and HEADER_SIZE <= next_off < len(package) and next_off % 4 == 0:
                    self.log("尾部数据未收齐 (设备已收到 %d), 补齐后重发 END" % next_off)
                    start_off = confirmed = next_off
                    continue

            raise BootError("升级失败 (%s): %s" % ("0x%02X" % status, p.status_text(status)))

        if not auto_reboot:
            self.log("固件写入与提交成功 (设备按要求停留在 Bootloader)")
            return True

        self.log("固件写入与提交成功, 设备正在复位启动新固件...")
        if verify_boot:
            # END 应答发出后设备还有 600ms 才复位, 趁此立即切回默认波特率监听启动日志
            self._confirm_boot("固件已提交", 8.0)
        return True

    def _confirm_boot(self, action, duration):
        self.ser.baudrate = 115200
        self.baud = 115200
        if not self.watch_boot(duration):
            raise BootError("%s，但未确认 APP 启动，请检查 115200 串口日志" % action)

    def watch_boot(self, duration=8.0):
        """监听复位后的串口日志直到看到 APP 启动日志或超时。"""
        deadline = time.monotonic() + duration
        seen_started = False
        while time.monotonic() < deadline:
            self._pump(0.05)
            txt = self.get_log_text()
            if re.search(r"APP v[0-9]+\.[0-9]+ started\b", txt):
                seen_started = True
                # 再收 0.4s 打印完整启动信息即可返回
                extra_end = time.monotonic() + 0.4
                while time.monotonic() < extra_end:
                    self._pump(0.05)
                break
            if "APP jump failed" in txt or "Waiting for UBP" in txt:
                break
        txt = self.get_log_text().strip("\r\n")
        if txt:
            self.log("---- 设备启动日志 ----")
            for line in txt.splitlines():
                s = line.strip()
                if s and not s.startswith("0x"):
                    self.log("  " + s)
            self.log("----------------------")
        return seen_started

    def rollback(self):
        """在 BL 下触发从备份区恢复旧固件并重启。"""
        self.open()
        self.enter_bootloader()
        self.clear_log()
        status, _ = self.raw_request(p.CMD_ROLLBACK, b"", timeout=5.0, retries=0)
        if status != p.ST_OK:
            raise BootError("回滚失败: " + p.status_text(status))
        self.log("回滚指令已接受, 正在从备份恢复上一版固件...")
        # 恢复备份与写入期间设备尚未启动 APP, 提前切回默认波特率等待复位后的日志
        self._confirm_boot("回滚指令已接受", 12.0)

    def reboot(self, wait_app=False):
        self.open()
        self.enter_bootloader()
        self.clear_log()
        status, _ = self.raw_request(p.CMD_REBOOT, b"", timeout=3.0, retries=0)
        if status != p.ST_OK:
            raise BootError("重启失败: " + p.status_text(status))
        self.log("重启指令已发送")
        if wait_app:
            self._confirm_boot("重启指令已发送", 8.0)

    def abort(self):
        self.open()
        status, _ = self.raw_request(p.CMD_ABORT, b"", timeout=3.0, retries=0)
        if status != p.ST_OK:
            raise BootError("中止失败: " + p.status_text(status))

    def query_info(self, enter_bl=True, stay=False):
        """查询设备状态。默认若在 APP 模式则唤醒进 BL 查询后自动重启回 APP。"""
        self.open()
        info = self.try_ping_bl(duration=0.8)
        if info is not None:
            return info, True

        if not enter_bl:
            return None, False

        info = self.enter_bootloader()
        if not stay and not info.in_session:
            status, _ = self.raw_request(p.CMD_REBOOT, b"", timeout=2.0, retries=1)
            if status == p.ST_OK:
                self.log("查询完成, 已重启设备返回原运行模式")
        return info, True
