#ifndef __BOOT_PUBKEY
#define __BOOT_PUBKEY

#include <stdint.h>

/* RSA-2048 公钥常量，由 tools/fw_sign.py keygen 生成，勿手工修改 */
#define BOOT_PUBKEY_LIMBS    64
#define BOOT_PUBKEY_E        65537u

extern const uint32_t g_boot_pubkey_n[BOOT_PUBKEY_LIMBS];
extern const uint32_t g_boot_pubkey_n0inv;
extern const uint32_t g_boot_pubkey_r2[BOOT_PUBKEY_LIMBS];

#endif /* __BOOT_PUBKEY */
