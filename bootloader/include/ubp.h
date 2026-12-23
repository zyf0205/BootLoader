#ifndef __UBP_H
#define __UBP_H

/* ================================================================== *
 * UBP (UART Boot Protocol) v1 - 自定义串口升级协议帧层
 *
 * 请求帧 (上位机 -> 设备, 小端):
 *   [0]=0x55 'U'  [1]=0x42 'B'  [2]=VER(0x01)  [3]=CMD
 *   [4..5]=SEQ(u16)  [6..7]=LEN(u16)  [8..8+LEN-1]=PAYLOAD  [末2B]=CRC16
 * 响应帧 (设备 -> 上位机, 小端):
 *   [0]=0xAA      [1]=0x55      [2]=CMD        [3]=STATUS
 *   [4..5]=SEQ(u16)  [6..7]=LEN(u16)  [8..8+LEN-1]=PAYLOAD  [末2B]=CRC16
 * CRC16-CCITT-FALSE: 覆盖偏移 [2, 8+LEN) 共 6+LEN 字节。
 *
 * 本文件与 ubp.c 不含硬件依赖, 可在主机直接编译测试。
 * ================================================================== */

#include <stdint.h>

#define UBP_VERSION             0x01u
#define UBP_REQ_SOF0            0x55u
#define UBP_REQ_SOF1            0x42u
#define UBP_RSP_SOF0            0xAAu
#define UBP_RSP_SOF1            0x55u
#define UBP_HDR_SIZE            8u
#define UBP_CRC_SIZE            2u
#define UBP_MAX_PAYLOAD         1024u
#define UBP_MAX_FRAME           (UBP_HDR_SIZE + UBP_MAX_PAYLOAD + UBP_CRC_SIZE)

/* 命令字 */
#define UBP_CMD_PING            0x01u   /* 查询设备/BL 信息 */
#define UBP_CMD_BEGIN           0x02u   /* 开始(或续传)固件会话, 携带 300B 签名包头 */
#define UBP_CMD_DATA            0x03u   /* 固件数据帧: offset(u32) + data */
#define UBP_CMD_END             0x04u   /* 传输结束: 核对 SHA-256 并提交元数据 */
#define UBP_CMD_REBOOT          0x05u   /* 立即系统复位 (从 BL 复位后按启动策略跳 APP) */
#define UBP_CMD_ROLLBACK        0x06u   /* 从备份区恢复上一版固件并复位 */
#define UBP_CMD_SET_BAUD        0x07u   /* 切换波特率 (3s 内未收到合法帧自动回退 115200) */
#define UBP_CMD_ABORT           0x08u   /* 中止当前传输 (已进入擦写阶段则恢复备份) */

/* 状态码 */
#define UBP_ST_OK               0x00u
#define UBP_ST_BAD_CRC          0x01u
#define UBP_ST_BAD_CMD          0x02u
#define UBP_ST_BAD_PARAM        0x03u
#define UBP_ST_BAD_STATE        0x04u
#define UBP_ST_BAD_MANIFEST     0x05u
#define UBP_ST_BAD_SIG          0x06u
#define UBP_ST_DOWNGRADE        0x07u
#define UBP_ST_BACKUP_FAIL      0x08u
#define UBP_ST_ERASE_FAIL       0x09u
#define UBP_ST_WRITE_FAIL       0x0Au
#define UBP_ST_HASH_FAIL        0x0Bu
#define UBP_ST_NO_BACKUP        0x0Cu
#define UBP_ST_META_FAIL        0x0Du

/* BEGIN 参数标志位 */
#define UBP_BEGIN_FLAG_DOWNGRADE 0x0001u /* 允许安装低于当前版本的签名固件 */

/* 流式帧解析器: 单上下文 (仅主循环调用) */
typedef struct {
    uint8_t  buf[UBP_MAX_FRAME];
    uint16_t pos;        /* 已收字节数 (含 8B 头) */
    uint16_t expect;     /* 期望帧总长 (含 CRC, 不含已读满则未确定时为 0) */
    uint16_t len;        /* 当前帧 payload 长度 */
} ubp_parser_t;

typedef struct {
    uint8_t         cmd;
    uint8_t         status; /* 仅解析响应帧时使用; 请求帧中该字节是 CMD 本身 */
    uint16_t        seq;
    uint16_t        len;
    const uint8_t  *payload;
} ubp_frame_t;

void ubp_parser_reset(ubp_parser_t *p);

/* 喂入一个字节:
 *  返回  1: 收到完整且 CRC 正确的请求帧 (frame->payload 指向内部缓冲, 下次 feed 前有效)
 *  返回 -1: 收到完整帧但 CRC 错误 (frame 中 cmd/seq 仍有效, 可回 BAD_CRC)
 *  返回  0: 帧未收齐或噪声字节 */
int ubp_parser_feed(ubp_parser_t *p, uint8_t byte, ubp_frame_t *frame);

/* 打包响应帧到 out (长度须 >= UBP_HDR_SIZE + len + UBP_CRC_SIZE), 返回总字节数 */
uint16_t ubp_pack_response(uint8_t *out, uint8_t cmd, uint8_t status,
                           uint16_t seq, const uint8_t *payload, uint16_t len);

#endif /* __UBP_H */
