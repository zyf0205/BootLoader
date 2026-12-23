#ifndef __BOOT_CONFIG_H
#define __BOOT_CONFIG_H

/* ================================================================== *
 * Bootloader 行为配置
 * ================================================================== */

/* 复位阶段持续按住升级按键的判定时间 */
#define BOOT_KEY_HOLD_MS        100

/* 升级成功后受控复位前的等待时间 (让上位机看到结果并准备重连) */
#define BOOT_JUMP_DELAY_MS      600

/* 升级完成后的受控复位标志 (RTC BKP3R, 复位后跳过按键检测一次) */
#define BOOT_POST_UPDATE_MAGIC  0x504F5354  /* "POST" */

/* 连续内核异常复位达到该次数后, 不再自动跳 APP: 有有效备份镜像时
 * 自动回滚到上一版固件, 无备份时停在升级模式等待修复。计数存 RTC
 * BKP4R, 由升级成功提交与 APP 的 Boot_ReportHealthy() 清零 */
#define BOOT_FAULT_LIMIT        3

/* 默认通信波特率 (所有模式回退的安全值) */
#define BOOT_DEFAULT_BAUD       115200u

/* 升级会话空闲超时 (ms): 数据阶段超过该时间无任何字节则中止并回滚 */
#define BOOT_SESSION_TIMEOUT_MS 15000u

/* 切高波特率后的保护窗口 (ms): 窗口内未收到新波特率下的合法帧自动退回默认波特率 */
#define BOOT_BAUD_FALLBACK_MS   3000u

#endif /* __BOOT_CONFIG_H */
