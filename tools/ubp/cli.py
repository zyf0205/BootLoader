"""Bootloader 配套 Python CLI 入口。

子命令:
    ports     列出可用串口
    keygen    生成 RSA-2048 密钥对并导出 C 公钥常量
    sign      对原始 App.bin 签名打包 (支持从 app_version.h 读取版本)
    verify    本地校验签名包 (清单、RSA 签名、SHA-256)
    info      查询设备固件版本、备份状态、异常复位计数
    upgrade   自动进入 Bootloader、可选切高波特率、窗口传输签名包并升级
    rollback  从备份区恢复上一版固件并启动
    reboot    重启设备 (从 Bootloader 复位后按启动策略进入 APP)
    monitor   监听串口输出日志
"""

import argparse
import json
import os
import sys
import time

from . import protocol as p
from . import crypto
from .client import BootClient, BootError

REPO_ROOT = crypto.REPO_ROOT


def _list_serial_ports():
    try:
        from serial.tools import list_ports
    except ImportError:
        raise BootError("缺少 pyserial, 请先执行: pip install pyserial")
    return sorted(list_ports.comports(), key=lambda x: x.device)


def cmd_ports(args):
    ports = _list_serial_ports()
    if not ports:
        print("未检测到可用串口设备")
        return 1
    for port in ports:
        desc = port.description or ""
        hwid = port.hwid or ""
        print("%-8s  %-28s  %s" % (port.device, desc, hwid))
    return 0


def cmd_keygen(args):
    key = crypto.keygen_rsa(args.bits, args.e)
    private_path = args.private
    public_path = args.public or (os.path.splitext(private_path)[0].replace("_private", "_public") + ".json")
    if public_path == private_path:
        public_path = private_path + ".pub.json"

    out_c = None if args.no_c else args.out_c
    out_h = None if args.no_c else args.out_h
    crypto.save_keypair(key, private_path, public_path, out_c=out_c, out_h=out_h)
    print("私钥文件 : %s (请妥善保管, 勿提交公开仓库)" % private_path)
    print("公钥文件 : %s" % public_path)
    if not args.no_c:
        print("C 公钥   : %s, %s" % (out_h, out_c))
        print("注意: 已生成新公钥, 需重新编译并烧录 Bootloader, 旧签名包将不再通过验签")
    return 0


def cmd_sign(args):
    with open(args.input, "rb") as f:
        app = f.read()

    ver_str = args.version or crypto.read_app_version_h(args.version_header)
    ver = crypto.parse_version(ver_str)
    key = crypto.load_private_key(args.key)
    package = crypto.build_package_from_bytes(app, ver, key, args.max_app_size)

    output = args.output
    if not output:
        base, _ = os.path.splitext(args.input)
        output = base + ".signed.bin"

    parent = os.path.dirname(os.path.abspath(output))
    os.makedirs(parent, exist_ok=True)
    with open(output, "wb") as f:
        f.write(package)

    print("输入固件 : %s (%d bytes)" % (args.input, len(app)))
    print("版本号   : %s (0x%04X)" % (crypto.format_version(ver), ver))
    print("SHA-256  : %s" % crypto.hashlib.sha256(app).hexdigest())
    print("签名包   : %s (%d bytes, 含 %d B 包头)" % (
        output, len(package), crypto.HEADER_SIZE))
    if args.sign_sha_only:
        print("APP sha256 (纯固件): %s" % crypto.hashlib.sha256(app).hexdigest())
    return 0


def cmd_verify(args):
    with open(args.package, "rb") as f:
        package = f.read()
    public_key = crypto.load_public_key(args.public)
    ok, detail, info = crypto.verify_package_bytes(package, public_key)
    if ok and info:
        magic, size, ver, _, digest, _ = crypto.parse_manifest(package)
        print("PASS: %s" % detail)
        print("  清单 magic : 0x%08X (FWMF)" % magic)
        print("  固件版本   : %s" % crypto.format_version(ver))
        print("  固件大小   : %d bytes" % size)
        print("  SHA-256    : %s" % digest.hex())
        return 0
    print("FAIL: %s" % detail, file=sys.stderr)
    return 1


def _make_progress(start_time):
    last_len = 0
    last_t = start_time

    def cb(done, total):
        nonlocal last_len, last_t
        now = time.monotonic()
        pct = (done * 100.0 / total) if total else 100.0
        elapsed = max(1e-3, now - start_time)
        speed = done / elapsed / 1024.0
        bar_len = 28
        filled = int(bar_len * done / max(1, total))
        bar = "#" * filled + "-" * (bar_len - filled)
        sys.stdout.write("\r  [%s] %5.1f%%  %d/%d B  %.1f KB/s   " % (
            bar, pct, done, total, speed))
        sys.stdout.flush()
        last_len, last_t = done, now

    return cb


def cmd_upgrade(args):
    input_path = args.file

    # 1. 若输入是原始 bin, 先用私钥签名到临时或指定输出
    with open(input_path, "rb") as f:
        raw = f.read()

    tmp_pkg = None
    if crypto.is_signed_package(raw) and not args.version:
        package = raw
        _, size, ver, _, digest, sig = crypto.parse_manifest(package)
        print("检测到已签名固件包: 版本 %s, 固件 %d bytes" % (crypto.format_version(ver), size))
        # 若指定了验签公钥, 先本地校验再发给设备
        if args.public:
            pub = crypto.load_public_key(args.public)
            ok, detail, _ = crypto.verify_package_bytes(package, pub)
            if not ok:
                raise BootError("本地签名校验未通过, 已取消发送 (%s)" % detail)
            print("本地签名校验通过: %s" % detail)
    else:
        ver_str = args.version or crypto.read_app_version_h(args.version_header)
        ver = crypto.parse_version(ver_str)
        key = crypto.load_private_key(args.key)
        if crypto.is_signed_package(raw) and args.version:
            # 用户给的是已签名包但同时指定了 --version 与 --key -> 视为重签内部 APP
            app_payload = raw[crypto.HEADER_SIZE:]
            print("对已签名包内的固件按新版本 %s 重新签名" % crypto.format_version(ver))
        else:
            app_payload = raw
        package = crypto.build_package_from_bytes(app_payload, ver, key, args.max_app_size)
        if args.save_signed:
            out = args.save_signed
            if args.save_signed is True:
                out = os.path.splitext(input_path)[0] + ".signed.bin"
            with open(out, "wb") as f:
                f.write(package)
            print("已保存签名包到: %s" % out)
        print("已将原始 BIN 签名: 版本 %s, 固件 %d bytes" % (crypto.format_version(ver), len(app_payload)))

    client = BootClient(args.port, baud=args.port_baud)
    try:
        t0 = time.monotonic()
        bar_state = {"shown": False}

        def cb(done, total):
            bar_state["shown"] = True
            _make_progress(t0)(done, total)

        client.upgrade(
            package,
            baud=args.baud,
            window=args.window,
            chunk=args.chunk,
            allow_downgrade=args.allow_downgrade,
            auto_reboot=not args.no_reboot,
            resume=not args.no_resume,
            progress_cb=cb,
            verify_boot=not args.no_verify_boot and not args.no_reboot,
        )
        if bar_state["shown"]:
            sys.stdout.write("\n")
            sys.stdout.flush()
        print("升级完成 (耗时 %.2f s)" % (time.monotonic() - t0))
        if args.no_reboot:
            print("设备当前停留在 Bootloader, 可执行 reboot 命令启动 APP")
        return 0
    except BootError as exc:
        print("\n错误: %s" % exc, file=sys.stderr)
        return 1
    finally:
        client.close()


def cmd_info(args):
    client = BootClient(args.port, baud=args.port_baud)
    try:
        info, reachable = client.query_info(enter_bl=not args.no_enter_bl, stay=args.stay)
        if info is None:
            print("未收到 Bootloader 响应 (设备可能正在运行 APP 且未集成 UBP 唤醒序列, 或线路未连接)")
            return 1
        if args.json:
            print(json.dumps(info.as_dict(), ensure_ascii=False, indent=2))
        else:
            print("Bootloader 版本 : %s" % info.bl_version)
            print("协议版本        : UBP v%d" % info.proto_ver)
            print("当前 APP        : %s (有效: %s)" % (
                info.app_version if info.app_valid else "无有效固件",
                "是" if info.app_valid else "否"))
            print("备份镜像        : %s" % ("有效 (可回滚)" if info.backup_valid else "无"))
            print("升级会话        : %s" % ("进行中" if info.in_session else "空闲"))
            print("异常复位计数    : %d / 3" % info.fault_count)
            print("APP 分区上限    : %d KB" % (info.max_app_size // 1024))
            print("最大传输窗口    : %d B" % info.max_window)
        return 0
    except BootError as exc:
        print("查询失败: %s" % exc, file=sys.stderr)
        return 1
    finally:
        client.close()


def cmd_rollback(args):
    client = BootClient(args.port, baud=args.port_baud)
    try:
        client.rollback()
        return 0
    except BootError as exc:
        print("回滚失败: %s" % exc, file=sys.stderr)
        return 1
    finally:
        client.close()


def cmd_reboot(args):
    client = BootClient(args.port, baud=args.port_baud)
    try:
        client.reboot(wait_app=args.wait)
        return 0
    except BootError as exc:
        print("重启失败: %s" % exc, file=sys.stderr)
        return 1
    finally:
        client.close()


def cmd_monitor(args):
    try:
        import serial  # type: ignore
    except ImportError as exc:
        print("缺少 pyserial: 请先执行 pip install pyserial", file=sys.stderr)
        return 1

    print("监听 %s @ %d (Ctrl+C 退出)..." % (args.port, args.baud))
    try:
        ser = serial.Serial(args.port, args.baud, timeout=0.05)
    except Exception as exc:
        print("打开串口失败: %s" % exc, file=sys.stderr)
        return 1

    try:
        t0 = time.monotonic()
        while True:
            data = ser.read(256)
            if data:
                if args.hex:
                    sys.stdout.write(" ".join("%02X" % b for b in data) + "\n")
                else:
                    sys.stdout.write(data.decode("utf-8", "replace"))
                sys.stdout.flush()
            elif args.seconds and (time.monotonic() - t0) >= args.seconds:
                break
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()
    return 0


def build_parser():
    parser = argparse.ArgumentParser(
        prog="bl.py",
        description="STM32F411 UBP Bootloader 上位机工具 (签名 / 升级 / 状态 / 回滚)",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""常用示例:
  python tools/bl.py ports
  python tools/bl.py sign app/build/app/App.bin --version 1.0
  python tools/bl.py verify app/build/app/App.signed.bin
  python tools/bl.py upgrade COM3 app/build/app/App.signed.bin --baud 921600
  python tools/bl.py upgrade COM3 app/build/app/App.bin --version 1.1
  python tools/bl.py info COM3
  python tools/bl.py rollback COM3
""",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    # ports
    sp = sub.add_parser("ports", help="列出本机串口")
    sp.set_defaults(func=cmd_ports)

    # keygen
    sp = sub.add_parser("keygen", help="生成 RSA-2048 密钥并导出 C 公钥常量")
    sp.add_argument("--bits", type=int, default=2048)
    sp.add_argument("--e", type=int, default=65537)
    sp.add_argument("--private", default=crypto.DEFAULT_PRIVATE_KEY, help="私钥 JSON 输出路径")
    sp.add_argument("--public", default=crypto.DEFAULT_PUBLIC_KEY, help="公钥 JSON 输出路径")
    sp.add_argument("--out-c", default=crypto.DEFAULT_PUBKEY_C)
    sp.add_argument("--out-h", default=crypto.DEFAULT_PUBKEY_H)
    sp.add_argument("--no-c", action="store_true", help="只生成 JSON 密钥, 不覆盖 Bootloader 的 C 公钥")
    sp.set_defaults(func=cmd_keygen)

    # sign
    sp = sub.add_parser("sign", help="对原始 App.bin 进行 RSA-2048 签名打包")
    sp.add_argument("input", help="原始 APP bin 文件 (链接地址须为 0x08008000)")
    sp.add_argument("-o", "--output", help="输出签名包路径 (默认 <输入名>.signed.bin)")
    sp.add_argument("--version", help="版本号 X.Y (默认读取 app/include/app_version.h)")
    sp.add_argument("--version-header", default=crypto.DEFAULT_APP_VERSION_H)
    sp.add_argument("--key", default=crypto.DEFAULT_PRIVATE_KEY, help="私钥 JSON 路径")
    sp.add_argument("--max-app-size", type=int, default=crypto.DEFAULT_MAX_APP_SIZE)
    sp.add_argument("--sign-sha-only", action="store_true", help=argparse.SUPPRESS)
    sp.set_defaults(func=cmd_sign)

    # verify
    sp = sub.add_parser("verify", help="本地校验签名包")
    sp.add_argument("package", help="待校验的签名包 (.signed.bin)")
    sp.add_argument("--public", default=crypto.DEFAULT_PUBLIC_KEY, help="公钥 JSON 路径")
    sp.set_defaults(func=cmd_verify)

    # upgrade
    sp = sub.add_parser("upgrade", help="通过 UBP 协议升级固件 (支持直接传裸 BIN 或签名包)")
    sp.add_argument("port", help="串口号, 如 COM3")
    sp.add_argument("file", help="签名包 (.signed.bin) 或原始固件 (.bin)")
    sp.add_argument("--version", help="当 file 为原始 bin (或需重签) 时指定版本号 X.Y")
    sp.add_argument("--version-header", default=crypto.DEFAULT_APP_VERSION_H)
    sp.add_argument("--key", default=crypto.DEFAULT_PRIVATE_KEY, help="裸 BIN 签名用私钥")
    sp.add_argument("--public", default=crypto.DEFAULT_PUBLIC_KEY,
                    help="升级前本地预检公钥 (设为空字符串可跳过预检)")
    sp.add_argument("--max-app-size", type=int, default=crypto.DEFAULT_MAX_APP_SIZE)
    sp.add_argument("--port-baud", type=int, default=115200, help="初始串口波特率 (默认 115200)")
    sp.add_argument("--baud", type=int, default=921600,
                    help="进入 BL 后协商切换的目标传输波特率 (默认 921600, 失败自动回退)")
    sp.add_argument("--window", type=int, default=4096, help="滑动窗口字节数 (默认 4096)")
    sp.add_argument("--chunk", type=int, default=1020, help="单帧数据字节数 (默认 1020, 最大 1020)")
    sp.add_argument("--allow-downgrade", action="store_true", help="允许安装低于当前版本的签名包")
    sp.add_argument("--no-reboot", action="store_true", help="升级完成后停留在 Bootloader 不自动启动 APP")
    sp.add_argument("--no-resume", action="store_true", help="禁用会话内断点续传, 总是从头擦写")
    sp.add_argument("--no-verify-boot", action="store_true", help="升级后不等待检查 APP 启动日志")
    sp.add_argument("--save-signed", nargs="?", const=True, default=None,
                    help="对裸 BIN 签名时同时把签名包保存到磁盘 (可选指定路径)")
    sp.set_defaults(func=cmd_upgrade)

    # info
    sp = sub.add_parser("info", help="查询设备固件版本、备份状态与复位计数")
    sp.add_argument("port", help="串口号, 如 COM3")
    sp.add_argument("--port-baud", type=int, default=115200, help="串口初始波特率")
    sp.add_argument("--no-enter-bl", action="store_true", help="若设备在运行 APP 不主动唤醒进 BL")
    sp.add_argument("--stay", action="store_true", help="进入 BL 查询后保持停留在 BL (默认查询后重启)")
    sp.add_argument("--json", action="store_true", help="以 JSON 格式输出结果")
    sp.set_defaults(func=cmd_info)

    # rollback
    sp = sub.add_parser("rollback", help="从备份区恢复上一版固件并启动")
    sp.add_argument("port", help="串口号, 如 COM3")
    sp.add_argument("--port-baud", type=int, default=115200)
    sp.set_defaults(func=cmd_rollback)

    # reboot
    sp = sub.add_parser("reboot", help="重启设备")
    sp.add_argument("port", help="串口号, 如 COM3")
    sp.add_argument("--port-baud", type=int, default=115200)
    sp.add_argument("--wait", action="store_true", help="重启后等待并打印 APP 启动日志")
    sp.set_defaults(func=cmd_reboot)

    # monitor
    sp = sub.add_parser("monitor", help="监听串口日志")
    sp.add_argument("port", help="串口号, 如 COM3")
    sp.add_argument("--baud", type=int, default=115200)
    sp.add_argument("--seconds", type=float, default=0.0, help="监听秒数 (0 表示一直监听到 Ctrl+C)")
    sp.add_argument("--hex", action="store_true", help="以十六进制格式打印")
    sp.set_defaults(func=cmd_monitor)

    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if getattr(args, "public", None) == "":
        args.public = None
    try:
        return args.func(args) or 0
    except KeyboardInterrupt:
        print("\n已取消", file=sys.stderr)
        return 130
    except (OSError, ValueError) as exc:
        print("错误: %s" % exc, file=sys.stderr)
        return 1
