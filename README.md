# UniXNU-wuji

> [!IMPORTANT]
> **项目公告（2026-12-25）**
>
> - **开发重心转移至 macOS**：即日起，本人主要精力已转移至 **Y700 五代（Wuji / `TB324ZC`，SM8850）的 macOS 27.3（`26C5035r`）适配**（含 `hybrid 16K/4K`、上游 `outside-memory-adoption` 大内存方案及 `NativeMetal` Adreno 840v2 原生 Metal 路线）。
> - **代码仓库已完整开源**：所有自研代码、补丁、DTS、CI 工作流与 UEFI 平台包均已整理并完整开源——主仓库 [K1ym/UniXNU-wuji](https://github.com/K1ym/UniXNU-wuji)（默认分支 `ipados27`）、UEFI 仓库 [K1ym/uefi-wuji](https://github.com/K1ym/uefi-wuji)（分支 `wuji`），并附带可直接交由 AI Agent 执行的构建与刷入指引 [docs/AI_FLASHING_GUIDE.md](docs/AI_FLASHING_GUIDE.md)。
> - **欢迎社区接力 PR**：iPadOS 27.0.1（`24A446`, `fix28`）目前已跑通可日用基线（120 Hz DPU、Adreno 840v2 GPU、Wi-Fi 6、125 Hz 触控、音频/震动、PSCI C4 温控），欢迎开发者与 AI Agent 基于本仓库继续完善剩余项（自动横竖屏 / `locationd`、>6 GiB 内存与台前调度、蓝牙、`FairPlayIOKit`）。
> - **合规说明**：按版权与安全红线，本仓库及关联公开仓库不包含任何 Apple IPSW/二进制、Qualcomm 专有固件或个人设备 ID；请按指引从本机与官方渠道自行提取至个人私有仓库。

**Lenovo Legion Y700 五代（Wuji / `TB324ZC`，Qualcomm SM8850 `canoe` v2）** 的 **UniXNU** 主设备仓库，用于在该平板上以 UEFI + `fastboot boot` 纯内存启动方式运行 **iPadOS 27.0.1（`24A446`, arm64e）** 与后续的 **macOS 27.3（`26C5035r`, arm64e）**。

- 默认分支：`ipados27`（iPadOS 27.0.1 `24A446` 活跃主线，当前实测基线 **`fix28` @ `d3bea0e`**）
- 历史分支：`main`（保留 iPadOS 17.7.11 `21H461` 里程碑 `wuji-17.7.11-r67`）
- **AI 刷入与构建完整指引**：[docs/AI_FLASHING_GUIDE.md](docs/AI_FLASHING_GUIDE.md)

---

## 关联仓库全景（以本仓库为中心）

| 角色 | 仓库 | 可见性 | 分支 / 说明 |
| --- | --- | --- | --- |
| **主设备仓库** | [K1ym/UniXNU-wuji](https://github.com/K1ym/UniXNU-wuji) | Public | `ipados27`（主线）、`main`（17.7.11 里程碑）；含内核补丁、驱动源码、板级 DTS、CI 工作流与文档（macOS 27.3 将在独立新仓库推进） |
| **UEFI 固件源码** | [K1ym/uefi-wuji](https://github.com/K1ym/uefi-wuji) | Public | `wuji` 分支（基于 Mu-Silicium `30cadfb4`）；**不含**原厂专有 `Binaries/wuji/` DXE，需从本机 `xbl_config` 提取 |
| **上游 UniXNU 核心** | [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | Public | iPadOS 27 CI 锁定 `0ae5817` |
| **个人 UniXNU Fork** | [K1ym/UniXNU](https://github.com/K1ym/UniXNU) | Public | 早期 Linux XNU 工具链 CI fork |
| **上游原生 Metal 驱动** | [UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal) | Public | 零 `metal2vulkan`/Turnip 原生 `AIR → NIR → IR3 → PM4`；社区已提交 Adreno 830 Gen8 PR #93/#97，后续用于 Wuji A840v2 与 macOS 27.3 |
| **历史归档** | [K1ym/wuji-gpu-addon-builder](https://github.com/K1ym/wuji-gpu-addon-builder) | Public | 早期独立 GPU Addon 构建器，**已废弃并整合进本仓库** [`.github/workflows/build-gpu-addon.yml`](.github/workflows/build-gpu-addon.yml) |
| **专有构建产物（不公开）** | `UniXNU-wuji-artifacts` | **Private Only** | 仅存放本人 Apple IPSW/内核/GPU Addon 构建产物，因版权与合规红线**永久保持私有** |
| **专有数据种子（不公开）** | `wuji-private-seeds` | **Private Only** | 仅存放本人私有数据种子与平台身份相关输入，**永久保持私有** |

> **开源说明**：所有自研代码、补丁、DTS、UEFI 平台包与 CI 工作流均已公开；不包含任何 Apple IPSW/系统镜像、Qualcomm 固件二进制或个人 `UNIXNU_UNIQUE_CHIP_ID`。任何复现者（或 AI Agent）只需自建一个 **Private** 产物仓库，并按 [docs/AI_FLASHING_GUIDE.md](docs/AI_FLASHING_GUIDE.md) 从自己的平板与官方 IPSW 提取即可。

---

## 硬件规格

| 项目 | 参数 |
| --- | --- |
| 机型 | Lenovo Legion Y700 五代 / Wuji（`TB324ZC`, `wuji_prc_consumer_5G`） |
| SoC | Qualcomm SM8850（`qcom,canoe` v2, `soc_id = 0x294`, rev 2.0） |
| 内存 | 12 GiB：`0x80000000 + 2 GiB`, `0x880000000 + 10 GiB` |
| 存储 | 256 GB UFS（LUN 0, 4096 B/LBA, `userdata` 5661992..61390842） |
| 屏幕 | 天马 RM693A0 AMOLED，1600×2560，120 Hz，Command Mode + DSC |
| GPU | Adreno 840v2（`0x44050A01`, gen8-2-1, 18 MiB GMEM, UBWC 6.0） |
| 触控 | Goodix GT9976N（THP4 44×28，QUP SE19 GENI-DMA SPI，125 Hz） |
| 无线 | WCN7860 / Peach（Wi-Fi 6/7 + 蓝牙） |
| 音频 / 马达 | 双 AW88480 SmartPA（AudioReach GPR）/ 双 AW86937 线性马达 |
| 传感器 | Hexagon ADSP + ST LSM6DSV 6 轴 IMU（accel/gyro/als/hall/mag） |

---

## 当前适配进度（截至 `fix28` @ `d3bea0e`，实机实测）

| 子系统 | 状态 | 当前实测表现与说明 |
| --- | --- | --- |
| **启动与存储** | ✅ 稳定 | `fastboot boot` 纯内存启动（不刷分区、保留安卓）；UFS DMA + VerifiedRoot + 持久化 APFS Data（`data.dbr`） |
| **显示与亮度** | ✅ 稳定 | RM693A0 1600×2560 **120 Hz** DPU 直扫 + VSYNC IRQ + CoreBrightness `text_fixups`（2 条） |
| **GPU 图形** | ✅ 可日用 | Adreno 840v2 Turnip + AdrenoMetal（45 Mesa + 4 AdrenoMetal 补丁），`1536M` 显存池，`WebKit.GPU` `syscall-mig 254/319` 刷屏归零（`69,379 → 0`）；偶发冷启动掉 `768M` 池；后续计划移植 `NativeMetal` A840v2 |
| **性能与功耗** | ✅ 稳定 | SCMI CPUfreq（`d0` 3.63 GHz / `d1` 4.74 GHz）、PSCI C4 深度休眠 **~86%**、`tcpu ~45–52°C`、`tgpu ~45–50°C`、零冻屏/零设置注销 |
| **触控与按键** | ✅ 可日用 | Goodix GT9976N 125 Hz GENI-DMA THP4、防误触、Safari 顶栏标签页触控修复（`etip 28.8% → 9.2%`）、音量/电源/Home 键 |
| **Wi-Fi** | ✅ 稳定 | WCN7860/Peach（`ath12k` + `wpa_supplicant`），**Wi-Fi 6 576–648 Mbps**（`rx e=0/0`） |
| **音频与马达** | ✅ 已工作 | 双 AW88480 SmartPA + AudioReach GPR + `ShengAudio.driver` HAL；双 AW86937 线性马达可正常震动 |
| **ADSP 与传感器** | ⚠️ 偶发超时 | Hexagon ADSP PAS + GLINK + FastRPC + QMI SNS，5 个 SUID 全部识别、25 Hz 加速度计出数；部分冷启动偶发 `st=1 err=-60` 超时 |
| **自动横竖屏** | 🔧 待修 | `WujiAccelService` / `WujiGyroService` / `WujiOrientationService` 已注册并正常发事件（`ori_svc=2`），受阻于 `locationd` 启动即 `EXC_ARM_PAC_FAIL at 0xdac11a30` 崩溃循环 |
| **大内存与台前调度** | 🔧 待修 | **6 GiB（`0x180000000`）稳定启动**；8 GiB 连续窗口（`0x200000000`）在 DarwinBoot 绿方块后卡死（后续参考上游 `6 GiB + outside-memory-adoption` 方案）；台前调度开关可开，6 GiB 下尚未触发分窗 |
| **AppSync / 第三方 App** | ✅ 砸壳可用 | `appsync=1` 支持 USB 安装并运行**已砸壳（`cryptid=0`）** arm64 IPA；未砸壳加密包（`cryptid=1`）因 `24A446` prelink 未纳入 `FairPlayIOKit` 报 `set_code_unprotect() error 4` |
| **蓝牙** | 🔧 待修 | WCN7860 蓝牙驱动与用户态已合入，默认 `wuji-bt=0` 关闭（`wuji-bt=3` 启动卡死待二分） |
| **macOS 27.3（`26C5035r`）** | 🚧 规划中 | 计划在**独立新仓库**推进适配（与本仓库 `ipados27` 解耦，上线后补充链接） |

---

## 仓库目录结构

- `board.toml` — 板级配置（iPadOS 27 主配置 + iPadOS 17.7.11 与 macOS 27.3 overrides）
- `configs/` — 内核 defconfig（`wuji_ipados27_defconfig` / `wuji_defconfig` / `wuji_macos_defconfig`）
- `dts/wuji.dts` & `soc/sm8850/` — SM8850 本地过渡 SoC 层与板级 DTS
- `patches/` — `xnu-12377/`（29 个）、`xnu/`（12 个）、`mesa/`（9 个）、`adreno-metal/`（4 个）
- `scripts/` — 内核驱动源码（Display/DPU、Goodix 触控、Wi-Fi、BT、ADSP/IMU、Audio、Haptics、USB 诊断、GPU 构建与打包脚本）
- `tests/` — 主机端协议与策略单元测试
- `.github/workflows/` — `build-gpu-addon.yml`（Turnip A840 + AdrenoMetal）、`build-ipados27.yml`（内核/payload）、`package.yml`、`porting-record.yml`
- `docs/AI_FLASHING_GUIDE.md` — 面向人类与 AI Agent 的完整构建、刷入、诊断与排障指南
- `proprietary-files.txt` — 所需本机专有 GPU 固件的来源与 SHA-256 校验表（不含文件本身）

## 本地自检命令

在主 `UniXNU` 检出目录中执行：

```sh
./unixnu defconfig wuji_ipados27_defconfig -D ../UniXNU-wuji
./unixnu status --json -D ../UniXNU-wuji
./unixnu tree -D ../UniXNU-wuji
python3 scripts/porting-record.py check --device ../UniXNU-wuji
```

## PR 与 Fork 策略

- **分支定位**：`ipados27`（默认活跃主线，开放接收社区 PR）；`main`（只读冻结，保留 iPadOS 17.7.11 `r67`）；macOS 27.3 适配计划在独立新仓库推进。
- **Fork 规则**：开源代码直接 Fork 本仓库，专有固件与 CI 产物放入各自 **Private** 仓库；严禁向公开 Fork 提交 Apple/Qualcomm 专有文件、`unique-chip-id`、UUID 或 Token。
- **PR 门槛**：单主题小 PR、零专有/敏感泄露、严守硬件安全红线（内核态无浮点、INTID 240 保持屏蔽、仅 `fastboot boot`）、诚实标注验证级别（`L1`/`L2`/`L3`，未实机测试加 `[Untested]`）。

详见 [CONTRIBUTING.md](CONTRIBUTING.md) 与开源协议 [LICENSE](LICENSE)（`BSD-2-Clause-Patent`）。

## 参考文档

- [AI 刷入与构建完整指引](docs/AI_FLASHING_GUIDE.md)
- [UniXNU 官方移植文档](https://unixnu.com/porting/)
- [UniXNU NativeMetal 文档](https://unixnu.com/drivers/native-metal)
- [UEFI 固件源码仓库 (K1ym/uefi-wuji)](https://github.com/K1ym/uefi-wuji)