#ifndef __BOOT_H
#define __BOOT_H

#include "stm32f4xx.h"

/* ================================================================== *
 * 启动决策: 决定进入升级模式还是跳转 APP
 * ================================================================== */

/* 读取并清除 APP 的一次性升级请求 */
uint8_t Boot_TakeAppRequest(void);

/* 读取并清除 APP 重入时指定的初始波特率 (无请求或非法时返回 0) */
uint32_t Boot_TakeInitialBaud(void);

/* 检测启动阶段是否持续按住升级按键 */
uint8_t Boot_IsUpdateKeyHeld(void);

/* 消费升级完成后的受控复位标志 */
uint8_t Boot_TakePostUpdate(void);

/* 标记升级完成并执行系统复位 (不返回) */
void Boot_ResetAfterUpdate(void);

/* 跳转到 APP (APP 无效时返回) */
void Boot_JumpToApp(void);

/* ---- 内核异常复位循环保护 (RTC BKP4R) ---- */

/* 查询连续内核异常复位次数 (不清零) */
uint32_t Boot_PeekFaultResets(void);

/* 内核异常处理中记录一次复位 (计数封顶 0xFFFF, 防溢出) */
void Boot_RecordFaultReset(void);

/* 升级成功后清零计数。不要在跳转前调用: 崩溃循环的 APP 会每次重新
 * 获得清零。APP 侧由 boot_api.h 的 Boot_ReportHealthy() 在稳定运行后清零 */
void Boot_ClearFaultResets(void);

/* 尝试从备份区恢复旧固件: 成功则清零 Fault 计数、失效备份并系统复位
 * (不返回); 无有效备份或恢复失败返回 0 */
uint8_t Boot_RestoreBackupAndReset(void);

#endif /* __BOOT_H */
