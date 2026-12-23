#ifndef __CRC16_H
#define __CRC16_H

#include <stdint.h>

/* CRC16-CCITT-FALSE
 *   多项式: 0x1021, 初始值: 0xFFFF, 无输入/输出反转
 *   校验值: "123456789" -> 0x29B1
 */
uint16_t Crc16_Update(uint16_t crc, const uint8_t *data, uint32_t len);
uint16_t Crc16_Calc(const uint8_t *data, uint32_t len);

#endif /* __CRC16_H */
