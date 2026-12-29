"""F411 手动断电演示。只在显式指定的串口上发送演示包。"""
import argparse
import datetime
import hashlib
from pathlib import Path
import struct
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

from ubp import crypto, protocol as p
from ubp.client import BootClient

DEMO = Path(__file__).parent / "build" / "board"
SIZE = 200 * 1024


def prepare(binary, version):
    app = binary.read_bytes()
    if not 10 <= len(app) <= SIZE:
        raise ValueError("请先构建演示 APP，大小上限为 200 KiB")
    msp, reset = struct.unpack_from("<II", app)
    if not (0x20000000 < msp <= 0x20020000 and reset & 1 and
            0x08008009 <= reset < 0x08008000 + len(app)):
        raise ValueError("BIN 向量表与 F411 APP 分区不匹配")
    # 填充不同字节，ST-Link 回读时可区分旧版和写入一部分的候选版。
    image = app.ljust(SIZE, b"\xff" if version == "1.6" else b"\xa5")
    key = crypto.load_private_key(crypto.DEFAULT_PRIVATE_KEY)
    pkg = crypto.build_package_from_bytes(image, version, key)
    DEMO.mkdir(parents=True, exist_ok=True)
    name = DEMO / ("v" + version + ".bin")
    name.write_bytes(image)
    print(name, "SHA256", hashlib.sha256(image).hexdigest())
    (DEMO / ("v" + version + ".signed.bin")).write_bytes(pkg)
    return pkg


def pause_upgrade(client, package, percent):
    info = client.enter_bootloader()
    if not info.app_valid or info.app_version != "v1.6" or info.bl_version != "v5.1":
        raise RuntimeError("需要先安装 BL 5.1 和有效的 APP 1.6")
    offset = client._send_begin(package[:crypto.HEADER_SIZE], False, 4096)
    if offset != crypto.HEADER_SIZE:
        raise RuntimeError("检测到旧会话，请复位后重试")
    stop = offset + SIZE * percent // 100
    while offset < stop:
        end = min(stop, offset + 1020)
        status, reply = client.raw_request(
            p.CMD_DATA, struct.pack("<I", offset) + package[offset:end], retries=0)
        if status != p.ST_OK or reply != struct.pack("<I", end):
            raise RuntimeError((offset, status, reply))
        offset = end
    print(f"已确认 {offset - crypto.HEADER_SIZE} B ({percent}%)。请在 15 秒内断开板电源，再上电。", flush=True)


def capture(port, seconds=45):
    import serial

    DEMO.mkdir(parents=True, exist_ok=True)
    path = DEMO / (datetime.datetime.now().strftime("%Y%m%d-%H%M%S-%f") + ".log")
    print("监听 115200，日志写入", path, flush=True)
    with serial.Serial(port, 115200, timeout=0.1) as uart, path.open("wb") as out:
        start = time.monotonic()
        banner = None
        started = None
        recovered = False
        while time.monotonic() - start < seconds:
            raw = uart.readline()
            if not raw:
                continue
            t = time.monotonic() - start
            line = raw.decode("ascii", errors="replace").strip()
            out.write(("%.3f " % t).encode() + raw)
            out.flush()
            print(f"{t:7.3f}  {line}", flush=True)
            if "Bootloader v" in line and banner is None:
                banner = t
            if "Restoring backup firmware" in line:
                recovered = True
            if "APP v" in line and "started" in line:
                started = t
            if "APP healthy reported" in line and started is not None:
                if banner is not None:
                    print(f"首条 BL 版本日志到 APP 启动 {started - banner:.3f} s")
                print(f"启动到健康上报 {t - started:.3f} s，观察到恢复日志 {recovered}")
                return recovered
    raise RuntimeError("未收齐启动和健康日志，请检查供电、按键及串口日志")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("prepare", "install", "cut", "listen"))
    parser.add_argument("--port")
    parser.add_argument("--percent", type=int, choices=(0, 20, 80))
    args = parser.parse_args()
    if args.action != "prepare" and not args.port:
        parser.error("请用 --port 指定设备串口")
    if args.action == "cut" and args.percent is None:
        parser.error("请用 --percent 指定断电位置")
    if args.action == "listen":
        capture(args.port)
        return
    binary = ROOT / "app/build/app/App.bin"
    if args.action == "prepare":
        for version in ("1.6", "1.7"):
            prepare(binary, version)
        return
    package = prepare(binary, "1.6" if args.action == "install" else "1.7")
    with BootClient(args.port) as client:
        if args.action == "install":
            client.upgrade(package)
            return
        pause_upgrade(client, package, args.percent)
    if not capture(args.port):
        raise RuntimeError("缺少恢复日志，检查是否触发了会话超时")
    with BootClient(args.port) as client:
        info, _ = client.query_info()
        print(info.as_dict())
        if not info.app_valid or info.app_version != "v1.6" or info.fault_count or info.backup_valid:
            raise RuntimeError("恢复后版本或故障计数不符合预期")


if __name__ == "__main__":
    main()
