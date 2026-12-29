#ifndef __FLASH_H
#define __FLASH_H

#include "stm32f4xx.h"
#include "flash_config.h"
#include "fw_manifest.h"

/* ================================================================== *
 * 内部 Flash 驱动: APP 区按需擦除/写入 + 追加日志元数据 + 备份镜像管理
 *
 * Sector 1 (16KB) 划分为两个 8KB 半区:
 *   前半区 0x08004000: 生效固件元数据追加日志 (26 槽 x 304B)
 *   后半区 0x08006000: 备份固件元数据追加日志 (26 槽 x 304B)
 * 每条记录除 magic 外的字先写, magic 最后写; 读取取索引最大的有效槽。
 * 更新元数据只追加新槽, 不动旧槽, 追加中途掉电旧记录仍然有效。
 * ================================================================== */

typedef enum {
    FLASH_OK = 0,        /* 成功 */
    FLASH_ERR_ERASE,     /* 扇区擦除失败 */
    FLASH_ERR_WRITE,     /* 编程 (写入) 失败 */
    FLASH_ERR_VERIFY,    /* 写入后回读校验不一致 */
    FLASH_ERR_PARAM,     /* 参数非法 (空指针 / 地址越界) */
} flash_err_t;

typedef struct {
    fw_manifest_t manifest;                    /* 44B: 含 magic/size/version/sha256 */
    uint8_t       signature[FW_SIGNATURE_SIZE];/* 256B: RSA-2048 签名 */
    uint32_t      meta_crc32;                  /* 跳过 magic，校验清单其余字段及签名 */
} fw_meta_t;

/* 编译期断言: 布局固定为 304B (AC5 --c99 无 _Static_assert) */
#define FLASH_STATIC_ASSERT(cond, tag) \
    typedef char flash_assert_##tag[(cond) ? 1 : -1]
FLASH_STATIC_ASSERT(sizeof(fw_meta_t) == 304, meta_size_304);

void Flash_Init(void);

/* 启动和新会话开始前，先完成上次中断的快照回收或日志重建。 */
flash_err_t Flash_RecoverMetadata(void);

/* END 提交前检查栈顶和复位入口，防止提交无法启动的镜像。 */
uint8_t Flash_AppVectorsValid(uint32_t size);

/* 只擦除容纳 size 字节 APP 固件所需的扇区 (size 范围 1..APP_SIZE) */
flash_err_t Flash_EraseAppForSize(uint32_t size);

/* 写入 APP 区数据 (按字编程, 跳过全 0xFF 字, 带写后回读验证) */
flash_err_t Flash_Write(uint32_t addr, const uint8_t *buf, uint32_t len);

/* 检查 APP 是否有效: 元数据 + 验签 + 向量表 + SHA-256 (结果缓存,
 * 元数据失效/写入/保存后自动重算) */
uint8_t Flash_IsAppValid(void);

/* 计算 APP 区前 size 字节的 SHA-256 摘要 */
void Flash_CalcAppSha256(uint32_t size, uint8_t digest[32]);

/* 保存/读取/失效当前固件元数据 (半区满时自动压缩并保留另一半区记录) */
flash_err_t Flash_InvalidateMeta(void);
flash_err_t Flash_SaveMeta(const fw_meta_t *meta);
uint8_t     Flash_LoadMeta(fw_meta_t *meta);

/* ---- 备份镜像 (Sector 6-7, 元数据存于 Sector 1 后半区) ---- */

/* 把当前有效 APP 镜像与元数据复制到备份区 (必要时回收快照) */
flash_err_t Flash_CreateBackup(void);

/* 检查备份镜像是否有效: 元数据 + 验签 + 向量表 + SHA-256 */
uint8_t Flash_IsBackupValid(void);

/* 把备份镜像恢复到 APP 区并提交当前元数据 (备份元数据保留,
 * 由调用方在清零 Fault 计数后显式失效) */
flash_err_t Flash_RestoreBackup(void);

/* 失效最新一条备份元数据 (追加墓碑) */
flash_err_t Flash_InvalidateBackupMeta(void);

#endif /* __FLASH_H */
