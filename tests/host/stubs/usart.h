#ifndef __USART_SIM_H
#define __USART_SIM_H
#include <stdint.h>
void Usart_Init(void);
void Usart_Putc(uint8_t ch);
uint8_t Usart_ReadByte(uint8_t *byte);
void Usart_FlushRx(void);
uint8_t Usart_TakeRxOverflow(void);
void Usart_WaitTxIdle(void);
void Usart_DeInit(void);
void Usart_SetBaudrate(uint32_t baud);
int Sim_Printf(const char *fmt, ...);
#endif
