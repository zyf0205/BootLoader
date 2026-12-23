#ifndef __FLASH_CONFIG_H
#define __FLASH_CONFIG_H

/* ================================================================== *
 * Flash 分区表 - STM32F411CEU6 (512KB Flash / 128KB SRAM)
 *
 *  +----------------+----------+----------+----------------------+
 *  | 区域           | 地址      | 大小     | 用途                 |
 *  +----------------+----------+----------+----------------------+
 *  | Bootloader     | 0x08000000|  16KB    | Sector 0, 只读      |
 *  | Metadata       | 0x08004000|  16KB    | Sector 1, 前8KB生效  |
 *  |                |          |          | 元数据/后8KB备份元数据 |
 *  | APP            | 0x08008000|  224KB   | Sector 2-5, 运行槽   |
 *  | Backup         | 0x08040000|  256KB   | Sector 6-7, 备份镜像 |
 *  +----------------+----------+----------+----------------------+
 *
 * Sector 1 前半区 (0x08004000) 与后半区 (0x08006000) 各自是一个 26 槽
 * 追加日志 (每槽 304B, 含作废墓碑记录), 互不擦除对方。备份镜像放在
 * Sector 6-7, 元数据放在 Sector 1 后半区, 即使备份大于 224KB 也不冲突。
 * APP 地址/大小以 boot_api.h 契约为准。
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

/* ---- Metadata (Sector 1: 前 8KB 生效元数据, 后 8KB 备份元数据) ---- */
#define META_ADDR           0x08004000
#define BACKUP_META_ADDR    0x08006000

/* ---- Backup (Sector 6-7, 纯镜像区) ---- */
#define BACKUP_ADDR         0x08040000
#define BACKUP_SIZE         0x40000     /* 256KB */

/* ---- 串口接收缓冲 ---- */
#define USART_RX_BUF_SIZE   8192        /* DMA 环形缓冲, 支撑 4KB 滑动窗口 */

#endif /* __FLASH_CONFIG_H */
