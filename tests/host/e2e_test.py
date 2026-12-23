#!/usr/bin/env python3
"""UBP Bootloader + Python CLI 全链路端到端测试 (PC 仿真环境, 无硬件依赖)。

直接驱动仓库真实的 bootloader/src/*.c 与 app/src/main.c (编译成 bl_sim.exe),
通过 tcp:127.0.0.1:<port> 调用 tools/bl.py 与 BootClient。

覆盖:
  T01 签名与验签正反例 (sign/verify 正常与篡改样本拒绝)
  T02 首次安装裸 BIN v1.1: 自动签名 + 切 921600 + 窗口传输 + 启动验证
  T03 info 查询: 自动唤醒进 BL 查询并自动重启回 APP
  T04 升级 v1.1 (48KB) -> v1.2 (200KB): 跨 128KB 扇区按需擦除与自动备份
  T05 拒绝降级: 默认拒绝低于已装版本的签名包且旧固件完好
  T06 拒绝伪造签名与篡改固件内容, 摘要不符时自动恢复旧固件
  T07 会话内断点续传: 断开重连后重发 BEGIN 从已确认偏移继续, 随后 ABORT 回滚
  T08 3% DATA 帧随机丢失下自动重传收敛完成升级
  T09 rollback 命令从备份恢复上一版固件
  T10 真实断电注入 (taskkill /F 强杀进程, Flash 文件持久化):
      (a) 已写墓碑+擦除+部分 DATA 后强杀: 重启判无效停在 BL, 备份完好, rollback 恢复
  T10b 元数据提交完成后立即强杀: 重启直接运行已提交的新固件
  T10c 首次安装无备份时写入中强杀: 重启停恢复模式, 重发签名包救砖成功

用法: python tests/host/e2e_test.py
"""

import hashlib
import json
import os
import random
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools"))

from ubp import crypto, protocol as p
from ubp.client import BootClient, BootError

SIM_EXE = os.path.join(ROOT, "tests", "host", "build", "bl_sim.exe")
BUILD_DIR = os.path.join(ROOT, "tests", "host", "build", "e2e")

APP_ADDR = 0x08008000


def make_test_app(size, tag_byte):
    """生成一个向量表合法的测试固件 (MSP=0x20020000, Reset=0x08008101)。"""
    rng = random.Random(tag_byte * 7919 + size)
    body = bytearray(rng.getrandbits(8) for _ in range(size))
    struct.pack_into("<II", body, 0, 0x20020000, APP_ADDR + 0x101)
    # 写入标记字符串便于区分
    tag = ("TEST-FW-%d-%d" % (size, tag_byte)).encode()
    body[16:16 + len(tag)] = tag
    return bytes(body)


def cli(*args):
    cmd = [sys.executable, os.path.join(ROOT, "tools", "bl.py")] + list(args)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    return r.returncode, r.stdout, r.stderr


class SimDevice:
    def __init__(self, port):
        self.port = port
        self.work = tempfile.mkdtemp(prefix="ubp_sim_")
        self.flash_path = os.path.join(self.work, "flash.img")
        self.state_path = os.path.join(self.work, "state.txt")
        self.ctrl_path = os.path.join(self.work, "ctrl.txt")
        self.proc = None

    def start(self, clean=False):
        cmd = [
            SIM_EXE, "--port", str(self.port),
            "--flash", self.flash_path,
            "--state", self.state_path,
            "--ctrl", self.ctrl_path,
        ]
        if clean:
            cmd.append("--clean")
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # 等监听端口就绪
        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.3):
                    pass
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("模拟器端口未就绪")

    def kill_power(self):
        """模拟直接拔掉电源 (不留任何清理、不写回缓存)。"""
        if self.proc and self.proc.poll() is None:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(self.proc.pid)],
                           capture_output=True)
        self.proc = None

    def stop(self):
        self.kill_power()

    def read_state(self):
        try:
            with open(self.state_path, "r", encoding="utf-8") as f:
                txt = f.read()
        except OSError:
            return {}
        out = {}
        for line in txt.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                out[k] = v
        return out

    def write_ctrl(self, text):
        with open(self.ctrl_path, "w", encoding="utf-8") as f:
            f.write(text)

    @property
    def addr(self):
        return "tcp:127.0.0.1:%d" % self.port


def wait_until(pred, timeout=12.0, interval=0.2):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if pred():
            return True
        time.sleep(interval)
    return False


def prepare_keys(tmp_dir):
    # 用仓库演示密钥 (公钥已编译进 boot_pubkey.c)
    return (crypto.DEFAULT_PRIVATE_KEY, crypto.DEFAULT_PUBLIC_KEY)


def t01_sign_and_verify(tmp_dir, app_v10):
    bin_path = os.path.join(tmp_dir, "App_v1.0.bin")
    sig_path = os.path.join(tmp_dir, "App_v1.0.signed.bin")
    with open(bin_path, "wb") as f:
        f.write(app_v10)

    rc, out, err = cli("sign", bin_path, "--version", "1.0", "-o", sig_path)
    assert rc == 0, f"sign failed: {out} {err}"
    rc, out, err = cli("verify", sig_path)
    assert rc == 0 and "PASS" in out, f"verify failed: {out} {err}"

    # 反例: 篡改 3 个位置都必须 FAIL
    orig = open(sig_path, "rb").read()
    for pos, expect in ((1, "magic"), (50, "signature"), (400, "sha256")):
        b = bytearray(orig)
        b[pos] ^= 0x01
        bad = os.path.join(tmp_dir, "bad_%d.bin" % pos)
        with open(bad, "wb") as f:
            f.write(b)
        rc, out, err = cli("verify", bad)
        assert rc == 1 and "FAIL" in (out + err), f"tamper at {pos} not caught: {out} {err}"
    print("PASS T01: sign / verify 正反例")


def run_tests():
    os.makedirs(BUILD_DIR, exist_ok=True)
    tmp_dir = BUILD_DIR
    priv_path, pub_path = prepare_keys(tmp_dir)
    priv = crypto.load_private_key(priv_path)
    pub = crypto.load_public_key(pub_path)

    app_v10 = make_test_app(4 * 1024, 10)
    app_v11 = make_test_app(48 * 1024, 11)
    app_v12 = make_test_app(200 * 1024, 12)

    t01_sign_and_verify(tmp_dir, app_v10)

    port = 19230
    dev = SimDevice(port)
    pkg_v10 = crypto.build_package_from_bytes(app_v10, "1.0", priv)
    pkg_v11 = crypto.build_package_from_bytes(app_v11, "1.1", priv)
    pkg_v12 = crypto.build_package_from_bytes(app_v12, "1.2", priv)

    pkg_v10_path = os.path.join(tmp_dir, "v10.signed.bin")
    pkg_v11_path = os.path.join(tmp_dir, "v11.signed.bin")
    pkg_v12_path = os.path.join(tmp_dir, "v12.signed.bin")
    for path, pkg in ((pkg_v10_path, pkg_v10), (pkg_v11_path, pkg_v11), (pkg_v12_path, pkg_v12)):
        with open(path, "wb") as f:
            f.write(pkg)

    bin_v11_path = os.path.join(tmp_dir, "raw_v11.bin")
    with open(bin_v11_path, "wb") as f:
        f.write(app_v11)

    dev.start(clean=True)
    try:
        # ---- T02: 首次安装裸 BIN (自动签名) + 自动切 921600 ----
        t0 = time.time()
        rc, out, err = cli("flash", "--port", dev.addr, bin_v11_path, "--version", "1.1")
        assert rc == 0, f"T02 upgrade raw bin failed:\n{out}\n{err}"
        print(f"PASS T02: 首次安装裸 BIN v1.1 (48KB) 自动签名+升级成功, 耗时 {time.time()-t0:.2f}s")

        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.1", f"bad state: {st}"

        # info 查询
        rc, out, err = cli("info", dev.addr, "--json")
        assert rc == 0, f"info failed: {out} {err}"
        info = json.loads(out)
        assert info["app_valid"] and info["app_version"] == "v1.1", info
        assert info["backup_valid"] is False, info
        print("PASS T03: info 自动唤醒进 BL 查询并自动重启回 APP")

        # ---- T04: 升级到 v1.2 (200KB, 覆盖 Sector 5) ----
        rc, out, err = cli("upgrade", dev.addr, pkg_v12_path, "--baud", "921600")
        assert rc == 0, f"T04 upgrade v1.2 failed:\n{out}\n{err}"
        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.2", st
        print("PASS T04: 升级 v1.1 -> v1.2 (200KB, 跨 128KB 扇区) 并自动备份旧固件")

        # ---- T05: 拒绝降级 ----
        rc, out, err = cli("upgrade", dev.addr, pkg_v11_path)
        assert rc != 0 and ("DOWNGRADE" in out + err or "拒绝降级" in out + err), f"T05 downgrade not rejected:\n{out}\n{err}"
        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.2", st
        assert wait_until(lambda: dev.read_state().get("baud") == "921600", timeout=1), dev.read_state()
        assert wait_until(lambda: dev.read_state().get("baud") == "115200", timeout=5), dev.read_state()
        rc, out, err = cli("info", dev.addr, "--stay", "--json")
        assert rc == 0, f"T05 reconnect at 115200 failed:\n{out}\n{err}"
        assert json.loads(out)["app_version"] == "v1.2", out
        print("PASS T05: 降级被拒绝，默认波特率可重连且旧固件 v1.2 完好")

        # ---- T06: 篡改包拒绝 (签名错 / 载荷错在 BL 端拦截) ----
        bad_sig = bytearray(pkg_v12)
        bad_sig[50] ^= 0xFF
        bad_sig_path = os.path.join(tmp_dir, "bad_sig_v12.bin")
        with open(bad_sig_path, "wb") as f:
            f.write(bad_sig)
        # 升级前先本地预检 (默认开 --public), 再测绕过本地预检直接打设备 (--public 空)
        rc, out, err = cli("upgrade", dev.addr, bad_sig_path, "--version", "1.2")
        # bad_sig 会被当原始 bin 重签 --version, 因此直接测原始包不发 --version:
        rc, out, err = cli("upgrade", dev.addr, bad_sig_path, "--public", "")
        assert rc != 0 and "签名" in (out + err), f"T06a bad sig accepted:\n{out}\n{err}"

        bad_payload = bytearray(pkg_v12)
        bad_payload[-100] ^= 0x01
        bad_pay_path = os.path.join(tmp_dir, "bad_pay_v12.bin")
        with open(bad_pay_path, "wb") as f:
            f.write(bad_payload)
        rc, out, err = cli("upgrade", dev.addr, bad_pay_path, "--public", "")
        assert rc != 0 and ("SHA-256" in out + err or "摘要" in out + err), f"T06b corrupted payload not caught:\n{out}\n{err}"
        # 摘要错误发生在写完后的 END: 设备应已触发备份恢复 (或重启后恢复) 保持 v1.2
        time.sleep(3.0)
        st = dev.read_state()
        print("   T06b 后状态:", st)
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.2", st
        print("PASS T06: 伪造签名与固件内容篡改均被拦截, 旧固件自动恢复")

        # ---- T07: 会话内断点续传 ----
        c = BootClient(dev.addr, log=lambda *a: None)
        with c:
            c.enter_bootloader()
            c.switch_baud(115200)
            # 开始 BEGIN 并发一半数据后主动断开串口连接 (模拟上位机崩溃退出)
            flags = 1  # 允许降级: 当前 v1.2, 故意刷 v1.1 测试续传
            status, rp = c.raw_request(p.CMD_BEGIN, pkg_v11[:crypto.HEADER_SIZE] + struct.pack("<HH", flags, 4096), timeout=60, retries=0)
            assert status == p.ST_OK, rp
            sent = crypto.HEADER_SIZE
            # 发送约 30% 数据
            target = crypto.HEADER_SIZE + int((len(pkg_v11) - crypto.HEADER_SIZE) * 0.3)
            target -= (target - crypto.HEADER_SIZE) % 4
            while sent < target:
                chunk = pkg_v11[sent:sent + 512]
                c.ser.write(p.pack_request(p.CMD_DATA, 1, struct.pack("<I", sent) + chunk))
                c.ser.flush()
                sent += len(chunk)
                time.sleep(0.01)
            time.sleep(0.3)
            c.close()

        # 重连上位机, 发同一包 BEGIN, 检查设备返回的 next_offset > 300 (续传)
        c2 = BootClient(dev.addr, log=lambda *a: None)
        with c2:
            c2.enter_bootloader()
            status, rp = c2.raw_request(p.CMD_BEGIN, pkg_v11[:crypto.HEADER_SIZE] + struct.pack("<HH", 1, 4096), timeout=60, retries=0)
            assert status == p.ST_OK
            resumed_off = struct.unpack("<I", rp[:4])[0]
            assert resumed_off > crypto.HEADER_SIZE, f"expected resume offset, got {resumed_off}"
            c2.abort()
        print(f"PASS T07: 会话内断点续传 (断线时已确认偏移 {resumed_off} > 300)")

        # ---- T08: 随机丢包 3% 下完整升级 v1.3 ----
        pkg_v13_path = os.path.join(tmp_dir, "v13.signed.bin")
        with open(pkg_v13_path, "wb") as f:
            f.write(crypto.build_package_from_bytes(app_v12, "1.3", priv))
        dev.write_ctrl("drop_data_pct=3\n")
        time.sleep(0.2)
        rc, out, err = cli("upgrade", dev.addr, pkg_v13_path, "--baud", "115200", "--window", "4096")
        dev.write_ctrl("drop_data_pct=0\n")
        assert rc == 0, f"T08 lossy transfer failed:\n{out}\n{err}"
        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.3", st
        print("PASS T08: 3% 帧随机丢包下自动重传收敛, 固件完好")

        # ---- T09: rollback 命令恢复上一版 (v1.2) ----
        rc, out, err = cli("rollback", dev.addr)
        assert rc == 0, f"T09 rollback failed:\n{out}\n{err}"
        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.2", st
        print("PASS T09: rollback 命令从备份恢复上一版 v1.2")

        # ---- T10: 设备确认写入部分数据后立即终止仿真 ----
        # v1.2 升级到 v1.4，BEGIN 完成时设备已创建备份并擦除 APP。
        pkg_v14 = crypto.build_package_from_bytes(make_test_app(200 * 1024, 14), "1.4", priv)
        with BootClient(dev.addr, log=None) as c_kill:
            c_kill.enter_bootloader()
            offset = c_kill._send_begin(pkg_v14[:crypto.HEADER_SIZE], allow_downgrade=False, window=4096)
            assert offset == crypto.HEADER_SIZE, offset
            stop = offset + 30 * 1024
            while offset < stop:
                end = min(offset + 1020, stop)
                status, response = c_kill.raw_request(p.CMD_DATA, struct.pack("<I", offset) + pkg_v14[offset:end])
                assert status == p.ST_OK and struct.unpack("<I", response)[0] == end, (status, response)
                offset = end
            dev.kill_power()

        dev.start(clean=False)
        time.sleep(1.5)
        st = dev.read_state()
        print("   擦写中强杀断电重启后状态:", st)
        # 元数据已写墓碑, APP 为半成品: 必须判无效并停在 BL, 绝不跳 APP
        assert st.get("app_valid") == "0" and st.get("context") == "1" and st.get("backup_valid") == "1", st
        # 备份元数据独立存放未被擦除: 用 rollback 命令从备份恢复 v1.2
        rc, out, err = cli("rollback", dev.addr)
        assert rc == 0, f"rollback after power loss failed:\n{out}\n{err}"
        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.2", st
        print("PASS T10: 擦写中途真实断电(强杀)后不执行半成品, 备份完好且可 rollback 恢复 v1.2")

        # (b) 提交元数据完成后立即断电 -> 重启后必须运行新版本 v1.3
        pkg_v13 = crypto.build_package_from_bytes(app_v12, "1.3", priv)
        c3 = BootClient(dev.addr, log=lambda *a: None)
        with c3:
            c3.enter_bootloader()
            c3.upgrade(pkg_v13, auto_reboot=False, verify_boot=False)
        dev.kill_power()
        dev.start(clean=False)
        time.sleep(1.5)
        st = dev.read_state()
        assert st.get("app_valid") == "1" and st.get("app_ver") == "1.3", st
        print("PASS T10b: 元数据提交后断电重启直接运行已提交的新固件 v1.3")

        # (c) 首次安装无备份时写入中掉电 -> 停在恢复模式, 重新发送即可救砖
        dev.stop()
        dev2 = SimDevice(port + 1)
        dev2.start(clean=True)
        try:
            time.sleep(1.0)
            ck = BootClient(dev2.addr, log=lambda *a: None)
            ck.open()
            ck.enter_bootloader()
            off0 = ck._send_begin(pkg_v11[:crypto.HEADER_SIZE], allow_downgrade=False, window=4096)
            assert off0 == crypto.HEADER_SIZE
            status, response = ck.raw_request(p.CMD_DATA, struct.pack("<I", off0) + pkg_v11[off0:off0 + 1020])
            assert status == p.ST_OK and struct.unpack("<I", response)[0] == off0 + 1020, (status, response)
            dev2.kill_power()
            ck.close()
            dev2.start(clean=False)
            time.sleep(1.5)
            st = dev2.read_state()
            assert st.get("app_valid") == "0" and st.get("backup_valid") == "0", st
            rc, out, err = cli("upgrade", dev2.addr, pkg_v11_path, "--baud", "921600")
            assert rc == 0, f"rescue upgrade failed:\n{out}\n{err}"
            st = dev2.read_state()
            assert st.get("app_valid") == "1" and st.get("app_ver") == "1.1", st
            print("PASS T10c: 首次安装写入中途断电无备份可回滚, 停在恢复模式后重发成功救砖")
        finally:
            dev2.stop()

        print("\n全部端到端测试通过。")
    finally:
        dev.stop()


if __name__ == "__main__":
    run_tests()
