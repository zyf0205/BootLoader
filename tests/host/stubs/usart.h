#ifndef __USART_SIM_H
#define __USART_SIM_H
#include <stdint.h>
void Usart_Init(void);
void Usart_Putc(uint8_t ch);
uint16_t Usart_RxAvailable(void);
uint8_t Usart_ReadByte(uint8_t *byte);
void Usart_FlushRx(void);
void Usart_SyncRxIdle(uint32_t idle_ms);
uint8_t Usart_TakeRxOverflow(void);
void Usart_WaitTxIdle(void);
void Usart_DeInit(void);
void Usart_SetBaudrate(uint32_t baud);
int Sim_Printf(const char *fmt, ...);
#endif
