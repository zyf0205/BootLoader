#!/usr/bin/env python3
"""STM32F411 UBP Bootloader 上位机 CLI。

用法:
    python tools/bl.py --help
    python tools/bl.py sign App.bin --version 1.0
    python tools/bl.py upgrade COM3 App.signed.bin --baud 921600

依赖:
    - 纯串口协议通信与签名算法仅需 pyserial (pip install pyserial), 其余用标准库。
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from ubp.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
