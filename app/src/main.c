/* ================================================================== *
 * APP 演示固件入口
 * 功能: 启动打印版本; LED 心跳 (每 2 s 翻转, 完整周期 4 s); 长按 USER 键 1.5s 或
 * 串口收到唤醒序列 "UBPENTER" 时通过 boot_api 请求重入 Bootloader 进入 UBP
 * 升级模式; 稳定运行 5 s 后通过 boot_api 上报健康, 清零 Fault 计数。
 *
 * 板级测试宏 (默认关闭, 在工程预处理宏中定义):
 *   APP_TEST_FAULT_BEFORE_HEALTHY - 健康上报前经 Boot_ReportFaultReset()
 *       上报一次致命异常并复位, 用于验证连续异常后的自动回滚
 *   APP_TEST_HEALTHY_DELAY_MS     - 覆盖 5 s 健康上报延时
 * ================================================================== */

#include "stm32f4xx.h"
#include "systick.h"
#include "led.h"
#include "key.h"
#include "usart.h"
#include "boot_api.h"
#include "flash_config.h"
#include "app_version.h"
#include <stdio.h>

#define LED_BLINK_INTERVAL_MS  2000    /* 心跳翻转间隔 (完整周期 4 s) */
#define REENTRY_HOLD_MS        1500    /* 长按进入升级模式的判定时间 */
#define REENTRY_BLINK_MS       100     /* 长按期间 LED 快闪提示 */

#ifndef APP_TEST_HEALTHY_DELAY_MS
#define APP_TEST_HEALTHY_DELAY_MS   5000   /* 稳定运行多久后清零 Fault 计数 */
#endif
#define HEALTHY_REPORT_MS      APP_TEST_HEALTHY_DELAY_MS

#ifdef APP_TEST_FAULT_BEFORE_HEALTHY
#define TEST_FAULT_DELAY_MS    300
#endif

void Systick_OnTick(void)
{
    Led_Tick();
    Key_Tick();
}

int main(void)
{
    uint32_t blink_tick;
    uint32_t blink_interval = LED_BLINK_INTERVAL_MS;
    uint32_t press_tick = 0;
    uint32_t run_tick;
    uint8_t  healthy_reported = 0;
    uint8_t  wake_idx = 0;
    uint8_t  b;

    /* 向量表偏移: Bootloader 跳转到此, 中断必须使用 APP 向量表 */
    SCB->VTOR = APP_ADDR;

    Systick_Init();
    Led_Init();
    Key_Init();
    Usart_Init();

    printf("\r\nAPP v%d.%d started\r\n", APP_VERSION_MAJOR, APP_VERSION_MINOR);

    Led_Set(LED_ON);
    blink_tick = Systick_GetTick();
    run_tick   = Systick_GetTick();

    while (1)
    {
#ifdef APP_TEST_FAULT_BEFORE_HEALTHY
        /* 测试模式: 在健康上报前上报致命异常并复位, 连续 3 次后
         * Bootloader 应自动从备份恢复上一版固件 */
        if ((Systick_GetTick() - run_tick) >= TEST_FAULT_DELAY_MS)
        {
            printf("APP test: fatal fault reset\r\n");
            Boot_ReportFaultReset();   /* 不返回 */
        }
#endif

        /* 稳定运行 5 s 后上报健康, 清零 Bootloader 的连续 Fault 复位
         * 计数。必须放在"跑稳之后": 启动就崩的固件到不了这里, 计数
         * 才能连续累积, 达到上限后 Bootloader 停在升级模式。
         * 上报后不再重复调用 */
        if (!healthy_reported &&
            (Systick_GetTick() - run_tick) >= HEALTHY_REPORT_MS)
        {
            Boot_ReportHealthy();
            healthy_reported = 1;
            printf("APP healthy reported\r\n");
        }

        /* 串口唤醒序列 "UBPENTER": 连续匹配 8 字节后请求重入 Bootloader,
         * 便于上位机免按键直接发起升级。波特率由上位机在 BL 下协商 */
        while (Usart_ReadByte(&b) == 0)
        {
            if (b == (uint8_t)BOOT_WAKEUP_SEQ[wake_idx])
            {
                wake_idx++;
                if (wake_idx >= BOOT_WAKEUP_LEN)
                {
                    Usart_WaitTxIdle();
                    printf("\r\nRebooting to bootloader...\r\n");
                    Usart_DeInit();
                    Boot_RequestBootloader();   /* 不返回 */
                }
            }
            else
            {
                wake_idx = (b == (uint8_t)BOOT_WAKEUP_SEQ[0]) ? 1u : 0u;
            }
        }

        /* 长按 USER 键 (PC13) 1.5s -> 请求重入 Bootloader 升级模式:
         * 写 BKP 魔数后系统复位, Bootloader 检测到魔数进入升级模式。
         * 短按不动作, 防止误触; 长按期间 LED 快闪给出提示 */
        if (Key_GetEvent())
            press_tick = Systick_GetTick();
        if (!Key_Read())
            press_tick = 0;

        if (press_tick != 0 &&
            (Systick_GetTick() - press_tick) >= REENTRY_HOLD_MS)
        {
            Led_Set(LED_ON);
            Boot_RequestBootloader();   /* 写魔数并复位, 不返回 */
        }

        /* LED 心跳闪烁 (长按期间转为快闪提示) */
        blink_interval = (press_tick != 0) ? REENTRY_BLINK_MS
                                           : LED_BLINK_INTERVAL_MS;
        if ((Systick_GetTick() - blink_tick) >= blink_interval)
        {
            blink_tick = Systick_GetTick();
            Led_Toggle();
        }
    }
}
