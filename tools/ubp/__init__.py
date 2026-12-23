"""UBP (UART Boot Protocol) 上位机工具包。

模块划分:
    crypto    - RSA-2048 签名/验签、密钥生成、签名包打包解析 (纯标准库)
    protocol  - UBP 帧打包/解析、CRC16-CCITT-FALSE
    client    - 串口客户端: 自动进 BL、波特率协商、滑动窗口传输、断点续传、回滚
    cli       - 命令行入口 (也可通过 tools/bl.py 调用)
"""
