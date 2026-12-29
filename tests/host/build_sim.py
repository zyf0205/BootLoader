#!/usr/bin/env python3
"""编译 PC 端全链路仿真器 tests/host/build/bl_sim.exe。

把仓库真实的 bootloader/main.c、updater.c、ubp.c、flash.c、boot.c、
boot_policy.c、crc16.c、crc32(桩)、sha256.c、rsa_verify.c、fw_manifest.c、
boot_pubkey.c 与 app/main.c 编译成一个可执行程序, 由 sim_hw.c 提供外设桩。

用法: python tests/host/build_sim.py
"""

import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT = os.environ.get("UBP_TEST_BUILD", os.path.join(ROOT, "tests", "host", "build"))


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print("CMD:", " ".join(cmd))
        print(r.stdout)
        print(r.stderr)
        sys.exit(r.returncode)
    return r


COMMON = [
    "-D_WIN32_WINNT=0x0601", "-std=gnu99", "-O2", "-Wall", "-Wno-unused-but-set-variable", "-Wno-int-to-pointer-cast",
    "-I" + os.path.join(ROOT, "tests", "host", "stubs"),
    "-I" + os.path.join(ROOT, "bootloader", "include"),
    "-I" + os.path.join(ROOT, "app", "include"),
    "-include", os.path.join(ROOT, "tests", "host", "stubs", "printf_redirect.h"),
]


def compile_one(src, obj, extra_defs=()):
    cmd = ["gcc"] + COMMON + ["-D" + d for d in extra_defs] + ["-c", src, "-o", obj]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0 or "warning:" in r.stderr:
        print("=== compile:", src)
        print(r.stdout)
        print(r.stderr)
        sys.exit(r.returncode if r.returncode != 0 else 1)


def main():
    os.makedirs(OUT, exist_ok=True)
    bsrc = os.path.join(ROOT, "bootloader", "src")
    asrc = os.path.join(ROOT, "app", "src")
    hsrc = os.path.join(ROOT, "tests", "host")

    objs = []

    def add(src, name, defs=()):
        obj = os.path.join(OUT, name + ".o")
        compile_one(src, obj, defs)
        objs.append(obj)

    add(os.path.join(bsrc, "main.c"), "bl_main", ("main=BlMainEntry",))
    add(os.path.join(asrc, "main.c"), "app_main", ("main=AppMainEntry", "Systick_OnTick=App_Systick_OnTick"))

    for name in (
        "updater.c", "ubp.c", "crc16.c", "flash.c",
        "boot.c", "boot_policy.c", "sha256.c", "rsa_verify.c",
        "fw_manifest.c", "boot_pubkey.c",
    ):
        add(os.path.join(bsrc, name), "bl_" + name[:-2])

    add(os.path.join(hsrc, "sim_hw.c"), "sim_hw")

    exe = os.path.join(OUT, "bl_sim.exe")
    run(["gcc"] + objs + ["-o", exe, "-lws2_32"])
    print("Built:", exe)


if __name__ == "__main__":
    main()
