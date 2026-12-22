# STM32F411 安全启动 Bootloader

面向 STM32F411CEU6 的串口 Bootloader：通过 USART1 接收**签名固件包**（SHA-256 摘要 +
RSA-2048 签名），验签后写入 APP 分区、提交元数据并跳转运行。支持主备镜像备份与自动回滚：
升级失败或新固件连续异常复位时，自动恢复上一版固件。仓库同时提供一个 LED 演示 APP。

> A secure UART (YMODEM) bootloader for STM32F411CEU6 with SHA-256 + RSA-2048 firmware
> signature verification, power-fail-safe metadata commit, backup image rollback, and a
> demonstration application. Docs are in Chinese.

## 关键事实

| 项 | 配置 |
|---|---|
| MCU | STM32F411CEU6，512 KB Flash，128 KB SRAM |
| 时钟 | 12 MHz HSE → PLL(M=12, N=192, P=2) → 96 MHz |
| 串口 | USART1，PA9/PA10，115200-8-N-1 |
| 协议 | YMODEM CRC16，支持 128 B SOH 与 1 KB STX 数据包 |
| 固件包 | `[manifest 44B][RSA-2048 签名 256B][APP 数据]`，需用配套工具签名 |
| 密码算法 | SHA-256（软件）+ RSA-2048 PKCS#1 v1.5 验签（公钥指数 65537） |
| 分区 | BL 16 KB / Metadata 16 KB / APP 224 KB / Backup 256 KB |
| Bootloader 体积 | 13712 B / 16384 B 上限（ARM Compiler 5 `-O2` 口径） |
| 构建 | Windows Keil MDK 或 VSCode + EIDE，均使用 ARM Compiler 5 |

## 架构

```mermaid
flowchart TD
    pc["PC 工具<br/>fw_sign.py 签名 App.signed.bin"]

    subgraph BL["Bootloader (0x08000000, 16KB)"]
        boot["启动决策<br/>BootPolicy_Select"]
        rollback["异常循环保护<br/>自动回滚备份"]
        recv["升级模式<br/>验签 → 备份旧固件 → 写 APP → 提交元数据"]
        jump["校验签名与镜像后跳转"]
    end

    subgraph AP["APP (0x08008000, 224KB)"]
        run["正常业务运行<br/>LED 心跳 + 版本日志"]
        reentry["长按 PC13 1.5s<br/>Boot_RequestBootloader()"]
    end

    bk["Backup (0x08040000, 256KB)<br/>上一版有效镜像"]

    pc <-->|"USART1 PA9/PA10<br/>115200-8-N-1"| recv
    boot -->|"APP 有效"| jump
    jump --> run
    boot -->|"APP 无效 / 升级键按住 /<br/>重入请求 / 连续异常复位"| recv
    run --> reentry
    reentry -->|"写 BKP 魔数 + 软复位"| boot
    recv -->|"升级前先备份当前有效 APP"| bk
    recv -->|"升级成功, 1s 后受控复位"| boot
    bk -->|"升级失败 / 新固件崩溃循环"| rollback
    rollback -->|"恢复并复位"| boot
```

分层：`src/` 内按职责划分——启动与业务编排（`main.c`、`boot.c`、`boot_policy.c`、
`updater.c`）、升级协议（`ymodem.c`、`crc16.c`）、硬件驱动（`usart.c`、`flash.c`、
`crc32.c`）、板级模块（`led.c`、`key.c`、`systick.c`、`board.h`、`boot_api.h`）；
`sha256.c`、`rsa_verify.c`、`fw_manifest.c`、`boot_pubkey.c` 为平台无关的纯算法层。

## 技术亮点

- **安全启动**：固件签名清单绑定版本、大小和 SHA-256 摘要，RSA-2048 公钥固化在
  Bootloader 中。升级时先收齐包首 300 B 验签，未签名、篡改、降级的包在擦除旧固件前
  就被拒绝；每次启动都重新验签 + 重算 SHA-256，来源不可信或内容被改的固件不会运行。
- **自动回滚**：升级前把当前有效 APP 复制到备份区；升级后失败（摘要不符、发送端中止、
  写入失败）自动恢复旧固件；新固件连续 3 次未到达健康上报即异常复位，Bootloader 自动
  从备份恢复上一版固件。首次安装无备份时仍停在恢复模式等待重传。
- **掉电安全**：元数据两阶段提交（内容先写、`magic` 最后写作为提交点），擦除前先使旧
  元数据失效。任何时刻断电，重启后要么运行已验证过的固件，要么进入恢复模式；备份、回滚
  过程中的断电均可收敛或重试。
- **可信版本与防降级**：版本号来自已验签的 manifest，改名无法绕过；已装固件完好时拒绝
  更旧的版本，APP 损坏或处于恢复模式时放行任意签名版本（旧版本可救砖）。
- **单上下文状态机**：SysTick 中断只累加 1 ms 节拍，协议状态机全部在主循环串行执行，
  避免中断与主循环并发读写协议状态。
- **协议健壮性**：8-bit 序号回绕（255→0）、1 s 帧内超时（半包滞留）、包内 `CAN CAN`
  快速中止、重复包去重、最终 ACK 丢失重传兼容。
- **数据通路**：USART1 + DMA2_Stream2 循环缓冲，主循环轮询；用回卷计数与已消费字节数比较检测溢出。
- **启动安全**：元数据校验 + 签名验证 + 向量表检查 + 全固件 SHA-256；跨镜像异常复位
  循环保护（RTC BKP4R 计数，覆盖 HardFault 等全部内核异常，APP 稳定运行后自清）。

## 目录

```text
BootLoader/
├── bootloader/              Bootloader 独立 Keil/EIDE 工程
│   ├── include/             工程头文件：配置、分区、驱动、模块、协议、验签
│   ├── src/                 工程源码：启动/升级、YMODEM、驱动、模块、SHA-256/RSA
│   ├── lib/cmsis/           Cortex-M4 CMSIS 头文件、启动文件、系统时钟
│   ├── lib/stdperiph/       实际使用的 STM32F4 StdPeriph 驱动子集
│   ├── .eide/               EIDE 工程配置
│   ├── bootloader.uvprojx   Keil 工程
│   └── bootloader.code-workspace
├── app/                     演示 APP 独立 Keil/EIDE 工程（与 bootloader 结构一致）
│   ├── include/             工程头文件：版本、分区、驱动、模块
│   ├── src/                 APP 源码
│   ├── lib/                 CMSIS 与 StdPeriph 子集
│   ├── .eide/
│   ├── app.uvprojx
│   └── app.code-workspace
├── tools/                   签名工具 fw_sign.py + 板级测试脚本 hil_test.py
├── keys/                    演示 RSA-2048 密钥（仅演示用）
├── docs/                    构建、设计、升级和测试文档
└── LICENSE
```

## 快速开始

1. 用 VSCode + EIDE 打开 `bootloader/bootloader.code-workspace` 和 `app/app.code-workspace`，或分别用 Keil 打开两个子工程的 `.uvprojx`。
2. 构建 `bootloader` 工程，通过 ST-Link 烧录 Bootloader 到 `0x08000000`。
3. 构建 `app` 工程，得到 `app/build/app/App.bin`，用演示密钥签名：
   `python tools/fw_sign.py sign --input app/build/app/App.bin --output app/build/app/App.signed.bin --version 1.0`
4. 串口工具选择 115200-8-N-1 和 `Ymodem`，发送 `App.signed.bin`。
5. 升级成功后 Bootloader 验签、校验摘要、提交元数据，1 秒后受控复位并重新校验后启动 APP。

正常复位且 APP 有效时会立即跳转，不再开放固定的串口等待窗口。进入升级模式的三种方式：
上电/复位时按住 PC13 约 100 ms；APP 运行中长按 PC13 约 1.5 s（演示 APP 已内置，LED 快闪
提示后复位，业务固件可直接调用 `Boot_RequestBootloader()`）；没有有效 APP 时自动进入
恢复模式。

升级与启动都会校验签名：APP 完好时拒绝版本号低于已装版本的签名包；APP 损坏或恢复模式
下放行任意签名版本，保证可救砖。Bootloader 另有内核异常复位循环保护：Bootloader 自身与
APP 经 `boot_api.h` 的 `Boot_ReportFaultReset()` 上报的致命异常累计到 3 次时，有有效备份
则自动回滚到上一版固件，无备份则停在升级模式等待修复。计数只由升级成功和 APP 稳定运行后
的 `Boot_ReportHealthy()` 清零，崩溃循环的固件到不了上报点，因此计数能连续累积。

## 设计取舍与已知局限

- **备份槽采用复制恢复，不是双地址直接启动**：APP 只有一套链接地址，不需要位置无关代码
  或 swap 状态机；代价是升级前多一次备份拷贝、回滚时多一次恢复拷贝。备份区 256 KB，
  可保存最大 224 KB 的完整镜像和 304 B 备份元数据。
- **威胁边界**：签名防的是串口升级通道上的篡改、伪造和降级，以及误刷未签名固件；不防
  SWD 物理重刷/读取（能连上调试口即可改写 Bootloader 与公钥）。仓库内的 `keys/dev_*`
  是演示密钥，量产必须用 `fw_sign.py keygen` 重新生成并保护私钥。
- **CRC32 只做元数据自校验**：固件完整性、来源认证使用 SHA-256 与 RSA-2048；硬件 CRC32
  单元保留用于元数据记录自身的位翻转检测。
- **恢复模式下允许任意签名版本**：为了旧版本可救砖，APP 无效时不做防降级限制。
- **不使用 IWDG**：所有等待路径均有软件超时；看门狗运行时不可关闭，会把"必须持续喂狗"
  义务传染给 APP，破坏跳转契约（详见架构详解决策 #2）。
- **升级中断电**：若断电发生在旧元数据已失效、新元数据未提交期间，重启进入恢复模式，
  需重新发送签名包；备份镜像保留但不会自动激活。

## 文档

- [开发与构建](docs/开发与构建.md)：EIDE、Keil、签名工具、输出文件和配置同步
- [架构详解](docs/架构详解.md)：签名安全启动、升级与回滚全景、状态机、掉电安全、RX 数据通路、设计决策
- [系统设计](docs/系统设计.md)：Flash 分区图、启动决策流程图、升级与回滚流程
- [升级与排错](docs/升级与排错.md)：YMODEM 操作、签名包、LED 状态和常见问题
- [测试报告](docs/测试报告.md)：主机验证记录与板级回归脚本、用例和结果
