"""用 Keil 重建演示固件、签名，并可选执行无硬件回归。"""
import argparse
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from ubp import crypto

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / "tests/host"


def compile_target(uv4, work, name, fault=False):
    # 使用独立工程，避免残留的 BIN 掩盖 fromelf 失败，也不改动用户的 IDE 设置。
    project = work / ("fault" if fault else name)
    for folder in ("include", "lib", "src"):
        shutil.copytree(ROOT / name / folder, project / folder)
    target = name + ".uvprojx"
    shutil.copyfile(ROOT / name / target, project / target)
    if fault:
        header = project / "include/app_version.h"
        if crypto.read_app_version_h(header) != "1.6":
            raise ValueError("连续故障演示需要仓库的 v1.6 APP")
        text = re.sub(r"(#define\s+APP_VERSION_MINOR\s+)6\b", r"\g<1>7", header.read_text(encoding="utf-8"))
        header.write_text(text, encoding="utf-8")
        main = project / "src/main.c"
        main.write_bytes(b"#define APP_TEST_FAULT_BEFORE_HEALTHY 1\n" + main.read_bytes())

    print("Keil", project.name, flush=True)
    result = subprocess.run([uv4, "-r", target, "-o", "build.log"], cwd=project, timeout=180)
    log = project / "build.log"
    report = log.read_text(errors="replace") if log.exists() else ""
    if result.returncode or "0 Error(s), 0 Warning(s)" not in report:
        raise RuntimeError("Keil 编译失败或存在警告 (exit %d)\n%s" % (result.returncode, report))
    binary = project / "build" / name / (name.capitalize() + ".bin")
    data = binary.read_bytes()
    if name == "bootloader":
        if not 10 <= len(data) <= 16384:
            raise ValueError("Bootloader 大小越界")
        msp, reset = struct.unpack_from("<II", data)
        if not (0x20000000 < msp <= 0x20020000 and msp % 4 == 0 and
                0x08000009 <= reset < 0x08000000 + len(data) and reset & 1):
            raise ValueError("Bootloader 向量表无效")
    else:
        crypto.check_app_vectors(data)
    print(binary.name, len(data), "B, 0 errors, 0 warnings", flush=True)
    return binary


def signed_app(binary):
    version = crypto.read_app_version_h(binary.parents[2] / "include/app_version.h")
    key = crypto.load_private_key(crypto.DEFAULT_PRIVATE_KEY)
    package = crypto.build_package_from_bytes(binary.read_bytes(), version, key)
    public = crypto.load_public_key(crypto.DEFAULT_PUBLIC_KEY)
    ok, detail, _ = crypto.verify_package_bytes(package, public)
    if not ok:
        raise ValueError(detail)
    print("签名包校验通过", detail, flush=True)
    return package


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--uv4", default=shutil.which("UV4.exe") or "D:/Keil_v5/UV4/UV4.exe")
    parser.add_argument("--test", action="store_true", help="运行客户端、端到端和断电测试")
    parser.add_argument("--fault", action="store_true", help="额外生成用于连续异常回滚测试的 v1.7 故障包")
    args = parser.parse_args()
    uv4 = Path(args.uv4).resolve()
    if not uv4.is_file():
        parser.error("请用 --uv4 指定 Keil UV4.exe 路径")
    if args.test and not shutil.which("gcc"):
        parser.error("执行仿真需要将 MinGW GCC 加入 PATH")
    for shared in ("include/boot_api.h", "include/usart.h", "src/usart.c"):
        if (ROOT / "app" / shared).read_bytes() != (ROOT / "bootloader" / shared).read_bytes():
            raise ValueError("两个工程的 %s 不一致" % shared)

    with tempfile.TemporaryDirectory(prefix="ubp_") as tmp:
        work = Path(tmp)
        bl = compile_target(uv4, work, "bootloader")
        app = compile_target(uv4, work, "app")
        files = {
            ROOT / "bootloader/build/bootloader/Bootloader.bin": bl.read_bytes(),
            ROOT / "app/build/app/App.bin": app.read_bytes(),
            ROOT / "app/build/app/App.signed.bin": signed_app(app),
        }
        if args.fault:
            fault = compile_target(uv4, work, "app", fault=True)
            files[HOST / "build/board/fault-v1.7.signed.bin"] = signed_app(fault)
        if args.test:
            env = dict(os.environ, UBP_TEST_BUILD=str(work / "host"), PYTHONDONTWRITEBYTECODE="1")
            for test in (["test_client.py"], ["build_sim.py"], ["e2e_test.py"],
                         ["power_test.py", "--demo", "--app-bin", str(app)]):
                subprocess.run([sys.executable, "-u", *test], cwd=HOST, env=env, check=True)
        for path, data in files.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
            print(path.relative_to(ROOT))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))
