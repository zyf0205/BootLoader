"""可复现的 Flash 故障注入。先运行 build_sim.py，现场保存在 build/power 下。"""
import argparse
import hashlib
import struct
from pathlib import Path

from e2e_test import BUILD_DIR, SimDevice, make_test_app, crypto, BootClient, wait_until

from ubp import protocol as p
from ubp.client import BootError

OUT = Path(BUILD_DIR).parent / "power"
# Flash 文件以 0x08000000 为起点，下面的地址都是文件内偏移。
ACTIVE = 0x4000
BACKUP = 0x6000
APP = 0x8000
IMAGE_BACKUP = 0x40000
SNAPSHOT = 0x78000
SLOT = 304
SNAPSHOT_SIZE = 2 * SLOT + 12  # 两份元数据、CRC、提交字、完成字
OLD = make_test_app(4096, 10)
NEW = make_test_app(200 * 1024, 11)


def fill_half(image, base):
    record = image[base:base + SLOT]
    slots = (BACKUP - ACTIVE) // SLOT
    image[base:base + slots * SLOT] = record * slots


def run():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--baseline", action="store_true", help="用旧版仿真器采集断电镜像")
    modes.add_argument("--replay", action="store_true", help="回放 before 目录中的旧版镜像")
    parser.add_argument("--demo", action="store_true", help="使用已编译的 App.bin 验证三个传输位置")
    parser.add_argument("--app-bin", type=Path, help="指定 --demo 使用的 AC5 固件")
    args = parser.parse_args()
    before = args.baseline
    if args.replay and not (OUT / "before").is_dir():
        parser.error("请先用旧版仿真器运行 --baseline，生成 build/power/before 下的镜像")
    folder = OUT / ("before" if before else "after")
    folder.mkdir(parents=True, exist_ok=True)
    dev = SimDevice(19234)
    flash = Path(dev.flash_path)
    key = crypto.load_private_key(crypto.DEFAULT_PRIVATE_KEY)
    pkg = crypto.build_package_from_bytes(NEW, "1.1", key)
    with (folder / "serial.log").open("wb") as log:
        def boot(image, cut=None, held=False):
            dev.kill_power()
            flash.write_bytes(image)
            args = ["--cut", cut] if cut else []
            if held:
                args.append("--key")
            dev.start(args=args, log=log)

        def check(name, image, version, payload=OLD, held=False):
            """从断电现场冷启动。version 为 None 时应留在 BL，否则逐字节核对 APP。"""
            log.write(("\n--- " + name + " restart ---\n").encode())
            log.flush()
            boot(image, held=held)
            expected = "2" if version else "1"

            state = {}

            def ready():
                nonlocal state
                state = dev.read_state()
                return (state.get("context") == expected and "baud" in state and
                        (not version or state.get("app_ver") == version))

            ok = wait_until(ready, timeout=6 if before else 15)
            dev.kill_power()
            actual = flash.read_bytes()[APP:APP + len(payload)]
            digest = hashlib.sha256(actual).hexdigest()
            if version:
                ok = ok and state.get("app_valid") == "1" and actual == payload
            if name in ("retired", "stale", "bad-backup", "bad-snapshot-crc", "empty"):
                ok = ok and state.get("backup_valid") == "0"
            if name in ("forced-key", "no-space", "compact", "second-erase", "torn-sector1"):
                ok = ok and state.get("backup_valid") == "1"
            print("PASS" if ok else "FAIL", name, state, digest, flush=True)
            if not ok:
                (folder / (name + ".img")).write_bytes(image)
                if not before:
                    raise AssertionError((name, state))

        def interrupt(name, image, cut, upgrade=True):
            """在指定擦写操作完成后退出，返回只包含 Flash 的断电现场。"""
            print(name, cut, flush=True)
            boot(image, cut)
            if upgrade:
                try:
                    with BootClient(dev.addr, log=lambda *args: None) as client:
                        # 切断后立即结束等待，避免 BEGIN 的真机擦除超时。
                        read = client.ser.read

                        def checked_read(size=1):
                            if dev.proc.poll() == 77:
                                raise ConnectionAbortedError("power cut")
                            return read(size)

                        client.ser.read = checked_read
                        client.upgrade(pkg, baud=921600, auto_reboot=False)
                except (BootError, OSError):
                    if dev.proc.wait(timeout=2) != 77:
                        raise
            result = dev.proc.wait(timeout=6)
            if result != 77:
                raise AssertionError((name, result))
            data = flash.read_bytes()
            (folder / (name + ".img")).write_bytes(data)
            return data

        try:
            dev.start(clean=True, log=log)
            with BootClient(dev.addr, log=lambda *args: None) as client:
                client.upgrade(crypto.build_package_from_bytes(OLD, "1.0", key), auto_reboot=False)
            dev.kill_power()
            seed = flash.read_bytes()
            erased = interrupt("no-data", seed, "erase:5:1")
            check("no-data", erased, "1.0")
            full = bytearray(seed)
            fill_half(full, ACTIVE)
            compact = interrupt("compact", full, "erase:1:1")
            check("compact", compact, "1.0")
            if before:
                return

            # 从同一份断电现场重启，避免把不同构建的初始状态混在一起。
            if args.replay:
                for saved, expected in (("no-data", "1.0"), ("compact", None)):
                    original = OUT / "before" / (saved + ".img")
                    check("baseline-" + saved, original.read_bytes(), expected)

            check("forced-key", erased, None, held=True)
            bad = bytearray(erased)
            bad[IMAGE_BACKUP] ^= 1
            check("bad-backup", bad, None)
            check("empty", b"\xff" * len(seed), None)
            no_space = bytearray(erased)
            no_space[SNAPSHOT:] = bytes(32768)
            check("no-space", no_space, None)
            corrupt = bytearray(compact)
            corrupt[SNAPSHOT + 8] ^= 1
            check("bad-snapshot-crc", corrupt, None)
            torn_sector = bytearray(compact)
            torn_sector[BACKUP:BACKUP + SLOT] = compact[SNAPSHOT + SLOT:SNAPSHOT + 2 * SLOT]
            check("torn-sector1", torn_sector, "1.0")
            for name, point in (
                ("re-erase", "erase:2:1"),
                ("re-copy", "write:0x08008400:1"),
                ("re-meta", "write:0x08004264:1"),
                ("re-commit", "write:0x08004260:1"),
                ("re-retire", "write:0x08006130:1"),
            ):
                check(name, interrupt(name, erased, point, False), "1.0")

            for name, point in (
                ("snapshot-body", "write:0x08078004:1"),
                ("snapshot-crc", "write:0x08078260:1"),
                ("snapshot-commit", "write:0x08078264:1"),
                ("active-body", "write:0x08004004:1"),
                ("active-record", "write:0x08004000:1"),
                ("backup-body", "write:0x08006004:2"),
                ("backup-record", "write:0x08006000:2"),
                ("snapshot-done", "write:0x08078268:1"),
            ):
                check(name, interrupt(name, full, point), "1.0")

            again = interrupt("second-erase", compact, "erase:1:1", False)
            check("second-erase", again, "1.0")
            backup_full = bytearray(seed)
            backup_full[BACKUP:BACKUP + SLOT] = seed[ACTIVE:ACTIVE + SLOT]
            fill_half(backup_full, BACKUP)
            check("backup-full", interrupt("backup-full", backup_full, "erase:1:1"), "1.0")

            for name, point in (
                ("boundary", "write:0x08020000:1"),
                ("20pct", "write:0x08011ffc:1"),
                ("80pct", "write:0x0802fffc:1"),
                ("before-magic", "write:0x0800438c:1"),
                ("after-magic", "write:0x08004260:1"),
            ):
                committed = interrupt(name, seed, point)
                if name == "after-magic":
                    check(name, committed, "1.1", NEW)
                else:
                    check(name, committed, "1.0")

            # 模拟旧快照在 Sector 7 部分擦除后重新露出提交标志。
            exhausted = bytearray(seed)
            exhausted[SNAPSHOT:] = b"\x00" * 32768
            recycling = interrupt("recycle", exhausted, "erase:7:1")
            check("recycle", recycling, "1.0")
            torn = bytearray(recycling)
            torn[SNAPSHOT:SNAPSHOT + SNAPSHOT_SIZE] = compact[SNAPSHOT:SNAPSHOT + SNAPSHOT_SIZE]
            # 若误重放，备份记录会复活。
            torn[IMAGE_BACKUP:IMAGE_BACKUP + len(OLD)] = OLD
            check("stale", torn, "1.0")
            # 放弃已完成事务的旧快照，即使主日志已前进。
            finished = bytearray(erased)
            finished[SNAPSHOT:SNAPSHOT + SNAPSHOT_SIZE] = compact[SNAPSHOT:SNAPSHOT + SNAPSHOT_SIZE]
            finished[SNAPSHOT + SNAPSHOT_SIZE - 4:SNAPSHOT + SNAPSHOT_SIZE] = bytes(4)
            finished[IMAGE_BACKUP] ^= 1
            check("retired", finished, None)
            check("reuse", interrupt("reuse", exhausted, "erase:5:1"), "1.0")

            # APP 正好为 200 KiB，备份跨 Sector 6/7，恢复再次中断。
            pkg = crypto.build_package_from_bytes(NEW, "1.2", key)
            large = interrupt("large", committed, "erase:5:1")
            check("large", large, "1.1", NEW)
            large_again = interrupt("large-copy", large, "write:0x08020000:1", False)
            check("large-copy", large_again, "1.1", NEW)

            # 复用实际 AC5 编译的 200 KiB 演示固件，在仿真串口逐帧确认停止位置。
            if args.demo:
                from board_power import pause_upgrade, prepare
                board_bin = args.app_bin or Path(__file__).resolve().parents[2] / "app/build/app/App.bin"
                stable = prepare(board_bin, "1.6", OUT / "demo")
                incoming = prepare(board_bin, "1.7", OUT / "demo")
                dev.start(clean=True, log=log)
                with BootClient(dev.addr, log=lambda *args: None) as client:
                    client.upgrade(stable, baud=921600, auto_reboot=False)
                dev.kill_power()
                board_seed = flash.read_bytes()
                for percent in (0, 20, 80):
                    boot(board_seed)
                    with BootClient(dev.addr, log=lambda *args: None) as client:
                        pause_upgrade(client, incoming, percent)
                        dev.kill_power()
                    check("demo-" + str(percent), flash.read_bytes(), "1.6", stable[crypto.HEADER_SIZE:])

            for name, data in (
                ("short", OLD[:8]),
                ("msp", struct.pack("<I", 0) + OLD[4:]),
                ("reset", OLD[:4] + struct.pack("<I", 0x08008100) + OLD[8:]),
            ):
                boot(seed)
                invalid = crypto.build_package_from_bytes(data, "1.1", key)
                with BootClient(dev.addr, log=lambda *args: None) as client:
                    try:
                        client.upgrade(invalid, auto_reboot=False)
                    except BootError as exc:
                        if p.status_text(p.ST_BAD_MANIFEST) not in str(exc):
                            raise
                    else:
                        raise AssertionError(name)
                # BEGIN 拒绝过短镜像后停在 BL，END 拒绝向量后回滚并跳 APP。
                expected = "1" if name == "short" else "2"
                if not wait_until(lambda: dev.read_state().get("context") == expected):
                    raise AssertionError((name, dev.read_state()))
                dev.kill_power()
                check(name, flash.read_bytes(), "1.0")
        finally:
            dev.stop()


if __name__ == "__main__":
    run()
