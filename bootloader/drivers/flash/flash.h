#ifndef __FLASH_H
#define __FLASH_H

#include "stm32f4xx.h"
#include "flash_config.h"
#include "fw_manifest.h"

/* ================================================================== *
 * 内部 Flash 驱动: APP 区擦写 + 固件元数据 + 备份镜像管理
 * ================================================================== */

/* Flash 操作结果 (驱动层领域错误码) */
typedef enum {
    FLASH_OK = 0,        /* 成功 */
    FLASH_ERR_ERASE,     /* 扇区擦除失败 */
    FLASH_ERR_WRITE,     /* 编程 (写入) 失败 */
    FLASH_ERR_VERIFY,    /* 写入后回读校验不一致 */
    FLASH_ERR_PARAM,     /* 参数非法 (空指针 / 地址越界) */
} flash_err_t;

/* 固件元数据 (304 字节): 签名清单 + RSA 签名 + 记录自身 CRC32。
 * 存于 Sector 1 (生效固件) 或 Backup 区尾部 (备份镜像), 字段 4 字节
 * 对齐便于按字编程; manifest.magic 最后写入作为提交点。 */
typedef struct {
    fw_manifest_t manifest;                    /* 44B: 含 magic/size/version/sha256 */
    uint8_t       signature[FW_SIGNATURE_SIZE];/* 256B: RSA-2048 签名 */
    uint32_t      meta_crc32;                  /* 前 300 字节的 CRC32 */
} fw_meta_t;

/* 编译期断言: 布局固定为 304B (AC5 --c99 无 _Static_assert) */
#define FLASH_STATIC_ASSERT(cond, tag) \
    typedef char flash_assert_##tag[(cond) ? 1 : -1]
FLASH_STATIC_ASSERT(sizeof(fw_meta_t) == 304, meta_size_304);

void Flash_Init(void);

/* 擦除 APP 区 (Sector 2-5) */
flash_err_t Flash_EraseApp(void);

/* 写入 APP 区数据 (按字编程, 带写后回读验证) */
flash_err_t Flash_Write(uint32_t addr, const uint8_t *buf, uint32_t len);

/* 检查 APP 是否有效: 元数据 + 验签 + 向量表 + SHA-256 */
uint8_t Flash_IsAppValid(void);

/* 计算指定区域 SHA-256 摘要 */
void Flash_CalcRegionSha256(uint32_t addr, uint32_t size, uint8_t digest[32]);

/* 计算 APP 区固件 SHA-256 摘要 */
void Flash_CalcAppSha256(uint32_t size, uint8_t digest[32]);

/* 保存/读取/失效当前固件元数据 */
flash_err_t Flash_InvalidateMeta(void);
flash_err_t Flash_SaveMeta(const fw_meta_t *meta);
uint8_t     Flash_LoadMeta(fw_meta_t *meta);

/* ---- 备份镜像 (Sector 6-7) ---- */

/* 把当前有效 APP 镜像与元数据复制到备份区 */
flash_err_t Flash_CreateBackup(void);

/* 检查备份镜像是否有效: 元数据 + 验签 + 向量表 + SHA-256 */
uint8_t Flash_IsBackupValid(void);

/* 把备份镜像恢复到 APP 区并提交当前元数据 (备份元数据保留,
 * 由调用方在清零 Fault 计数后显式失效) */
flash_err_t Flash_RestoreBackup(void);

/* 失效备份元数据 (把 magic 编程为 0) */
flash_err_t Flash_InvalidateBackupMeta(void);

#endif /* __FLASH_H */
