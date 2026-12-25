#include "rsa_verify.h"
#include "boot_pubkey.h"
#include "sha256.h"
#include <string.h>

/* ================================================================== *
 * RSA-2048 PKCS#1 v1.5 + SHA-256 验签
 *
 * 公钥指数 65537，模数 64 个 32-bit limb（小端）来自 boot_pubkey.c。
 * 算法: 蒙哥马利乘法 + 平方-乘模幂，最终核对 PKCS#1 v1.5 填充与
 * DigestInfo。只做验签，不涉及私钥运算或密钥生成。
 * ================================================================== */

#define S               BOOT_PUBKEY_LIMBS
#define DIGEST_INFO_LEN 19

static const uint8_t s_digest_info_sha256[DIGEST_INFO_LEN] = {
    0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
    0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05,
    0x00, 0x04, 0x20
};

/* 比较 S limb 无符号数: a >= b 返回 1 */
static int Bn_CmpGe(const uint32_t *a, const uint32_t *b)
{
    int i;

    for (i = S - 1; i >= 0; i--)
    {
        if (a[i] != b[i])
            return (a[i] > b[i]) ? 1 : 0;
    }
    return 1;
}

/* 蒙哥马利乘法: out = a * b * R^-1 mod n (a, b < n) */
static void Mont_Mul(uint32_t out[S], const uint32_t a[S], const uint32_t b[S])
{
    uint32_t t[2 * S + 2];
    int i, j, k;
    uint32_t n0inv = g_boot_pubkey_n0inv;
    const uint32_t *n = g_boot_pubkey_n;

    memset(t, 0, sizeof(t));

    /* 学校乘法: t = a * b */
    for (i = 0; i < S; i++)
    {
        uint64_t carry = 0;

        for (j = 0; j < S; j++)
        {
            uint64_t sum = (uint64_t)t[i + j] +
                           (uint64_t)a[i] * (uint64_t)b[j] + carry;
            t[i + j] = (uint32_t)sum;
            carry = sum >> 32;
        }
        k = i + S;
        while (carry != 0)
        {
            uint64_t sum = (uint64_t)t[k] + carry;
            t[k++] = (uint32_t)sum;
            carry = sum >> 32;
        }
    }

    /* 蒙哥马利约减: for i: t = (t + m*n) / 2^32 */
    for (i = 0; i < S; i++)
    {
        uint32_t m = (uint32_t)(t[i] * n0inv);
        uint64_t carry = 0;

        for (j = 0; j < S; j++)
        {
            uint64_t sum = (uint64_t)t[i + j] +
                           (uint64_t)m * (uint64_t)n[j] + carry;
            t[i + j] = (uint32_t)sum;
            carry = sum >> 32;
        }
        k = i + S;
        while (carry != 0)
        {
            uint64_t sum = (uint64_t)t[k] + carry;
            t[k++] = (uint32_t)sum;
            carry = sum >> 32;
        }
    }

    /* 结果在 t[S .. 2S]，可能 >= n，需条件减一次 */
    if (t[2 * S] != 0 || Bn_CmpGe(&t[S], n))
    {
        uint64_t borrow = 0;

        for (i = 0; i < S; i++)
        {
            uint64_t diff = (uint64_t)t[S + i] - (uint64_t)n[i] - borrow;
            out[i] = (uint32_t)diff;
            borrow = (diff >> 63) & 1u;
        }
    }
    else
    {
        for (i = 0; i < S; i++)
            out[i] = t[S + i];
    }
}

/* 验证 PKCS#1 v1.5 (SHA-256) 编码格式 */
static int Check_Pkcs1_Sha256(const uint8_t em[RSA_SIG_SIZE],
                              const uint8_t digest[32])
{
    uint32_t ps_len = RSA_SIG_SIZE - 3 - DIGEST_INFO_LEN - 32;  /* 202 */
    uint32_t i;

    if (em[0] != 0x00 || em[1] != 0x01)
        return 0;
    for (i = 0; i < ps_len; i++)
    {
        if (em[2 + i] != 0xFF)
            return 0;
    }
    if (em[2 + ps_len] != 0x00)
        return 0;
    if (memcmp(&em[3 + ps_len], s_digest_info_sha256, DIGEST_INFO_LEN) != 0)
        return 0;
    if (memcmp(&em[3 + ps_len + DIGEST_INFO_LEN], digest, 32) != 0)
        return 0;
    return 1;
}

int Rsa_VerifyPkcs1Sha256(const uint8_t *msg, uint32_t msg_len,
                          const uint8_t signature[RSA_SIG_SIZE])
{
    uint32_t sig[S];
    uint32_t base[S];
    uint32_t res[S];
    uint32_t one[S];
    uint8_t  em[RSA_SIG_SIZE];
    uint8_t  digest[32];
    uint32_t e = BOOT_PUBKEY_E;
    int i, bit, top_bit;

    /* 签名必须小于模数 */
    for (i = 0; i < S; i++)
    {
        uint32_t idx = (uint32_t)(S - 1 - i) * 4;
        sig[i] = ((uint32_t)signature[idx] << 24) |
                 ((uint32_t)signature[idx + 1] << 16) |
                 ((uint32_t)signature[idx + 2] << 8) |
                 (uint32_t)signature[idx + 3];
    }
    if (Bn_CmpGe(sig, g_boot_pubkey_n))
        return 0;

    /* 转换到蒙哥马利域: base = sig * R mod n */
    Mont_Mul(base, sig, g_boot_pubkey_r2);

    /* 平方-乘: 从指数最高有效位开始，跳过前导零 */
    top_bit = 31;
    while (top_bit > 0 && ((e >> top_bit) & 1u) == 0u)
        top_bit--;
    memcpy(res, base, sizeof(res));
    for (bit = top_bit - 1; bit >= 0; bit--)
    {
        Mont_Mul(res, res, res);
        if ((e >> bit) & 1u)
            Mont_Mul(res, res, base);
    }

    /* 转回普通域 */
    memset(one, 0, sizeof(one));
    one[0] = 1;
    Mont_Mul(res, res, one);

    /* 大端输出 EM */
    for (i = 0; i < S; i++)
    {
        uint32_t idx = (uint32_t)(S - 1 - i) * 4;
        em[idx]     = (uint8_t)(res[i] >> 24);
        em[idx + 1] = (uint8_t)(res[i] >> 16);
        em[idx + 2] = (uint8_t)(res[i] >> 8);
        em[idx + 3] = (uint8_t)(res[i]);
    }

    Sha256_Calc(msg, msg_len, digest);
    return Check_Pkcs1_Sha256(em, digest);
}
