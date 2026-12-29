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

/* 压缩或回收失败时屏蔽半写日志，下一次 BEGIN 可重试恢复。 */
static uint8_t s_meta_ready;
static int8_t s_app_valid_cache = -1;   /* -1 未计算, 0 无效, 1 有效 */

/* ======================== 内部辅助 ======================== */

void Flash_Init(void)
{
    Crc32_Init();
    s_meta_ready = 0;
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

/* APP 和备份都是内存映射区。复用普通写入路径，再按签名清单校验目标镜像。 */
static flash_err_t CopyImage(uint32_t dst, uint32_t src, const fw_manifest_t *manifest)
{
    uint8_t digest[32];
    flash_err_t err = Flash_WriteRaw(dst, (const uint8_t *)(uintptr_t)src, manifest->size);
    if (err != FLASH_OK)
        return err;

    Sha256_Calc((const uint8_t *)(uintptr_t)dst, manifest->size, digest);
    if (memcmp(digest, manifest->sha256, sizeof(digest)) != 0)
        return FLASH_ERR_VERIFY;
    return FLASH_OK;
}

void Flash_CalcAppSha256(uint32_t size, uint8_t digest[32])
{
    Sha256_Calc((const uint8_t *)(uintptr_t)APP_ADDR, size, digest);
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

static uint8_t IsBlank(const void *addr, uint32_t len)
{
    const volatile uint32_t *p = (const volatile uint32_t *)addr;
    while (len >= 4u)
    {
        if (*p++ != 0xFFFFFFFFu)
            return 0;
        len -= 4;
    }
    return 1;
}

/* 断电可能留下部分写入的槽。只有整槽全为 FF 才能继续编程。 */
static int FindFreeSlot(uint32_t half_base)
{
    const fw_meta_t *slots = (const fw_meta_t *)(uintptr_t)half_base;
    int i;

    for (i = 0; i < (int)META_SLOTS; i++)
    {
        if (IsBlank(&slots[i], sizeof(fw_meta_t)))
            return i;
    }
    return -1;
}

/* 先写并回读正文和 CRC，最后单独写 magic。断电时旧记录仍可用。 */
static flash_err_t WriteMetaRecord(uint32_t addr, const fw_meta_t *meta)
{
    fw_meta_t record = *meta;
    const uint8_t *bytes = (const uint8_t *)&record;
    flash_err_t err;

    record.meta_crc32 = Meta_ComputeCrc(&record);
    err = Flash_WriteRaw(addr + 4, bytes + 4, sizeof(record) - 4);
    if (err != FLASH_OK)
        return err;

    return Flash_WriteRaw(addr, bytes, 4);
}

/* 备份末尾 32 KiB：保存压缩前两半区最新记录（包括墓碑）。
 * 空半区用全零表示。commit 和 done 分开编程，避免重复编程同一字。 */
typedef struct {
    fw_meta_t active;
    fw_meta_t backup;
    uint32_t crc;
    uint32_t commit;
    uint32_t done;
} snapshot_t;

#define SNAP_MAGIC 0x534E4150u
#define SNAP_COUNT ((SNAPSHOT_END - SNAPSHOT_ADDR) / sizeof(snapshot_t))
#define SNAP_LOG ((const snapshot_t *)SNAPSHOT_ADDR)
FLASH_STATIC_ASSERT(BACKUP_ADDR + APP_SIZE <= SNAPSHOT_ADDR, snapshot_bounds);

/* 擦除 Sector 7 时断电，旧快照的 done 可能变回全 FF，看起来像未完成的快照。
 * 因此在 Sector 1 的空余位置记录擦除进度，重启时先检查这对标记。 */
typedef struct {
    uint32_t start;
    uint32_t done;
} recycle_t;

#define RECYCLE_LOG ((const recycle_t *)(META_ADDR + META_SLOTS * sizeof(fw_meta_t)))
#define RECYCLE_COUNT ((META_HALF_SIZE % sizeof(fw_meta_t)) / sizeof(recycle_t))

static flash_err_t WriteMarker(const uint32_t *addr, uint32_t value)
{
    return Flash_WriteRaw((uint32_t)(uintptr_t)addr, (const uint8_t *)&value, 4);
}

static uint32_t SnapshotCrc(const snapshot_t *snap)
{
    const uint32_t *words = (const uint32_t *)snap;
    uint32_t i;
    Crc32_Reset();
    for (i = 0; i < offsetof(snapshot_t, crc) / 4; i++)
        Crc32_Accumulate(words[i]);
    return Crc32_Result();
}

/* 重放前后都可再次断电。只有两个半区均已回读验证才关闭事务。 */
static flash_err_t ReplaySnapshot(const snapshot_t *snap)
{
    uint32_t sector = FLASH_Sector_1;
    if (snap->commit != SNAP_MAGIC || snap->crc != SnapshotCrc(snap))
        return FLASH_ERR_VERIFY;
    if (Flash_EraseSectors(&sector, 1) != FLASH_OK)
        return FLASH_ERR_ERASE;
    if (!IsBlank((const void *)META_ADDR, 2 * META_HALF_SIZE))
        return FLASH_ERR_VERIFY;
    if (snap->active.manifest.magic && WriteMetaRecord(META_ADDR, &snap->active) != FLASH_OK)
        return FLASH_ERR_WRITE;
    if (snap->backup.manifest.magic && WriteMetaRecord(BACKUP_META_ADDR, &snap->backup) != FLASH_OK)
        return FLASH_ERR_WRITE;
    s_meta_ready = (WriteMarker(&snap->done, 0) == FLASH_OK);
    return s_meta_ready ? FLASH_OK : FLASH_ERR_WRITE;
}

/* 从尾部找最后一个用过的槽，跳过半写记录。返回尾后地址表示日志已满。 */
static const snapshot_t *NextSnapshot(void)
{
    int i;
    for (i = SNAP_COUNT - 1; i >= 0; i--)
        if (!IsBlank(&SNAP_LOG[i], sizeof(snapshot_t)))
            break;
    return &SNAP_LOG[i + 1];
}

static const recycle_t *NextRecycleMarker(void)
{
    int i;
    for (i = RECYCLE_COUNT - 1; i >= 0; i--)
        if (!IsBlank(&RECYCLE_LOG[i], sizeof(recycle_t)))
            break;
    return &RECYCLE_LOG[i + 1];
}

static flash_err_t ReclaimSnapshots(const recycle_t *marker)
{
    uint32_t sector = FLASH_Sector_7;
    if (!Flash_IsAppValid())
        return FLASH_ERR_VERIFY;
    s_meta_ready = 0;
    /* 断电重试时，已写入的开始标记可以直接复用。 */
    if (marker->start != 0 && WriteMarker(&marker->start, 0) != FLASH_OK)
        return FLASH_ERR_WRITE;
    if (Flash_EraseSectors(&sector, 1) != FLASH_OK)
        return FLASH_ERR_ERASE;
    if (!IsBlank(SNAP_LOG, SNAPSHOT_END - SNAPSHOT_ADDR))
        return FLASH_ERR_VERIFY;
    s_meta_ready = (WriteMarker(&marker->done, 0) == FLASH_OK);
    return s_meta_ready ? FLASH_OK : FLASH_ERR_WRITE;
}

flash_err_t Flash_RecoverMetadata(void)
{
    const recycle_t *marker = NextRecycleMarker();
    const snapshot_t *next = NextSnapshot();

    s_app_valid_cache = -1;
    s_meta_ready = 0;
    /* 两种操作都可能被断电打断，只检查各自最后一个已用槽。 */
    if (marker != RECYCLE_LOG && marker[-1].start == 0u && marker[-1].done == 0xFFFFFFFFu)
    {
        /* 擦 Sector 1 时残留的回收标记不能覆盖待重放的快照。 */
        s_meta_ready = 1;
        if (Flash_IsAppValid())
            return ReclaimSnapshots(marker - 1);
        s_meta_ready = 0;
    }

    if (next != SNAP_LOG && next[-1].commit == SNAP_MAGIC && next[-1].done == 0xFFFFFFFFu)
    {
        s_app_valid_cache = -1;
        return ReplaySnapshot(next - 1);
    }
    s_meta_ready = 1;
    return FLASH_OK;
}

static flash_err_t CompactMetadata(void)
{
    snapshot_t snap;
    const snapshot_t *slot = NextSnapshot();
    uint32_t app = FindLatestCommittedAddr(META_ADDR);
    uint32_t backup = FindLatestCommittedAddr(BACKUP_META_ADDR);
    if (!s_meta_ready || slot == SNAP_LOG + SNAP_COUNT)
        return FLASH_ERR_WRITE;
    memset(&snap, 0, sizeof(snap));
    if (app)
        memcpy(&snap.active, (const void *)(uintptr_t)app, sizeof(fw_meta_t));
    if (backup)
        memcpy(&snap.backup, (const void *)(uintptr_t)backup, sizeof(fw_meta_t));
    snap.crc = SnapshotCrc(&snap);
    s_meta_ready = 0;
    if (Flash_WriteRaw((uint32_t)(uintptr_t)slot, (const uint8_t *)&snap,
                       offsetof(snapshot_t, commit)) != FLASH_OK ||
        WriteMarker(&slot->commit, SNAP_MAGIC) != FLASH_OK)
        return FLASH_ERR_WRITE;
    /* 快照已提交。正常压缩和断电恢复共用同一条重建路径。 */
    return ReplaySnapshot(slot);
}

static flash_err_t AppendMetaToHalf(uint32_t half_base, const fw_meta_t *meta)
{
    int slot = FindFreeSlot(half_base);
    if (!s_meta_ready)
        return FLASH_ERR_VERIFY;
    if (slot < 0)
    {
        flash_err_t err = CompactMetadata();
        if (err != FLASH_OK)
            return err;
        slot = FindFreeSlot(half_base);
        if (slot < 0)
            return FLASH_ERR_VERIFY;
    }
    return WriteMetaRecord(half_base + (uint32_t)slot * sizeof(fw_meta_t), meta);
}

/* 读取当前生效元数据: 最新已提交记录必须是正常固件且 manifest 合法,
 * 若最新记录是墓碑则返回 0, 绝不继续向更早的旧槽回退 */
static uint8_t LoadMetaFromHalf(uint32_t half_base, fw_meta_t *out)
{
    uint32_t addr;
    const fw_meta_t *stored;

    if (!s_meta_ready)
        return 0;
    addr = FindLatestCommittedAddr(half_base);
    if (addr == 0)
        return 0;

    stored = (const fw_meta_t *)addr;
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

/* 向量表从实际存储区读取。备份也按 APP 地址链接，复位入口必须指向运行区。 */
static uint8_t VectorsValid(uint32_t storage, uint32_t size)
{
    const volatile uint32_t *vectors = (const volatile uint32_t *)(uintptr_t)storage;
    uint32_t msp = vectors[0];
    uint32_t reset = vectors[1];
    return size >= 10u && size <= APP_SIZE &&
           msp > SRAM_BASE_ADDR && msp <= SRAM_BASE_ADDR + SRAM_SIZE && !(msp & 3u) &&
           reset >= APP_ADDR + 9u && reset < APP_ADDR + size && (reset & 1u);
}

uint8_t Flash_AppVectorsValid(uint32_t size)
{
    return VectorsValid(APP_ADDR, size);
}

static uint8_t ValidateMetaWithImage(const fw_meta_t *meta, uint32_t storage_addr)
{
    uint8_t digest[32];

    if (!FwManifest_IsValid(&meta->manifest, APP_SIZE) ||
        !VectorsValid(storage_addr, meta->manifest.size) ||
        !FwManifest_VerifySignature(&meta->manifest, meta->signature))
        return 0;

    Sha256_Calc((const uint8_t *)(uintptr_t)storage_addr,
                meta->manifest.size, digest);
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

    s_app_valid_cache = -1;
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

    if (!s_meta_ready)
        return 0;
    if (s_app_valid_cache >= 0)
        return (uint8_t)s_app_valid_cache;

    if (!Flash_LoadMeta(&meta))
    {
        s_app_valid_cache = 0;
        return 0;
    }
    s_app_valid_cache = ValidateMetaWithImage(&meta, APP_ADDR) ? 1 : 0;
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
    flash_err_t err;
    uint32_t sector = FLASH_Sector_6;

    if (!Flash_IsAppValid() || !Flash_LoadMeta(&meta))
        return FLASH_ERR_VERIFY;

    /* 只在运行镜像有效时回收。预留主备压缩及恢复重试的空间。 */
    if (meta.manifest.size > SECTOR7_ADDR - BACKUP_ADDR ||
        NextSnapshot() >= SNAP_LOG + SNAP_COUNT - 3)
    {
        if (NextRecycleMarker() == RECYCLE_LOG + RECYCLE_COUNT && CompactMetadata() != FLASH_OK)
            return FLASH_ERR_WRITE;
        if (ReclaimSnapshots(NextRecycleMarker()) != FLASH_OK)
            return FLASH_ERR_ERASE;
    }
    err = Flash_EraseSectors(&sector, 1);
    if (err != FLASH_OK)
        return err;

    err = CopyImage(BACKUP_ADDR, APP_ADDR, &meta.manifest);
    if (err != FLASH_OK)
        return err;

    /* 新记录写成功前旧槽仍完整, 提交点由新槽 magic 决定 */
    return AppendMetaToHalf(BACKUP_META_ADDR, &meta);
}

uint8_t Flash_IsBackupValid(void)
{
    fw_meta_t meta;

    if (!LoadMetaFromHalf(BACKUP_META_ADDR, &meta))
        return 0;

    return ValidateMetaWithImage(&meta, BACKUP_ADDR);
}

flash_err_t Flash_RestoreBackup(void)
{
    fw_meta_t meta;
    flash_err_t err;

    /* 先确认还有压缩空间，避免擦完 APP 才发现无法提交恢复记录。 */
    if (NextSnapshot() == SNAP_LOG + SNAP_COUNT ||
        !LoadMetaFromHalf(BACKUP_META_ADDR, &meta) ||
        !ValidateMetaWithImage(&meta, BACKUP_ADDR))
        return FLASH_ERR_VERIFY;

    err = Flash_EraseAppForSize(meta.manifest.size);
    if (err != FLASH_OK)
        return err;

    err = CopyImage(APP_ADDR, BACKUP_ADDR, &meta.manifest);
    if (err != FLASH_OK)
        return err;

    return Flash_SaveMeta(&meta);
}
