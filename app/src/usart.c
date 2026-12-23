#include "usart.h"
#include "board.h"
#include "flash_config.h"
#include "systick.h"
#include <stdio.h>

/* ================================================================== *
 * DMA 映射 (USART1 固定使用, 更换串口时需同步修改)
 *   RX: DMA2_Stream2 / Channel 4  (Circular 环形缓冲)
 *   TX: 阻塞发送 (printf / 协议应答, 升级场景吞吐低, 简单可靠)
 * ================================================================== */
#define RX_DMA_STREAM   DMA2_Stream2
#define RX_DMA_CHANNEL  DMA_Channel_4
#define RX_DMA_TC_FLAG  DMA_FLAG_TCIF2   /* 环形回卷 (传输完成) 粘滞标志 */
#define TX_TIMEOUT_MS   100     /* 发送忙等超时兜底 */

/* ---- RX 环形缓冲 ---- */
static uint8_t  s_rx_buf[USART_RX_BUF_SIZE];
static uint16_t s_rx_read_pos = 0;      /* 消费位置 (仅主循环访问) */
static uint16_t s_rx_base_pos = 0;      /* 上次清空时的 DMA 写位置 */
static uint32_t s_rx_wraps = 0;         /* 自上次清空以来 DMA 回卷次数 */
static uint32_t s_rx_consumed = 0;      /* 自上次清空以来已消费字节数 */
static uint8_t  s_rx_overflow = 0;      /* 未读数据被 DMA 覆盖标志 */

/* ---- printf 重定向 (microlib) ---- */
struct __FILE { int handle; };
FILE __stdout;

int fputc(int ch, FILE *f)
{
    (void)f;
    Usart_Putc((uint8_t)ch);
    return ch;
}

/* ======================== 内部实现 ======================== */

/* DMA 当前写入位置 (环形缓冲写指针)
 * 计数恰好为 0 的瞬间相减得到 SIZE, 归一化为 0, 避免越界索引 */
static uint16_t Usart_RxWritePos(void)
{
    uint16_t pos = (uint16_t)(USART_RX_BUF_SIZE -
                              (uint16_t)DMA_GetCurrDataCounter(RX_DMA_STREAM));
    return (pos < USART_RX_BUF_SIZE) ? pos : 0;
}

void Usart_Init(void)
{
    GPIO_InitTypeDef  gpio;
    USART_InitTypeDef usart;
    DMA_InitTypeDef   dma;

    /* 1. 时钟 */
    RCC_AHB1PeriphClockCmd(CONSOLE_GPIO_CLK | RCC_AHB1Periph_DMA2, ENABLE);
    RCC_APB2PeriphClockCmd(CONSOLE_USART_CLK, ENABLE);

    /* 2. GPIO: PA9=TX, PA10=RX (USART1 专用) */
    gpio.GPIO_Pin   = CONSOLE_TX_PIN | CONSOLE_RX_PIN;
    gpio.GPIO_Mode  = GPIO_Mode_AF;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd  = GPIO_PuPd_UP;
    GPIO_Init(CONSOLE_GPIO, &gpio);

    GPIO_PinAFConfig(CONSOLE_GPIO, GPIO_PinSource9, GPIO_AF_USART1);
    GPIO_PinAFConfig(CONSOLE_GPIO, GPIO_PinSource10, GPIO_AF_USART1);

    /* 3. USART 参数 */
    usart.USART_BaudRate   = CONSOLE_BAUDRATE;
    usart.USART_WordLength = USART_WordLength_8b;
    usart.USART_StopBits   = USART_StopBits_1;
    usart.USART_Parity     = USART_Parity_No;
    usart.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    usart.USART_Mode       = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(CONSOLE_USART, &usart);

    /* 4. RX DMA: 环形模式, 持续接收 (无中断, 主循环轮询) */
    DMA_DeInit(RX_DMA_STREAM);
    dma.DMA_Channel            = RX_DMA_CHANNEL;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&CONSOLE_USART->DR;
    dma.DMA_Memory0BaseAddr    = (uint32_t)s_rx_buf;
    dma.DMA_DIR                = DMA_DIR_PeripheralToMemory;
    dma.DMA_BufferSize         = USART_RX_BUF_SIZE;
    dma.DMA_PeripheralInc      = DMA_PeripheralInc_Disable;
    dma.DMA_MemoryInc          = DMA_MemoryInc_Enable;
    dma.DMA_PeripheralDataSize = DMA_PeripheralDataSize_Byte;
    dma.DMA_MemoryDataSize     = DMA_MemoryDataSize_Byte;
    dma.DMA_Mode               = DMA_Mode_Circular;
    dma.DMA_Priority           = DMA_Priority_High;
    dma.DMA_FIFOMode           = DMA_FIFOMode_Disable;
    dma.DMA_MemoryBurst        = DMA_MemoryBurst_Single;
    dma.DMA_PeripheralBurst    = DMA_PeripheralBurst_Single;
    DMA_Init(RX_DMA_STREAM, &dma);
    USART_DMACmd(CONSOLE_USART, USART_DMAReq_Rx, ENABLE);

    /* 清掉配置阶段可能置位的回卷标志, 避免把初始化当成溢出 */
    DMA_ClearFlag(RX_DMA_STREAM, RX_DMA_TC_FLAG);
    DMA_Cmd(RX_DMA_STREAM, ENABLE);

    /* 5. 使能串口 */
    USART_Cmd(CONSOLE_USART, ENABLE);

    s_rx_read_pos = 0;
    s_rx_base_pos = 0;
    s_rx_wraps    = 0;
    s_rx_consumed = 0;
    s_rx_overflow = 0;
}

void Usart_Putc(uint8_t ch)
{
    uint32_t start = Systick_GetTick();

    while (USART_GetFlagStatus(CONSOLE_USART, USART_FLAG_TXE) == RESET)
    {
        if ((Systick_GetTick() - start) >= TX_TIMEOUT_MS)
            return;   /* 发送器无响应, 丢弃该字节避免挂死 */
    }
    USART_SendData(CONSOLE_USART, ch);
}

uint16_t Usart_RxAvailable(void)
{
    uint32_t produced;
    uint16_t write_pos;

    /* 先取写位置再查回卷标志, 见标志后再取一次写位置: 避免"查标志"
     * 与"读 NDTR"之间恰好发生回卷——那会漏计一次回卷且读到回卷后的
     * 小位置, 使累计产量回退、减法下溢成假溢出 */
    write_pos = Usart_RxWritePos();
    if (DMA_GetFlagStatus(RX_DMA_STREAM, RX_DMA_TC_FLAG) != RESET)
    {
        DMA_ClearFlag(RX_DMA_STREAM, RX_DMA_TC_FLAG);
        s_rx_wraps++;
        write_pos = Usart_RxWritePos();
    }

    produced = s_rx_wraps * USART_RX_BUF_SIZE + write_pos - s_rx_base_pos;

    /* 生产超过消费量达到缓冲容量: 未读数据已被 DMA 覆盖, 数据不可信。
     * 返回 0 让主循环尽快退出喂字节循环, 由上层检查溢出并重启会话 */
    if ((produced - s_rx_consumed) > USART_RX_BUF_SIZE)
    {
        s_rx_overflow = 1;
        return 0;
    }

    return (uint16_t)(produced - s_rx_consumed);
}

uint8_t Usart_ReadByte(uint8_t *byte)
{
    if (Usart_RxAvailable() == 0)
        return 1;

    *byte = s_rx_buf[s_rx_read_pos];
    s_rx_read_pos = (uint16_t)((s_rx_read_pos + 1) % USART_RX_BUF_SIZE);
    s_rx_consumed++;
    return 0;
}

void Usart_FlushRx(void)
{
    s_rx_read_pos = Usart_RxWritePos();
    s_rx_base_pos = s_rx_read_pos;
    s_rx_wraps    = 0;
    s_rx_consumed = 0;
    DMA_ClearFlag(RX_DMA_STREAM, RX_DMA_TC_FLAG);   /* 丢弃的数据不再算回卷 */
    s_rx_overflow = 0;   /* 数据已丢弃, 溢出标志一并清除, 避免重复重启 */
}

void Usart_SyncRxIdle(uint32_t idle_ms)
{
    uint32_t total = Systick_GetTick();
    uint16_t last  = Usart_RxWritePos();
    uint32_t start = total;

    /* 一帧发送过程中字节连续到达; 等待连续 idle_ms 无新字节再丢弃,
     * 避免在半帧中间清空后留下残帧。最长等待 500ms 防止持续流挂死 */
    while ((Systick_GetTick() - start) < idle_ms &&
           (Systick_GetTick() - total) < 500u)
    {
        uint16_t now = Usart_RxWritePos();
        if (now != last)
        {
            last  = now;
            start = Systick_GetTick();
        }
    }

    Usart_FlushRx();
}

uint8_t Usart_TakeRxOverflow(void)
{
    uint8_t overflow = s_rx_overflow;
    s_rx_overflow = 0;
    return overflow;
}

void Usart_WaitTxIdle(void)
{
    uint32_t start = Systick_GetTick();

    while (USART_GetFlagStatus(CONSOLE_USART, USART_FLAG_TC) == RESET)
    {
        if ((Systick_GetTick() - start) >= TX_TIMEOUT_MS)
            break;
    }
}

void Usart_SetBaudrate(uint32_t baud)
{
    USART_InitTypeDef usart;

    if (baud < 4800u || baud > 2000000u)
        return;

    Usart_WaitTxIdle();

    DMA_Cmd(RX_DMA_STREAM, DISABLE);
    while (DMA_GetCmdStatus(RX_DMA_STREAM) != DISABLE)
    {
    }
    USART_DMACmd(CONSOLE_USART, USART_DMAReq_Rx, DISABLE);
    USART_Cmd(CONSOLE_USART, DISABLE);

    usart.USART_BaudRate            = baud;
    usart.USART_WordLength          = USART_WordLength_8b;
    usart.USART_StopBits            = USART_StopBits_1;
    usart.USART_Parity              = USART_Parity_No;
    usart.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    usart.USART_Mode                = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(CONSOLE_USART, &usart);

    DMA_ClearFlag(RX_DMA_STREAM, DMA_FLAG_TCIF2 | DMA_FLAG_HTIF2 |
                                  DMA_FLAG_TEIF2 | DMA_FLAG_DMEIF2 |
                                  DMA_FLAG_FEIF2);
    DMA_SetCurrDataCounter(RX_DMA_STREAM, USART_RX_BUF_SIZE);
    DMA_Cmd(RX_DMA_STREAM, ENABLE);
    USART_DMACmd(CONSOLE_USART, USART_DMAReq_Rx, ENABLE);
    USART_Cmd(CONSOLE_USART, ENABLE);

    Usart_FlushRx();
}

void Usart_DeInit(void)
{
    DMA_Cmd(RX_DMA_STREAM, DISABLE);
    USART_DMACmd(CONSOLE_USART, USART_DMAReq_Rx, DISABLE);
    DMA_DeInit(RX_DMA_STREAM);
    USART_Cmd(CONSOLE_USART, DISABLE);
    USART_DeInit(CONSOLE_USART);
    DMA_ClearFlag(RX_DMA_STREAM, RX_DMA_TC_FLAG);
    s_rx_wraps    = 0;
    s_rx_consumed = 0;
    s_rx_overflow = 0;
}
