#include "updater.h"
#include "ymodem.h"
#include "usart.h"
#include "flash.h"
#include "led.h"
#include "systick.h"
#include "boot.h"
#include "boot_policy.h"
#include "boot_config.h"
#include <stdio.h>
#include <string.h>

/* ================================================================== *
 * 固件升级状态机
 *
 * 签名包格式 (总长 = APP字节数 + 300):
 *   [manifest 44B][RSA-2048 签名 256B][APP 原始字节 N B]
 *
 * 流程:
 *   1. 文件头: 检查文件名/包总大小
 *   2. 前 300B: 校验 manifest 与签名、防降级 —— 失败不触碰旧固件
 *   3. 准备: 备份当前有效 APP → 失效旧元数据 → 擦 APP 区
 *   4. 写入 APP 字节, 跳过末包填充
 *   5. 完成: 核对大小 + 重算 SHA-256 → 提交元数据 → 延时复位
 *   准备阶段后的任何失败: 有有效备份则自动恢复旧 APP 并复位
 * ================================================================== */

/* ---- 内部状态 ---- */
static updater_state_t s_state = UPDATER_WAITING;
static uint32_t s_done_tick = 0;    /* 升级完成时刻 (SUCCESS 延时跳转用) */

/* ---- 传输上下文 ---- */
static uint32_t s_pkg_size = 0;     /* 签名包总大小 (字节) */
static uint32_t s_pkg_off  = 0;     /* 已处理的包字节数 */
static uint8_t  s_hdr_buf[FW_PACKAGE_HEADER]; /* 包首 manifest + 签名 */
static fw_manifest_t s_manifest;    /* 已验签的 manifest */
static uint8_t  s_signature[FW_SIGNATURE_SIZE];
static uint32_t s_app_written = 0;  /* 已写入 APP 区的固件字节数 */
static uint8_t  s_prepared = 0;     /* 已备份/失效元数据/擦 APP, 失败需回滚 */

/* ======================== 辅助函数 ======================== */

/* 取文件名 (去掉路径前缀) */
static const char *BaseName(const char *name)
{
    const char *p = name;
    const char *base = name;

    while (*p)
    {
        if (*p == '/' || *p == '\\')
            base = p + 1;
        p++;
    }
    return base;
}

static uint8_t IsHexFile(const char *name)
{
    const char *p = name;
    const char *ext = NULL;

    while (*p)
    {
        if (*p == '.')
            ext = p + 1;
        p++;
    }

    return ext != NULL &&
           (ext[0] == 'h' || ext[0] == 'H') &&
           (ext[1] == 'e' || ext[1] == 'E') &&
           (ext[2] == 'x' || ext[2] == 'X') &&
           ext[3] == '\0';
}

/* 协议控制字节使用阻塞发送，确保 ACK/NAK/C 已交给 USART 后再推进状态机。 */
static int YmodemSend(const uint8_t *data, uint16_t len)
{
    uint16_t i;

    for (i = 0; i < len; i++)
        Usart_Putc(data[i]);
    return 0;
}

/* 准备接收: 验证 manifest/签名/防降级, 成功后备份并擦除旧固件。
 * 返回非 0 时尚未改动任何 Flash (备份创建失败除外, 旧固件仍完好) */
static int PreparePackage(void)
{
    fw_manifest_t m;
    fw_meta_t cur;
    const uint8_t *sig = &s_hdr_buf[FW_MANIFEST_SIZE];
    uint8_t app_valid;

    memcpy(&m, s_hdr_buf, sizeof(m));

    if (!FwManifest_IsValid(&m, APP_SIZE))
    {
        printf("\r\nError: invalid manifest.\r\n");
        return -1;
    }

    if (m.size != (s_pkg_size - FW_PACKAGE_HEADER))
    {
        printf("\r\nError: package size mismatch.\r\n");
        return -1;
    }

    printf("Verifying signature...");
    if (!FwManifest_VerifySignature(&m, sig))
    {
        printf("FAILED\r\n");
        printf("Error: signature verification failed.\r\n");
        return -1;
    }
    printf("OK\r\n");

    printf("File size: %lu bytes\r\n", (unsigned long)m.size);
    printf("Version  : v%u.%u\r\n", m.version >> 8, m.version & 0xFF);

    /* 防降级: 仅当当前 APP 实际完好时, 拒绝比已装版本更旧的签名版本 */
    app_valid = Flash_IsAppValid();
    if (app_valid && Flash_LoadMeta(&cur) &&
        !BootPolicy_AllowUpgrade(app_valid, cur.manifest.version, m.version))
    {
        printf("Error: downgrade rejected (installed v%u.%u, incoming v%u.%u).\r\n",
               cur.manifest.version >> 8, cur.manifest.version & 0xFF,
               m.version >> 8, m.version & 0xFF);
        return -1;
    }

    /* 改动旧固件前先备份 (仅当前固件有效时) */
    if (app_valid)
    {
        printf("Creating backup...");
        if (Flash_CreateBackup() != FLASH_OK)
        {
            printf("FAILED\r\n");
            printf("Error: backup creation failed.\r\n");
            return -1;
        }
        printf("OK\r\n");
    }

    /* 进入准备阶段: 之后的任何失败由 Restart() 尝试回滚 */
    s_prepared = 1;

    printf("Invalidating old metadata...");
    if (Flash_InvalidateMeta() != FLASH_OK)
    {
        printf("FAILED\r\n");
        return -1;
    }
    printf("OK\r\n");

    printf("Erasing APP region...");
    if (Flash_EraseApp() != FLASH_OK)
    {
        printf("FAILED\r\n");
        return -1;
    }
    printf("OK\r\nReceiving ");

    /* 验签/备份/擦除期间发送端可能反复重传首包, 缓冲区里只剩重复帧或
     * 半帧。等线路空闲后丢弃这些残留并清溢出标志, 再返回让 YMODEM 发 ACK */
    Usart_SyncRxIdle(20);

    s_manifest = m;
    memcpy(s_signature, sig, FW_SIGNATURE_SIZE);
    s_app_written = 0;
    Led_Set(LED_BLINK_FAST);
    return 0;
}

/* ======================== YMODEM 回调 ======================== */

static int OnHeader(const char *name, uint32_t size)
{
    const char *base = BaseName(name);

    if (IsHexFile(base))
    {
        printf("\r\nError: HEX files are not supported. Send App.signed.bin.\r\n");
        return -1;
    }

    /* 包总大小 = APP 字节数 + manifest/签名头 */
    if (size <= FW_PACKAGE_HEADER || size > (APP_SIZE + FW_PACKAGE_HEADER))
    {
        printf("\r\nError: signed package size %lu out of range (max %lu).\r\n",
               (unsigned long)size,
               (unsigned long)(APP_SIZE + FW_PACKAGE_HEADER));
        return -1;
    }

    s_pkg_size    = size;
    s_pkg_off     = 0;
    s_app_written = 0;
    s_prepared    = 0;

    printf("\r\nFile   : %s\r\n", base);
    return 0;
}

/* 文件头已 ACK, 准备动作推迟到收到包首 300B 并验签之后 */
static int OnPrepare(void)
{
    return 0;
}

static int OnData(const uint8_t *data, uint16_t len)
{
    uint32_t i = 0;

    while (i < len && s_pkg_off < s_pkg_size)
    {
        if (!s_prepared)
        {
            uint32_t need = FW_PACKAGE_HEADER - s_pkg_off;
            uint32_t take = (uint32_t)len - i;

            if (take > need)
                take = need;
            memcpy(&s_hdr_buf[s_pkg_off], &data[i], take);
            s_pkg_off += take;
            i += take;

            if (s_pkg_off == FW_PACKAGE_HEADER)
            {
                if (PreparePackage() != 0)
                    return -1;
            }
        }
        else
        {
            uint32_t app_remain = s_manifest.size - s_app_written;
            uint32_t pkg_remain = s_pkg_size - s_pkg_off;
            uint32_t take = (uint32_t)len - i;

            if (take > app_remain)
                take = app_remain;
            if (take > pkg_remain)
                take = pkg_remain;
            if (take == 0)
                break;

            if (Flash_Write(APP_ADDR + s_app_written, &data[i], take) != FLASH_OK)
            {
                printf("\r\nError: flash write failed.\r\n");
                return -1;
            }
            s_app_written += take;
            s_pkg_off     += take;
            i += take;
        }
    }

    /* 包尾填充字节 (s_pkg_off 已到 s_pkg_size) 直接忽略 */
    return 0;
}

static void OnAbort(const char *reason)
{
    printf("\r\nAborted: %s\r\n", reason);
}

/* 会话是否已越过"等待文件头"阶段: 只有受理了文件头才会进入这三个状态 */
static uint8_t SessionStarted(void)
{
    ymodem_state_t st = ymodem_state();

    return (st == YMODEM_RX_DATA || st == YMODEM_WAIT_EOT || st == YMODEM_DONE);
}

/* ======================== 升级流程 ======================== */

/* 回到等待状态。若已进入准备阶段 (旧 APP 已被擦除), 先尝试用备份
 * 自动恢复旧固件并复位; 无备份或恢复失败才继续等待重新上传 */
static void Restart(void)
{
    if (s_prepared)
    {
        printf("\r\nUpdate failed, restoring backup...\r\n");
        if (Boot_RestoreBackupAndReset())
            return;   /* 正常路径不返回 (复位回旧 APP) */
        printf("Restore failed, staying in recovery mode.\r\n");
    }

    s_prepared    = 0;
    s_pkg_off     = 0;
    s_app_written = 0;

    Led_Set(LED_BLINK_SLOW);   /* 回到等待状态, 恢复慢闪指示 */
    printf("\r\nRestarting receiver, waiting for YMODEM...\r\n");
    ymodem_stop();
    Usart_FlushRx();   /* 丢弃残留脏数据, 避免污染新会话 (如 0x18 误判中止) */
    ymodem_start();
    s_state = UPDATER_WAITING;
}

/* 传输完成: 核对大小 + SHA-256 摘要, 成功后保存元数据并延时复位 */
static void Finalize(void)
{
    fw_meta_t meta;
    uint8_t   digest[32];

    printf("done.\r\n");

    if (s_app_written != s_manifest.size || s_pkg_off != s_pkg_size)
    {
        printf("Error: package incomplete (%lu != %lu).\r\n",
               (unsigned long)s_app_written,
               (unsigned long)s_manifest.size);
        Restart();
        return;
    }

    printf("Calculating SHA-256...");
    Flash_CalcAppSha256(s_manifest.size, digest);
    if (memcmp(digest, s_manifest.sha256, 32) != 0)
    {
        printf("FAILED\r\nError: firmware digest mismatch.\r\n");
        Restart();
        return;
    }
    printf("OK\r\n");

    printf("Saving metadata...");
    memset(&meta, 0, sizeof(meta));
    meta.manifest = s_manifest;
    memcpy(meta.signature, s_signature, FW_SIGNATURE_SIZE);
    meta.meta_crc32 = 0;

    if (Flash_SaveMeta(&meta) != FLASH_OK)
    {
        printf("FAILED\r\n");
        Restart();
        return;
    }
    printf("OK\r\n");

    s_prepared = 0;

    /* 升级成功: 固件已被校验与提交, Fault 计数失去意义, 复位前清零。
     * 备份镜像保留为上一版可回退固件, 直到下次升级覆盖或发生回滚 */
    Boot_ClearFaultResets();

    printf("\r\nUpdate success! Rebooting to APP in %d s...\r\n",
           BOOT_JUMP_DELAY_MS / 1000);
    Led_Set(LED_ON);

    s_done_tick = Systick_GetTick();
    s_state     = UPDATER_SUCCESS;
}

/* ======================== 公开接口 ======================== */

void Updater_Init(void)
{
    static const ymodem_callbacks_t callbacks = {
        .send        = YmodemSend,
        .on_header   = OnHeader,
        .on_prepare  = OnPrepare,
        .on_data     = OnData,
        .on_complete = NULL,    /* 完成逻辑在 Updater_Process 中处理 */
        .on_abort    = OnAbort,
    };

    ymodem_init(&callbacks);
    s_state = UPDATER_WAITING;
}

void Updater_Begin(void)
{
    s_state       = UPDATER_WAITING;
    s_prepared    = 0;
    s_pkg_off     = 0;
    s_app_written = 0;

    Usart_FlushRx();   /* 丢弃上电/上次会话残留的 RX 脏数据 */
    ymodem_start();
}

void Updater_Process(void)
{
    uint8_t byte;

    /* 0. RX 缓冲溢出检测 (仅接收相关状态): DMA 已绕过未读数据
     *    (如发送端不等 'C' 在擦除期间硬冲), 缓冲内容不可信, 重启
     *    接收会话。SUCCESS 阶段的残留垃圾不重新开放会话,
     *    避免刚提交的固件被新会话擦除 */
    if ((s_state == UPDATER_WAITING || s_state == UPDATER_RECEIVING) &&
        Usart_TakeRxOverflow())
    {
        printf("\r\nRX buffer overflow, restarting receiver...\r\n");
        Restart();
        return;
    }

    /* 1. 灌入串口数据 (ReadByte 内部已含可用字节更新与溢出检测) */
    while (Usart_ReadByte(&byte) == 0)
        ymodem_feed(byte);

    /* 2. 状态机推进 */
    switch (s_state)
    {
    case UPDATER_WAITING:
        if (ymodem_state() == YMODEM_ABORTED)
            Restart();   /* 文件头被拒 / 发送端中止 -> 重启接收 */
        else if (SessionStarted())
            s_state = UPDATER_RECEIVING;   /* 文件头已受理 */
        break;

    case UPDATER_RECEIVING:
        if (ymodem_state() == YMODEM_DONE)
            Finalize();
        else if (ymodem_state() == YMODEM_ABORTED)
            Restart();
        break;

    case UPDATER_SUCCESS:
        if ((Systick_GetTick() - s_done_tick) >= BOOT_JUMP_DELAY_MS)
            Boot_ResetAfterUpdate();
        break;

    default:
        break;
    }
}
