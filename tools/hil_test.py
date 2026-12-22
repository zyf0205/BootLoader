#!/usr/bin/env python3
"""Bootloader 板级回归脚本（YMODEM 发送端 + 串口日志采集）

依赖: pip install pyserial

用法示例:
    python tools/hil_test.py send --port COM3 --file App.signed.bin --follow 3
    python tools/hil_test.py listen --port COM3 --seconds 5

send 子命令流程:
    1. 打开串口, 可选执行 --reset-cmd 复位开发板 (也可按提示手动复位)
    2. 等待 Bootloader 进入升级模式 (捕获 'C')
    3. 发送 YMODEM 文件头 -> 接收 ACK + 'C'
    4. 发送 SOH/STX 数据包(逐包等 ACK), EOT 两次, 结束空文件头
    5. 等待升级结果日志, 可选继续监听复位后的 APP 启动日志
"""

import argparse
import os
import subprocess
import sys
import time

SOH = 0x01
STX = 0x02
EOT = 0x04
ACK = 0x06
NAK = 0x15
CAN = 0x18
CRC_C = 0x43

DEFAULT_TIMEOUT = 30.0
FIRST_PACKET_TIMEOUT = 60.0  # 首包期间执行签名校验、备份与擦除


def crc16(data):
    crc = 0
    for b in data:
        crc ^= (b << 8) & 0xFFFF
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def make_packet(seq, payload, size):
    if len(payload) > size:
        raise ValueError("payload larger than packet size")
    data = payload + bytes([0x1A]) * (size - len(payload))
    crc = crc16(data)
    return bytes([STX if size == 1024 else SOH, seq & 0xFF,
                  (~seq) & 0xFF]) + data + bytes([crc >> 8, crc & 0xFF])


class SerialLink:
    def __init__(self, port, baud):
        try:
            import serial  # type: ignore
        except ImportError as exc:
            raise SystemExit("缺少 pyserial: 请先执行 pip install pyserial") from exc
        self.ser = serial.Serial(port, baud, timeout=0.05)
        self.raw = bytearray()
        self.text = []
        self._pending_text = bytearray()
        self.invite_seen = False

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass

    def _record(self, b):
        self.raw.append(b)
        # 独立的 'C' (行首且前面没有正在累积的文本, 或连续多个 'C')
        # 视为 YMODEM 邀请字符, 不计入文本缓冲
        if b == CRC_C and (not self._pending_text or
                           all(ch == CRC_C for ch in self._pending_text)):
            self.invite_seen = True
        if b in (0x0A, 0x0D) or 0x20 <= b <= 0x7E or b == 0x09:
            self._pending_text.append(b)
            if b == 0x0A:
                line = self._pending_text.decode("ascii", "replace")
                self.text.append(line)
                self._pending_text = bytearray()
                sys.stdout.write(line)
                sys.stdout.flush()

    def poll(self, timeout):
        """读取一个字节, 超时返回 None"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            b = self.ser.read(1)
            if b:
                self._record(b[0])
                return b[0]
        return None

    def drain(self, duration):
        end = time.time() + duration
        while time.time() < end:
            b = self.ser.read(1)
            if b:
                self._record(b[0])
            else:
                time.sleep(0.01)

    def wait_for_c(self, timeout):
        """等待 'C' 邀请字符 (仅统计独立出现的字节, 忽略日志文本里的 C)"""
        self.invite_seen = False
        deadline = time.time() + timeout
        while time.time() < deadline:
            self.poll(0.2)
            if self.invite_seen:
                return True
        return False

    def wait_response(self, timeout, allow_c=False):
        """等待 ACK/NAK/CAN CAN/C; 返回 ('ack'|'nak'|'can'|'c'|'timeout', None)"""
        deadline = time.time() + timeout
        last_can = False
        while time.time() < deadline:
            b = self.poll(0.2)
            if b is None:
                continue
            if b == ACK:
                return "ack", None
            if b == NAK:
                return "nak", None
            if b == CAN:
                if last_can:
                    return "can", None
                last_can = True
                continue
            last_can = False
            if allow_c and b == CRC_C:
                return "c", None
        return "timeout", None

    def text_so_far(self):
        if self._pending_text:
            return "".join(self.text) + self._pending_text.decode("ascii", "replace")
        return "".join(self.text)

    def wait_text(self, needles, timeout, fail_needles=()):
        """等待日志文本出现; 返回匹配到的字符串或 None"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            txt = self.text_so_far()
            for needle in fail_needles:
                if needle in txt:
                    return needle
            for needle in needles:
                if needle in txt:
                    return needle
            self.poll(0.2)
        return None


def maybe_reset(reset_cmd):
    if reset_cmd:
        print("执行复位命令: %s" % reset_cmd)
        subprocess.run(reset_cmd, shell=True, check=False)


def send_file(link, path, packet_size, stop_time, follow):
    with open(path, "rb") as f:
        payload = f.read()
    name = os.path.basename(path)
    if len(name) > 63:
        raise SystemExit("文件名过长 (YMODEM 文件头限 62 字节)")

    print("等待 Bootloader 发送 'C' ...")
    if not link.wait_for_c(10.0):
        # 可能已在等待状态且 'C' 已发过, 再等一轮
        print("未捕获到 'C', 继续等待 (请确认已进入升级模式)...")
        if not link.wait_for_c(stop_time):
            raise SystemExit("等待 'C' 超时: 请复位开发板并按住升级键, 或长按 APP 键进入升级模式")

    # 文件头包: 文件名\0大小\0...
    header = name.encode("ascii", "replace") + b"\x00" + str(len(payload)).encode() + b"\x00"
    pkt = make_packet(0, header, 128)

    for attempt in range(1, 4):
        link.ser.write(pkt)
        resp, _ = link.wait_response(10.0)
        if resp == "ack":
            break
        if resp == "can":
            print("\n发送端收到 CAN (接收端拒绝文件头)")
            return 10
        if resp == "timeout" and attempt == 3:
            raise SystemExit("发送文件头超时")
        print("\n文件头未确认 (%s), 重试 %d" % (resp, attempt))
    else:
        return 10

    # 文件头 ACK 后接收端会发 'C' 请求数据
    resp, _ = link.wait_response(10.0, allow_c=True)
    if resp == "can":
        return 10
    if resp != "c":
        # 部分发送器对 ACK+C 已在同一轮读到 C; 若未见 C 再等一会
        if not link.wait_for_c(5.0):
            print("\n警告: 未收到第二个 'C', 继续尝试发送数据包")

    # 数据包
    total = len(payload)
    seq = 1
    offset = 0
    while offset < total:
        chunk = payload[offset:offset + packet_size]
        pkt = make_packet(seq, chunk, packet_size)
        ok = False
        for attempt in range(1, 4):
            link.ser.write(pkt)
            timeout = FIRST_PACKET_TIMEOUT if (seq == 1 and offset == 0) else 10.0
            resp, _ = link.wait_response(timeout)
            if resp == "ack":
                ok = True
                break
            if resp == "can":
                print("\n接收端发送 CAN, 中止传输")
                return 10
            if resp == "timeout" and attempt == 3:
                raise SystemExit("数据包 %d 等待 ACK 超时" % seq)
            print("\n数据包 seq=%d 返回 %s, 重传" % (seq, resp))
        if not ok:
            return 10
        offset += len(chunk)
        seq = (seq + 1) & 0xFF
        sys.stdout.write("\r发送进度: %d/%d bytes" % (offset, total))
        sys.stdout.flush()
    print()

    # EOT 双握手: EOT -> NAK, EOT -> ACK + 'C'
    for attempt in range(1, 4):
        link.ser.write(bytes([EOT]))
        resp, _ = link.wait_response(10.0)
        if resp == "nak":
            break
        if resp == "ack":
            # 兼容单 EOT 直接进入结束空包阶段的发送器
            break
        if resp == "can":
            return 10
    link.ser.write(bytes([EOT]))
    resp, _ = link.wait_response(10.0, allow_c=True)
    if resp == "can":
        return 10
    if resp != "ack":
        print("\n第二次 EOT 返回 %s" % resp)

    # 结束空文件头 (seq 0, 128 字节全 0)
    empty = make_packet(0, b"\x00" * 128, 128)
    link.ser.write(empty)
    resp, _ = link.wait_response(10.0)
    if resp == "can":
        return 10
    if resp != "ack":
        print("\n结束空文件头返回 %s" % resp)

    # 等待升级结果或回滚日志
    result = link.wait_text(
        needles=("Update success!", "Update failed, restoring backup"),
        timeout=stop_time,
        fail_needles=("Error:", "FAILED"),
    )
    if result == "Update success!":
        print("\n结果: 升级成功")
        if follow > 0:
            print("继续监听 %d 秒..." % follow)
            link.drain(follow)
        return 0
    if result == "Update failed, restoring backup":
        print("\n结果: 升级失败, 正在自动恢复备份")
        if follow > 0:
            link.drain(follow)
        return 11
    if result in ("Error:", "FAILED"):
        follow_up = link.wait_text(
            needles=("Update failed, restoring backup", "Restarting receiver"),
            timeout=5.0,
        )
        if follow_up == "Update failed, restoring backup":
            print("\n结果: 升级失败, 正在自动恢复备份")
            if follow > 0:
                link.drain(follow)
            return 11
        print("\n结果: 接收端拒绝或失败")
        if follow > 0:
            link.drain(follow)
        return 10
    print("\n结果: 等待最终结果超时")
    return 1


def do_send(args):
    link = SerialLink(args.port, args.baud)
    try:
        # 先清空串口残留数据
        link.drain(0.2)
        if args.reset_cmd:
            maybe_reset(args.reset_cmd)
        elif args.prompt:
            input("请将开发板复位/长按进入升级模式 (看到 C 后按回车)...")
        rc = send_file(link, args.file, args.packet_size, args.timeout, args.follow)
        return rc
    finally:
        link.close()


def do_listen(args):
    link = SerialLink(args.port, args.baud)
    try:
        print("监听 %s, %d 秒, Ctrl+C 结束..." % (args.port, args.seconds))
        link.drain(args.seconds)
        return 0
    except KeyboardInterrupt:
        return 0
    finally:
        link.close()


def build_parser():
    parser = argparse.ArgumentParser(description="Bootloader 板级回归脚本")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("send", help="通过 YMODEM 发送签名包/普通文件")
    p.add_argument("--port", required=True, help="串口号, 如 COM3")
    p.add_argument("--baud", type=int, default=115200)
    p.add_argument("--file", required=True, help="待发送文件 (App.signed.bin)")
    p.add_argument("--packet-size", type=int, choices=(128, 1024), default=1024)
    p.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT,
                   help="等待最终结果的秒数")
    p.add_argument("--follow", type=float, default=2.0,
                   help="结果出现后继续监听日志的秒数 (观察 APP 启动)")
    p.add_argument("--reset-cmd", default="",
                   help="发送前执行的复位命令 (可选, 如 openocd 脚本)")
    p.add_argument("--prompt", action="store_true",
                   help="手动复位前等待回车提示")
    p.set_defaults(func=do_send)

    p = sub.add_parser("listen", help="监听串口日志")
    p.add_argument("--port", required=True)
    p.add_argument("--baud", type=int, default=115200)
    p.add_argument("--seconds", type=float, default=5.0)
    p.set_defaults(func=do_listen)

    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args) or 0
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
