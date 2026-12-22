#ifndef __FLASH_CONFIG_H
#define __FLASH_CONFIG_H

/* ================================================================== *
 * Flash 分区表 - STM32F411CEU6 (512KB Flash / 128KB SRAM)
 *
 *  +----------------+----------+----------+----------------------+
 *  | 区域           | 地址      | 大小     | 用途                 |
 *  +----------------+----------+----------+----------------------+
 *  | Bootloader     | 0x08000000|  16KB    | Sector 0, 只读      |
 *  | Metadata       | 0x08004000|  16KB    | Sector 1, 生效固件元数据 |
 *  | APP            | 0x08008000|  224KB   | Sector 2-5, 运行槽   |
 *  | Backup         | 0x08040000|  256KB   | Sector 6-7, 备份镜像 |
 *  |                |          |          | (前 224KB) + 备份元数据 |
 *  +----------------+----------+----------+----------------------+
 *
 * 备份元数据位于 Backup 区尾部 0x08078000 (留 32KB 余量), 与镜像
 * 不重叠。APP 地址/大小以 boot_api.h 契约为准, 修改分区时两个工程
 * 必须同步更新链接配置。
 * ================================================================== */

#include "stm32f4xx.h"
#include "boot_api.h"

/* ---- SRAM 范围 (用于 MSP 校验) ---- */
#define SRAM_BASE_ADDR      0x20000000
#define SRAM_SIZE           0x20000     /* 128KB */

/* ---- APP (Sector 2-5, 以 boot_api.h 契约为准) ---- */
#define APP_ADDR            BOOT_APP_BASE_ADDR
#define APP_SIZE            BOOT_APP_MAX_SIZE
#define APP_END_ADDR        (APP_ADDR + APP_SIZE)

/* ---- Metadata (Sector 1) ---- */
#define META_ADDR           0x08004000

/* ---- Backup (Sector 6-7) ---- */
#define BACKUP_ADDR         0x08040000
#define BACKUP_SIZE         0x40000     /* 256KB */
#define BACKUP_META_ADDR    0x08078000  /* Backup 区尾部, 与镜像不重叠 */

/* ---- 串口接收缓冲 ---- */
#define USART_RX_BUF_SIZE   2048        /* DMA 环形缓冲, 为主循环阻塞操作留余量 */

#endif /* __FLASH_CONFIG_H */
