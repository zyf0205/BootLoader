/* 仿真硬件层 (仅用于 tests/host 测试):
 *
 * 1. 独立 OS 线程模拟 SysTick(1ms) + UART/DMA 外设:
 *    - 每 1ms 累加 g_now_ms
 *    - 从 TCP socket 读字节写入 8KB 环形缓冲 (与真机 USART_RX_BUF_SIZE 一致),
 *      按当前波特率限制速率, 缓冲溢出时置溢出标志
 *    - 按当前波特率限速把 TX 缓冲字节写入 socket
 * 2. Flash 映射在真实物理地址 0x08000000 (MapViewOfFileEx 持久化到磁盘),
 *    进程被强杀时 Flash 内容保留, 可模拟真实断电。
 * 3. 主线程直接运行仓库原封不动的 bootloader/src/main.c 和 app/src/main.c,
 *    复位用 setjmp/longjmp 回到外层主循环, APP 跳转在 boot.c 末尾的 __ISB()
 *    处由 Sim_EnterAppMode 转入 APP main。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <setjmp.h>
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "stm32f4xx.h"
#include "flash.h"
#include "updater.h"
#include "systick.h"
#include "usart.h"
#include "key.h"
#include "led.h"
#include "boot.h"
#include "boot_api.h"
#include "ubp.h"

int BlMainEntry(void);

/* ---------------- 寄存器对象 ---------------- */
static RTC_TypeDef s_rtc_obj;
static PWR_TypeDef s_pwr_obj;
static RCC_TypeDef s_rcc_obj;
static SysTick_Type s_systick_obj;
static NVIC_Type s_nvic_obj;
static SCB_Type s_scb_obj;

RTC_TypeDef *RTC = &s_rtc_obj;
PWR_TypeDef *PWR = &s_pwr_obj;
RCC_TypeDef *RCC = &s_rcc_obj;
SysTick_Type *SysTick = &s_systick_obj;
NVIC_Type *NVIC = &s_nvic_obj;
SCB_Type *SCB = &s_scb_obj;
uint32_t SystemCoreClock = 96000000u;

#define FLASH_MAP_BASE   0x08000000u
#define FLASH_MAP_SIZE   0x00080000u

static uint8_t  *g_flash = NULL;
static volatile uint32_t  g_flash_unlocked = 0;
static uint32_t  g_crc_acc = 0xFFFFFFFFu;

/* ---------------- UART + 时间 (硬件线程独占) ---------------- */
#define UART_RX_CAP    8192          /* 与 flash_config.h USART_RX_BUF_SIZE 一致 */
#define UART_TX_CAP    65536

static volatile uint32_t  g_now_ms = 0;
static volatile uint32_t  g_baud = 115200;
static volatile uint32_t  g_rx_ovf = 0;

static uint8_t   s_rx_buf[UART_RX_CAP];

static uint8_t   s_tx_buf[UART_TX_CAP];
static uint32_t  s_tx_head = 0;
static uint32_t  s_tx_tail = 0;

static CRITICAL_SECTION g_uart_cs;
static SOCKET    g_listen_sock = INVALID_SOCKET;
static SOCKET    g_client = INVALID_SOCKET;

static jmp_buf   g_bl_jmp;
static jmp_buf   g_app_jmp;
static int       g_context = 0;      /* 0=初始/复位后, 1=BL 运行中, 2=APP 运行中 */

static volatile uint32_t  g_key_held = 0;
static const char *g_state_file = NULL;
static void WriteStateFile(void);
static const char *g_ctrl_path = NULL;

/* ---------------- 硬件线程: 模拟 SysTick 1ms + UART DMA + 波特率限速 ---------------- */

static uint16_t SimCrc16(const uint8_t *d, uint32_t n)
{
    uint16_t crc = 0xFFFF;
    uint32_t i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (b = 0; b < 8; b++)
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
    }
    return crc;
}

/* 用于测试丢帧: 在 TCP 字节流进入 RX ring 前按 UBP 帧粒度丢弃一部分 DATA 帧 */
static volatile uint32_t g_drop_data_pct = 0;

static uint32_t s_q_count = 0;
static uint32_t s_q_rd = 0;

static void HwPushByte(uint8_t b)
{
    if (s_q_count >= UART_RX_CAP) {
        g_rx_ovf = 1;
        return;
    }
    s_rx_buf[(s_q_rd + s_q_count) % UART_RX_CAP] = b;
    s_q_count++;
}



static void CheckControlFile(void)
{
    FILE *f;
    char line[128];
    if (!g_ctrl_path) return;
    f = fopen(g_ctrl_path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        unsigned int v;
        if (sscanf(line, "drop_data_pct=%u", &v) == 1) g_drop_data_pct = v;
        else if (sscanf(line, "key_held=%u", &v) == 1) g_key_held = v;
    }
    fclose(f);
    remove(g_ctrl_path);
}

static void PollTestState(void)
{
    static uint32_t last_poll;
    uint32_t now = g_now_ms;

    if (now - last_poll >= 150u) {
        last_poll = now;
        CheckControlFile();
        WriteStateFile();
    }
}

static DWORD WINAPI HardwareThread(LPVOID arg)
{
    uint64_t last_ms = GetTickCount64();
    uint64_t byte_budget = 0;
    uint8_t net_in[8192];
    int net_in_len = 0, net_in_off = 0;
    (void)arg;

    for (;;)
    {
        uint64_t now = GetTickCount64();
        if (now <= last_ms) {
            Sleep(1);
            continue;
        }
        /* 每过去 1ms 执行一次硬件 tick */
        last_ms++;
        g_now_ms++;


        EnterCriticalSection(&g_uart_cs);

        /* 1. TX: 按波特率输出字节到 socket */
        if (g_client != INVALID_SOCKET) {
            uint32_t out[512];
            int n = 0;
            int one = 1;
            (void)one;
            /* 1ms 内可发出的字节数 = baud / 10000 */
            uint32_t allow = (g_baud / 10000u);
            if (allow == 0) allow = 1;
            if (allow > 512) allow = 512;

            while (n < (int)allow && s_tx_tail != s_tx_head) {
                out[n++] = s_tx_buf[s_tx_tail % UART_TX_CAP];
                s_tx_tail++;
            }
            if (n > 0) {
                char tmp[512];
                int i, sent = 0;
                for (i = 0; i < n; i++) tmp[i] = (char)out[i];
                sent = send(g_client, tmp, n, 0);
                if (sent <= 0) {
                    if (WSAGetLastError() != WSAEWOULDBLOCK) {
                        closesocket(g_client);
                        g_client = INVALID_SOCKET;
                    }
                } else if (sent < n) {
                    /* 未全部发出则把剩余退回 ring (简单回推处理) */
                    int rem = n - sent;
                    s_tx_tail -= (uint32_t)rem;
                }
            }
        } else {
            /* 未连接上位机时 TX 自然丢弃 */
            s_tx_tail = s_tx_head;
        }

        /* 2. RX: 非阻塞从 socket 读原始流, 按波特率限量推入 DMA ring */
        if (g_client != INVALID_SOCKET) {
            int space;
            if (net_in_off > 0) {
                memmove(net_in, net_in + net_in_off, net_in_len - net_in_off);
                net_in_len -= net_in_off;
                net_in_off = 0;
            }
            space = 8192 - net_in_len;
            if (space > 0) {
                int r = recv(g_client, (char *)net_in + net_in_len, space, 0);
                if (r > 0) {
                    net_in_len += r;
                } else if (r == 0 || (WSAGetLastError() != WSAEWOULDBLOCK)) {
                    closesocket(g_client);
                    g_client = INVALID_SOCKET;
                    net_in_len = net_in_off = 0;
                }
            }

            /* 按当前波特率计算本毫秒最多消费多少字节进 DMA */
            byte_budget += g_baud / 10000.0;   /* 每秒 baud 位 -> 每毫秒 baud/10 字节 -> 等下: baud bits/s, 1 byte=10bit -> 每 ms 字节 = baud/10000 */
            while (byte_budget >= 1.0 && net_in_off < net_in_len) {
                byte_budget -= 1.0;
                if (net_in[net_in_off] == UBP_REQ_SOF0 && net_in_len - net_in_off >= 2 &&
                    net_in[net_in_off + 1] == UBP_REQ_SOF1 &&
                    g_drop_data_pct > 0) {
                    /* 完整 UBP 帧粒度丢包测试 (只对 DATA 命令丢) */
                    if (net_in_len - net_in_off >= 8) {
                        uint16_t plen = (uint16_t)(net_in[net_in_off + 6] | (net_in[net_in_off + 7] << 8));
                        uint32_t flen = 10u + plen;
                        if (plen <= 1024 && net_in[net_in_off + 3] == UBP_CMD_DATA &&
                            net_in_len - net_in_off >= (int)flen) {
                            uint16_t rx_crc = (uint16_t)(net_in[net_in_off + flen - 2] |
                                                         (net_in[net_in_off + flen - 1] << 8));
                            if (SimCrc16(&net_in[net_in_off + 2], 6u + plen) == rx_crc &&
                                (uint32_t)(rand() % 100) < g_drop_data_pct) {
                                net_in_off += (int)flen;
                                byte_budget -= 1.0;
                                continue;
                            }
                        }
                    }
                }
                HwPushByte(net_in[net_in_off++]);
                if (net_in_off >= net_in_len) {
                    net_in_off = 0;
                    net_in_len = 0;
                    break;
                }
            }
        }

        LeaveCriticalSection(&g_uart_cs);

        /* 3. accept 新连接 (非临界区) */
        if (g_client == INVALID_SOCKET) {
            fd_set rfds;
            struct timeval tv = {0, 0};
            FD_ZERO(&rfds);
            FD_SET(g_listen_sock, &rfds);
            if (select(0, &rfds, NULL, NULL, &tv) > 0) {
                SOCKET c = accept(g_listen_sock, NULL, NULL);
                if (c != INVALID_SOCKET) {
                    u_long nb = 1;
                    int one = 1;
                    ioctlsocket(c, FIONBIO, &nb);
                    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
                    EnterCriticalSection(&g_uart_cs);
                    g_client = c;
                    net_in_len = net_in_off = 0;
                    s_tx_tail = s_tx_head;
                    LeaveCriticalSection(&g_uart_cs);
                }
            }
        }
    }
    return 0;
}

/* ---------------- Flash / CRC ---------------- */
void FLASH_Unlock(void) { g_flash_unlocked = 1; }
void FLASH_Lock(void)   { g_flash_unlocked = 0; }
void FLASH_ClearFlag(uint32_t flags) { (void)flags; }

static uint32_t SectorBaseAndSize(uint32_t sec, uint32_t *size)
{
    switch (sec) {
    case FLASH_Sector_0: *size = 0x4000; return 0x08000000u;
    case FLASH_Sector_1: *size = 0x4000; return 0x08004000u;
    case FLASH_Sector_2: *size = 0x4000; return 0x08008000u;
    case FLASH_Sector_3: *size = 0x4000; return 0x0800C000u;
    case FLASH_Sector_4: *size = 0x10000; return 0x08010000u;
    case FLASH_Sector_5: *size = 0x20000; return 0x08020000u;
    case FLASH_Sector_6: *size = 0x20000; return 0x08040000u;
    case FLASH_Sector_7: *size = 0x20000; return 0x08060000u;
    default: *size = 0; return 0;
    }
}

/* --cut erase:5:1 或 write:0x08004000:2, 在第 N 次匹配操作完成后切断。 */
static char cut_op[16];
static unsigned cut_count;
static unsigned cut_target;

static void PowerCut(const char *op, uint32_t target)
{
    if (cut_count && cut_target == target && strcmp(op, cut_op) == 0 && --cut_count == 0) {
        FlushViewOfFile(g_flash, FLASH_MAP_SIZE);
        ExitProcess(77);
    }
}

FLASH_Status FLASH_EraseSector(uint32_t sector, uint8_t range)
{
    uint32_t size = 0;
    uint32_t base = SectorBaseAndSize(sector, &size);
    DWORD ticks;
    (void)range;
    if (!g_flash_unlocked || size == 0)
        return FLASH_ERROR_OPERATION;

    /* 擦除耗时约为真机 1/4, 主线程 Sleep 期间 DMA 硬件线程照常接收 */
    ticks = (size <= 0x4000) ? 40u : (size <= 0x10000 ? 120u : 220u);
    memset(g_flash + (base - FLASH_MAP_BASE), 0xFF, size);
    FlushInstructionCache(GetCurrentProcess(), (LPVOID)(uintptr_t)base, size);
    PowerCut("erase", sector / 8u);
    Sleep(ticks);
    return FLASH_COMPLETE;
}

FLASH_Status FLASH_ProgramWord(uint32_t address, uint32_t data)
{
    volatile uint32_t *dst = (volatile uint32_t *)address;
    uint32_t old = *dst;

    if (!g_flash_unlocked || address < 0x08000000u || address >= 0x08080000u)
        return FLASH_ERROR_OPERATION;
    if ((data & ~old) != 0)
        return FLASH_ERROR_PROGRAM;

    *dst = data;
    PowerCut("write", address);
    return FLASH_COMPLETE;
}

void Crc32_Init(void) { g_crc_acc = 0xFFFFFFFFu; }
void Crc32_Reset(void) { g_crc_acc = 0xFFFFFFFFu; }
uint32_t Crc32_Result(void) { return g_crc_acc; }

void Crc32_Accumulate(uint32_t word)
{
    uint32_t crc = g_crc_acc ^ word;
    int i;
    for (i = 0; i < 32; i++) {
        if (crc & 0x80000000u) crc = (crc << 1) ^ 0x04C11DB7u;
        else crc <<= 1;
    }
    g_crc_acc = crc;
}

/* ---------------- SysTick / LED / KEY ---------------- */
void Systick_Init(void) {}
uint32_t Systick_GetTick(void) { return g_now_ms; }
void Systick_DelayMs(uint32_t ms) {
    uint32_t start = g_now_ms;
    while ((g_now_ms - start) < ms) Sleep(1);
}

void Led_Init(void) {}
void Led_Set(led_state_t s) { (void)s; }
void Led_Toggle(void) {}
void Led_Tick(void) {}

void Key_Init(void) {}
uint8_t Key_Read(void) { return (uint8_t)g_key_held; }
uint8_t Key_GetEvent(void) { return 0; }
void Key_Tick(void) {}

/* ---------------- USART (供 main.c / boot.c 调用) ---------------- */
void __disable_irq(void) {}
void __enable_irq(void) {}
void __DSB(void) {}
void __set_MSP(uint32_t top) { (void)top; }
void __set_CONTROL(uint32_t ctrl) { (void)ctrl; }
void GPIO_DeInit(void *GPIOx) { (void)GPIOx; }
void RCC_DeInit(void) {}

void Usart_Init(void) { g_baud = 115200; }
void Usart_DeInit(void) {}

void Usart_Putc(uint8_t ch)
{
    EnterCriticalSection(&g_uart_cs);
    if (s_tx_head - s_tx_tail < UART_TX_CAP) {
        s_tx_buf[s_tx_head % UART_TX_CAP] = ch;
        s_tx_head++;
    }
    LeaveCriticalSection(&g_uart_cs);
}

int Sim_Printf(const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    int n, i;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    fputs(tmp, stderr);
    fflush(stderr);
    if (n > (int)sizeof(tmp)) n = (int)sizeof(tmp);
    for (i = 0; i < n; i++) Usart_Putc((uint8_t)tmp[i]);
    return n;
}

uint8_t Usart_ReadByte(uint8_t *byte)
{
    uint8_t ok = 1;
    /* 主线程在帧处理之间采样，避免状态探测与固件争用 CRC32 累加器。 */
    PollTestState();
    EnterCriticalSection(&g_uart_cs);
    if (s_q_count > 0) {
        *byte = s_rx_buf[s_q_rd];
        s_q_rd = (s_q_rd + 1) % UART_RX_CAP;
        s_q_count--;
        ok = 0;
    }
    LeaveCriticalSection(&g_uart_cs);
    return ok;
}

void Usart_FlushRx(void)
{
    EnterCriticalSection(&g_uart_cs);
    s_q_count = 0;
    s_q_rd = 0;
    g_rx_ovf = 0;
    LeaveCriticalSection(&g_uart_cs);
}

uint8_t Usart_TakeRxOverflow(void)
{
    uint8_t v = (uint8_t)g_rx_ovf;
    g_rx_ovf = 0;
    return v;
}

void Usart_WaitTxIdle(void)
{
    uint32_t start = g_now_ms;
    while (s_tx_tail != s_tx_head && (g_now_ms - start) < 1000u)
        Sleep(1);
    Sleep(2);
}

void Usart_SetBaudrate(uint32_t baud)
{
    Usart_WaitTxIdle();
    g_baud = baud;
    Usart_FlushRx();
}

/* ---------------- 复位与 APP 跳转 ---------------- */


void NVIC_SystemReset(void)
{
    Usart_WaitTxIdle();
    if (g_context == 2)
        longjmp(g_app_jmp, 1);
    longjmp(g_bl_jmp, 1);
}

/* 写状态文件供测试脚本核对 */
static void WriteStateFile(void)
{
    FILE *f;
    fw_meta_t m;
    uint8_t has_meta;
    memset(&m, 0, sizeof(m));
    has_meta = Flash_LoadMeta(&m);
    uint8_t app_ok = Flash_IsAppValid();
    uint8_t bk_ok = Flash_IsBackupValid();

    if (!g_state_file) return;
    f = fopen(g_state_file, "w");
    if (!f) return;
    fprintf(f,
        "context=%d\n"
        "app_valid=%d\n"
        "app_ver=%u.%u\n"
        "app_size=%u\n"
        "backup_valid=%d\n"
        "fault=%u\n"
        "baud=%u\n",
        g_context, app_ok, m.manifest.version >> 8, m.manifest.version & 0xFF,
        has_meta ? m.manifest.size : 0, bk_ok, RTC->BKP4R, g_baud);
    fclose(f);
}

/* boot.c 跳转前 __ISB() 钩入 */
static volatile uint32_t g_app_ret_ms = 0;

void Sim_EnterAppMode(void)
{
    g_context = 2;
    longjmp(g_bl_jmp, 2);
}

/* APP 运行模拟包装: 调用真实的 app/src/main.c, 由它自己的循环处理 UBPENTER 与健康上报 */
int AppMainEntry(void);

int main(int argc, char **argv)
{
    int port = 0, clean = 0, i;
    const char *flash_path = NULL;
    HANDLE hf, hm;
    WSADATA wsa;
    struct sockaddr_in addr;

    for (i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--flash") == 0 && i + 1 < argc) flash_path = argv[++i];
        else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) g_state_file = argv[++i];
        else if (strcmp(argv[i], "--ctrl") == 0 && i + 1 < argc) g_ctrl_path = argv[++i];
        else if (strcmp(argv[i], "--key") == 0) g_key_held = 1;
        else if (strcmp(argv[i], "--cut") == 0 && i + 1 < argc) {
            int target;
            if (sscanf(argv[++i], "%15[^:]:%i:%u", cut_op, &target, &cut_count) != 3 ||
                target < 0 || cut_count == 0)
                return 2;
            cut_target = (unsigned)target;
            if (strcmp(cut_op, "erase") != 0 && strcmp(cut_op, "write") != 0)
                return 2;
        }
        else if (strcmp(argv[i], "--clean") == 0) clean = 1;
    }
    if (!port || !flash_path) {
        fprintf(stderr, "usage: bl_sim --port P --flash F [--clean] [--state S] [--ctrl C]\n");
        return 2;
    }

    InitializeCriticalSection(&g_uart_cs);

    if (clean) DeleteFileA(flash_path);
    {
        LARGE_INTEGER sz;
        DWORD file_size_low = 0;
        hf = CreateFileA(flash_path, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
        file_size_low = GetFileSize(hf, NULL);
        sz.QuadPart = FLASH_MAP_SIZE;
        SetFilePointerEx(hf, sz, NULL, FILE_BEGIN);
        SetEndOfFile(hf);
        hm = CreateFileMappingA(hf, NULL, PAGE_READWRITE, 0, FLASH_MAP_SIZE, NULL);
        g_flash = (uint8_t *)MapViewOfFileEx(hm, FILE_MAP_ALL_ACCESS, 0, 0, FLASH_MAP_SIZE, (LPVOID)FLASH_MAP_BASE);
        if (!g_flash) { fprintf(stderr, "map failed %lu\n", GetLastError()); return 1; }
        if (clean || file_size_low < FLASH_MAP_SIZE) {
            memset(g_flash, 0xFF, FLASH_MAP_SIZE);
            FlushViewOfFile(g_flash, FLASH_MAP_SIZE);
        }
    }

    WSAStartup(MAKEWORD(2, 2), &wsa);
    g_listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    {
        int one = 1;
        setsockopt(g_listen_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(g_listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(g_listen_sock, 4) != 0)
    {
        fprintf(stderr, "bind/listen failed on port %d\n", port);
        return 1;
    }

    srand(12345);
    _beginthreadex(NULL, 0, (unsigned (__stdcall *)(void *))HardwareThread, NULL, 0, NULL);

    /* 仿真主循环:
     * BL main 是 while(1) 死循环; 复位通过 NVIC_SystemReset longjmp(g_bl_jmp, 1)。
     * 跳转 APP 通过 Sim_EnterAppMode longjmp(g_bl_jmp, 2) 进入 APP main。
     * APP main 若请求软复位, NVIC_SystemReset 里根据 g_context 决定跳回哪个 jmp。
     */
    for (;;)
    {
        int jv = setjmp(g_bl_jmp);
        if (jv == 1) {
            /* MCU 软复位: 外设与主栈全部重来 */
            g_context = 0;
            g_now_ms = 0;
            Usart_Init();
            Usart_FlushRx();
            jv = 0;
        }
        if (jv == 2) {
            /* 进入 APP */
            Usart_FlushRx();
            g_context = 2;
            /* 启动 APP main; APP 内的 NVIC_SystemReset 会 longjmp(g_app_jmp, 1) */
            {
                int aj = setjmp(g_app_jmp);
                if (aj == 1) {
                    /* APP 请求软复位: 重新走完整上电流程 */
                    g_context = 0;
                    g_now_ms = 0;
                    Usart_Init();
                    Usart_FlushRx();
                    continue;
                }
                AppMainEntry();
                continue;
            }
        }

        g_context = 1;
        BlMainEntry();
        /* 不应到达 */
        return 0;
    }
}
