# STM32 升级断电恢复实验

在电脑端把真实 Bootloader C 源码编译进仿真器，通过 TCP 发送 UBP 串口帧。断电后只保留 512 KiB Flash 镜像，重新启动进程，清空 RAM 和模拟备份域。测试脚本在设备自行选择启动路径后检查运行上下文、版本、有效性和镜像内容。

## 本次结果

| 验证 | 结果 | 证据 |
|---|---|---|
| Keil AC5 全量构建 | Bootloader 和 APP 均为 0 错误、0 警告 | Bootloader 占 13,512 B，距 16 KiB 上限还有 2,872 B |
| 端到端场景 | 13/13 通过 | [签名、传输、回滚与首次安装](e2e.log) |
| 恢复专项 | 42/42 通过 | [每个触发位置、实际版本、镜像摘要与状态](power.log) |
| 200 KiB 旧版与候选版 | 3/3 个暂停位置均启动 v1.6，回读完整镜像与旧版一致 | [仿真串口记录](after.log) |
| 真机复测 | 待接板 | 下方操作表 |

**42 项包括 26 个指定擦写操作后的断电场景、3 个串口确认偏移后的强制断电场景、2 份旧版现场回放，以及 11 项构造状态或异常输入检查。** 同一物理地址可以对应多个不同事务阶段。故障注入发生在仿真器完成指定操作之后。部分擦除另用构造镜像覆盖。仿真器把 APP 跳转映射到演示程序入口，启动版本以固件校验过的元数据和 Flash 回读为准。

| 场景 | 修改前 | v5.1.1 验证 |
|---|---|---|
| 擦完 APP 后、首个 DATA 前 | APP 与备份都显示无效 | 从备份地址读取向量表，自动启动 v1.0。旧断电镜像也能恢复。 |
| 元数据日志满后刚擦完 Sector 1 | 主备记录均丢失 | 新版先提交快照，冷启动重建两份记录。旧版已擦空且无快照的镜像停在串口模式。 |
| 恢复期间再次断电 | 原流程依赖备份域故障计数 | 在擦除、复制、写主记录、提交、作废备份时再次断电，均启动原镜像。 |
| 新版本元数据提交前后 | 以 magic 为提交点 | 最后写入 magic 前启动旧版，之后启动新版。 |
| 日志写满、回收中断 | RAM 暂存记录 | 主备半区分别填满、快照主体和提交、重复擦除、旧快照重现、快照耗尽及回收均按预期处理。 |

修改前在 [v5.0 串口日志](before.log) 中可见设备等待 UBP。快照重放和镜像复制分两步执行，断电后可以再次重放或重新复制。[固件设计](../架构详解.md#64-掉电安全断电点分析)

## 在电脑上复现

Windows、MinGW GCC、Python 和仓库依赖安装完成后，在仓库根目录运行以下命令。两个测试依次执行。包含中文输出时可先设置 `$env:PYTHONUTF8=1`。

```powershell
python -m pip install -e .
python tests/host/build_sim.py
python -u tests/host/e2e_test.py
python -u tests/host/power_test.py
```

完整测试包已附带两份历史断电镜像，解压后可直接构建仿真器并运行下方命令。从 Git 克隆时按本节末尾的步骤单独采集旧版现场。

基础专项包含 37 项。`--demo` 增加三项基于 AC5 演示程序的用例，先构建 APP。`--replay` 增加两项历史现场回放，使用 `tests/host/build/power/before/` 中的原始镜像。备齐文件后可运行全部 42 项。

```powershell
python -u tests/host/power_test.py --demo --replay
```

- 恢复现场和串口输出位于 `tests/host/build/power/after/`，每次仿真以独立 Flash 文件运行。固件操作注入参数为 `--cut erase:5:1`（首次擦 Sector 5 后）或 `--cut write:0x08006000:2`（第二次写该地址后）。退出码 77 表示触发断电。
- 回放旧版现场时，在独立副本中检出 `93bcc8f` 的 `bootloader/`，保留当前版本的 `tests/host/` 和 `tools/`。在该副本中运行 `python tests/host/build_sim.py` 和 `python tests/host/power_test.py --baseline`，再将生成的 `tests/host/build/power/before/` 复制到当前工作区的同一位置。压缩场景用重复的有效记录填满 26 槽，直接触发边界。
- 数字摘要取自每个用例最终运行区。停留在 BL 时，摘要仅记录现场内容，判断依据为运行上下文及备份状态。入板前复查 UBP 命令、镜像摘要和复位后的串口输出。

## 真机验收

构建 Bootloader 和演示 APP 后，运行下方的 `prepare` 命令生成两个 200 KiB 的演示包。脚本将文件写入 `tests/host/build/board/`，使用仓库自带的开发密钥签名。

1. 在 Keil 使用当前工程构建 Bootloader 与演示 APP。通过 ST-Link 将 Bootloader 写入 `0x08000000`，选择按需扇区擦除，回读校验。使用串口升级安装 APP 以生成元数据。首次演示使用支持当前仓库开发公钥的测试板。
2. USB 转串口独立供电，板上 PA9 接适配器 RX、PA10 接 TX，电平 3.3 V，共地。断电测试期间断开 ST-Link 供电，避免 USB 和串口 TX 反向供电。用万用表确认断电时 VDD 失电，重新上电前保持串口适配器在线。停发后拔掉整板电源，单独拔串口会触发 15 秒会话超时而走软件恢复。
3. 关闭其他串口终端。以下 PowerShell 命令在仓库根目录运行，按实际情况替换 COM 号。默认演示签名使用项目开发密钥。候选包从同一演示程序填充不同尾部，版本来自签名清单。每个包的 APP 数据为 204,800 B，另有 300 B 包头。

```powershell
$boardPort = 'COM15'
python tests/host/board_power.py prepare
python tests/host/board_power.py install --port $boardPort
python tests/host/board_power.py cut --port $boardPort --percent 20
```

看到“已确认 40960 B”后 **15 秒内切断板电源**。脚本会重新打开串口监听，看到“监听 115200”后恢复供电。设备应自行打印 `Restoring backup firmware...`，复位后出现 `APP v1.6 verified`、`APP v1.6 started`，约 5 秒后出现健康上报。脚本随后查询版本、故障计数及备份状态，日志位于 `tests/host/build/board/`。每次成功恢复后直接执行下一条 `cut`。

| 用例 | 操作与预期 | 通过次数 | 启动耗时 | 健康确认耗时 |
|---|---|---|---|---|
| 首帧前 | `--percent 0`，BEGIN 已确认，旧版自动启动 | 待测 / 3 | 待测 | 待测 |
| 20% | `--percent 20`，40,960 B 已确认 | 待测 / 3 | 待测 | 待测 |
| 80% | `--percent 80`，163,840 B 已确认 | 待测 / 3 | 待测 | 待测 |
| 恢复时再次断电 | 在恢复日志出现后立即再次断电，上电后完成恢复 | 待测 | 待测 | 待测 |
| 强制升级 | 中断后按住 PC13 上电，设备等待 UBP。松开后复位恢复旧版 | 待测 | 待测 | 待测 |
| 连续异常 | 先安装稳定版，再安装故障版，确认连续三次异常后旧版健康上报 | 待测 | 待测 | 待测 |

串口脚本分别计算首条 BL 版本行到 APP 启动、启动到健康上报的时间。要测**上电到启动**，用逻辑分析仪同时采集 VDD 上升沿与 PA9 的 115200 8N1 数据。以首次上电为起点，保留自动复位过程，记录 `APP v1.6 started` 末字节和健康上报末字节的时刻。每轮运行一次 ST-Link 回读，从 `0x08008000` 读取 `0x32000` 字节，与 `tests/host/build/board/v1.6.bin` 做 SHA-256 比对。记录试次、原始日志、镜像摘要和供电方式。可用以下命令比较回读文件。

```powershell
Get-FileHash tests/host/build/board/v1.6.bin, .\readback.bin
```

### 连续异常回滚

完整测试包在 `tests/host/build/board/` 内提供单独的故障包。使用 Git 源码时，先在仓库根目录执行 `python tools/build.py --fault`。脚本在临时副本中启用 `APP_TEST_FAULT_BEFORE_HEALTHY`，将演示 APP 的版本改为 v1.7，独立编译并签名。确认测试板上的 v1.6 已健康上报，再执行以下命令。

```powershell
python tools/bl.py upgrade $boardPort tests/host/build/board/fault-v1.7.signed.bin --no-verify-boot
python tools/bl.py monitor $boardPort --seconds 20
python tools/bl.py info $boardPort --json
```

观察连续三次异常后的恢复、旧版启动和健康上报。`prepare` 生成的 `v1.7.signed.bin` 仅用于暂停传输，连续异常测试使用单独构建的 `fault-v1.7.signed.bin`。
