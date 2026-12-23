#ifndef __UPDATER_H
#define __UPDATER_H

#include "stm32f4xx.h"

/* ================================================================== *
 * UBP 升级会话状态机 (主循环单上下文驱动)
 *
 *  IDLE --(BEGIN 验签/备份/擦除通过)--> RECV --(END 摘要+提交通过)--> DONE -> 延时复位
 *    ^                                   |
 *    +----(失败/超时/中止: 有备份先恢复)--+
 * ================================================================== */

void Updater_Init(void);

/* 初始化空闲会话状态并清空串口接收缓冲; init_baud 非默认波特率时启用回退保护 */
void Updater_Begin(uint32_t init_baud);

/* 主循环周期调用: 读取串口 -> 解析 UBP 帧 -> 分发命令 -> 处理超时 */
void Updater_Process(void);

#endif /* __UPDATER_H */
