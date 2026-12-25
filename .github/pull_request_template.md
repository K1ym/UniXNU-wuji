## 目标分支
- [ ] 目标分支为 `ipados27`（注：`main` 冻结归档；macOS 27.3 在独立新仓库推进）

## 改动摘要与动机
<!-- 单主题小 PR：简述解决了什么问题、改动了哪些文件 -->

## 验证级别（请诚实勾选）
- [ ] **L1（代码 / 单测）**：`git apply --check` / ASan+UBSan 单测 / 语法检查通过
- [ ] **L2（CI 编译）**：免费 `macos-26` CI 通过（已核对 `__TEXT_EXEC+__KLD` 与 `__DATA` 余量）
- [ ] **L3（实机验证）**：已在 Y700 五代 (`TB324ZC`) 通过 `fastboot boot` 内存启动验证
- [ ] **未实机测试**：标题已加上 `[Untested]`

## 安全与红线自检（必选）
- [ ] 未提交任何 Apple 二进制/IPSW、Qualcomm 固件、UEFI `Binaries/`、`*.bak` 临时文件
- [ ] 未泄露个人 `UNIXNU_UNIQUE_CHIP_ID`、`OWNER_DATA_VOLUME_UUID` 或 GitHub Token
- [ ] 未弱化 `private: true` 私有产物仓库校验
- [ ] 内核态 C/C++ 代码无 `float` / `double`（符合 `-mgeneral-regs-only`）
- [ ] 未取消屏蔽 SM8850 TLMM summary GIC INTID 240
- [ ] 未引入 `fastboot flash`、`data-reset=1`、`--init-data` 或破坏安卓 `userdata` 的行为

## 脱敏验证日志 / 测试输出
```text
（粘贴关键日志片段，如单测结果、段大小、wuji-diag 6278 遥测输出）
```