"""UBP 协议帧编解码与状态码定义 (与 bootloader ubp.h 对应)。"""

import struct

UBP_VERSION = 0x01

REQ_SOF0 = 0x55
REQ_SOF1 = 0x42
RSP_SOF0 = 0xAA
RSP_SOF1 = 0x55

HDR_SIZE = 8
CRC_SIZE = 2
MAX_PAYLOAD = 1024

# 命令字
CMD_PING = 0x01
CMD_BEGIN = 0x02
CMD_DATA = 0x03
CMD_END = 0x04
CMD_REBOOT = 0x05
CMD_ROLLBACK = 0x06
CMD_SET_BAUD = 0x07
CMD_ABORT = 0x08

# 状态码
ST_OK = 0x00
ST_BAD_CRC = 0x01
ST_BAD_CMD = 0x02
ST_BAD_PARAM = 0x03
ST_BAD_STATE = 0x04
ST_BAD_MANIFEST = 0x05
ST_BAD_SIG = 0x06
ST_DOWNGRADE = 0x07
ST_BACKUP_FAIL = 0x08
ST_ERASE_FAIL = 0x09
ST_WRITE_FAIL = 0x0A
ST_HASH_FAIL = 0x0B
ST_NO_BACKUP = 0x0C
ST_META_FAIL = 0x0D

BEGIN_FLAG_DOWNGRADE = 0x0001

# APP 串口唤醒序列 (见 boot_api.h BOOT_WAKEUP_SEQ)
WAKEUP_SEQ = b"UBPENTER"

STATUS_NAMES = {
    ST_OK: "OK",
    ST_BAD_CRC: "CRC 校验失败",
    ST_BAD_CMD: "未知命令",
    ST_BAD_PARAM: "参数非法",
    ST_BAD_STATE: "当前状态不允许该命令",
    ST_BAD_MANIFEST: "固件清单非法 (manifest)",
    ST_BAD_SIG: "RSA 签名验签失败",
    ST_DOWNGRADE: "拒绝降级 (固件版本低于已安装版本)",
    ST_BACKUP_FAIL: "备份当前固件失败",
    ST_ERASE_FAIL: "擦除 APP 扇区失败",
    ST_WRITE_FAIL: "写入 Flash 失败",
    ST_HASH_FAIL: "固件 SHA-256 摘要不符",
    ST_NO_BACKUP: "无有效备份镜像",
    ST_META_FAIL: "写入元数据失败",
}


def status_text(code):
    return STATUS_NAMES.get(code, "未知状态码 0x%02X" % code)


def _build_crc_table():
    table = []
    for i in range(256):
        crc = i << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
        table.append(crc)
    return tuple(table)


_CRC_TABLE = _build_crc_table()


def crc16(data, crc=0xFFFF):
    tbl = _CRC_TABLE
    for b in data:
        crc = ((crc << 8) & 0xFFFF) ^ tbl[((crc >> 8) ^ b) & 0xFF]
    return crc


def pack_request(cmd, seq, payload=b""):
    if len(payload) > MAX_PAYLOAD:
        raise ValueError("payload 超过 %d 字节" % MAX_PAYLOAD)
    hdr = struct.pack("<BBBBHH", REQ_SOF0, REQ_SOF1, UBP_VERSION, cmd, seq & 0xFFFF, len(payload))
    body = hdr[2:] + payload
    return hdr + payload + struct.pack("<H", crc16(body))


class ResponseParser:
    """增量解析设备响应帧 (自动跳过日志文本与噪声字节)。"""

    def __init__(self):
        self.buf = bytearray()

    def reset(self):
        self.buf.clear()

    def feed(self, data):
        """返回解析出的响应列表 [(cmd, status, seq, payload), ...]。"""
        out = []
        self.buf.extend(data)
        while True:
            # 找帧头 AA 55
            idx = self.buf.find(bytes([RSP_SOF0, RSP_SOF1]))
            if idx < 0:
                # 保留末尾可能的 0xAA
                if len(self.buf) > 0 and self.buf[-1] == RSP_SOF0:
                    self.buf[:] = b"\xaa"
                else:
                    self.buf.clear()
                break
            if idx > 0:
                del self.buf[:idx]
            if len(self.buf) < HDR_SIZE:
                break

            _s0, _s1, cmd, status, seq, length = struct.unpack("<BBBBHH", self.buf[:HDR_SIZE])
            if length > MAX_PAYLOAD:
                # 伪帧头, 丢掉首字节继续找
                del self.buf[0]
                continue

            total = HDR_SIZE + length + CRC_SIZE
            if len(self.buf) < total:
                break

            body = bytes(self.buf[2:HDR_SIZE + length])
            rx_crc = struct.unpack("<H", self.buf[HDR_SIZE + length:total])[0]
            if crc16(body) != rx_crc:
                # 损坏的长度字段可能跨过下一帧的帧头。
                del self.buf[0]
                continue
            del self.buf[:total]

            payload = body[6:]
            out.append((cmd, status, seq, payload))
        return out
