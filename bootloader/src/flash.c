#include "flash.h"
#include "crc32.h"
#include "sha256.h"
#include "fw_manifest.h"
#include <string.h>
#include <stddef.h>

/* 元数据扇区 (Sector 1, 16KB) */
static const uint32_t s_meta_sectors[] = {
    FLASH_Sector_1,
};

/* APP 区扇区列表 (Sector 2-5, 224KB) */
static const uint32_t s_app_sectors[] = {
    FLASH_Sector_2,
    FLASH_Sector_3,
    FLASH_Sector_4,
    FLASH_Sector_5,
};

/* 备份区扇区列表 (Sector 6-7, 256KB) */
static const uint32_t s_backup_sectors[] = {
    FLASH_Sector_6,
    FLASH_Sector_7,
};

#define FLASH_CLEAR_FLAGS (FLASH_FLAG_EOP | FLASH_FLAG_OPERR | \
                           FLASH_FLAG_WRPERR | FLASH_FLAG_PGAERR | \
                           FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR)

/* ======================== 内部辅助 ======================== */

/* 初始化依赖的外设: 硬件 CRC 单元 (元数据自校验) */
void Flash_Init(void)
{
    Crc32_Init();
}

static flash_err_t Flash_EraseSectors(const uint32_t *sectors, uint32_t count)
{
    uint32_t i;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);

    for (i = 0; i < count; i++)
    {
        if (FLASH_EraseSector(sectors[i], VoltageRange_3) != FLASH_COMPLETE)
        {
            FLASH_Lock();
            return FLASH_ERR_ERASE;
        }
    }

    FLASH_Lock();
    return FLASH_OK;
}

/* 按字编程并回读验证 (调用方保证地址范围与 4 字节对齐) */
static flash_err_t Flash_WriteRaw(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if (buf == NULL || len == 0)
        return FLASH_ERR_PARAM;
    if ((addr & 3u) != 0)
        return FLASH_ERR_PARAM;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);

    /* 逐字写入 (不足 4 字节的尾部用 0xFF 补齐, 与擦除态一致) */
    for (i = 0; i < len; i += 4)
    {
        uint32_t word = 0xFFFFFFFFu;
        uint32_t j;

        for (j = 0; j < 4 && (i + j) < len; j++)
        {
            word &= ~(0xFFu << (j * 8));
            word |= (uint32_t)buf[i + j] << (j * 8);
        }

        if (FLASH_ProgramWord(addr + i, word) != FLASH_COMPLETE)
        {
            FLASH_Lock();
            return FLASH_ERR_WRITE;
        }
    }

    FLASH_Lock();

    /* 回读验证 */
    for (i = 0; i < len; i++)
    {
        if (*(volatile uint8_t *)(addr + i) != buf[i])
            return FLASH_ERR_VERIFY;
    }

    return FLASH_OK;
}

/* 区域间按字拷贝 + 回读验证 (源/目标地址 4 字节对齐) */
static flash_err_t Flash_CopyRegion(uint32_t dst_addr, uint32_t src_addr, uint32_t size)
{
    uint32_t i;

    if (size == 0 || (dst_addr & 3u) != 0 || (src_addr & 3u) != 0)
        return FLASH_ERR_PARAM;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);

    for (i = 0; i < size; i += 4)
    {
        uint32_t word = 0xFFFFFFFFu;
        uint32_t j;

        for (j = 0; j < 4 && (i + j) < size; j++)
        {
            word &= ~(0xFFu << (j * 8));
            word |= (uint32_t)(*(volatile uint8_t *)(src_addr + i + j)) << (j * 8);
        }

        if (FLASH_ProgramWord(dst_addr + i, word) != FLASH_COMPLETE)
        {
            FLASH_Lock();
            return FLASH_ERR_WRITE;
        }
    }

    FLASH_Lock();

    for (i = 0; i < size; i++)
    {
        if (*(volatile uint8_t *)(dst_addr + i) !=
            *(volatile uint8_t *)(src_addr + i))
            return FLASH_ERR_VERIFY;
    }

    return FLASH_OK;
}

/* 计算指定区域 SHA-256 摘要 (从 Flash 分块读入) */
void Flash_CalcRegionSha256(uint32_t addr, uint32_t size, uint8_t digest[32])
{
    sha256_ctx_t ctx;
    uint8_t buf[64];
    uint32_t off = 0;

    Sha256_Init(&ctx);
    while (off < size)
    {
        uint32_t chunk = size - off;
        if (chunk > sizeof(buf))
            chunk = sizeof(buf);
        memcpy(buf, (const void *)(uintptr_t)(addr + off), chunk);
        Sha256_Update(&ctx, buf, chunk);
        off += chunk;
    }
    Sha256_Final(&ctx, digest);
}

void Flash_CalcAppSha256(uint32_t size, uint8_t digest[32])
{
    Flash_CalcRegionSha256(APP_ADDR, size, digest);
}

/* 元数据记录自身 CRC32 (覆盖除 meta_crc32 外的全部字段) */
static uint32_t Meta_ComputeCrc(const fw_meta_t *meta)
{
    const uint32_t *p = (const uint32_t *)meta;
    uint32_t i;

    Crc32_Reset();
    for (i = 0; i < sizeof(fw_meta_t) / 4 - 1; i++)
        Crc32_Accumulate(p[i]);
    return Crc32_Result();
}

/* 从指定地址读取并校验元数据记录 */
static uint8_t LoadMetaFrom(uint32_t addr, fw_meta_t *meta)
{
    const fw_meta_t *stored;

    if (meta == NULL)
        return 0;

    stored = (const fw_meta_t *)addr;

    if (stored->manifest.magic != FW_MANIFEST_MAGIC)
        return 0;

    if (stored->meta_crc32 != Meta_ComputeCrc(stored))
        return 0;

    memcpy(meta, stored, sizeof(fw_meta_t));
    return 1;
}

/* 把已擦除扇区内的元数据记录按字写入, magic 最后提交 */
static flash_err_t WriteMetaRecord(uint32_t addr, const fw_meta_t *meta)
{
    fw_meta_t committed;
    const uint32_t *p;
    uint32_t i;

    committed = *meta;
    committed.meta_crc32 = Meta_ComputeCrc(&committed);
    p = (const uint32_t *)&committed;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);

    for (i = 1; i < sizeof(fw_meta_t) / 4; i++)
    {
        if (FLASH_ProgramWord(addr + i * 4, p[i]) != FLASH_COMPLETE)
        {
            FLASH_Lock();
            return FLASH_ERR_WRITE;
        }
    }

    if (FLASH_ProgramWord(addr, p[0]) != FLASH_COMPLETE)
    {
        FLASH_Lock();
        return FLASH_ERR_WRITE;
    }

    FLASH_Lock();

    if (memcmp((const void *)addr, &committed, sizeof(fw_meta_t)) != 0)
        return FLASH_ERR_VERIFY;
    return FLASH_OK;
}

/* 校验镜像向量表与内容摘要:
 *   storage_addr - 镜像实际存放地址 (APP 或 Backup)
 *   vector_base  - 镜像按链接地址应处的基址 (备份目标是 APP 区) */
static uint8_t CheckImageAt(uint32_t storage_addr, uint32_t vector_base,
                            const fw_meta_t *meta)
{
    uint32_t msp;
    uint32_t reset;
    uint8_t digest[32];

    msp   = *(volatile uint32_t *)(vector_base);
    reset = *(volatile uint32_t *)(vector_base + 4);

    if (msp < SRAM_BASE_ADDR || msp > (SRAM_BASE_ADDR + SRAM_SIZE))
        return 0;
    if (reset < vector_base || reset >= (vector_base + meta->manifest.size) ||
        (reset & 1) == 0)
        return 0;

    Flash_CalcRegionSha256(storage_addr, meta->manifest.size, digest);
    return (memcmp(digest, meta->manifest.sha256, 32) == 0) ? 1 : 0;
}

/* 元数据签名与镜像内容联合校验 */
static uint8_t ValidateMetaWithImage(const fw_meta_t *meta,
                                     uint32_t storage_addr,
                                     uint32_t vector_base)
{
    if (!FwManifest_IsValid(&meta->manifest, APP_SIZE))
        return 0;
    if (!FwManifest_VerifySignature(&meta->manifest, meta->signature))
        return 0;
    return CheckImageAt(storage_addr, vector_base, meta);
}

/* ======================== APP 区操作 ======================== */

flash_err_t Flash_EraseApp(void)
{
    return Flash_EraseSectors(s_app_sectors,
                              sizeof(s_app_sectors) / sizeof(s_app_sectors[0]));
}

flash_err_t Flash_Write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (buf == NULL || len == 0)
        return FLASH_ERR_PARAM;

    /* 边界检查: 防止写穿到其他分区 */
    if (addr < APP_ADDR || addr > APP_END_ADDR ||
        len > (APP_END_ADDR - addr))
        return FLASH_ERR_PARAM;

    return Flash_WriteRaw(addr, buf, len);
}

uint8_t Flash_IsAppValid(void)
{
    fw_meta_t meta;

    if (!Flash_LoadMeta(&meta))
        return 0;
    return ValidateMetaWithImage(&meta, APP_ADDR, APP_ADDR);
}

/* ======================== 元数据操作 ======================== */

flash_err_t Flash_InvalidateMeta(void)
{
    const fw_meta_t *stored = (const fw_meta_t *)META_ADDR;
    FLASH_Status status;

    if (stored->manifest.magic != FW_MANIFEST_MAGIC)
        return FLASH_OK;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);
    status = FLASH_ProgramWord(META_ADDR, 0);
    FLASH_Lock();

    if (status != FLASH_COMPLETE || *(volatile uint32_t *)META_ADDR != 0)
        return FLASH_ERR_WRITE;
    return FLASH_OK;
}

flash_err_t Flash_SaveMeta(const fw_meta_t *meta)
{
    flash_err_t err;

    if (meta == NULL || !FwManifest_IsValid(&meta->manifest, APP_SIZE))
        return FLASH_ERR_PARAM;

    err = Flash_EraseSectors(s_meta_sectors,
                             sizeof(s_meta_sectors) / sizeof(s_meta_sectors[0]));
    if (err != FLASH_OK)
        return err;

    return WriteMetaRecord(META_ADDR, meta);
}

uint8_t Flash_LoadMeta(fw_meta_t *meta)
{
    return LoadMetaFrom(META_ADDR, meta);
}

/* ======================== 备份区操作 ======================== */

flash_err_t Flash_InvalidateBackupMeta(void)
{
    const fw_meta_t *stored = (const fw_meta_t *)BACKUP_META_ADDR;
    FLASH_Status status;

    if (stored->manifest.magic != FW_MANIFEST_MAGIC)
        return FLASH_OK;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);
    status = FLASH_ProgramWord(BACKUP_META_ADDR, 0);
    FLASH_Lock();

    if (status != FLASH_COMPLETE ||
        *(volatile uint32_t *)BACKUP_META_ADDR != 0)
        return FLASH_ERR_WRITE;
    return FLASH_OK;
}

flash_err_t Flash_CreateBackup(void)
{
    fw_meta_t meta;
    uint8_t digest[32];
    flash_err_t err;

    /* 前提: 当前 APP 完好 (元数据 + 签名 + 向量表 + 摘要) */
    if (!Flash_IsAppValid() || !Flash_LoadMeta(&meta))
        return FLASH_ERR_VERIFY;

    /* 先失效旧备份元数据, 防止备份擦写中途断电后留下指向损坏
     * 镜像的有效元数据 */
    err = Flash_InvalidateBackupMeta();
    if (err != FLASH_OK)
        return err;

    err = Flash_EraseSectors(s_backup_sectors,
                             sizeof(s_backup_sectors) / sizeof(s_backup_sectors[0]));
    if (err != FLASH_OK)
        return err;

    err = Flash_CopyRegion(BACKUP_ADDR, APP_ADDR, meta.manifest.size);
    if (err != FLASH_OK)
        return err;

    Flash_CalcRegionSha256(BACKUP_ADDR, meta.manifest.size, digest);
    if (memcmp(digest, meta.manifest.sha256, 32) != 0)
        return FLASH_ERR_VERIFY;

    /* 备份元数据写入已擦除的 Sector 7 尾部, magic 最后提交 */
    return WriteMetaRecord(BACKUP_META_ADDR, &meta);
}

uint8_t Flash_IsBackupValid(void)
{
    fw_meta_t meta;

    if (!LoadMetaFrom(BACKUP_META_ADDR, &meta))
        return 0;
    /* 备份镜像按 APP 地址链接, 恢复后运行于 APP 区, 向量表按 APP 基址校验 */
    return ValidateMetaWithImage(&meta, BACKUP_ADDR, APP_ADDR);
}

flash_err_t Flash_RestoreBackup(void)
{
    fw_meta_t meta;
    uint8_t digest[32];
    flash_err_t err;

    if (!Flash_IsBackupValid() || !LoadMetaFrom(BACKUP_META_ADDR, &meta))
        return FLASH_ERR_VERIFY;

    /* 先失效当前元数据, 避免恢复中途断电后运行半成品 */
    err = Flash_InvalidateMeta();
    if (err != FLASH_OK)
        return err;

    err = Flash_EraseApp();
    if (err != FLASH_OK)
        return err;

    err = Flash_CopyRegion(APP_ADDR, BACKUP_ADDR, meta.manifest.size);
    if (err != FLASH_OK)
        return err;

    Flash_CalcRegionSha256(APP_ADDR, meta.manifest.size, digest);
    if (memcmp(digest, meta.manifest.sha256, 32) != 0)
        return FLASH_ERR_VERIFY;

    /* 写回当前元数据 (复用备份元数据中的签名清单与签名) */
    return Flash_SaveMeta(&meta);
}
