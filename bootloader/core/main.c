#include "stm32f4xx.h"
#include "systick.h"
#include "led.h"
#include "key.h"
#include "usart.h"
#include "flash.h"
#include "ymodem.h"
#include "boot.h"
#include "boot_policy.h"
#include "updater.h"
#include "boot_config.h"
#include "version.h"
#include <stdio.h>

/* ================================================================== *
 * Bootloader 入口
 *
 * 启动流程:
 *   1. 硬件初始化 (SysTick/LED/按键/Flash/串口)
 *   2. 启动决策: APP 升级请求 > 按键 > APP 有效性 (+ HardFault
 *      复位循环保护); 异常循环达到上限且存在有效备份时自动回滚
 *   3. 决定跳 APP 则校验后跳转; 否则进入 YMODEM 升级主循环,
 *      升级成功自动复位进 APP
 * ================================================================== */

/* 1ms 中断只做轻量计数与消抖。YMODEM 超时逻辑不在这里跑:
 * 协议状态机由主循环独占访问, 避免中断/主循环双上下文并发
 * 读写状态与在中断里执行 printf/发送等非重入回调 */
static volatile uint32_t s_ymodem_ticks = 0;

void Systick_OnTick(void)
{
    Led_Tick();
    Key_Tick();
    s_ymodem_ticks++;
}

/* 消费中断累积的 1ms 节拍, 在主循环上下文驱动 YMODEM 超时状态机 */
static void PumpYmodemTicks(void)
{
    uint32_t pending;

    __disable_irq();
    pending        = s_ymodem_ticks;
    s_ymodem_ticks = 0;
    __enable_irq();

    while (pending--)
        ymodem_tick();
}

static void PrintBanner(void)
{
    printf("\r\n============================================\r\n");
    printf("  STM32F411 Bootloader v%s\r\n", BL_VERSION_STR);
    printf("  Protocol : YMODEM (CRC16, SOH/STX)\r\n");
    printf("  Security : SHA-256 + RSA-2048 signature\r\n");
    printf("============================================\r\n");
}

int main(void)
{
    boot_reason_t reason;
    uint8_t app_requested;
    uint8_t post_update;
    uint8_t key_held;
    uint8_t app_valid;
    uint32_t fault_resets;
    fw_meta_t meta;

    /* ---- 1. 硬件初始化 ---- */
    Systick_Init();
    Led_Init();
    Key_Init();
    Flash_Init();
    Usart_Init();
    Updater_Init();

    PrintBanner();

    /* ---- 2. 确定性启动决策 ---- */
    fault_resets  = Boot_PeekFaultResets();
    post_update   = Boot_TakePostUpdate();
    app_requested = Boot_TakeAppRequest();
    key_held      = (app_requested || post_update) ? 0 : Boot_IsUpdateKeyHeld();
    app_valid     = (app_requested || key_held) ? 0 : Flash_IsAppValid();
    reason        = BootPolicy_Select(app_requested, key_held, app_valid);

    /* 连续异常复位保护:
     *   - 用户明确请求升级 (APP 请求 / 按住按键) 时优先进入升级模式
     *   - 否则若存在有效备份, 自动回滚到旧固件 (Boot_RestoreBackupAndReset
     *     成功后复位, 不返回)
     *   - 无备份则停在升级模式等待修复 (升级入口本身即逃生通道) */
    if (fault_resets >= BOOT_FAULT_LIMIT)
    {
        if (reason == BOOT_REASON_APP_REQUEST || reason == BOOT_REASON_KEY)
        {
            printf("\r\nUpdate requested with %lu fault resets, skipping rollback.\r\n",
                   (unsigned long)fault_resets);
        }
        else
        {
            printf("\r\nWarning: %lu consecutive fault resets detected.\r\n",
                   (unsigned long)fault_resets);
            printf("Restoring backup firmware...\r\n");
            (void)Boot_RestoreBackupAndReset();   /* 成功不返回 */
            printf("Error: no valid backup to restore, staying in recovery.\r\n");
            reason = BOOT_REASON_INVALID_APP;
        }
    }

    if (reason == BOOT_REASON_NORMAL)
    {
        if (Flash_LoadMeta(&meta))
            printf("\r\nAPP v%u.%u verified. Jumping...\r\n",
                   meta.manifest.version >> 8, meta.manifest.version & 0xFF);
        else
            printf("\r\nAPP verified. Jumping...\r\n");
        Boot_JumpToApp();
        printf("APP jump failed. Enter recovery mode.\r\n");
    }

    switch (reason)
    {
    case BOOT_REASON_KEY:
        printf("\r\nUpdate key held during reset.\r\n");
        break;
    case BOOT_REASON_APP_REQUEST:
        printf("\r\nUpdate requested by APP.\r\n");
        break;
    case BOOT_REASON_INVALID_APP:
        printf("\r\nAPP is missing or invalid.\r\n");
        break;
    default:
        printf("\r\nRecovery mode.\r\n");
        break;
    }

    printf("Waiting for YMODEM (send App.signed.bin)...\r\n\r\n");
    Led_Set(LED_BLINK_SLOW);
    /* Fault 计数刻意不在跳转前清零: 若在跳转前清零, 崩溃循环的 APP
     * 每次复位都会重新拿到清零, 计数永远到不了上限。计数只由两处
     * 清零——升级成功提交后 (updater.c Finalize) 与 APP 稳定运行后
     * 调用 boot_api.h 的 Boot_ReportHealthy()。崩在启动阶段的固件
     * 到不了上报点, 计数得以连续累积, 达到上限后自动回滚或停在
     * 升级模式 */
    Updater_Begin();

    /* ---- 3. 升级主循环 (完成后自动跳转 APP) ---- */
    while (1)
    {
        Updater_Process();
        PumpYmodemTicks();
    }
}
