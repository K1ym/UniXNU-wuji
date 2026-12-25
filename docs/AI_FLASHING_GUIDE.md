# Y700 五代（Wuji / `TB324ZC`）UniXNU iPadOS 27 AI 构建与刷入指引

本文档面向 **AI Coding Agent**（Antigravity / Claude Code / Codex / Cursor 等）与开发者，提供从零准备环境、提取专有输入、通过免费 GitHub Actions 构建、到本地校验打包与 `fastboot boot` 内存启动排障的完整可执行规范。

- **主设备仓库**：[K1ym/UniXNU-wuji](https://github.com/K1ym/UniXNU-wuji)（默认分支 `ipados27`）
- **UEFI 固件源码**：[K1ym/uefi-wuji](https://github.com/K1ym/uefi-wuji)（分支 `wuji`）
- **上游核心**：[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU)（CI 锁定 `0ae5817`）

---

## 0. 安全铁律（AI Agent 必须严格遵守）

1. **只允许内存启动（RAM-boot ONLY）**：只使用 `fastboot boot <pe.img>`。**严禁**执行 `fastboot flash`、**严禁**擦除或格式化安卓 `userdata`、**严禁**在已有持久化数据时使用 `data-reset=1` 或 `--init-data`。
2. **严禁泄露专有文件与凭据**：
   - 不得向任何公开仓库提交 Apple IPSW、解包内核缓存、`kernel.macho`、GPU Addon 产物、Qualcomm 固件、UEFI `Binaries/` DXE。
   - 不得打印或提交 GitHub Token、个人 `UNIXNU_UNIQUE_CHIP_ID`、个人 `OWNER_DATA_VOLUME_UUID`。
   - 存放构建产物的 GitHub 仓库（如 `<user>/UniXNU-wuji-artifacts`）必须确认 `private: true`。
3. **硬件安全红线**：
   - **严禁**取消屏蔽 SM8850 TLMM summary GIC INTID 240。
   - 内核态 C/C++ 代码使用 `-mgeneral-regs-only` 编译，**严禁**使用 `float` / `double`。
   - USB 操作必须精准锁定 Wuji 设备（`DLXWUJI00001`, `05AC:12AB`），严禁误操作同机连接的其他 Apple 设备（如 iPhone `05AC:12A8`）。
   - 不要随意改动 `scripts/wuji_backlight.cpp` 中已实测正常的 SDR 亮度曲线与上下限。
4. **不要破坏原有 `data.dbr`**：一旦首次初始化生成稳定 `data.dbr`，后续更新内核/Addon 时必须固定复用原有 `data.dbr`，确保用户数据与已装应用不丢失。

---

## 1. 前置准备与 Bootloader 解锁

### 1.1 机型与宿主机要求
- **目标设备**：联想拯救者 Y700 五代 / Wuji（`TB324ZC`, Qualcomm SM8850 `canoe` v2, 12 GiB + 256 GB UFS, 参考基线系统 ZUXOS 2.0.10.262）。
- **宿主机工具**：
  - Windows + WSL2 Ubuntu 24.04（或 Linux / macOS）
  - `fastboot`（Android Platform Tools）
  - `mtools`（`mcopy` / `mdir` / `mtype`）
  - Python 3.12+
  - GitHub CLI（`gh`）并已登录
  - 若需连接设备 USB 诊断口：Apple Mobile Device / `usbmuxd` 服务

### 1.2 EDL/9008 完整回读备份（强烈建议）
在任何解锁或启动尝试前，通过 9008/Firehose 至少备份以下关键分区：
- `efisp`（原始 EFI 分区，便于随时恢复）
- `frp`
- `xbl_config`（后续提取 UEFI DXE 与核对 FD 基址用）
- `vendor_a`（提取 Adreno 840v2 固件用）
- `modem_a`（Wi-Fi 等无线固件用）

### 1.3 Bootloader 解锁原理要点（TB324ZC）
- **注意**：仅修改 `frp` 的 ability 位并不可靠——启动链会在进入原厂 Fastboot 前清零相关标志位。
- 实测有效路径：
  1. 将自定义补丁 EFI（强制 `get_unlock_ability` 返回 `1` 并放行解锁检查）写入 `efisp`。
  2. 重启时**按住音量下键**进入自定义 EFI 的 Fastboot（用 `fastboot devices` 检查，序列号变为 `0000000000000000` 即说明自定义 EFI 已接管；普通 `adb reboot bootloader` 不会进入）。
  3. 执行：
     ```sh
     fastboot flashing get_unlock_ability   # 期望返回 1
     fastboot flashing unlock
     fastboot oem device-info               # 确认 Device unlocked: true
     ```
  4. 正式解锁会触发恢复出厂清除，操作前务必完成个人数据备份。

---

## 2. 提取本机专有输入（仅放本地 `.cache/` 与个人私有仓库）

### 2.1 Adreno 840v2 GPU 固件（4 个文件）
从本机 `vendor_a:/firmware/` 提取并放到 `.cache/firmware/wuji-gpu/`，校验 SHA-256 与 [`proprietary-files.txt`](../proprietary-files.txt) 一致：

| 文件名 | 大小 | SHA-256 |
| --- | --- | --- |
| `gen80200_gmu.bin` | 114,231 B | `259c6a9f3b59333da4d99a966dc313853b571989b35022464ceb38e9aaef4e8c` |
| `gen80200_sqe.fw` | 121,172 B | `1f1c7bae8050a9910902ec42b3d741ff3a68bc21114dea966a502ade2a9b606d` |
| `gen80200_zap.mbn` | 12,288 B | `218140bf234184d45a03558793c863b5d66dde7a6c20d0d0d3c067d8ab8e425b` |
| `gen80200_aqe.fw` | 25,880 B | `ed7916ca84e663d63fa94b0d40cc8c222e362e6cff860c539a8cca30d3721b68` |

### 2.2 UEFI 专有 DXE 二进制
克隆 [K1ym/uefi-wuji](https://github.com/K1ym/uefi-wuji)（分支 `wuji`），从本机 `xbl_config` / 固件备份中提取 `Platforms/Lenovo/wujiPkg/Include/DXE.inc` 所列的原厂 DXE 文件放入本地 `Binaries/wuji/` 后再构建 UEFI FD（基址 `0xC6900000`, 大小 `0x300000`）。

### 2.3 iPadOS 27.0.1 (`24A446`) 官方 IPSW 与平台种子
- 官方 IPSW 由 UniXNU / CI 根据 `profiles/os/ipados-27.0.1-24A446/profile.toml` 自动拉取（`iPad17,3`）。
- 自行随机生成一个 64-bit 十六进制字符串作为你个人的 `UNIXNU_UNIQUE_CHIP_ID`（16 个 hex 字符，**勿与他人共用，勿公开提交**）。

---

## 3. GitHub Actions（免费 `macos-26`）错峰构建流水线

1. Fork [K1ym/UniXNU-wuji](https://github.com/K1ym/UniXNU-wuji)（默认分支 `ipados27`）。
2. 新建一个 **PRIVATE** 仓库 `<user>/UniXNU-wuji-artifacts`，把提取好的 4 个 GPU 固件上传到该私有仓库供 CI 拉取。
3. 在你 fork 的 `UniXNU-wuji` → **Settings → Secrets and variables → Actions** 中配置：
   - `ARTIFACTS_TOKEN`：对 `<user>/UniXNU-wuji-artifacts` 有读写权限的 Fine-grained PAT。
   - `UNIXNU_UNIQUE_CHIP_ID`：你的 16 位十六进制平台种子。
4. **第一步：先触发 GPU Addon 构建**（约 10–12 分钟）
   ```sh
   gh workflow run build-gpu-addon.yml -R <user>/UniXNU-wuji --ref ipados27 \
     -f target=ios27 \
     -f publish_private_tag=fix-gpu-v1
   ```
   等待该 run 完全绿灯（`conclusion == "success"`）。
5. **第二步：错峰触发内核构建**（避免免费 `macos-26` runner 同时抢占导致排队取消，约 18–20 分钟）
   ```sh
   gh workflow run build-ipados27.yml -R <user>/UniXNU-wuji --ref ipados27 \
     -f steps=kernel \
     -f defconfig=wuji_ipados27_defconfig \
     -f publish_private_tag=fix-v1
   ```
   （首次从零构建 `userdata` 和 `payload` 时可按需选择 `kernel userdata payload`。）
6. **第三步：下载到本机并逐项校验**
   - 确认产物仓库 `private: true`。
   - 校验压缩包内 `SHA256SUMS` 全部 `OK`。
   - 核查 `kernel.json`：
     - `gpu_fw_embedded: true`
     - `__TEXT_EXEC + __KLD < 11968 KiB`
     - `__DATA < 1952 KiB`
   - 核查 Addon & TrustCache：
     - `kernel.macho.gpuaddon` 中 **`BTAudioHALPlugin` bundle 条目数为 `0`**（允许 `bluetoothd` / `launchd.plist` 中原本就存在的 XPC 字符串引用）。
     - 新的 3 个 GPU CDHash 已同步写入 `kernel.macho.trustcache` / `owner-trust.bundle`。
   - 核查最终 `boot-args` 总长度 **严格 `< 1000` 字节**。

---

## 4. 部署与内存启动（`fastboot boot`）

### 4.1 推荐日常稳定 `boot-args`（6 GiB 窗口）
截至 `fix28`，**6 GiB（`0x180000000`）** 是已验证稳定进桌面的内存窗口：

```text
debug=0x14e kt_fixed_zones=120 -no_slto_panic use_contiguous_hint=0 dk=0 smp=1 smp-gic=1 armcpu-self-ipi=1 armcpu-edge=1 cpus=8 sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 rd=wujiufs0 wuji_ufs_dma=1 offline-apfs-load=1 data-persist=2 no-lc=1 offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-gop=1 offline-legacy-unit-scale=2 offline-legacy-pm=1 offline-legacy-validate=1 offline-legacy-transfer=1 offline-legacy-cpu-present=1 offline-legacy-phase=4 vsync=120 vsync-fixed=1 aks=1 aks-sls=3 gpu-addon=1 wuji-gpu-auto=1 pagani-gpu-acd=1 fb-gpu=1 fb-bgra=1 fb-half=2 dpu-scanout=2 dpu-vsync-irq=1 backlight=1 battery=1 wuji-rot=1 disable-watchdogd=1 lite=1 appsync=1 owner-dataprotect=1 owner-staged-apps=1 usb=1 wuji-diag-port=6278 wuji-wifi=3 wuji-bt=0 wuji-adsp=2 wuji-audio=2 wuji-haptics=2 wuji-psci-idle=1 pagani-gpu-dcvs-min=222 pagani-gpu-ddr-floor=3 ca-triple-buffer=1 disable-jobs=com.apple.locationd
```

- 默认先带 `disable-jobs=com.apple.locationd` 避免当前 `locationd` `EXC_ARM_PAC_FAIL at 0xdac11a30` 崩溃循环。
- **不要**在日常稳定启动时把 `darwinboot-memory-size` 改成 `0x200000000`（8 GiB 连续窗口目前会卡在 DarwinBoot 绿方块之后）。

### 4.2 执行内存启动
1. 长按平板 **音量下 + 电源** 进入 Fastboot。
2. 检查设备已连接，然后**仅内存启动**：
   ```sh
   fastboot devices
   fastboot boot wuji-ipados27-boot-pe-<variant>.img
   ```
3. 等待约 15–30 秒，`DLXWUJI00001`（`05AC:12AB`）会在 USB 枚举上线，随后进入桌面（重启平板即自动回到安卓，不破坏双系统）。

### 4.3 安装第三方 App（AppSync）
- 当前 `appsync=1` 已启用，直接通过 USB 安装 **已砸壳（decrypted，`cryptid = 0`）** 的 arm64 IPA 即可，`installd` 会自动重签并写入动态 TrustCache，重启保留。
- **未砸壳的 App Store 加密包（`cryptid = 1`）** 目前无法启动，内核会报 `proc <pid>: set_code_unprotect() error 4`（需等后续 prelink 接入 `com.apple.driver.FairPlayIOKit`）。

---

## 5. USB 诊断控制台（`usbmux` 端口 `6278`）与排障速查

连接 `DLXWUJI00001` 的 `usbmux` 端口 `6278` 即可读取内核日志与下发诊断命令：

| 命令 | 作用 |
| --- | --- |
| `?` | 查看全部可用命令 |
| `h` | 心跳检查 |
| `g` | GPU 状态、显存池（`pool=1536M` vs `768M`）与寄存器 |
| `f` | CPUfreq（`d0`/`d1`）、PSCI C4 计数、CPU/GPU 温度 |
| `t` | 触控校准、`etip` 比例、`dup/torn/fail` 统计 |
| `imu` | ADSP 与 6 轴 IMU（`st=8` 正常，`st=1 err=-60` 为超时） |
| `rot [0..3\|off\|live]` | 手动注入屏幕方向或切回传感器 |
| `wifi [0..3\|scan]` | 查看或控制 WCN7860 Wi-Fi |
| `audio [probe\|test\|vol <0..100>\|stop]` | 音频测试 |
| `vib [l\|r\|lr\|test\|stop]` | 线性马达测试 |
| `bl [0..4095]` | 背光亮度调试 |
| `BOOTFB!` / `BOOTOS!` | 重启回 Fastboot / 重启回安卓 |

### 典型故障速查

| 现象 | 根因 | 处理方式 |
| --- | --- | --- |
| 卡在 DarwinBoot 右下角绿方块 | `darwinboot-memory-size = 0x200000000`（8 GiB 连续窗口）在 `start_first_cpu` 后早期卡死 | 回退到 `0x180000000`（6 GiB），等待后续 `outside-memory-adoption` 适配 |
| 卡在苹果 Logo 或 `wuji-bt=3` 冻屏 | 蓝牙路径启动挂起 | 保持 `wuji-bt=0` |
| `locationd` 每 0.3s 崩溃刷屏 | `EXC_ARM_PAC_FAIL at 0xdac11a30`（`libdispatch _dispatch_lane_serial_drain+192`） | `boot-args` 加 `disable-jobs=com.apple.locationd` |
| App 点开秒退且无 `.ips` 日志，dmesg 报 `set_code_unprotect() error 4` | 安装了未砸壳 App Store 加密 IPA（`cryptid=1`），`24A446` prelink 缺少 `FairPlayIOKit` | 换用 `cryptid=0` 已砸壳 arm64 IPA |
| `IMU: st=1 err=-60` 偶发不旋转 | 部分冷启动 ADSP 握手超时 | 重启一次即可大概率恢复 `st=8` |
| `MEM pool=768M`（正常应为 `1536M`） | 启动时连续物理内存碎片导致回落一半，重负载多窗口易卡顿 | 重启通常恢复 `1536M` |
| GitHub Actions `macos-26` 排队 15 分钟被取消 | Runner 容量限制，非代码错误 | 错峰单任务触发，直接 `gh run rerun` |

---

## 6. 给 AI Agent 的一键开箱提示词模板

```text
请协助我为联想拯救者 Y700 五代（Wuji, TB324ZC, SM8850）构建并内存启动 UniXNU iPadOS 27。
先完整阅读以下仓库与文档：
1. 主仓库：https://github.com/K1ym/UniXNU-wuji （默认分支 ipados27）
2. 刷入与构建指引：https://github.com/K1ym/UniXNU-wuji/blob/ipados27/docs/AI_FLASHING_GUIDE.md
3. UEFI 固件仓库：https://github.com/K1ym/uefi-wuji （分支 wuji）

严格遵守安全铁律：
- 只允许 `fastboot boot <pe.img>` 内存启动，绝不执行 fastboot flash、绝不擦除 Android userdata、绝不加 data-reset=1 或 --init-data。
- 绝不向公开仓库提交 Apple 二进制、Qualcomm 固件、个人 UNIXNU_UNIQUE_CHIP_ID、UUID 或 Token。
- 免费 macos-26 CI 必须错峰运行（先 build-gpu-addon.yml，绿灯后再 build-ipados27.yml）。
- USB 仅锁定 DLXWUJI00001 (05AC:12AB)。

请先检查我当前的本机环境、设备状态与仓库，给我列出下一步最小可行执行计划。
```