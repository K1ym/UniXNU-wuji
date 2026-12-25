# 贡献、PR 与 Fork 策略

感谢关注 **UniXNU-wuji**（Lenovo Legion Y700 五代 / `TB324ZC`，SM8850）。本文档同时面向人类开发者与 **AI Coding Agent**。

---

## 1. 分支定位

| 分支 | 定位 | PR 接收策略 |
| --- | --- | --- |
| **`ipados27`**（默认） | iPadOS 27.0.1（`24A446`, arm64e）活跃主线 | **开放接收社区 PR** |
| **`main`** | iPadOS 17.7.11（`21H461`, `r67`）历史里程碑 | **只读冻结**，不接新功能 PR |
| macOS 27.3（`26C5035r`） | 计划在**独立新仓库**推进 | 不在本仓库新开分支，上线后更新主 README 链接 |

---

## 2. Fork 策略

1. **开源代码走公开 Fork，专有产物走各自私有仓**：
   - 直接 Fork 本仓库（以及按需 Fork [K1ym/uefi-wuji](https://github.com/K1ym/uefi-wuji)）。
   - 自建一个 **Private** 仓库存放 GPU 固件与 CI 产物（如 `<user>/UniXNU-wuji-artifacts`），在自己的 Fork 中配置 `ARTIFACTS_TOKEN` 与 `UNIXNU_UNIQUE_CHIP_ID` 即可使用免费 `macos-26` CI。
2. **严禁推入公开 Fork 的内容**：
   - Apple IPSW / 解包内核缓存 / `kernel.macho` / GPU Addon 二进制产物
   - Qualcomm 固件（`gen80200_*`、`modem`、`adsp` 等）与 UEFI `Binaries/wuji/` 原厂 DXE
   - 个人 `UNIXNU_UNIQUE_CHIP_ID`、个人 `OWNER_DATA_VOLUME_UUID`、GitHub Token
3. **长期独立分支**：如基于本仓库做长期魔改，请保留原出处并在 README 注明基线 commit（如 `fix28 @ d3bea0e`）。

---

## 3. PR 五条硬门槛

1. **单主题小 PR**：一个 PR 只解决一个明确问题，不混改多个子系统，不夹带 `.bak`、临时文件或无关格式化改动。
2. **零专有/敏感物泄露（一票否决）**：出现任何二进制固件、Apple 文件、真实 UUID / `unique-chip-id`、Token 或弱化 `private: true` 校验的 PR 将直接关闭。
3. **硬件安全红线（一票否决）**：
   - 内核态 C/C++ 代码使用 `-mgeneral-regs-only` 编译，**严禁**引入 `float` / `double`。
   - **严禁**取消屏蔽 SM8850 TLMM summary GIC INTID 240。
   - **严禁**引入 `fastboot flash`、`data-reset=1`、`--init-data` 或任何破坏安卓 `userdata` 的默认参数。
   - 未经实机验证论证，不要改动 `scripts/wuji_backlight.cpp` 中已确认正常的 SDR 亮度曲线与上下限。
4. **诚实标注验证级别并附证据**：
   - **L1（代码 / 单测）**：涉及 `tests/` 须贴 ASan+UBSan 通过输出；涉及 `patches/` 须通过 `git apply --check`；脚本须过语法检查。
   - **L2（CI 编译）**：给出 `macos-26` CI 编译通过证据，并确认 `__TEXT_EXEC+__KLD < 11968 KiB` 与 `__DATA < 1952 KiB`。
   - **L3（实机验证，强烈推荐）**：标注 `on-device verified`，贴出脱敏后的 `wuji-diag`（port `6278`）关键日志（如 `IMU:` / `ROT:` / `MEM pool=` / `CPUF` / `etip`）。仅编译未实机测试的 PR 请在标题加 `[Untested]`。
5. **开源协议一致**：提交到本仓库的 PR 默认遵循 [LICENSE](LICENSE)（`BSD-2-Clause-Patent`）；针对第三方上游（XNU / Mesa / Linux ath12k 等）的补丁遵循对应上游协议。

---

## 4. 欢迎接力的优先任务（`ipados27`）

- **自动横竖屏 / `locationd`**：排查并修复 `locationd` 启动即 `EXC_ARM_PAC_FAIL at 0xdac11a30`（`libdispatch _dispatch_lane_serial_drain + 192`）的崩溃循环。
- **>6 GiB 大内存与台前调度**：排查 `0x200000000`（8 GiB）连续窗口绿方块卡死，或移植上游 `6 GiB + owned_memory_outside_ranges + window-outside-memory-adoption.patch`。
- **蓝牙**：二分排查 `wuji-bt=3` 启动挂起问题。
- **未砸壳 App（FairPlay）**：评估并接入 `24A446` `com.apple.driver.FairPlayIOKit`，解决 `set_code_unprotect() error 4`。
- **稳定性打磨**：排查 ADSP 冷启动偶发 `st=1 err=-60` 超时，以及 GPU 显存池偶发回落 `768M`。

---

## 5. 同步更新 `porting.toml`

改动硬件/驱动状态时，请同步更新 [`porting.toml`](porting.toml) 并通过上游 `porting-record.py check` 校验（`.github/workflows/porting-record.yml` 会自动检查）。