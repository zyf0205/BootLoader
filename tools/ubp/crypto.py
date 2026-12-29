"""固件签名与密钥管理 (纯 Python 标准库, 与 Bootloader fw_manifest/rsa_verify 对应)。

签名包格式:
    [manifest 44B][RSA-2048 签名 256B][APP 原始字节 N B]
    manifest 小端 <IIHH32s: magic "FWMF"(0x46574D46), size(u32), version(u16),
                   reserved(u16, 恒 0), sha256(app)[32]
    签名: RSA-2048 PKCS#1 v1.5 + SHA-256, 覆盖 44 字节 manifest
"""

import hashlib
import json
import os
import random
import re
import struct

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_KEYS_DIR = os.path.join(REPO_ROOT, "keys")
DEFAULT_PRIVATE_KEY = os.path.join(DEFAULT_KEYS_DIR, "dev_private.json")
DEFAULT_PUBLIC_KEY = os.path.join(DEFAULT_KEYS_DIR, "dev_public.json")
DEFAULT_PUBKEY_C = os.path.join(REPO_ROOT, "bootloader", "src", "boot_pubkey.c")
DEFAULT_PUBKEY_H = os.path.join(REPO_ROOT, "bootloader", "include", "boot_pubkey.h")
DEFAULT_APP_VERSION_H = os.path.join(REPO_ROOT, "app", "include", "app_version.h")

MAGIC = 0x46574D46  # "FWMF"
MANIFEST_FMT = "<IIHH32s"
MANIFEST_SIZE = struct.calcsize(MANIFEST_FMT)  # 44
SIG_SIZE = 256
HEADER_SIZE = MANIFEST_SIZE + SIG_SIZE  # 300
DEFAULT_MAX_APP_SIZE = 224 * 1024

PUBKEY_LIMBS = 64  # 2048 / 32

DIGEST_INFO_SHA256 = bytes.fromhex("3031300d060960864801650304020105000420")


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
    if bits < 2048 or bits % 512 != 0:
        raise ValueError("密钥位数须为 >= 2048 且为 512 的倍数")
    if e < 3 or e % 2 == 0:
        raise ValueError("公钥指数 e 必须为奇数且 >= 3")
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

def _parse_pub_exp(val):
    if isinstance(val, str):
        s = val.strip()
        return int(s, 16) if s.lower().startswith("0x") else int(s, 10)
    return int(val)


def load_private_key(path):
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    key = {
        "n": int(data["n"], 16),
        "e": _parse_pub_exp(data["e"]),
        "d": int(data["d"], 16),
    }
    if key["n"].bit_length() != SIG_SIZE * 8:
        raise ValueError("当前固件仅支持 RSA-2048 私钥")
    return key


def load_public_key(path):
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    return {
        "n": int(data["n"], 16),
        "e": _parse_pub_exp(data["e"]),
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
    e = int(public_key["e"])
    if n.bit_length() != SIG_SIZE * 8:
        raise ValueError("public key must be RSA-2048")
    n0inv = (-pow(n & 0xFFFFFFFF, -1, 1 << 32)) & 0xFFFFFFFF
    r2 = pow(1 << (SIG_SIZE * 8), 2, n)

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
        "/* RSA-2048 公钥常量，由 tools/bl.py keygen 生成，勿手工修改 */\n"
        "#define BOOT_PUBKEY_LIMBS    %d\n"
        "#define BOOT_PUBKEY_E        %du\n\n"
        "extern const uint32_t g_boot_pubkey_n[BOOT_PUBKEY_LIMBS];\n"
        "extern const uint32_t g_boot_pubkey_n0inv;\n"
        "extern const uint32_t g_boot_pubkey_r2[BOOT_PUBKEY_LIMBS];\n\n"
        "#endif /* __%s */\n" % (guard, guard, PUBKEY_LIMBS, e, guard)
    )
    c_text = (
        '#include "boot_pubkey.h"\n\n'
        "/* RSA-2048 公钥常量，由 tools/bl.py keygen 生成，勿手工修改 */\n"
        + fmt_array("g_boot_pubkey_n", n_limbs)
        + "\nconst uint32_t g_boot_pubkey_n0inv = 0x%08Xu;\n\n" % n0inv
        + fmt_array("g_boot_pubkey_r2", r2_limbs)
    )
    for path, text in ((h_path, h_text), (c_path, c_text)):
        parent = os.path.dirname(os.path.abspath(path))
        os.makedirs(parent, exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)


def save_keypair(key, private_path, public_path, out_c=DEFAULT_PUBKEY_C,
                 out_h=DEFAULT_PUBKEY_H):
    priv = {
        "n": "%0512x" % key["n"],
        "e": key["e"],
        "d": "%0512x" % key["d"],
    }
    if "p" in key and "q" in key:
        priv["p"] = "%0512x" % key["p"]
        priv["q"] = "%0512x" % key["q"]
    pub = {"n": priv["n"], "e": key["e"]}
    for path, data in ((private_path, priv), (public_path, pub)):
        parent = os.path.dirname(os.path.abspath(path))
        os.makedirs(parent, exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            json.dump(data, f, indent=2)
            f.write("\n")
    if out_c and out_h:
        write_pubkey_c({"n": key["n"], "e": key["e"]}, out_c, out_h)


# ============================ 版本与签名包 ============================

def parse_version(text):
    """支持 X.Y (0..255) 或纯整数 1..65535。"""
    s = str(text).strip()
    if "." in s:
        parts = s.split(".")
        if len(parts) != 2 or not all(p.isdigit() for p in parts):
            raise ValueError("版本格式应为 X.Y，例如 1.2")
        major, minor = int(parts[0]), int(parts[1])
        if not (0 <= major <= 255 and 0 <= minor <= 255):
            raise ValueError("版本号每段范围 0..255")
        version = (major << 8) | minor
    elif s.isdigit():
        version = int(s)
        if not (1 <= version <= 0xFFFF):
            raise ValueError("数值版本范围 1..65535")
    else:
        raise ValueError("版本格式应为 X.Y，例如 1.2")

    if version == 0:
        raise ValueError("版本号不能为 0.0")
    return version


def read_app_version_h(path=DEFAULT_APP_VERSION_H):
    if not os.path.isfile(path):
        raise ValueError("找不到版本头文件: %s" % path)
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    m_major = re.search(r"^\s*#define\s+APP_VERSION_MAJOR\s+(\d+)", text, re.M)
    m_minor = re.search(r"^\s*#define\s+APP_VERSION_MINOR\s+(\d+)", text, re.M)
    if not m_major or not m_minor:
        raise ValueError("无法从 %s 解析 APP_VERSION_MAJOR/MINOR" % path)
    return "%s.%s" % (m_major.group(1), m_minor.group(1))


def format_version(version):
    return "v%d.%d" % (version >> 8, version & 0xFF)


def check_app_vectors(app):
    """按 flash.c 的 VectorsValid 规则检查 F411 运行地址和栈顶。"""
    if len(app) < 10:
        raise ValueError("APP 长度不足，缺少向量表或首条指令")
    msp, reset = struct.unpack_from("<II", app)
    if not (0x20000000 < msp <= 0x20020000 and msp % 4 == 0):
        raise ValueError("APP 向量表的初始栈指针无效 (0x%08X)" % msp)
    if not (0x08008009 <= reset < 0x08008000 + len(app) and reset & 1):
        raise ValueError("APP 复位入口无效 (0x%08X)，请检查链接地址 0x08008000" % reset)


def build_package_from_bytes(app_bytes, version, private_key, max_app_size=DEFAULT_MAX_APP_SIZE):
    if not app_bytes:
        raise ValueError("输入固件为空")
    if len(app_bytes) > max_app_size:
        raise ValueError("固件大小 %d 超过分区上限 %d" % (len(app_bytes), max_app_size))
    if isinstance(version, str):
        ver = parse_version(version)
    else:
        ver = parse_version(str(version)) if version < 1 else int(version)
        if not (1 <= ver <= 0xFFFF):
            raise ValueError("版本号范围 1..65535")

    digest = hashlib.sha256(app_bytes).digest()
    manifest = struct.pack(MANIFEST_FMT, MAGIC, len(app_bytes), ver, 0, digest)
    signature = rsa_sign_sha256(manifest, private_key)
    return manifest + signature + app_bytes


def parse_manifest(package):
    """返回 (magic, size, version, reserved, sha256_bytes, signature)。"""
    if len(package) < HEADER_SIZE:
        raise ValueError("文件长度 %d 小于签名包头 %d 字节" % (len(package), HEADER_SIZE))
    magic, size, version, reserved, digest = struct.unpack(
        MANIFEST_FMT, package[:MANIFEST_SIZE])
    return magic, size, version, reserved, digest, package[MANIFEST_SIZE:HEADER_SIZE]


def is_signed_package(data):
    """粗判是否为签名包 (只看 magic 与最小长度, 用于 CLI 自动分流)。"""
    if len(data) <= HEADER_SIZE:
        return False
    magic = struct.unpack("<I", data[:4])[0]
    return magic == MAGIC


def verify_package_bytes(package, public_key, max_app_size=DEFAULT_MAX_APP_SIZE):
    if len(package) < HEADER_SIZE + 1:
        return False, "package too short", None
    magic, size, version, _reserved, digest, signature = parse_manifest(package)
    app = package[HEADER_SIZE:]
    info = {"version": version, "size": size}
    if magic != MAGIC:
        return False, "bad manifest magic", info
    if version == 0:
        return False, "bad version (0)", info
    if size != len(app) or size == 0 or size > max_app_size:
        return False, "size mismatch (manifest=%d, payload=%d)" % (size, len(app)), info
    if not rsa_verify_sha256(package[:MANIFEST_SIZE], signature,
                             public_key["n"], public_key["e"]):
        return False, "signature invalid", info
    if hashlib.sha256(app).digest() != digest:
        return False, "app sha256 mismatch", info
    try:
        check_app_vectors(app)
    except ValueError as exc:
        return False, str(exc), info
    return True, "ok (%s, %d bytes)" % (format_version(version), size), info
