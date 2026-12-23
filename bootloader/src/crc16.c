#include "crc16.h"

/* 逐位实现: 无 512B 查表, 节省 ROM。单帧 ≤1KB, 校验耗时约百微秒级 */
uint16_t Crc16_Update(uint16_t crc, const uint8_t *data, uint32_t len)
{
    uint32_t i;
    uint8_t j;

    for (i = 0; i < len; i++)
    {
        crc ^= (uint16_t)data[i] << 8;
        for (j = 0; j < 8; j++)
        {
            if (crc & 0x8000u)
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

uint16_t Crc16_Calc(const uint8_t *data, uint32_t len)
{
    return Crc16_Update(0xFFFFu, data, len);
}
