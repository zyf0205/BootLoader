#ifndef __CRC_SHA256_H
#define __CRC_SHA256_H

#include <stdint.h>

/* ================================================================== *
 * SHA-256 (FIPS 180-4) 流式实现，平台无关
 * ================================================================== */

typedef struct {
    uint32_t state[8];
    uint64_t total_bytes;
    uint8_t  block[64];
    uint32_t block_len;
} sha256_ctx_t;

void Sha256_Init(sha256_ctx_t *ctx);
void Sha256_Update(sha256_ctx_t *ctx, const uint8_t *data, uint32_t len);
void Sha256_Final(sha256_ctx_t *ctx, uint8_t digest[32]);

/* 一次性计算摘要 */
void Sha256_Calc(const uint8_t *data, uint32_t len, uint8_t digest[32]);

#endif /* __CRC_SHA256_H */
