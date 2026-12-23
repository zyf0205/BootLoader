#ifndef __CRC32_SIM_H
#define __CRC32_SIM_H
#include <stdint.h>
void Crc32_Init(void);
void Crc32_Reset(void);
void Crc32_Accumulate(uint32_t word);
uint32_t Crc32_Result(void);
#endif
