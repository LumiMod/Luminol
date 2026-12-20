# 为 Luminol (`lumix-s5-devkit`) 贡献代码指南

欢迎为 **Luminol（Panasonic LUMIX DC-S5 / DC-S5D V2.90 扩展固件与热插拔插件套件）** 贡献代码！  
本项目运行在裸机 ARMv7 RTOS 与真实相机硬件之上，提 PR 前请先速览本指南与 [`AGENTS.md`](AGENTS.md)（架构总览、硬件红线与文档索引）。

---

## 一、安全基线与分层原则

1. **严格遵守硬件红线**：详参 [`AGENTS.md`](AGENTS.md) 与 [`docs/guides/core-engineering.md`](docs/guides/core-engineering.md)（55 保护区、`0x0F000000` 禁写、严禁 `MC801e.upd`、FAT32 8.3、`FS_OPEN=0x0001`、热路径零阻塞写盘）。引入新固件地址须附反汇编或实机/QEMU 依据；高风险未实测插件请标注 `[不稳定测试版]` 并在默认 `LIST.TXT` 中注释关闭。
2. **非必要不改动底层**：优先在 `plugins/` 层基于现有 ABI v3 服务实现功能，避免为单插件私有需求修改 `sdk/`、`core/`、`loader/`、`safe-updater/` 或 `registry/`。确需改动底层时：
   - 先开 Issue 对齐，拆为独立极简 PR；
   - ABI 仅在结构体**尾部追加**并同步更新 `struct_size`，保持向前兼容；
   - 勿手改 `sdk/include/generated/*`，改 [`registry/s5_v29.json`](registry/s5_v29.json) 后运行 `python3 tools/sdkgen.py`；
   - `loader/` 与 `safe-updater/` 涉及刷机与救砖安全，改动须附完整反汇编、`--strict` 与 L3 `pvc03v` 验证。
3. **单一职责与干净基线**：一个 PR 聚焦一件事；提交前同步最新主干，不夹带无关格式化改动。
4. **内存、缓存与生命周期规范**：严格遵循 [`docs/reference/memory-map.md`](docs/reference/memory-map.md) 与 [`plugins/AGENTS.md`](plugins/AGENTS.md)——`-Wall -Wextra -Werror` 零告警、默认启用硬件 VFPv4/NEON (`softfp`，严禁 `hard` 与 `libm` 外部符号)、单函数栈 `<= 1,024 B`、`>= 16 KiB` 缓冲走 `api->heap_alloc()`、DMA `64 B`（纹理 `128 B`）对齐，并实现 `S5PluginDesc::on_deinit(ctx, reason)`（区分 `UNLOAD` 与 `POWER_OFF`，多轮热卸载 `heap_get_stats()` 归零）。

---

## 二、仓库与文档卫生

1. **禁止提交非必须资源与二进制资产**：
   - 不提交个人或示例媒体（`.cube` / `.vlt` / `.S5L` / `.wav` / `.pcm` / `.S5B` / `.png` / `.jpg`），建议由 `tools/` 脚本本地生成或在 Release 分享；
   - 不提交官方固件（`*.bin` / `*.upd`）、EEPROM 备份、实机日志（`*.LOG`）、照片或编译产物（`build/`、`out/`、`*.s5p`、`*.o`、`*.elf`）；
   - 辅助工具请用跨平台 Python 3 写入 `tools/`，勿提交单平台批处理脚本；测试样本由脚本程序化生成。
2. **遵循四象限 SSOT 文档体系**：
   - 直接修订对应权威文档（`docs/user/`、`docs/guides/`、`docs/reference/`、`docs/design/`），勿新建内容重叠的文档副本；
   - 与上游的阶段性差异、改造记录请写在 PR Description / Commit Message 中，勿作为永久文档入库；
   - 确需新增 `docs/**/*.md` 时，同步在 [`docs/README.md`](docs/README.md) 与 [`AGENTS.md`](AGENTS.md) 登记并通过 `python3 tools/check_docs.py`。

---

## 三、UI 美观度与易用性要求

1. **视觉统一与克制**：延续纯黑高对比原生美学，优先使用声明式 UI 组件（一/二级纵向条、开关/数值/枚举、弹窗、Toast），不随意修改全局字号与配色。
2. **严守 `960×640` 可见视口**：全部菜单、弹窗与 HUD 须约束在 `960×640` 可见区内（弹窗单行建议 `<= 22` 全角字），避免裁切、重叠或大面积遮挡取景。
3. **直觉交互与预览截图**：贴合机身按键/拨盘习惯且不穿透底层菜单，高风险操作配二次确认与 Toast；涉及界面改动的 PR 请附 QEMU 渲染图、`s5_dev.py screen` 截屏或实机照片。

---

## 四、本地验证与提交流程

完整 L0–L3 验证体系见 [`docs/guides/testing-and-qemu.md`](docs/guides/testing-and-qemu.md)。提交 PR 前请跑通：

```bash
python3 tools/doctor.py                                  # L0 预检（含 check_docs.py）
python3 tools/build_devkit.py --mod-only --all-tests     # 插件/Core 构建 + 5 门禁 + Host + L2/L3 QEMU
# 若改动涉及底座 / Loader / Safe-Updater：
python3 tools/build_devkit.py --official <path/to/S5___V29.bin> --all-tests
node safe-updater/tools/verify_s5_v29_flash_safety.mjs out/S5___V29_DEVKIT_NET.bin --strict --allow-partition rootfs1
```

- **强制 AI Code Review 门禁**：**所有代码提交与 PR**（含新增模块、功能改动与缺陷修复）在提交前均须按 [`docs/guides/ai-code-review.md`](docs/guides/ai-code-review.md) 执行 AI Code Review，并**解决审阅报出的全部非「设计如此」问题**；若某条确属「设计如此（By Design）」，须在 PR 描述或代码注释中写明技术理由与边界前提。
- 新增插件请配套 L2 QEMU 回归脚本并接入 `tools/run_qemu_suite.py`；修复 Bug 请补 Host/QEMU 回归断言（测试桩按原厂反汇编建模，禁止“循环自证”）。
- Commit / PR 标题推荐 Conventional Commits：`feat(lut17): ...` / `fix(v_patch): ...` / `refactor(sdk): ...` / `docs(user): ...`。

---

## 五、PR 提交前自检清单（请复制到 PR 描述）

- [ ] **硬件安全与 8.3 兼容**：路径/文件名符合 FAT32 8.3；未触碰 55 保护区与 `0x0F000000`；热路径无阻塞写盘；未引导创建 `MC801e.upd`。
- [ ] **分层与 ABI 边界**：PR 职责单一；非必要未改动 `sdk/core/loader/safe-updater/registry`（如改动已说明并保持 ABI 向前兼容）。
- [ ] **仓库与文档卫生**：无媒体/固件/构建产物；无重复或孤立文档；`python3 tools/check_docs.py` 通过。
- [ ] **内存与生命周期**：栈 `<= 1,024 B`、`>= 16 KiB` 走 `api->heap_alloc()`、DMA `64 B`（纹理 `128 B`）对齐、已实现 `on_deinit` 且多轮热卸载无泄漏。
- [ ] **UI 体验（如涉及）**：符合 `960×640` 视口与整体风格，已附截屏/实拍对比。
- [ ] **AI Code Review（全提交必检）**：本次全部改动已按 [`docs/guides/ai-code-review.md`](docs/guides/ai-code-review.md) 完成 AI Code Review，已解决所有非「设计如此」问题（如有设计如此保留项已在 PR 中写明理由）。
- [ ] **自测结果**：`doctor.py` / `build_devkit.py --mod-only --all-tests` 结果，及实机验证范围（机型、SD 卡格式与场景；未实机测试请如实注明）。
