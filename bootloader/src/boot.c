#include "boot.h"
#include <stdio.h>
#include "boot_api.h"
#include "flash_config.h"
#include "flash.h"
#include "usart.h"
#include "key.h"
#include "board.h"
#include "systick.h"
#include "boot_config.h"

/* ================================================================== *
 * 启动决策执行层
 *
 * 跨复位状态全部存放在 RTC 备份域寄存器 (软件复位不清零):
 *   BKP1R/BKP2R - APP 升级请求魔数 + 反码
 *   BKP3R       - 升级完成后的受控复位标志 (仅跳过一次按键检测)
 *   BKP4R       - 连续内核异常复位计数 (BL 自身 + APP 经 boot_api 上报)
 *   BKP5R       - APP 重入时指定的初始波特率
 * 写备份域前需开 PWR 时钟并置 DBP 解除写保护, 下同。
 * ================================================================== */

/* 读取并清除 APP 升级请求。魔数与反码须同时匹配才认定有效
 * (降低随机位翻转/残留值误判概率); 读后立即清零, 请求一次性生效 */
uint8_t Boot_TakeAppRequest(void)
{
    uint8_t requested = 0;

    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    if (BOOT_BKP_REG == BOOT_REQUEST_MAGIC &&
        BOOT_BKP_INV_REG == ~BOOT_REQUEST_MAGIC)
    {
        requested = 1;
    }

    BOOT_BKP_REG = 0;
    BOOT_BKP_INV_REG = 0;

    PWR->CR &= ~PWR_CR_DBP;
    return requested;
}

uint32_t Boot_TakeInitialBaud(void)
{
    uint32_t baud;

    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    baud = RTC->BKP5R;
    RTC->BKP5R = 0;

    PWR->CR &= ~PWR_CR_DBP;

    if (baud < 4800u || baud > 2000000u)
        return 0;
    return baud;
}

uint8_t Boot_IsUpdateKeyHeld(void)
{
    uint32_t i;

    /* 必须在整个检测窗口保持按下，避免上电毛刺误触发。 */
    for (i = 0; i < BOOT_KEY_HOLD_MS; i++)
    {
        if (!Key_Read())
            return 0;
        Systick_DelayMs(1);
    }
    return 1;
}

/* 读取并清除升级完成标志 (Boot_ResetAfterUpdate 写入, 一次性) */
uint8_t Boot_TakePostUpdate(void)
{
    uint8_t post_update = 0;

    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    if (RTC->BKP3R == BOOT_POST_UPDATE_MAGIC)
        post_update = 1;
    RTC->BKP3R = 0;

    PWR->CR &= ~PWR_CR_DBP;
    return post_update;
}

/* 标记 "升级已完成" 并复位。下次启动 Boot_TakePostUpdate() 消费该
 * 标志, 仅用于跳过一次按键检测——避免用户仍按着键时升级会话被
 * 意外重开; 新 APP 校验通过则直接启动, 不改变启动决策 */
void Boot_ResetAfterUpdate(void)
{
    Usart_WaitTxIdle();

    __disable_irq();
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;
    RTC->BKP3R = BOOT_POST_UPDATE_MAGIC;
    PWR->CR &= ~PWR_CR_DBP;
    __DSB();
    NVIC_SystemReset();

    while (1)
    {
    }
}

void Boot_JumpToApp(void)
{
    uint32_t msp;
    uint32_t reset;
    uint32_t i;

    /* 1. 校验 APP 向量表, 避免校验失败后留下已关闭的外设/中断。 */
    msp   = *(volatile uint32_t *)APP_ADDR;
    reset = *(volatile uint32_t *)(APP_ADDR + 4);

    if (msp < SRAM_BASE_ADDR || msp > (SRAM_BASE_ADDR + SRAM_SIZE))
        return;
    if (reset < APP_ADDR || reset >= APP_END_ADDR || (reset & 1) == 0)
        return;

    /* 2. 等日志发送完成后关闭外设, 还给 APP 一个干净的环境。 */
    Usart_WaitTxIdle();
    __disable_irq();
    Usart_DeInit();

    /* 引脚恢复复位默认态: RCC_DeInit 不会复位 GPIO 配置, 残留的
     * AF/输出配置可能干扰 APP 的引脚初始化。GPIO_DeInit 脉冲复位
     * 整个端口, BL 仅用过 GPIOA (LED/USART) 与 GPIOC (KEY) */
    GPIO_DeInit(LED_PORT);
    GPIO_DeInit(KEY_PORT);

    SysTick->CTRL = 0;
    SysTick->LOAD = 0;
    SysTick->VAL  = 0;

    for (i = 0; i < 8; i++)
    {
        NVIC->ICER[i] = 0xFFFFFFFFU;
        NVIC->ICPR[i] = 0xFFFFFFFFU;
    }

    /* 3. 复位时钟树并关闭外设时钟: RCC_DeInit 只复位 CR/CFGR 等
     *    配置寄存器, 不清除 AHB1/APB1/APB2 的外设时钟使能位,
     *    GPIO/DMA2/USART1/CRC/PWR 时钟需显式关闭。 */
    RCC_DeInit();
    RCC->AHB1ENR = 0;
    RCC->APB1ENR = 0;
    RCC->APB2ENR = 0;
    (void)RCC->AHB1ENR;   /* 读回, 确保时钟关闭已生效 */

    /* 4. 重定向向量表并跳转。Reset_Handler 应在中断开启状态运行。 */
    SCB->VTOR = APP_ADDR;
    __set_MSP(msp);
    __set_CONTROL(0);       /* 线程模式 + MSP (清空 PSP 使用标志) */
    __enable_irq();
    __DSB();
    __ISB();

    ((void (*)(void))reset)();
}

/* 查询连续内核异常复位次数 (不清零, 供 main 判断是否回滚或停在升级模式) */
uint32_t Boot_PeekFaultResets(void)
{
    uint32_t count;

    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    count = RTC->BKP4R;

    PWR->CR &= ~PWR_CR_DBP;
    return count;
}

/* BL 侧内核异常处理器调用: 计数 +1 (封顶 0xFFFF, 防溢出) 后立即复位。
 * APP 侧经 boot_api.h 的 Boot_ReportFaultReset() 写同一计数器, 两者
 * 上限一致; 判定统一用 >= BOOT_FAULT_LIMIT */
void Boot_RecordFaultReset(void)
{
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    if (RTC->BKP4R < 0xFFFFu)
        RTC->BKP4R++;
    __DSB();

    PWR->CR &= ~PWR_CR_DBP;
}

/* 系统恢复正常后清零计数 (升级成功提交后调用; APP 侧由
 * boot_api.h 的 Boot_ReportHealthy() 在稳定运行后清零) */
void Boot_ClearFaultResets(void)
{
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    RTC->BKP4R = 0;

    PWR->CR &= ~PWR_CR_DBP;
}

/* 回滚前先把 Fault 计数置为闩锁值: 升级失败触发的回滚 (计数可能
 * 还是 0) 若在恢复中途断电, 下次启动仍会因计数到上限且备份有效而
 * 重新执行恢复, 直到恢复完成并由 Boot_ClearFaultResets 清零 */
static void Boot_LatchFaultResets(void)
{
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    PWR->CR |= PWR_CR_DBP;

    RTC->BKP4R = BOOT_FAULT_LIMIT;

    PWR->CR &= ~PWR_CR_DBP;
}

/* 回滚: 备份区恢复旧固件并提交元数据。成功后严格按以下顺序收尾:
 *   1. 清零 Fault 计数 (若此时断电, 下次启动因计数仍高会重做恢复,
 *      备份仍在, 幂等)
 *   2. 失效备份元数据 (必须在清计数之后: 若先失效备份再断电, 会落
 *      入"计数高、备份无"的恢复模式闩锁, 而恢复后的 APP 实际有效)
 *   3. 系统复位, 从干净状态启动恢复后的 APP */
void Boot_RestoreBackupAndReset(void)
{
    if (!Flash_IsBackupValid())
        return;

    printf("Restoring backup firmware...\r\n");
    Boot_LatchFaultResets();

    if (Flash_RestoreBackup() != FLASH_OK)
        return;

    Boot_ClearFaultResets();
    if (Flash_InvalidateBackupMeta() != FLASH_OK)
        return;

    __DSB();
    NVIC_SystemReset();

    while (1)
    {
    }
}
