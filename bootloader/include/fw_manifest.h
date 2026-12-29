#ifndef __FW_MANIFEST_H
#define __FW_MANIFEST_H

#include <stdint.h>

/* ================================================================== *
 * 固件清单（签名包头部 44 字节）
 *
 * 固件包格式:
 *   [manifest 44B][RSA-2048 签名 256B][APP 原始字节 N B]
 * 签名覆盖 44 字节 manifest，manifest.sha256 为 APP 内容摘要。
 * ================================================================== */

#define FW_MANIFEST_MAGIC   0x46574D46u   /* "FWMF" 数值表示 */
#define FW_MANIFEST_SIZE    44u
#define FW_SIGNATURE_SIZE   256u
#define FW_PACKAGE_HEADER   (FW_MANIFEST_SIZE + FW_SIGNATURE_SIZE)  /* 300 */

typedef struct {
    uint32_t magic;       /* FW_MANIFEST_MAGIC */
    uint32_t size;        /* APP 原始字节数 (不含包头) */
    uint16_t version;     /* (major << 8) | minor, 不允许为 0 */
    uint16_t reserved;    /* 恒为 0 */
    uint8_t  sha256[32];  /* APP 内容 SHA-256 */
} fw_manifest_t;

/* 编译期断言: layout 固定 44 字节 */
typedef char fw_manifest_size_check[(sizeof(fw_manifest_t) == FW_MANIFEST_SIZE) ? 1 : -1];

/* 检查 manifest 基本字段: magic / size 范围 (10..max_size) / version 非 0 */
int FwManifest_IsValid(const fw_manifest_t *m, uint32_t max_size);

/* 用内置公钥校验 manifest 的 RSA 签名，成功返回 1 */
int FwManifest_VerifySignature(const fw_manifest_t *m, const uint8_t sig[FW_SIGNATURE_SIZE]);

#endif /* __FW_MANIFEST_H */
