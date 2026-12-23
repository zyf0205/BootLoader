# STM32F411 安全启动 Bootloader

面向 STM32F411CEU6 的串口 Bootloader：使用自定义二进制升级协议 **UBP**（UART Boot Protocol）接收**签名固件包**（SHA-256 摘要 + RSA-2048 签名），验签后写入 APP 分区、提交元数据并跳转运行。支持主备镜像备份与自动回滚：升级失败或新固件连续异常复位时，自动恢复上一版固件。配套 Python 上位机 `tools/bl.py` 提供签名、验签、免按键升级、状态查询、回滚和串口监听。

> Secure UART bootloader for STM32F411CEU6 using the custom windowed UBP protocol, with SHA-256 + RSA-2048 verification, power-fail-safe append-only metadata, automatic backup rollback, and a Python CLI.

## 关键事实

| 项 | 配置 |
|---|---|
| MCU | STM32F411CEU6，512 KB Flash，128 KB SRAM |
| 时钟 | 12 MHz HSE → PLL(M=12, N=192, P=2) → 96 MHz（HSE 失败回退 16 MHz HSI） |
| 串口 | USART1，PA9/PA10，8N1，默认 115200，可在线切换到 921600 等高速波特率 |
| 升级协议 | UBP v1：二进制帧 + CRC16-CCITT，4 KB 滑动窗口累积确认，会话内断点续传 |
| 固件包 | `[manifest 44B][RSA-2048 签名 256B][APP 数据 N B]`（总长 `N + 300`） |
| 密码算法 | SHA-256（软件）+ RSA-2048 PKCS#1 v1.5 验签（公钥指数 65537） |
| 分区 | BL 16 KB / 元数据 16 KB（双半区追加日志）/ APP 224 KB / 备份镜像 256 KB |
| Bootloader 体积 | 13144 B / 16384 B 上限（ARM Compiler 5 `-O2` 口径，余量 3240 B） |
| 上位机 | `tools/bl.py`（Python 3 + pyserial；签名/密钥生成仅需标准库） |
| 构建 | Windows Keil MDK 或 VSCode + EIDE，均使用 ARM Compiler 5 |

## 架构

```mermaid
flowchart TD
    pc["Python 上位机 bl.py<br/>签名 / 唤醒 / 窗口传输"]

    subgraph BL["Bootloader (0x08000000, 16KB)"]
        boot["启动决策<br/>BootPolicy_Select"]
        rollback["异常循环保护<br/>自动回滚备份"]
        recv["升级模式<br/>UBP 会话: 验签 → 备份 → 按需擦除 → 窗口写入 → 提交"]
        jump["校验签名与镜像后跳转"]
    end

    subgraph AP["APP (0x08008000, 224KB)"]
        run["正常业务运行<br/>LED 心跳 + 版本日志"]
        reentry["串口 UBPENTER / 长按 PC13 1.5s<br/>Boot_RequestBootloader()"]
    end

    bk["Backup (0x08040000, 256KB)<br/>上一版有效镜像"]

    pc <-->|"USART1 PA9/PA10<br/>115200 握手, 协商至 921600"| recv
    boot -->|"APP 有效"| jump
    jump --> run
    boot -->|"APP 无效 / 升级键按住 /<br/>重入请求 / 连续异常复位"| recv
    run --> reentry
    reentry -->|"写 BKP 魔数 + 软复位"| boot
    recv -->|"升级前先备份当前有效 APP"| bk
    recv -->|"提交元数据成功, 600ms 后受控复位"| boot
    bk -->|"升级失败 / 新固件崩溃循环"| rollback
    rollback -->|"恢复并复位"| boot
```

分层：`src/` 内按职责划分——启动与业务编排（`main.c`、`boot.c`、`boot_policy.c`、`updater.c`）、升级协议（`ubp.c`、`crc16.c`）、硬件驱动（`usart.c`、`flash.c`、`crc32.c`）、板级模块（`led.c`、`key.c`、`systick.c`、`board.h`、`boot_api.h`）；`sha256.c`、`rsa_verify.c`、`fw_manifest.c`、`boot_pubkey.c` 为平台无关的纯算法层。

## 技术亮点

- **高效自定义协议 UBP**：单帧最多携带 1020 B 固件数据（仅 14 B 帧头与校验开销）；4 KB 滑动窗口连续发送、设备累积确认，无需逐包停等 ACK；支持 115200 进 BL 后在线协商到 921600（带 3 秒链路异常自动回退兜底）；同一 Bootloader 会话内掉线重连可从已确认偏移断点续传。
- **免按键一键升级**：APP 串口收到 8 字节 `"UBPENTER"` 即软复位进入 Bootloader（仓库 APP 已内置；业务 APP 调用 `Boot_RequestBootloader()` 亦可），上位机 `upgrade` 自动完成唤醒、切波特率、传输与启动确认。
- **安全启动与先验签后擦写**：升级包首 300 B 先验 RSA-2048 签名与防降级，通过后才备份、擦写 APP；每次启动都重新验签 + 校验向量表 + 重算 SHA-256。版本号来自已验签 manifest，改文件名无法绕过防降级。
- **双半区追加式元数据，掉电安全**：Sector 1 前 8 KB 存生效元数据、后 8 KB 存备份元数据，各自是 26 槽追加日志；日常更新与作废（墓碑记录）只写空闲槽、不擦扇区，`magic` 字最后写入作为提交点；读取只认最新一条已提交记录，绝不回退到更早旧槽。备份元数据独立存放使创建备份时无需擦元数据扇区。
- **自动回滚与按需擦除**：升级前自动备份当前有效 APP，按固件大小只擦需要的扇区；升级失败（摘要不符、写入失败、超时、主动 ABORT）或连续 3 次异常复位时自动从备份恢复上一版固件。
- **单上下文状态机与 DMA 接收**：SysTick 中断只做 LED/按键节拍，协议解析与会话全部在主循环串行执行；RX 使用 8 KB DMA 循环缓冲，带 DMA 回卷溢出检测，溢出后靠上位机窗口重传恢复。

## 目录

```text
BootLoader/
├── bootloader/              Bootloader 独立 Keil/EIDE 工程
│   ├── include/             工程头文件：配置、分区、驱动、模块、协议、验签
│   ├── src/                 工程源码：启动/升级、UBP、驱动、模块、SHA-256/RSA
│   ├── lib/cmsis/           Cortex-M4 CMSIS 头文件、启动文件、系统时钟
│   ├── lib/stdperiph/       实际使用的 STM32F4 StdPeriph 驱动子集
│   ├── .eide/               EIDE 工程配置
│   ├── bootloader.uvprojx   Keil 工程
│   └── bootloader.code-workspace
├── app/                     演示 APP 独立 Keil/EIDE 工程（与 bootloader 结构一致）
│   ├── include/             工程头文件：版本、分区、驱动、模块
│   ├── src/                 APP 源码（内置 UBPENTER 唤醒与长按重入）
│   ├── lib/                 CMSIS 与 StdPeriph 子集
│   ├── .eide/
│   ├── app.uvprojx
│   └── app.code-workspace
├── tools/
│   ├── bl.py                上位机 CLI 入口
│   └── ubp/                 UBP 客户端、协议编解码、RSA/SHA-256 签名实现
├── tests/host/              PC 端全链路仿真与端到端测试（直接编译真实固件源码）
├── keys/                    RSA-2048 密钥（仓库内为公开演示密钥）
├── docs/                    构建、设计、升级排错和测试文档
└── LICENSE
```

## 快速开始

依赖 Python 3 与 pyserial（`pip install pyserial`），USB 转串口接 PA9/PA10（交叉连接 TX/RX，共地）。

1. 用 VSCode + EIDE 打开 `bootloader/bootloader.code-workspace` 和 `app/app.code-workspace`，或用 Keil 分别打开两个子工程的 `.uvprojx`，构建后先用 ST-Link 把 Bootloader 烧录到 `0x08000000`。
2. 生成签名包并本地自检（不传 `--version` 时自动读取 `app/include/app_version.h`）：
   ```bash
   python tools/bl.py sign app/build/app/App.bin --version 1.0
   python tools/bl.py verify app/build/app/App.signed.bin
   ```
3. 一键升级（支持直接传裸 BIN 自动签名，也支持传签名包；自动唤醒进 BL 并切到 921600）：
   ```bash
   python tools/bl.py upgrade COM3 app/build/app/App.signed.bin
   # 或直接传裸 BIN 并指定版本:
   python tools/bl.py upgrade COM3 app/build/app/App.bin --version 1.1
   ```
4. 查询状态、手动回滚、重启：
   ```bash
   python tools/bl.py info COM3
   python tools/bl.py rollback COM3
   python tools/bl.py reboot COM3
   ```

进入升级模式的四种方式：运行 `bl.py` 自动发送 `"UBPENTER"` 唤醒（APP 已集成时）；上电/复位时按住 PC13 约 100 ms；APP 运行中长按 PC13 约 1.5 s（或业务代码调用 `Boot_RequestBootloader()`）；APP 无效时自动进入恢复模式。

## 设计取舍与已知局限

- **备份槽采用复制恢复，不是双地址直接启动**：APP 只有一套链接地址，不需要位置无关代码或 swap 状态机；代价是升级前多一次备份拷贝、回滚时多一次恢复拷贝。备份区 256 KB 用于纯镜像，备份元数据放在元数据扇区后半区。
- **备份回滚成功后会失效备份记录**：回滚是一次性恢复动作，恢复完成并复位后备份元数据被标记作废（避免异常计数下反复回滚），下一次升级时会重新备份当前有效 APP。正常升级提交后备份保留，可执行 `bl.py rollback` 回退。
- **会话内断点续传不跨复位**：`BEGIN` 续传依赖 Bootloader RAM 中的会话上下文，仅在上位机进程断开、设备未复位且未超时的同一会话内有效；整板掉电或复位后重新走完整升级（失败后先自动回滚）。
- **威胁边界**：签名防的是串口升级通道上的篡改、伪造和降级，以及误刷未签名固件；不防 SWD 物理重刷/读取（能连上调试口即可改写 Bootloader 与公钥）。仓库内的 `keys/dev_*` 是演示密钥，量产必须用 `bl.py keygen` 重新生成并保护私钥。
- **CRC32 只做元数据自校验**：固件完整性、来源认证使用 SHA-256 与 RSA-2048；硬件 CRC32 单元保留用于元数据记录自身的位翻转检测。
- **恢复模式下允许任意签名版本**：为了旧版本可救砖，APP 无效或显式加 `--allow-downgrade` 时不做防降级限制。
- **不使用 IWDG**：所有等待路径均有软件超时；看门狗运行时不可关闭，会把"必须持续喂狗"义务传染给 APP，破坏跳转契约（详见架构详解决策 #2）。
- **升级中途断电**：若断电发生在元数据失效、新元数据提交之间，重启后若存在有效备份且属异常回滚路径会自动恢复；普通升级擦写掉电重启后进入恢复模式（备份仍保留，可直接重新发送签名包升级，或执行 `bl.py rollback` 恢复上一版）。

## 文档

- [开发与构建](docs/开发与构建.md)：EIDE、Keil、`bl.py` 全子命令、PC 仿真测试与配置同步
- [架构详解](docs/架构详解.md)：UBP 协议与帧格式、窗口传输、元数据追加日志、回滚、掉电安全与设计决策
- [系统设计](docs/系统设计.md)：Flash 分区图、启动决策流程图、升级与回滚流程
- [升级与排错](docs/升级与排错.md)：`bl.py` 操作、免按键唤醒、LED 状态和常见问题
- [测试报告](docs/测试报告.md)：AC5 构建验证、PC 全链路仿真测试结果与真机验收清单
