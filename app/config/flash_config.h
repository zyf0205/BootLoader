#ifndef __FLASH_CONFIG_H
#define __FLASH_CONFIG_H

#include "boot_api.h"

/* ================================================================== *
 * APP 分区配置
 * APP 区定义以 modules/bootapi/boot_api.h 契约为准,
 * 本文件提供工程内使用的别名。
 * ================================================================== */

#define APP_ADDR   BOOT_APP_BASE_ADDR   /* 0x08008000, 与链接脚本一致 */
#define APP_SIZE   BOOT_APP_MAX_SIZE    /* 224KB */

/* 串口驱动 RX 环形缓冲大小 (演示 APP 仅用 TX, 与 Bootloader 驱动共用实现) */
#define USART_RX_BUF_SIZE   2048

#endif /* __FLASH_CONFIG_H */
