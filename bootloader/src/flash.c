#include "flash.h"
#include "crc32.h"
#include "sha256.h"
#include "fw_manifest.h"
#include <string.h>
#include <stddef.h>

/* APP 区扇区表: sector 号与覆盖到的累计偏移上界 (相对 APP_ADDR) */
typedef struct {
    uint32_t sector;
    uint32_t end_off;
} app_sector_span_t;

static const app_sector_span_t s_app_spans[] = {
    { FLASH_Sector_2, 0x04000u },  /*  16KB: 0x08008000 */
    { FLASH_Sector_3, 0x08000u },  /*  16KB: 0x0800C000 */
    { FLASH_Sector_4, 0x18000u },  /*  64KB: 0x08010000 */
    { FLASH_Sector_5, 0x38000u },  /* 128KB: 0x08020000 */
};

/* 元数据日志参数: Sector 1 前半区存生效元数据, 后半区存备份元数据。
 * 记录首字 magic 为 FW_MANIFEST_MAGIC 表示有效固件; 为 META_TOMBSTONE_MAGIC
 * 表示作废墓碑 (同样带 CRC32, 最后写 magic 提交), 防止作废后旧槽复活。 */
#define META_HALF_SIZE          0x2000u
#define META_SLOTS              (META_HALF_SIZE / sizeof(fw_meta_t))  /* 26 槽 */
#define META_TOMBSTONE_MAGIC    0x544F4D42u  /* "TOMB" */

#define FLASH_CLEAR_FLAGS (FLASH_FLAG_EOP | FLASH_FLAG_OPERR | \
                           FLASH_FLAG_WRPERR | FLASH_FLAG_PGAERR | \
                           FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR)

static int8_t s_app_valid_cache = -1;   /* -1 未计算, 0 无效, 1 有效 */

/* ======================== 内部辅助 ======================== */

void Flash_Init(void)
{
    Crc32_Init();
    s_app_valid_cache = -1;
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

/* 按字编程并回读验证 (调用方保证地址范围与 4 字节对齐)
 * 目标已处于擦除态, 全 0xFF 的字直接跳过以缩短写入时间 */
static flash_err_t Flash_WriteRaw(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    if (buf == NULL || len == 0 || (addr & 3u) != 0)
        return FLASH_ERR_PARAM;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);

    for (i = 0; i < len; i += 4)
    {
        uint32_t avail = (len - i >= 4u) ? 4u : (len - i);
        uint32_t word  = 0xFFFFFFFFu;
        uint32_t j;

        for (j = 0; j < avail; j++)
        {
            word &= ~(0xFFu << (j * 8));
            word |= (uint32_t)buf[i + j] << (j * 8);
        }

        if (word == 0xFFFFFFFFu)
            continue;

        if (FLASH_ProgramWord(addr + i, word) != FLASH_COMPLETE)
        {
            FLASH_Lock();
            return FLASH_ERR_WRITE;
        }
    }

    FLASH_Lock();

    for (i = 0; i < len; i++)
    {
        if (*(volatile uint8_t *)(addr + i) != buf[i])
            return FLASH_ERR_VERIFY;
    }
    return FLASH_OK;
}

/* 区域间按字拷贝 + 回读验证 */
static flash_err_t Flash_CopyRegion(uint32_t dst_addr, uint32_t src_addr, uint32_t size)
{
    uint32_t i;

    if (size == 0 || (dst_addr & 3u) != 0 || (src_addr & 3u) != 0)
        return FLASH_ERR_PARAM;

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_CLEAR_FLAGS);

    for (i = 0; i < size; i += 4)
    {
        uint32_t avail = (size - i >= 4u) ? 4u : (size - i);
        uint32_t word  = 0xFFFFFFFFu;
        uint32_t j;

        for (j = 0; j < avail; j++)
        {
            uint32_t b = *(volatile uint8_t *)(src_addr + i + j);
            word &= ~(0xFFu << (j * 8));
            word |= (b << (j * 8));
        }

        if (word == 0xFFFFFFFFu)
            continue;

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

static void Flash_CalcRegionSha256(uint32_t addr, uint32_t size, uint8_t digest[32])
{
    sha256_ctx_t ctx;
    uint32_t off = 0;

    Sha256_Init(&ctx);
    while (off < size)
    {
        uint32_t chunk = size - off;
        if (chunk > 64u)
            chunk = 64u;
        Sha256_Update(&ctx, (const uint8_t *)(uintptr_t)(addr + off), chunk);
        off += chunk;
    }
    Sha256_Final(&ctx, digest);
}

void Flash_CalcAppSha256(uint32_t size, uint8_t digest[32])
{
    Flash_CalcRegionSha256(APP_ADDR, size, digest);
}

/* CRC32 覆盖第 1 字到倒数第 2 字 (不含首字 magic 提交字与末字 meta_crc32) */
static uint32_t Meta_ComputeCrc(const fw_meta_t *meta)
{
    const uint32_t *p = (const uint32_t *)meta;
    uint32_t i;

    Crc32_Reset();
    for (i = 1; i < sizeof(fw_meta_t) / 4 - 1; i++)
        Crc32_Accumulate(p[i]);
    return Crc32_Result();
}

/* 单槽是否为已完整提交的记录 (CRC 匹配且 magic 属于已知类型) */
static uint8_t SlotIsCommitted(uint32_t addr)
{
    const fw_meta_t *stored = (const fw_meta_t *)addr;

    if (stored->manifest.magic != FW_MANIFEST_MAGIC &&
        stored->manifest.magic != META_TOMBSTONE_MAGIC)
        return 0;
    return (stored->meta_crc32 == Meta_ComputeCrc(stored)) ? 1 : 0;
}

/* 找半区内最新一条已提交记录的槽地址 (不存在返回 0) */
static uint32_t FindLatestCommittedAddr(uint32_t half_base)
{
    int i;

    for (i = (int)META_SLOTS - 1; i >= 0; i--)
    {
        uint32_t addr = half_base + (uint32_t)i * sizeof(fw_meta_t);
        if (SlotIsCommitted(addr))
            return addr;
    }
    return 0;
}

/* 找半区内第一个全 0xFF 的空闲槽 (返回 -1 表示半区已满) */
static int FindFreeSlot(uint32_t half_base)
{
    int i;
    uint32_t w;

    for (i = 0; i < (int)META_SLOTS; i++)
    {
        const uint32_t *p = (const uint32_t *)(half_base + (uint32_t)i * sizeof(fw_meta_t));
        for (w = 0; w < sizeof(fw_meta_t) / 4; w++)
        {
            if (p[w] != 0xFFFFFFFFu)
                break;
        }
        if (w == sizeof(fw_meta_t) / 4)
            return i;
    }
    return -1;
}

/* 向已擦除空槽写记录 (meta->manifest.magic 决定固件或墓碑), magic 最后提交 */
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

/* 追加元数据到指定半区; 半区满时擦 Sector 1 压缩, 保留另一半区最新一条记录 */
static flash_err_t AppendMetaToHalf(uint32_t half_base, const fw_meta_t *meta)
{
    int slot = FindFreeSlot(half_base);

    if (slot >= 0)
        return WriteMetaRecord(half_base + (uint32_t)slot * sizeof(fw_meta_t), meta);

    /* 压缩: Sector 1 擦除会同时清空两个半区, 先把另一半区最新已提交记录存到 RAM */
    {
        uint32_t other_base = (half_base == META_ADDR) ? BACKUP_META_ADDR : META_ADDR;
        fw_meta_t other_meta;
        uint8_t has_other = 0;
        uint32_t other_addr = FindLatestCommittedAddr(other_base);
        uint32_t sector = FLASH_Sector_1;

        if (other_addr != 0)
        {
            memcpy(&other_meta, (const void *)other_addr, sizeof(other_meta));
            has_other = 1;
        }

        if (Flash_EraseSectors(&sector, 1) != FLASH_OK)
            return FLASH_ERR_ERASE;

        if (has_other)
        {
            if (WriteMetaRecord(other_base, &other_meta) != FLASH_OK)
                return FLASH_ERR_WRITE;
        }

        return WriteMetaRecord(half_base, meta);
    }
}

/* 读取当前生效元数据: 最新已提交记录必须是正常固件且 manifest 合法,
 * 若最新记录是墓碑则返回 0, 绝不继续向更早的旧槽回退 */
static uint8_t LoadMetaFromHalf(uint32_t half_base, fw_meta_t *out)
{
    uint32_t addr = FindLatestCommittedAddr(half_base);
    const fw_meta_t *stored;

    if (addr == 0)
        return 0;

    stored = (const fw_meta_t *)addr;
    if (stored->manifest.magic != FW_MANIFEST_MAGIC)
        return 0;
    if (!FwManifest_IsValid(&stored->manifest, APP_SIZE))
        return 0;

    if (out != NULL)
        memcpy(out, stored, sizeof(fw_meta_t));
    return 1;
}

/* 追加墓碑记录作废当前半区最新状态 (已是墓碑或无记录则不重复追加) */
static flash_err_t AppendTombstone(uint32_t half_base)
{
    uint32_t addr = FindLatestCommittedAddr(half_base);
    fw_meta_t tomb;

    if (addr == 0 || ((const fw_meta_t *)addr)->manifest.magic == META_TOMBSTONE_MAGIC)
        return FLASH_OK;

    memset(&tomb, 0, sizeof(tomb));
    tomb.manifest.magic = META_TOMBSTONE_MAGIC;
    return AppendMetaToHalf(half_base, &tomb);
}

static uint8_t ValidateMetaWithImage(const fw_meta_t *meta,
                                     uint32_t storage_addr,
                                     uint32_t vector_base)
{
    uint32_t msp;
    uint32_t reset;
    uint8_t digest[32];

    if (!FwManifest_IsValid(&meta->manifest, APP_SIZE))
        return 0;
    if (!FwManifest_VerifySignature(&meta->manifest, meta->signature))
        return 0;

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

/* ======================== APP 区操作 ======================== */

flash_err_t Flash_EraseAppForSize(uint32_t size)
{
    uint32_t sectors[4];
    uint32_t count = 0;
    uint32_t i;

    if (size == 0 || size > APP_SIZE)
        return FLASH_ERR_PARAM;

    for (i = 0; i < sizeof(s_app_spans) / sizeof(s_app_spans[0]); i++)
    {
        sectors[count++] = s_app_spans[i].sector;
        if (size <= s_app_spans[i].end_off)
            break;
    }

    return Flash_EraseSectors(sectors, count);
}

flash_err_t Flash_Write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (buf == NULL || len == 0)
        return FLASH_ERR_PARAM;

    if (addr < APP_ADDR || addr > APP_END_ADDR ||
        len > (APP_END_ADDR - addr))
        return FLASH_ERR_PARAM;

    s_app_valid_cache = -1;
    return Flash_WriteRaw(addr, buf, len);
}

uint8_t Flash_IsAppValid(void)
{
    fw_meta_t meta;

    if (s_app_valid_cache >= 0)
        return (uint8_t)s_app_valid_cache;

    if (!Flash_LoadMeta(&meta))
    {
        s_app_valid_cache = 0;
        return 0;
    }
    s_app_valid_cache = ValidateMetaWithImage(&meta, APP_ADDR, APP_ADDR) ? 1 : 0;
    return (uint8_t)s_app_valid_cache;
}

/* ======================== 元数据操作 ======================== */

flash_err_t Flash_InvalidateMeta(void)
{
    flash_err_t err = AppendTombstone(META_ADDR);
    s_app_valid_cache = 0;
    return err;
}

flash_err_t Flash_SaveMeta(const fw_meta_t *meta)
{
    flash_err_t err;

    if (meta == NULL || !FwManifest_IsValid(&meta->manifest, APP_SIZE))
        return FLASH_ERR_PARAM;

    err = AppendMetaToHalf(META_ADDR, meta);
    if (err == FLASH_OK)
        s_app_valid_cache = -1;
    return err;
}

uint8_t Flash_LoadMeta(fw_meta_t *meta)
{
    return LoadMetaFromHalf(META_ADDR, meta);
}

/* ======================== 备份区操作 ======================== */

flash_err_t Flash_InvalidateBackupMeta(void)
{
    return AppendTombstone(BACKUP_META_ADDR);
}

flash_err_t Flash_CreateBackup(void)
{
    fw_meta_t meta;
    uint8_t digest[32];
    flash_err_t err;
    uint32_t sectors[2];
    uint32_t count;

    if (!Flash_IsAppValid() || !Flash_LoadMeta(&meta))
        return FLASH_ERR_VERIFY;

    /* Sector 6 = 128KB, Sector 7 = 128KB, 只擦镜像实际覆盖到的部分 */
    sectors[0] = FLASH_Sector_6;
    count      = 1;
    if (meta.manifest.size > 0x20000u)
    {
        sectors[1] = FLASH_Sector_7;
        count      = 2;
    }

    err = Flash_EraseSectors(sectors, count);
    if (err != FLASH_OK)
        return err;

    err = Flash_CopyRegion(BACKUP_ADDR, APP_ADDR, meta.manifest.size);
    if (err != FLASH_OK)
        return err;

    Flash_CalcRegionSha256(BACKUP_ADDR, meta.manifest.size, digest);
    if (memcmp(digest, meta.manifest.sha256, 32) != 0)
        return FLASH_ERR_VERIFY;

    /* 新记录写成功前旧槽仍完整, 提交点由新槽 magic 决定 */
    return AppendMetaToHalf(BACKUP_META_ADDR, &meta);
}

uint8_t Flash_IsBackupValid(void)
{
    fw_meta_t meta;

    if (!LoadMetaFromHalf(BACKUP_META_ADDR, &meta))
        return 0;

    /* 备份镜像按 APP 地址链接, 恢复后运行于 APP 区, 向量表按 APP 基址校验 */
    return ValidateMetaWithImage(&meta, BACKUP_ADDR, APP_ADDR);
}

flash_err_t Flash_RestoreBackup(void)
{
    fw_meta_t meta;
    uint8_t digest[32];
    flash_err_t err;

    if (!LoadMetaFromHalf(BACKUP_META_ADDR, &meta))
        return FLASH_ERR_VERIFY;

    if (!Flash_IsBackupValid())
        return FLASH_ERR_VERIFY;

    err = Flash_EraseAppForSize(meta.manifest.size);
    if (err != FLASH_OK)
        return err;

    err = Flash_CopyRegion(APP_ADDR, BACKUP_ADDR, meta.manifest.size);
    if (err != FLASH_OK)
        return err;

    Flash_CalcRegionSha256(APP_ADDR, meta.manifest.size, digest);
    if (memcmp(digest, meta.manifest.sha256, 32) != 0)
        return FLASH_ERR_VERIFY;

    return Flash_SaveMeta(&meta);
}
