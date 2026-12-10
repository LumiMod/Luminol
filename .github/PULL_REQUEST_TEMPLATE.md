## 变更摘要

<!-- 简述本 PR 解决的问题或新增的能力，尽量保持职责单一。提交前请先阅读 CONTRIBUTING.md -->

- 影响范围（如 `plugins/xxx.c` / `tools/` / `docs/`）：
- 关联 Issue（如有）：
- UI 预览截图 / 真机实拍对比（如涉及界面或 HUD 变更）：

---

## 提交前自检清单（详参 [`CONTRIBUTING.md`](../CONTRIBUTING.md)）

- [ ] **硬件安全与 8.3 兼容**：全部路径与文件名符合 FAT32 8.3；未触碰 55 保护区与 `0x0F000000`；渲染/编码/关机热路径无阻塞 SD 写盘；未引导创建 `MC801e.upd`。
- [ ] **代码与分层边界**：PR 聚焦单一目标；非必要未改动 `sdk/` / `core/` / `loader/` / `safe-updater/` / `registry/`；如确需调整，已在上方说明原因、拆分独立 PR 并保持 ABI 向前兼容。
- [ ] **仓库与文档卫生**：未提交非必须的资源文件（示例 LUT `.cube`/`.vlt`/`.S5L`、音频 `.wav`、壁纸 `.S5B`、日志、固件、构建产物）；未提交重复或孤立文档，且 `python3 tools/check_docs.py` 通过。
- [ ] **UI 美观度与易用性**（如涉及界面）：符合整体纯黑原生风格与 `960×640` 可见视口规范，按键/拨盘交互顺手无穿透，并在上方附上了预览图。
- [ ] **内存管理与防泄漏**：单函数栈 `<= 1,024 B`（无 VLA）；`>= 16 KiB` 缓冲走 `api->heap_alloc/free`；DMA 缓冲满足 `64 B`（纹理 `128 B`）对齐；已注册 `api->register_deinit` 且多轮热加载/卸载无泄漏。

---

## 自测与验证记录

- `python3 tools/doctor.py`：（PASS / 备注）
- `python3 tools/check_docs.py`：（PASS / 备注）
- `python3 tools/build_devkit.py --mod-only --all-tests`：（PASS / 备注）
- **真机实测**（如尚未真机测试，请如实写明“仅 QEMU 仿真验证”）：
  - 机身与固件版本：
  - SD 卡格式（FAT32 `<= 32 GB` / exFAT）：
  - 实测场景（含开关机热启 / 休眠唤醒 / 菜单交互等）：
