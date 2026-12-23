#ifndef __SYSTICK_SIM_H
#define __SYSTICK_SIM_H
#include <stdint.h>
void Systick_Init(void);
void Systick_OnTick(void);
uint32_t Systick_GetTick(void);
void Systick_DelayMs(uint32_t ms);
#endif
