#include "updater.h"
#include "ubp.h"
#include "usart.h"
#include "flash.h"
#include "led.h"
#include "systick.h"
#include "boot.h"
#include "boot_policy.h"
#include "boot_config.h"
#include "version.h"
#include <string.h>

/* ================================================================== *
 * UBP 升级会话编排
 *
 * BEGIN payload (304B):
 *   [0..299] 签名包头 (manifest 44B + RSA 签名 256B)
 *   [300..301] flags (u16, bit0 = 允许降级)
 *   [302..303] 期望窗口大小 (u16, 仅信息记录)
 * BEGIN 响应 payload (4B): next_offset (u32, 包内偏移, 从 300 起)
 *
 * DATA payload:
 *   [0..3] offset (u32, 在签名包中的字节偏移, 300 起且相对 APP 4 字节对齐)
 *   [4..]  数据字节 (≤1020B, 4B 对齐)
 * DATA 响应 payload (4B): next_offset (u32, 累计已确认偏移; 未按序到达时
 *   返回当前期望值, 发送端从该偏移重发即可)
 *
 * PING 响应 payload (14B):
 *   [0]=协议版本(1) [1]=标志(bit0 app_valid, bit1 backup_valid, bit2 session_active)
 *   [2..3]=当前APP版本(u16) [4..5]=BL版本(u16)
 *   [6..9]=APP最大字节数(u32) [10..11]=最大窗口(u16)
 *   [12]=Fault复位计数(封顶255) [13]=保留(0)
 *
 * SET_BAUD payload (4B): baud (u32); 先按旧波特率回 OK 再切到新波特率,
 * BOOT_BAUD_FALLBACK_MS 内未收到合法帧自动回退 115200。
 * ================================================================== */

#define UP_IDLE     0
#define UP_RECV     1
#define UP_DONE     2

#define UBP_MAX_WINDOW   4096u

static uint8_t  s_up_state = UP_IDLE;
static uint8_t  s_prepared = 0;         /* 已擦除 APP/写墓碑, 失败需回滚 */
static uint8_t  s_auto_reboot = 1;      /* END 后是否自动延时复位 */
static ubp_parser_t s_parser;

static uint8_t  s_hdr[FW_PACKAGE_HEADER];  /* 已验签包首 300B */
static uint8_t  s_hdr_valid = 0;
static fw_manifest_t s_manifest;
static uint32_t s_pkg_size = 0;         /* manifest.size + 300 */
static uint32_t s_offset = 0;           /* 下一个期望的包字节偏移 */
static uint32_t s_last_tick = 0;        /* 最近一次活动时刻 */
static uint32_t s_done_tick = 0;        /* 进入 DONE 的时刻 */

static uint8_t  s_baud_fallback_en = 0; /* 非默认波特率待确认标志 */
static uint32_t s_baud_change_tick = 0;

/* 响应发送缓冲 (8B 头 + 16B payload + 2B CRC, 所有响应均不超过 16B payload) */
static uint8_t  s_tx_buf[UBP_HDR_SIZE + 32u + UBP_CRC_SIZE];

/* ======================== 辅助函数 ======================== */

static void PutLe16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void PutLe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t GetLe16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t GetLe32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void SendResp(uint8_t cmd, uint8_t status, uint16_t seq,
                     const uint8_t *payload, uint16_t len)
{
    uint16_t n = ubp_pack_response(s_tx_buf, cmd, status, seq, payload, len);
    uint16_t i;

    for (i = 0; i < n; i++)
        Usart_Putc(s_tx_buf[i]);
}

static void SendOffset(uint8_t cmd, uint8_t status, uint16_t seq, uint32_t offset)
{
    uint8_t buf[4];
    PutLe32(buf, offset);
    SendResp(cmd, status, seq, buf, 4);
}

static uint32_t NowMs(void)
{
    return Systick_GetTick();
}

static uint8_t WindowIdleElapsed(uint32_t limit_ms)
{
    return (uint8_t)((NowMs() - s_last_tick) >= limit_ms);
}

/* 会话失败后的收尾: 已进入擦写阶段则尝试恢复备份并复位; 否则回到空闲等待。
 * 只有确认旧固件已不可运行时才靠备份恢复; 无备份时留在 BL 等待重新 BEGIN */
static void FailAndRecover(void)
{
    uint8_t was_prepared = s_prepared;

    s_up_state    = UP_IDLE;
    s_prepared    = 0;
    s_offset      = 0;
    s_pkg_size    = 0;
    s_hdr_valid   = 0;

    Led_Set(LED_BLINK_SLOW);

    if (was_prepared)
    {
        Usart_WaitTxIdle();
        if (Boot_RestoreBackupAndReset())
            return;   /* 成功路径复位, 不返回 */
    }

    Usart_FlushRx();
    ubp_parser_reset(&s_parser);
    s_last_tick = NowMs();
}

static void DoSystemResetNow(void)
{
    Usart_WaitTxIdle();
    __disable_irq();
    NVIC_SystemReset();
    while (1)
    {
    }
}

/* ======================== 各命令处理 ======================== */

static void HandlePing(const ubp_frame_t *f)
{
    uint8_t buf[14];
    fw_meta_t meta;
    uint32_t faults = Boot_PeekFaultResets();
    uint8_t app_valid = Flash_IsAppValid();
    uint16_t cur_ver = 0;

    if (Flash_LoadMeta(&meta))
        cur_ver = meta.manifest.version;

    memset(buf, 0, sizeof(buf));
    buf[0] = UBP_VERSION;
    buf[1] = (uint8_t)((app_valid ? 0x01u : 0u) |
                       (Flash_IsBackupValid() ? 0x02u : 0u) |
                       (s_up_state == UP_RECV ? 0x04u : 0u));
    PutLe16(&buf[2], cur_ver);
    PutLe16(&buf[4], (uint16_t)((BL_VERSION_MAJOR << 8) | BL_VERSION_MINOR));
    PutLe32(&buf[6], (uint32_t)APP_SIZE);
    PutLe16(&buf[10], (uint16_t)UBP_MAX_WINDOW);
    buf[12] = (uint8_t)(faults > 255u ? 255u : faults);

    SendResp(UBP_CMD_PING, UBP_ST_OK, f->seq, buf, sizeof(buf));
}

/* 全新会话准备: 验签/防降级 -> 备份旧 APP -> 墓碑失效元数据 -> 按需擦除。
 * 返回 UBP_ST_OK 表示已进入 UP_RECV (s_offset=300)。失败时不改动旧固件
 * (除非已进入擦写阶段, 由调用方决定后续处理) */
static uint8_t PrepareFreshSession(const uint8_t *hdr, uint16_t flags)
{
    fw_manifest_t m;
    fw_meta_t cur;
    uint8_t app_valid;

    memcpy(&m, hdr, sizeof(m));
    if (!FwManifest_IsValid(&m, APP_SIZE))
        return UBP_ST_BAD_MANIFEST;

    if (!FwManifest_VerifySignature(&m, &hdr[FW_MANIFEST_SIZE]))
        return UBP_ST_BAD_SIG;

    app_valid = Flash_IsAppValid();
    if (app_valid && (flags & UBP_BEGIN_FLAG_DOWNGRADE) == 0u)
    {
        if (Flash_LoadMeta(&cur) &&
            !BootPolicy_AllowUpgrade(app_valid, cur.manifest.version, m.version))
            return UBP_ST_DOWNGRADE;
    }

    /* 备份当前有效 APP。若 APP 已无效 (如前一未完成会话留下的半成品),
     * 保留备份区里已有的上一份好固件不动, 不覆盖备份 */
    if (app_valid)
    {
        if (Flash_CreateBackup() != FLASH_OK)
            return UBP_ST_BACKUP_FAIL;
    }

    /* 进入准备阶段: 之后任何失败触发 FailAndRecover */
    s_prepared = 1;
    if (Flash_InvalidateMeta() != FLASH_OK)
        return UBP_ST_META_FAIL;
    if (Flash_EraseAppForSize(m.size) != FLASH_OK)
        return UBP_ST_ERASE_FAIL;

    s_manifest = m;
    memcpy(s_hdr, hdr, FW_PACKAGE_HEADER);
    s_hdr_valid = 1;
    s_pkg_size  = m.size + FW_PACKAGE_HEADER;
    s_offset    = FW_PACKAGE_HEADER;
    s_up_state  = UP_RECV;
    Led_Set(LED_BLINK_FAST);
    return UBP_ST_OK;
}

static void HandleBegin(const ubp_frame_t *f)
{
    uint16_t flags = 0;
    uint8_t st;

    if (f->len < FW_PACKAGE_HEADER)
    {
        SendResp(UBP_CMD_BEGIN, UBP_ST_BAD_PARAM, f->seq, NULL, 0);
        return;
    }

    if (f->len >= FW_PACKAGE_HEADER + 2u)
        flags = GetLe16(&f->payload[FW_PACKAGE_HEADER]);

    /* 同包续传: 会话仍在 UP_RECV 且包首 300B 完全一致 -> 直接告知续传偏移 */
    if (s_up_state == UP_RECV && s_hdr_valid &&
        memcmp(s_hdr, f->payload, FW_PACKAGE_HEADER) == 0)
    {
        s_last_tick = NowMs();
        SendOffset(UBP_CMD_BEGIN, UBP_ST_OK, f->seq, s_offset);
        return;
    }

    /* DONE 阶段不允许重开 BEGIN (防止复位前擦除刚提交的新固件) */
    if (s_up_state == UP_DONE)
    {
        SendResp(UBP_CMD_BEGIN, UBP_ST_BAD_STATE, f->seq, NULL, 0);
        return;
    }

    st = PrepareFreshSession(f->payload, flags);
    if (st != UBP_ST_OK)
    {
        SendResp(UBP_CMD_BEGIN, st, f->seq, NULL, 0);
        if (s_prepared)
            FailAndRecover();
        return;
    }

    s_last_tick = NowMs();
    SendOffset(UBP_CMD_BEGIN, UBP_ST_OK, f->seq, s_offset);
}

static void HandleData(const ubp_frame_t *f)
{
    uint32_t off;
    uint32_t data_len;

    if (s_up_state != UP_RECV)
    {
        SendResp(UBP_CMD_DATA, UBP_ST_BAD_STATE, f->seq, NULL, 0);
        return;
    }

    s_last_tick = NowMs();

    if (f->len <= 4u)
    {
        SendOffset(UBP_CMD_DATA, UBP_ST_BAD_PARAM, f->seq, s_offset);
        return;
    }

    off      = GetLe32(f->payload);
    data_len = (uint32_t)(f->len - 4u);

    /* 越界 / 相对 APP 未 4 字节对齐: 拒绝写入并告知当前期望偏移 */
    if (off < FW_PACKAGE_HEADER || off > s_pkg_size ||
        ((off - FW_PACKAGE_HEADER) & 3u) != 0u)
    {
        SendOffset(UBP_CMD_DATA, UBP_ST_BAD_PARAM, f->seq, s_offset);
        return;
    }

    if (off != s_offset)
    {
        /* 重复已确认区间 (off < s_offset) 或前序帧丢失造成空洞 (off > s_offset):
         * 统一回累积确认位置, 发送端据此去重或从空洞起点重发 */
        SendOffset(UBP_CMD_DATA, UBP_ST_OK, f->seq, s_offset);
        return;
    }

    {
        uint32_t pkg_remain = s_pkg_size - off;
        uint32_t app_off    = off - FW_PACKAGE_HEADER;
        uint32_t take       = data_len;
        uint32_t app_remain = (app_off < s_manifest.size)
                            ? (s_manifest.size - app_off) : 0u;

        if (take > pkg_remain)
            take = pkg_remain;
        if (take > app_remain)
            take = app_remain;

        if (take > 0u)
        {
            flash_err_t ferr = Flash_Write(APP_ADDR + app_off, &f->payload[4], take);
            if (ferr == FLASH_ERR_PARAM)
            {
                SendOffset(UBP_CMD_DATA, UBP_ST_BAD_PARAM, f->seq, s_offset);
                return;
            }
            if (ferr != FLASH_OK)
            {
                SendOffset(UBP_CMD_DATA, UBP_ST_WRITE_FAIL, f->seq, s_offset);
                Usart_WaitTxIdle();
                FailAndRecover();
                return;
            }
            s_offset += take;
        }
    }

    SendOffset(UBP_CMD_DATA, UBP_ST_OK, f->seq, s_offset);
}

static void HandleEnd(const ubp_frame_t *f)
{
    fw_meta_t meta;
    uint8_t digest[32];

    if (s_up_state != UP_RECV)
    {
        SendResp(UBP_CMD_END, UBP_ST_BAD_STATE, f->seq, NULL, 0);
        return;
    }

    /* 未收齐时回当前偏移, 发送端补发剩余字节后重发 END 即可 */
    if (s_offset != s_pkg_size)
    {
        SendOffset(UBP_CMD_END, UBP_ST_BAD_STATE, f->seq, s_offset);
        return;
    }

    s_last_tick = NowMs();
    Flash_CalcAppSha256(s_manifest.size, digest);
    if (memcmp(digest, s_manifest.sha256, 32) != 0)
    {
        SendResp(UBP_CMD_END, UBP_ST_HASH_FAIL, f->seq, NULL, 0);
        FailAndRecover();
        return;
    }

    memset(&meta, 0, sizeof(meta));
    meta.manifest = s_manifest;
    memcpy(meta.signature, &s_hdr[FW_MANIFEST_SIZE], FW_SIGNATURE_SIZE);

    if (Flash_SaveMeta(&meta) != FLASH_OK)
    {
        SendResp(UBP_CMD_END, UBP_ST_META_FAIL, f->seq, NULL, 0);
        FailAndRecover();
        return;
    }

    /* 元数据已提交, 此后不再因任何异常回滚。payload[0] bit0=1 时留在 BL */
    s_prepared    = 0;
    s_up_state    = UP_DONE;
    s_done_tick   = NowMs();
    s_auto_reboot = (uint8_t)((f->len >= 1u && (f->payload[0] & 0x01u) != 0u) ? 0u : 1u);
    Boot_ClearFaultResets();
    Led_Set(LED_ON);

    SendResp(UBP_CMD_END, UBP_ST_OK, f->seq, NULL, 0);
}

static void HandleSetBaud(const ubp_frame_t *f)
{
    uint32_t baud;

    if (f->len < 4u)
    {
        SendResp(UBP_CMD_SET_BAUD, UBP_ST_BAD_PARAM, f->seq, NULL, 0);
        return;
    }

    baud = GetLe32(f->payload);
    if (baud < 4800u || baud > 2000000u)
    {
        SendResp(UBP_CMD_SET_BAUD, UBP_ST_BAD_PARAM, f->seq, NULL, 0);
        return;
    }

    /* 先在当前波特率把响应完整发出去, 再切换硬件波特率 */
    SendResp(UBP_CMD_SET_BAUD, UBP_ST_OK, f->seq, NULL, 0);
    Usart_WaitTxIdle();

    Usart_SetBaudrate(baud);
    ubp_parser_reset(&s_parser);
    s_last_tick = NowMs();

    if (baud == BOOT_DEFAULT_BAUD)
        s_baud_fallback_en = 0;
    else
    {
        s_baud_fallback_en   = 1;
        s_baud_change_tick   = NowMs();
    }
}

static void HandleRollback(const ubp_frame_t *f)
{
    if (!Flash_IsBackupValid())
    {
        SendResp(UBP_CMD_ROLLBACK, UBP_ST_NO_BACKUP, f->seq, NULL, 0);
        return;
    }

    SendResp(UBP_CMD_ROLLBACK, UBP_ST_OK, f->seq, NULL, 0);
    Usart_WaitTxIdle();

    /* 恢复备份成功后复位, 不返回 */
    (void)Boot_RestoreBackupAndReset();
}

static void Dispatch(const ubp_frame_t *f)
{
    /* 收到任何 CRC 正确的帧说明当前波特率链路可用, 取消回退保护 */
    s_baud_fallback_en = 0;
    s_last_tick = NowMs();

    switch (f->cmd)
    {
    case UBP_CMD_PING:
        HandlePing(f);
        break;

    case UBP_CMD_BEGIN:
        HandleBegin(f);
        break;

    case UBP_CMD_DATA:
        HandleData(f);
        break;

    case UBP_CMD_END:
        HandleEnd(f);
        break;

    case UBP_CMD_SET_BAUD:
        HandleSetBaud(f);
        break;

    case UBP_CMD_ROLLBACK:
        HandleRollback(f);
        break;

    case UBP_CMD_ABORT:
        SendResp(UBP_CMD_ABORT, UBP_ST_OK, f->seq, NULL, 0);
        Usart_WaitTxIdle();
        FailAndRecover();
        break;

    case UBP_CMD_REBOOT:
        SendResp(UBP_CMD_REBOOT, UBP_ST_OK, f->seq, NULL, 0);
        DoSystemResetNow();
        break;

    default:
        SendResp(f->cmd, UBP_ST_BAD_CMD, f->seq, NULL, 0);
        break;
    }
}

/* ======================== 公开接口 ======================== */

void Updater_Init(void)
{
    s_up_state         = UP_IDLE;
    s_prepared         = 0;
    s_hdr_valid        = 0;
    s_baud_fallback_en = 0;
    ubp_parser_reset(&s_parser);
}

void Updater_Begin(uint32_t init_baud)
{
    Usart_FlushRx();
    ubp_parser_reset(&s_parser);
    s_last_tick = NowMs();

    if (init_baud != 0u && init_baud != BOOT_DEFAULT_BAUD)
    {
        s_baud_fallback_en = 1;
        s_baud_change_tick = NowMs();
    }
}

void Updater_Process(void)
{
    uint8_t byte;
    ubp_frame_t frame;
    int r;

    /* DONE 倒计时结束: 受控复位进入新 APP (手动重启模式下继续处理串口命令) */
    if (s_up_state == UP_DONE)
    {
        if (s_auto_reboot)
        {
            if ((NowMs() - s_done_tick) >= BOOT_JUMP_DELAY_MS)
                Boot_ResetAfterUpdate();
            return;
        }
    }

    /* 非默认波特率回退保护 */
    if (s_baud_fallback_en &&
        (NowMs() - s_baud_change_tick) >= BOOT_BAUD_FALLBACK_MS)
    {
        s_baud_fallback_en = 0;
        Usart_SetBaudrate(BOOT_DEFAULT_BAUD);
        ubp_parser_reset(&s_parser);
        s_last_tick = NowMs();
    }

    /* 会话空闲超时: 已进入擦写阶段的会话超时后回滚保护旧固件 */
    if (s_up_state == UP_RECV && !s_baud_fallback_en &&
        WindowIdleElapsed(BOOT_SESSION_TIMEOUT_MS))
    {
        FailAndRecover();
        return;
    }

    /* RX DMA 溢出: 缓冲数据可能已被覆盖, 丢弃本次帧并提示发送端重发 */
    if (Usart_TakeRxOverflow())
    {
        ubp_parser_reset(&s_parser);
        Usart_FlushRx();
    }

    while (Usart_ReadByte(&byte) == 0)
    {
        r = ubp_parser_feed(&s_parser, byte, &frame);
        if (r == 1)
        {
            Dispatch(&frame);
            if (s_up_state == UP_DONE && s_auto_reboot)
                return;
        }
        else if (r == -1)
        {
            /* CRC 错误: 回 BAD_CRC (携带原 seq 便于上位机定位重传) */
            SendResp(frame.cmd, UBP_ST_BAD_CRC, frame.seq, NULL, 0);
        }
    }
}
