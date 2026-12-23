#include "stm32f4xx.h"
#include "systick.h"
#include "led.h"
#include "key.h"
#include "usart.h"
#include "flash.h"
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
 *   2. 启动决策: APP 升级请求 > 按键 > APP 有效性 (+ 内核异常复位
 *      循环保护); 异常循环达到上限且存在有效备份时自动回滚
 *   3. 决定跳 APP 则校验后跳转; 否则进入 UBP 升级主循环
 * ================================================================== */

void Systick_OnTick(void)
{
    Led_Tick();
    Key_Tick();
}

static void PrintBanner(uint32_t baud)
{
    printf("\r\n============================================\r\n");
    printf("  STM32F411 Bootloader v%s\r\n", BL_VERSION_STR);
    printf("  Protocol : UBP v1 (binary, windowed)\r\n");
    printf("  Security : SHA-256 + RSA-2048 signature\r\n");
    printf("  UART     : %lu baud, 8N1\r\n", (unsigned long)baud);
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
    uint32_t init_baud;
    fw_meta_t meta;

    /* ---- 1. 硬件初始化 ---- */
    Systick_Init();
    Led_Init();
    Key_Init();
    Flash_Init();
    Usart_Init();
    Updater_Init();

    init_baud = Boot_TakeInitialBaud();
    if (init_baud != 0u && init_baud != BOOT_DEFAULT_BAUD)
        Usart_SetBaudrate(init_baud);
    else
        init_baud = BOOT_DEFAULT_BAUD;

    PrintBanner(init_baud);

    /* ---- 2. 确定性启动决策 ---- */
    fault_resets  = Boot_PeekFaultResets();
    post_update   = Boot_TakePostUpdate();
    app_requested = Boot_TakeAppRequest();
    key_held      = (app_requested || post_update) ? 0 : Boot_IsUpdateKeyHeld();
    app_valid     = (app_requested || key_held) ? 0 : Flash_IsAppValid();
    reason        = BootPolicy_Select(app_requested, key_held, app_valid);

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

    printf("Waiting for UBP on UART @ %lu...\r\n\r\n", (unsigned long)init_baud);
    Led_Set(LED_BLINK_SLOW);
    Updater_Begin(init_baud);

    /* Fault 计数不在跳转前清零: 只由升级成功提交与 APP 的
     * Boot_ReportHealthy() 清零, 崩溃循环固件才能连续累积到上限 */
    while (1)
    {
        Updater_Process();
    }
}
