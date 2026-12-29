"""无硬件、无串口依赖的 UBP 客户端边界测试。"""
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from ubp import crypto, protocol as p
from ubp.client import BootClient, BootError

START = crypto.HEADER_SIZE


class ClientTests(unittest.TestCase):
    def setUp(self):
        self.client = BootClient("mock", log=None)
        self.client.ser = Mock()
        self.client._pump = Mock()

    def test_window(self):
        for window in (1024, 2049, 4096):
            with self.subTest(window=window):
                pending = []
                ack = START

                def write(frame):
                    offset, = struct.unpack_from("<I", frame, 8)
                    end = offset + len(frame) - 14
                    self.assertEqual(offset, pending[-1] if pending else ack)
                    self.assertLessEqual(end - ack, window)
                    pending.append(end)

                def pump(_):
                    nonlocal ack
                    if pending:
                        ack = pending.pop(0)
                        self.client._rxq.append((p.CMD_DATA, p.ST_OK, 0, struct.pack("<I", ack)))

                self.client.ser.write.side_effect = write
                self.client._pump.side_effect = pump
                self.client._stream_data(bytes(10301), START, window, 1020)
                self.assertEqual(ack, 10301)

    def test_empty_error_response(self):
        self.client._rxq.append((p.CMD_DATA, p.ST_BAD_STATE, 0, b""))
        with self.assertRaisesRegex(BootError, p.status_text(p.ST_BAD_STATE)):
            self.client._stream_data(bytes(700), START, 1024, 512)
        self.client.ser.write.assert_not_called()

    def test_invalid_ack(self):
        for off in (START - 4, START + 1, 1024):
            self.client._rxq.append((p.CMD_DATA, p.ST_OK, 0, struct.pack("<I", off)))
            with self.assertRaisesRegex(BootError, "偏移"):
                self.client._stream_data(bytes(2048), START, 1024, 512)

    def test_crc_without_offset(self):
        calls = []

        def send(frame):
            calls.append(frame)
            if len(calls) == 1:
                self.client._rxq.append((p.CMD_DATA, p.ST_BAD_CRC, 1, b""))
            else:
                self.client._rxq.append((p.CMD_DATA, p.ST_OK, 2, struct.pack("<I", 700)))

        self.client.ser.write.side_effect = send
        self.client._stream_data(bytes(700), START, 1024, 512)
        self.assertEqual(len(calls), 2)
        self.assertEqual(calls[0][8:-2], calls[1][8:-2])

    def test_parser_resync(self):
        body = struct.pack("<BBHH", p.CMD_END, p.ST_OK, 8, 0)
        frame = b"\xaa\x55" + body + struct.pack("<H", p.crc16(body))
        parser = p.ResponseParser()
        # 前帧缺少 CRC，紧接着下一帧的同步字。
        self.assertEqual(parser.feed(b"log" + frame[:-2] + frame[:1]), [])
        self.assertEqual(parser.feed(frame[1:]), [(p.CMD_END, p.ST_OK, 8, b"")])

    def test_missing_boot_log(self):
        self.client._logbuf.extend(b"APP v1.6 verified. Jumping...\nWaiting for UBP")
        with self.assertRaisesRegex(BootError, "未确认 APP 启动"):
            self.client._confirm_boot("固件已提交", 1)

    def test_info_preserves_session(self):
        self.client.try_ping_bl = Mock(return_value=None)
        self.client.enter_bootloader = Mock(return_value=Mock(in_session=True))
        self.client.raw_request = Mock()
        self.client.query_info()
        self.client.raw_request.assert_not_called()

    def test_vectors(self):
        crypto.check_app_vectors(struct.pack("<IIH", 0x20020000, 0x08008009, 0))
        for stack, reset in ((0x20000001, 0x08008009), (0x20020000, 0x080001B5),
                             (0x20020000, 0x08008008), (0x20020000, 0x0800800B)):
            with self.assertRaises(ValueError):
                crypto.check_app_vectors(struct.pack("<IIH", stack, reset, 0))


if __name__ == "__main__":
    unittest.main()
