#ifndef __RSA_VERIFY_H
#define __RSA_VERIFY_H

#include <stdint.h>

/* ================================================================== *
 * RSA-2048 验签（PKCS#1 v1.5 + SHA-256），平台无关
 *
 * 公钥由 boot_pubkey.c 提供（工具生成），指数固定 65537。
 * 签名输入为 256 字节大端整数；失败返回 0，成功返回 1。
 * ================================================================== */

#define RSA_SIG_SIZE    256

int Rsa_VerifyPkcs1Sha256(const uint8_t *msg, uint32_t msg_len,
                          const uint8_t signature[RSA_SIG_SIZE]);

#endif /* __RSA_VERIFY_H */
