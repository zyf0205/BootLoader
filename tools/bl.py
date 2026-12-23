#!/usr/bin/env python3
"""从源码运行与 bl 命令相同的 CLI。"""

from ubp.cli import main

if __name__ == "__main__":
    raise SystemExit(main(prog="python tools/bl.py"))
