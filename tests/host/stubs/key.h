#ifndef __KEY_SIM_H
#define __KEY_SIM_H
#include <stdint.h>
void Key_Init(void);
uint8_t Key_Read(void);
uint8_t Key_GetEvent(void);
void Key_Tick(void);
#endif
