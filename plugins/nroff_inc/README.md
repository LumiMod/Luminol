# `nroff_inc` — 视频 NR/锐化关闭补丁核心（并入 `v_patch.s5p`）

本目录只包含一个头文件：

```text
nroff_core.h
```

它是 S5 V2.90 视频 NR/锐化补丁的**唯一真相源**：6 个站点、12 个半字、锚点校验、分步写入与还原。当前分支把它并入 `v_patch.s5p`，在「视频解锁」菜单中增加一个可逆开关。

---

## 1. 功能与边界

`v_patch.s5p` 在原有视频规格解锁之外，新增两行菜单：

```text
关闭视频降噪和锐化
降噪/锐化状态
```

- 默认关闭；
- 打开后**正常关机再开机**生效；
- 只改本次开机的 RAM 代码，不写 EEPROM/NAND；
- 拔电池或冷启动即回原厂；
- 关机/热卸载还原；录制中不改代码；
- 应用前核对 `MC801` 与 12 个半字，任一不符则不写并报「固件不匹配」。

> 本开关**不做热切换**。热切换方案曾评估，因视频流水线风险已放弃。

与独立插件的关系：本分支不包含 `nroff.s5p`。如果 SD 卡上同时存在旧的 `nroff.s5p`，请在 `LIST.TXT` 中只保留 `v_patch.s5p`，否则会出现两个独立开关。

---

## 2. 使用方式

```text
A:\S5_DK.BIN
A:\MODS\LIST.TXT        （只写 v_patch.s5p）
A:\MODS\v_patch.s5p
```

菜单入口：

```text
设置 → 其他 → Luminol → 视频解锁
```

生效流程：

1. 打开「关闭视频降噪和锐化」；
2. 状态显示「等待重启后生效」；
3. 正常关机再开机；
4. 状态显示「已生效（本次开机）」；
5. 想恢复：关掉开关，再关机开机；或直接拔电池/冷启动。

状态含义：

| 状态 | 含义 |
|---|---|
| `关闭（原厂画质）` | 未应用，12 个半字为原厂值 |
| `等待重启后生效` | 已保存请求，等待下次开机应用 |
| `已生效（本次开机）` | 本次开机已写入补丁 |
| `已生效（重启后恢复原厂）` | 已生效，但开关已关，下次开机还原 |
| `未生效：固件不匹配` | 机型/锚点不对，未写入 |
| `写入失败，请重启检查` | 写入或还原校验失败 |

---

## 3. 补丁表

来源：**S5 Unlocker（MIT）** 的 S5 V2.90 `PB2.tables.CINEMA_U16`。表已按低别名记录；写入时同时访问低别名与高别名（`| 0x80000000`）。

| 地址 | 原厂 | 补丁 |
|---|---|---|
| `0x06514FBC` | `D006` | `E006` |
| `0x0652DA84` | `201D` | `200B` |
| `0x067CD284` | `201E` | `200B` |
| `0x065256B4` | `4879 F24D 433C` | `2301 E7F9 BF00` |
| `0x067C936A` | `488B F64D 734E` | `2001 E0B5 BF00` |
| `0x06524AA8` | `4891 F64E 61F4` | `2001 E006 BF00` |

三个 6 字节站点为 `ldr + movw` → `movs + b + nop`。写入顺序：

- 应用：中间 → 最后 → 第一个；
- 还原：最后 → 第一个 → 中间；
- 每个半字：低别名写入 → `dcache_clean_inv` → 高别名写入 → `icache_sync_smp`；
- 每个站点写完后 `dsb sy; isb sy`。

该顺序保证每个中间状态都由 16 位分支跳过未完成的长指令。

---

## 4. 生命周期

`v_patch.c` 中的实现：

- `on_register()`：只注册 UI 与状态，不写代码；`_ui.9` 由 Core 的 `s5_ui_finalize_boot()` → `s5_ui_cfg_load()` 在启动阶段回放；
- `on_config_ready()`：核对机型与 12 个半字，并先同步真实 RAM 状态；在非录制、非实时取景且面板未打开时按开关应用或还原（保护 DevLink 热重载与 SD 热插拔不误改在途视频管线）；
- `on_deinit()`：录制中跳过；热卸载（`S5_DEINIT_UNLOAD`）时若实时取景、Luminol 面板打开或状态服务缺失则 fail-closed 跳过；正常关机（`S5_DEINIT_POWER_OFF`）在非录制态纯 RAM 还原。

补充约束：

- 开机 KV 回放（`s5_ui_finalize_boot()` → `set_val()`）不会写 KV/SD；`on_config_ready()` 之后的真实用户切换在非录制态下通过纯内存 `kv_set_i32()` 暂存 `_ui.9`（标脏 `g_kv_state.dirty`，由关闭菜单或关机前 `core_pre_power_off_flush()` 自动落盘），不阻塞 `uiTSK` 也不干扰「恢复默认设置」；
- 应用失败会尽力回滚，避免本次开机停在半补丁状态；
- 还原是否成功以实际半字状态为准，不只依赖内存标志。

---

## 5. 文件结构

```text
plugins/
├─ v_patch.c                  原有视频解锁 + 2 行 NR/锐化菜单
└─ nroff_inc/
   ├─ nroff_core.h            6 站点 / 12 半字 / 锚点 / 写入 / 还原
   └─ README.md               本文
```

相关文件：

```text
THIRD_PARTY_NOTICES.md          S5 Unlocker MIT 完整声明
tests/test_nroff_core.c         nroff_core.h Host 单测（含 ASan/UBSan）
tools/test_vpatch_nroff_qemu.py 合并版专项 QEMU（10 项）
tools/run_qemu_suite.py         注册 vpnroff 套件
docs/user/plugins.md            第 2 节 v_patch 使用说明
```

---

## 6. 安全边界

- 只适用于 **DC-S5 / DC-S5D（MC801，V2.90）**；
- 6 个地址都不在 `registry/s5_v29.json` 的 53 个保护区内；
- 不碰 `20_osdover` / `0x0F000000..0x0F9FFFFF`；
- 不写 NAND/EEPROM，不创建 `MC801e.upd`；
- 任何未知半字 => 不写、报 `ANCHOR_BAD`；
- 录制中不改代码且禁止切换开关；取景/面板打开/API 缺失时热重载与热卸载均 fail-closed 不改代码；
- 默认关闭，不默认启用。

---

## 7. 构建与测试

```bash
python3 tools/doctor.py
python3 tools/check_docs.py
python3 tools/build_devkit.py --mod-only --sanitize-host

python3 tools/run_qemu_suite.py --only vpatch,vpnroff,allplg
```

静态与门禁要求：

| 项目 | 基准 / 要求 |
|---|---|
| 产物 | `out/mods/v_patch.s5p`（严格 8.3，约 21 KiB，随 GCC 版本略有波动） |
| `.bss` / 最大函数栈 | `708 B`（`<= 64 KiB`）/ `184 B`（`<= 1,024 B`） |
| ABI 与卫生 | `NEON-VFPv4 (softfp)`、Zero-ARM-BLX、0 未定义外部符号 |
| Host 单测 | `tests/test_nroff_core.c`（Gate 2 + Gate 2+ ASan/UBSan） |
| QEMU 回归 | `vpatch` + `vpnroff`（10 项）+ `allplg`（18 插件共载） |

---

## 8. 出处与许可证

- **S5 Unlocker**：MIT License，`Copyright (c) 2026 Riley Deacon (rileydeacon.com)`；本插件使用其公开的 S5 V2.90 `CINEMA_U16` 地址/值表，代码为 Luminol 风格重写。完整 MIT 声明见 [`THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md)。
- **Lightbulb**：GPL-2.0-or-later；只借鉴产品思路与安全方法，未复制代码。
- **Luminol**：MIT；本插件按 S5P3 ABI v3 编写。
