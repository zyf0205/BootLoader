/* PC 仿真环境替代 CMSIS stm32f4xx.h */
#ifndef __STM32F4XX_SIM_H
#define __STM32F4XX_SIM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t pre[20];
    volatile uint32_t BKP0R, BKP1R, BKP2R, BKP3R, BKP4R, BKP5R, BKP6R, BKP7R;
} RTC_TypeDef;

typedef struct {
    volatile uint32_t CR, CSR;
} PWR_TypeDef;

typedef struct {
    volatile uint32_t CR, CFGR, CIR;
    volatile uint32_t AHB1RSTR, AHB2RSTR, AHB3RSTR, RESERVED0;
    volatile uint32_t APB1RSTR, APB2RSTR, RESERVED1, RESERVED2;
    volatile uint32_t AHB1ENR, AHB2ENR, AHB3ENR, RESERVED3;
    volatile uint32_t APB1ENR, APB2ENR, RESERVED4, RESERVED5;
} RCC_TypeDef;

typedef struct {
    volatile uint32_t CTRL, LOAD, VAL, CALIB;
} SysTick_Type;

typedef struct {
    volatile uint32_t ISER[8], ICER[8], ISPR[8], ICPR[8], IPR[40], STIR;
} NVIC_Type;

typedef struct {
    volatile uint32_t CPUID, ICSR, VTOR, AIRCR, SCR, CCR, SHPR[12], SHCSR;
} SCB_Type;

extern RTC_TypeDef *RTC;
extern PWR_TypeDef *PWR;
extern RCC_TypeDef *RCC;
extern SysTick_Type *SysTick;
extern NVIC_Type *NVIC;
extern SCB_Type *SCB;
extern uint32_t SystemCoreClock;

#define SRAM_BASE          0x20000000u
#define RCC_APB1ENR_PWREN  0x10000000u
#define PWR_CR_DBP         0x00000100u

void GPIO_DeInit(void *GPIOx);
#define GPIOA              ((void *)0x40020000u)
#define GPIOC              ((void *)0x40020800u)
void RCC_DeInit(void);

void __disable_irq(void);
void __enable_irq(void);
void __DSB(void);
void __set_MSP(uint32_t top);
void __set_CONTROL(uint32_t ctrl);

void Sim_EnterAppMode(void);
#define __ISB()            Sim_EnterAppMode()

void NVIC_SystemReset(void);

typedef enum {
    FLASH_BUSY = 1,
    FLASH_ERROR_PROGRAM,
    FLASH_ERROR_WRP,
    FLASH_ERROR_OPERATION,
    FLASH_COMPLETE
} FLASH_Status;

#define VoltageRange_3     ((uint8_t)0x02)
#define FLASH_Sector_0     ((uint16_t)0x0000)
#define FLASH_Sector_1     ((uint16_t)0x0008)
#define FLASH_Sector_2     ((uint16_t)0x0010)
#define FLASH_Sector_3     ((uint16_t)0x0018)
#define FLASH_Sector_4     ((uint16_t)0x0020)
#define FLASH_Sector_5     ((uint16_t)0x0028)
#define FLASH_Sector_6     ((uint16_t)0x0030)
#define FLASH_Sector_7     ((uint16_t)0x0038)

#define FLASH_FLAG_EOP     ((uint32_t)0x00000001)
#define FLASH_FLAG_OPERR   ((uint32_t)0x00000002)
#define FLASH_FLAG_WRPERR  ((uint32_t)0x00000004)
#define FLASH_FLAG_PGAERR  ((uint32_t)0x00000008)
#define FLASH_FLAG_PGPERR  ((uint32_t)0x00000010)
#define FLASH_FLAG_PGSERR  ((uint32_t)0x00000020)

void FLASH_Unlock(void);
void FLASH_Lock(void);
void FLASH_ClearFlag(uint32_t flags);
FLASH_Status FLASH_EraseSector(uint32_t sector, uint8_t range);
FLASH_Status FLASH_ProgramWord(uint32_t address, uint32_t data);

#ifdef __cplusplus
}
#endif
#endif
