"""Bootloader 的命令行入口。"""

import argparse
import hashlib
import json
import os
import sys
import time

from . import crypto
from .client import BootClient, BootError

DEFAULT_APP_BIN = os.path.join(crypto.REPO_ROOT, "app", "build", "app", "App.bin")


def _require_option(value, option):
    if not value:
        raise ValueError("请指定 %s" % option)
    return value


def _signing_options(args):
    version = args.version or crypto.read_app_version_h(
        _require_option(args.version_header, "--version 或 --version-header"))
    version = crypto.parse_version(version)
    key = crypto.load_private_key(_require_option(args.key, "--key"))
    return version, key


def _list_serial_ports():
    try:
        from serial.tools import list_ports
    except ImportError:
        raise BootError("缺少 pyserial, 请先执行: pip install pyserial")
    return sorted(list_ports.comports(), key=lambda x: x.device)


def _resolve_port(args):
    if args.port:
        return args.port
    # USB 标识可排除蓝牙虚拟串口。有多个候选时由用户指定。
    ports = [port.device for port in _list_serial_ports() if port.vid is not None]
    if len(ports) == 1:
        return ports[0]
    option = "用 --port 指定串口" if args.command == "flash" else "在子命令后指定串口"
    if ports:
        raise BootError("检测到多个 USB 串口 (%s)，请%s" % (", ".join(ports), option))
    raise BootError("未检测到 USB 串口。请检查接线，或%s" % option)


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
    private_path = _require_option(args.private, "--private")
    public_path = args.public or (os.path.splitext(private_path)[0].replace("_private", "_public") + ".json")
    if public_path == private_path:
        public_path = private_path + ".pub.json"

    out_c = None if args.no_c else _require_option(args.out_c, "--out-c 或 --no-c")
    out_h = None if args.no_c else _require_option(args.out_h, "--out-h 或 --no-c")
    key = crypto.keygen_rsa(args.bits, args.e)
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

    ver, key = _signing_options(args)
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
    digest = hashlib.sha256(app).hexdigest()
    print("SHA-256  : %s" % digest)
    print("签名包   : %s (%d bytes, 含 %d B 包头)" % (
        output, len(package), crypto.HEADER_SIZE))
    if args.sign_sha_only:
        print("APP sha256 (纯固件): %s" % digest)
    return 0


def cmd_verify(args):
    with open(args.package, "rb") as f:
        package = f.read()
    public_key = crypto.load_public_key(_require_option(args.public, "--public"))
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
    finished = False

    def cb(done, total):
        nonlocal finished
        if finished:
            return
        finished = done >= total
        elapsed = max(1e-3, time.monotonic() - start_time)
        speed = done / elapsed / 1024.0
        pct = done * 100.0 / total if total else 100.0
        print("\r写入 %5.1f%%  %d/%d B  %.1f KiB/s" % (pct, done, total, speed),
              end="\n" if finished else "", flush=True)

    return cb


def cmd_upgrade(args):
    input_path = _require_option(args.file, "固件文件路径")

    with open(input_path, "rb") as f:
        raw = f.read()

    port = _resolve_port(args)
    if not args.port:
        print("使用串口 %s" % port)

    signed = crypto.is_signed_package(raw)
    if signed and not args.version:
        package = raw
        _, size, ver, _, _, _ = crypto.parse_manifest(package)
        print("检测到已签名固件包: 版本 %s, 固件 %d bytes" % (crypto.format_version(ver), size))
        # 若指定了验签公钥, 先本地校验再发给设备
        if args.public != "":
            pub = crypto.load_public_key(_require_option(args.public, "--public"))
            ok, detail, _ = crypto.verify_package_bytes(package, pub)
            if not ok:
                raise BootError("本地签名校验未通过, 已取消发送 (%s)" % detail)
            print("本地签名校验通过: %s" % detail)
    else:
        ver, key = _signing_options(args)
        if signed:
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

    t0 = time.monotonic()
    with BootClient(port, baud=args.port_baud) as client:
        client.upgrade(
            package,
            baud=args.baud,
            window=args.window,
            chunk=args.chunk,
            allow_downgrade=args.allow_downgrade,
            auto_reboot=not args.no_reboot,
            resume=not args.no_resume,
            progress_cb=_make_progress(t0),
            verify_boot=not args.no_verify_boot and not args.no_reboot,
        )
    print("升级完成 (耗时 %.2f s)" % (time.monotonic() - t0))
    return 0


def cmd_info(args):
    def log(message):
        print(message, file=sys.stderr if args.json else sys.stdout)

    with BootClient(_resolve_port(args), baud=args.port_baud, log=log) as client:
        info, _ = client.query_info(enter_bl=not args.no_enter_bl, stay=args.stay)
        if info is None:
            log("未收到 Bootloader 响应 (设备可能正在运行 APP 且未集成 UBP 唤醒序列, 或线路未连接)")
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


def cmd_rollback(args):
    with BootClient(_resolve_port(args), baud=args.port_baud) as client:
        client.rollback()


def cmd_reboot(args):
    with BootClient(_resolve_port(args), baud=args.port_baud) as client:
        client.reboot(wait_app=args.wait)


def cmd_monitor(args):
    try:
        import serial  # type: ignore
    except ImportError as exc:
        raise BootError("缺少 pyserial，请先执行 python -m pip install pyserial") from exc

    port = _resolve_port(args)
    print("监听 %s @ %d (Ctrl+C 退出)..." % (port, args.baud))
    try:
        with serial.Serial(port, args.baud, timeout=0.05) as ser:
            start = time.monotonic()
            while not args.seconds or time.monotonic() - start < args.seconds:
                data = ser.read(256)
                if data:
                    text = data.hex(" ").upper() if args.hex else data.decode("utf-8", "replace")
                    print(text, end="\n" if args.hex else "", flush=True)
    except KeyboardInterrupt:
        pass


def build_parser(prog="bl"):
    in_checkout = os.path.isfile(os.path.join(crypto.REPO_ROOT, "tools", "bl.py"))

    def project_default(path):
        return path if in_checkout else None

    parser = argparse.ArgumentParser(
        prog=prog,
        description="STM32F411 UBP Bootloader 上位机工具 (签名 / 升级 / 状态 / 回滚)",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""常用示例:
  %(prog)s ports
  %(prog)s flash
  %(prog)s flash App.signed.bin --port COM5
  %(prog)s info
  %(prog)s rollback
""",
    )
    sub = parser.add_subparsers(dest="command")

    # ports
    sp = sub.add_parser("ports", help="列出本机串口")
    sp.set_defaults(func=cmd_ports)

    # keygen
    sp = sub.add_parser("keygen", help="生成 RSA-2048 密钥并导出 C 公钥常量")
    sp.add_argument("--bits", type=int, default=2048)
    sp.add_argument("--e", type=int, default=65537)
    sp.add_argument("--private", default=project_default(crypto.DEFAULT_PRIVATE_KEY), help="私钥 JSON 输出路径")
    sp.add_argument("--public", default=project_default(crypto.DEFAULT_PUBLIC_KEY), help="公钥 JSON 输出路径")
    sp.add_argument("--out-c", default=project_default(crypto.DEFAULT_PUBKEY_C))
    sp.add_argument("--out-h", default=project_default(crypto.DEFAULT_PUBKEY_H))
    sp.add_argument("--no-c", action="store_true", help="只生成 JSON 密钥, 不覆盖 Bootloader 的 C 公钥")
    sp.set_defaults(func=cmd_keygen)

    # sign
    sp = sub.add_parser("sign", help="对原始 App.bin 进行 RSA-2048 签名打包")
    sp.add_argument("input", help="原始 APP bin 文件 (链接地址须为 0x08008000)")
    sp.add_argument("-o", "--output", help="输出签名包路径 (默认 <输入名>.signed.bin)")
    sp.add_argument("--version", help="版本号 X.Y (默认读取 app/include/app_version.h)")
    sp.add_argument("--version-header", default=project_default(crypto.DEFAULT_APP_VERSION_H))
    sp.add_argument("--key", default=project_default(crypto.DEFAULT_PRIVATE_KEY), help="私钥 JSON 路径")
    sp.add_argument("--max-app-size", type=int, default=crypto.DEFAULT_MAX_APP_SIZE)
    sp.add_argument("--sign-sha-only", action="store_true", help=argparse.SUPPRESS)
    sp.set_defaults(func=cmd_sign)

    # verify
    sp = sub.add_parser("verify", help="本地校验签名包")
    sp.add_argument("package", help="待校验的签名包 (.signed.bin)")
    sp.add_argument("--public", default=project_default(crypto.DEFAULT_PUBLIC_KEY), help="公钥 JSON 路径")
    sp.set_defaults(func=cmd_verify)

    # flash 和 upgrade 共用传输和签名参数
    sp = argparse.ArgumentParser(add_help=False)
    sp.add_argument("--version", help="当 file 为原始 bin (或需重签) 时指定版本号 X.Y")
    sp.add_argument("--version-header", default=project_default(crypto.DEFAULT_APP_VERSION_H))
    sp.add_argument("--key", default=project_default(crypto.DEFAULT_PRIVATE_KEY), help="裸 BIN 签名用私钥")
    sp.add_argument("--public", default=project_default(crypto.DEFAULT_PUBLIC_KEY),
                    help="升级前本地预检公钥 (设为空字符串可跳过预检)")
    sp.add_argument("--baud", type=int, default=921600,
                    help="进入 BL 后协商切换的目标传输波特率 (默认 921600, 失败自动回退)")
    advanced = sp.add_argument_group("调试选项")
    advanced.add_argument("--max-app-size", type=int, default=crypto.DEFAULT_MAX_APP_SIZE)
    advanced.add_argument("--port-baud", type=int, default=115200, help="初始串口波特率 (默认 115200)")
    advanced.add_argument("--window", type=int, default=4096, help="滑动窗口字节数 (默认 4096)")
    advanced.add_argument("--chunk", type=int, default=1020, help="单帧数据字节数 (最大 1020)")
    advanced.add_argument("--allow-downgrade", action="store_true", help="允许安装低于当前版本的签名包")
    advanced.add_argument("--no-reboot", action="store_true", help="升级完成后停留在 Bootloader")
    advanced.add_argument("--no-resume", action="store_true", help="从包头重新传输")
    advanced.add_argument("--no-verify-boot", action="store_true", help="升级后不等待 APP 启动日志")
    advanced.add_argument("--save-signed", nargs="?", const=True, help="保存签名包，可指定输出路径")
    sp.set_defaults(func=cmd_upgrade)
    upgrade = sub.add_parser("upgrade", parents=[sp], help="指定串口进行 UBP 升级")
    upgrade.add_argument("port", help="串口号, 如 COM3")
    flash = sub.add_parser("flash", parents=[sp], help="从唯一的 USB 串口一键升级")
    flash.add_argument("-p", "--port", help="指定串口（省略时自动选唯一的 USB 串口）")
    for command in (upgrade, flash):
        command.add_argument("file", nargs="?", default=project_default(DEFAULT_APP_BIN),
                             help="签名包或原始 BIN（源码安装默认使用 app/build/app/App.bin）")

    # info
    sp = sub.add_parser("info", help="查询设备固件版本、备份状态与复位计数")
    sp.add_argument("--port-baud", type=int, default=115200, help="串口初始波特率")
    sp.add_argument("--no-enter-bl", action="store_true", help="若设备在运行 APP 不主动唤醒进 BL")
    sp.add_argument("--stay", action="store_true", help="进入 BL 查询后保持停留在 BL (默认查询后重启)")
    sp.add_argument("--json", action="store_true", help="以 JSON 格式输出结果")
    sp.set_defaults(func=cmd_info)

    # rollback
    sp = sub.add_parser("rollback", help="从备份区恢复上一版固件并启动")
    sp.add_argument("--port-baud", type=int, default=115200)
    sp.set_defaults(func=cmd_rollback)

    # reboot
    sp = sub.add_parser("reboot", help="重启设备")
    sp.add_argument("--port-baud", type=int, default=115200)
    sp.add_argument("--wait", action="store_true", help="重启后等待并打印 APP 启动日志")
    sp.set_defaults(func=cmd_reboot)

    # monitor
    sp = sub.add_parser("monitor", help="监听串口日志")
    sp.add_argument("--baud", type=int, default=115200)
    sp.add_argument("--seconds", type=float, default=0.0, help="监听秒数 (0 表示一直监听到 Ctrl+C)")
    sp.add_argument("--hex", action="store_true", help="以十六进制格式打印")
    sp.set_defaults(func=cmd_monitor)

    for name in ("info", "rollback", "reboot", "monitor"):
        sub.choices[name].add_argument("port", nargs="?", help="串口号（省略时自动选唯一的 USB 串口）")

    return parser


def main(argv=None, *, prog="bl"):
    parser = build_parser(prog)
    args = parser.parse_args(argv)
    if args.command is None:
        parser.print_help()
        return 0
    try:
        return args.func(args) or 0
    except KeyboardInterrupt:
        print("\n已取消", file=sys.stderr)
        return 130
    except (BootError, OSError, ValueError) as exc:
        print("错误: %s" % exc, file=sys.stderr)
        return 1
