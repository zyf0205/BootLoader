#include "fw_manifest.h"
#include "rsa_verify.h"
#include <stddef.h>

int FwManifest_IsValid(const fw_manifest_t *m, uint32_t max_size)
{
    if (m == NULL)
        return 0;
    if (m->magic != FW_MANIFEST_MAGIC)
        return 0;
    if (m->version == 0)
        return 0;
    /* 两个向量字之后，至少要能放下一条 Thumb 指令。 */
    if (m->size < 10u || m->size > max_size)
        return 0;
    return 1;
}

int FwManifest_VerifySignature(const fw_manifest_t *m, const uint8_t sig[FW_SIGNATURE_SIZE])
{
    if (m == NULL || sig == NULL)
        return 0;
    return Rsa_VerifyPkcs1Sha256((const uint8_t *)m, (uint32_t)sizeof(*m), sig);
}
