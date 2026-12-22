#!/usr/bin/env python3
"""固件签名工具（纯 Python 标准库）

固件包格式:
    [manifest 44B][RSA-2048 签名 256B][APP 原始字节 N B]
    manifest 小端: magic "FWMF"(0x46574D46), size(u32), version(u16),
                   reserved(u16), sha256(app)[32]
    签名: RSA-2048 PKCS#1 v1.5 + SHA-256，覆盖 44 字节 manifest

子命令:
    keygen  生成 RSA-2048 密钥并导出 C 公钥表
    sign    打包并签名 App.bin
    verify  校验签名包（正反例自检）
"""

import argparse
import hashlib
import json
import os
import random
import struct
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

MAGIC = 0x46574D46  # "FWMF"
MANIFEST_FMT = "<IIHH32s"
MANIFEST_SIZE = struct.calcsize(MANIFEST_FMT)  # 44
SIG_SIZE = 256
HEADER_SIZE = MANIFEST_SIZE + SIG_SIZE  # 300
DIGEST_INFO_SHA256 = bytes.fromhex(
    "3031300d060960864801650304020105000420"
)

PUBKEY_LIMBS = 64  # 2048 / 32


# ============================ RSA 基础 ============================

def _is_probable_prime(n, rounds=40):
    if n < 2:
        return False
    small_primes = (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47)
    for p in small_primes:
        if n == p:
            return True
        if n % p == 0:
            return False
    d = n - 1
    s = 0
    while d % 2 == 0:
        d //= 2
        s += 1
    rng = random.SystemRandom()
    for _ in range(rounds):
        a = rng.randrange(2, n - 1)
        x = pow(a, d, n)
        if x == 1 or x == n - 1:
            continue
        for _ in range(s - 1):
            x = pow(x, 2, n)
            if x == n - 1:
                break
        else:
            return False
    return True


def _gen_prime(bits, rng):
    while True:
        candidate = rng.getrandbits(bits) | (1 << (bits - 1)) | 1
        if _is_probable_prime(candidate):
            return candidate


def keygen_rsa(bits=2048, e=65537):
    rng = random.SystemRandom()
    half = bits // 2
    while True:
        p = _gen_prime(half, rng)
        q = _gen_prime(half, rng)
        if p == q:
            continue
        n = p * q
        if n.bit_length() != bits:
            continue
        phi = (p - 1) * (q - 1)
        try:
            d = pow(e, -1, phi)
        except ValueError:
            continue
        return {"n": n, "e": e, "d": d, "p": p, "q": q}


def emsa_pkcs1_v15_sha256(message):
    digest = hashlib.sha256(message).digest()
    t = DIGEST_INFO_SHA256 + digest
    if SIG_SIZE < len(t) + 11:
        raise ValueError("RSA key too short")
    ps_len = SIG_SIZE - len(t) - 3
    return b"\x00\x01" + b"\xff" * ps_len + b"\x00" + t


def rsa_sign_sha256(message, key):
    em = emsa_pkcs1_v15_sha256(message)
    n, d = key["n"], key["d"]
    m = int.from_bytes(em, "big")
    if m >= n:
        raise ValueError("EM out of range")
    sig = pow(m, d, n)
    return sig.to_bytes(SIG_SIZE, "big")


def rsa_verify_sha256(message, signature, n, e=65537):
    if len(signature) != SIG_SIZE:
        return False
    s = int.from_bytes(signature, "big")
    if s >= n:
        return False
    em = pow(s, e, n).to_bytes(SIG_SIZE, "big")
    return em == emsa_pkcs1_v15_sha256(message)


# ============================ 密钥文件 ============================

def load_private_key(path):
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    return {
        "n": int(data["n"], 16),
        "e": int(str(data["e"]), 10) if isinstance(data["e"], str) else int(data["e"]),
        "d": int(data["d"], 16),
    }


def load_public_key(path):
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    return {
        "n": int(data["n"], 16),
        "e": int(str(data["e"]), 10) if isinstance(data["e"], str) else int(data["e"]),
    }


def to_limbs_le(value, limbs=PUBKEY_LIMBS):
    out = []
    for _ in range(limbs):
        out.append(value & 0xFFFFFFFF)
        value >>= 32
    if value:
        raise ValueError("value exceeds limb capacity")
    return out


def write_pubkey_c(public_key, c_path, h_path):
    n = public_key["n"]
    if n.bit_length() != SIG_SIZE * 8:
        raise ValueError("public key must be RSA-2048")
    n0inv = (-pow(n & 0xFFFFFFFF, -1, 1 << 32)) & 0xFFFFFFFF
    r2 = pow(1 << (SIG_SIZE * 8), 2, n)  # 2^4096 mod n

    n_limbs = to_limbs_le(n)
    r2_limbs = to_limbs_le(r2)

    def fmt_array(name, limbs):
        lines = []
        for i in range(0, len(limbs), 4):
            row = ", ".join("0x%08Xu" % x for x in limbs[i:i + 4])
            lines.append("    " + row + ",")
        return "const uint32_t %s[%d] = {\n%s\n};\n" % (
            name, len(limbs), "\n".join(lines))

    guard = os.path.splitext(os.path.basename(h_path))[0].upper()
    h_text = (
        "#ifndef __%s\n"
        "#define __%s\n\n"
        "#include <stdint.h>\n\n"
        "/* RSA-2048 公钥常量，由 tools/fw_sign.py keygen 生成，勿手工修改 */\n"
        "#define BOOT_PUBKEY_LIMBS    %d\n"
        "#define BOOT_PUBKEY_E        65537u\n\n"
        "extern const uint32_t g_boot_pubkey_n[BOOT_PUBKEY_LIMBS];\n"
        "extern const uint32_t g_boot_pubkey_n0inv;\n"
        "extern const uint32_t g_boot_pubkey_r2[BOOT_PUBKEY_LIMBS];\n\n"
        "#endif /* __%s */\n" % (guard, guard, PUBKEY_LIMBS, guard)
    )
    c_text = (
        '#include "boot_pubkey.h"\n\n'
        "/* RSA-2048 公钥常量，由 tools/fw_sign.py keygen 生成，勿手工修改 */\n"
        + fmt_array("g_boot_pubkey_n", n_limbs)
        + "\nconst uint32_t g_boot_pubkey_n0inv = 0x%08Xu;\n\n" % n0inv
        + fmt_array("g_boot_pubkey_r2", r2_limbs)
    )
    for path, text in ((h_path, h_text), (c_path, c_text)):
        parent = os.path.dirname(path)
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)


# ============================ 子命令 ============================

def cmd_keygen(args):
    key = keygen_rsa(args.bits, args.e)
    priv = {
        "n": "%0512x" % key["n"],
        "e": key["e"],
        "d": "%0512x" % key["d"],
        "p": "%0512x" % key["p"],
        "q": "%0512x" % key["q"],
    }
    pub = {"n": priv["n"], "e": key["e"]}
    for path, data in ((args.private, priv), (args.public, pub)):
        parent = os.path.dirname(path)
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            json.dump(data, f, indent=2)
            f.write("\n")
    write_pubkey_c({"n": key["n"], "e": key["e"]}, args.out_c, args.out_h)
    print("private key: %s" % args.private)
    print("public key : %s" % args.public)
    print("pubkey C   : %s, %s" % (args.out_h, args.out_c))


def parse_version(text):
    parts = text.strip().split(".")
    if len(parts) != 2 or not all(p.isdigit() for p in parts):
        raise ValueError("版本格式应为 X.Y，例如 1.2")
    major, minor = int(parts[0]), int(parts[1])
    if not (0 <= major <= 255 and 0 <= minor <= 255):
        raise ValueError("版本号每段范围 0..255")
    version = (major << 8) | minor
    if version == 0:
        raise ValueError("版本号不能为 0.0")
    return version


def cmd_sign(args):
    with open(args.input, "rb") as f:
        app = f.read()
    if not app:
        raise ValueError("输入固件为空")
    if len(app) > args.max_app_size:
        raise ValueError("固件大小 %d 超过分区上限 %d" % (len(app), args.max_app_size))
    version = parse_version(args.version)
    key = load_private_key(args.key)
    digest = hashlib.sha256(app).digest()
    manifest = struct.pack(MANIFEST_FMT, MAGIC, len(app), version, 0, digest)
    signature = rsa_sign_sha256(manifest, key)
    package = manifest + signature + app
    out_dir = os.path.dirname(args.output)
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(args.output, "wb") as f:
        f.write(package)
    print("input      : %s (%d bytes)" % (args.input, len(app)))
    print("version    : v%d.%d" % (version >> 8, version & 0xFF))
    print("sha256     : %s" % digest.hex())
    print("output     : %s (%d bytes)" % (args.output, len(package)))


def verify_package(package, public_key):
    if len(package) < HEADER_SIZE + 1:
        return False, "package too short"
    manifest = package[:MANIFEST_SIZE]
    signature = package[MANIFEST_SIZE:HEADER_SIZE]
    app = package[HEADER_SIZE:]
    magic, size, version, _reserved, digest = struct.unpack(MANIFEST_FMT, manifest)
    if magic != MAGIC:
        return False, "bad manifest magic"
    if version == 0:
        return False, "bad version"
    if size != len(app):
        return False, "size mismatch"
    if not rsa_verify_sha256(manifest, signature, public_key["n"], public_key["e"]):
        return False, "signature invalid"
    if hashlib.sha256(app).digest() != digest:
        return False, "app sha256 mismatch"
    return True, "ok (v%d.%d, %d bytes)" % (version >> 8, version & 0xFF, size)


def cmd_verify(args):
    with open(args.package, "rb") as f:
        package = f.read()
    public_key = load_public_key(args.public)
    ok, detail = verify_package(package, public_key)
    print(("PASS: " if ok else "FAIL: ") + detail)
    return 0 if ok else 1


def build_parser():
    parser = argparse.ArgumentParser(description="Bootloader 固件签名工具")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("keygen", help="生成 RSA-2048 密钥并导出 C 公钥表")
    p.add_argument("--bits", type=int, default=2048)
    p.add_argument("--e", type=int, default=65537)
    p.add_argument("--private", default=os.path.join(REPO_ROOT, "keys", "dev_private.json"))
    p.add_argument("--public", default=os.path.join(REPO_ROOT, "keys", "dev_public.json"))
    p.add_argument("--out-c", default=os.path.join(REPO_ROOT, "bootloader", "crypto", "boot_pubkey.c"))
    p.add_argument("--out-h", default=os.path.join(REPO_ROOT, "bootloader", "crypto", "boot_pubkey.h"))
    p.set_defaults(func=cmd_keygen)

    p = sub.add_parser("sign", help="打包并签名 App.bin")
    p.add_argument("--input", required=True)
    p.add_argument("--output", required=True)
    p.add_argument("--version", required=True, help="固件版本 X.Y，例如 1.2")
    p.add_argument("--key", default=os.path.join(REPO_ROOT, "keys", "dev_private.json"))
    p.add_argument("--max-app-size", type=int, default=224 * 1024)
    p.set_defaults(func=cmd_sign)

    p = sub.add_parser("verify", help="校验签名包")
    p.add_argument("--package", required=True)
    p.add_argument("--public", default=os.path.join(REPO_ROOT, "keys", "dev_public.json"))
    p.set_defaults(func=cmd_verify)

    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args) or 0
    except (OSError, ValueError) as exc:
        print("error: %s" % exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
