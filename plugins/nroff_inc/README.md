# `nroff_inc` — 视频 NR/锐化关闭补丁核心

本目录是视频 NR/锐化补丁核心与开发说明。代码只有一份头文件：

```text
nroff_core.h
```

`nroff_core.h` 是 S5 V2.90 视频 NR/锐化补丁的**唯一真相源**。它同时服务两种打包：

- **standalone**：独立插件 `nroff.s5p`（推荐）；
- **merged**：并入 `v_patch.s5p`（备选，需维护者同意）。

---

## 1. 插件是什么

standalone `nroff.s5p` 给 DC-S5 / DC-S5D（MC801，V2.90）增加一个可逆的 **“0% 视频 NR + 锐化”** 开关；merged 版把同一个开关放进 `v_patch.s5p` 的「视频解锁」菜单。

两种打包的共同行为：

- 默认关闭；
- 打开后**正常关机再开机**生效；
- 只改本次开机的 RAM 代码，不写 EEPROM/NAND；
- 拔电池或冷启动即回原厂；
- 关机/热卸载还原；录制中不改代码；
- 失败不写，任何锚点不匹配直接报“固件不匹配”。

> 本插件**不做热切换**。热切换方案曾评估，因风险偏大已回退。

---

## 2. 使用方式

### 2.1 SD 卡布局

standalone：

```text
A:\S5_DK.BIN
A:\MODS\LIST.TXT
A:\MODS\nroff.s5p
```

`LIST.TXT` 增加一行：

```text
nroff.s5p
```

merged：

```text
A:\S5_DK.BIN
A:\MODS\LIST.TXT
A:\MODS\v_patch.s5p
```

`LIST.TXT` 只保留 `v_patch.s5p`，**不要**再放 `nroff.s5p`，否则会出现两个独立开关。

### 2.2 菜单入口

standalone：

```text
设置 → 其他 → Luminol → 视频降噪
```

merged：

```text
设置 → 其他 → Luminol → 视频解锁
```

两种入口都新增 3 行，文案略有差异：

| 版本 | 三行文案 |
|---|---|
| standalone | `关闭视频降噪和锐化` / `当前状态` / `说明` |
| merged | `关闭视频降噪和锐化` / `降噪/锐化状态` / `降噪/锐化说明` |

### 2.3 生效流程

1. 打开「关闭视频降噪和锐化」；
2. 状态显示“等待重启后生效”；
3. 正常关机再开机；
4. 状态显示“已生效（本次开机）”；
5. 想恢复：关掉开关，再关机开机；或直接拔电池/冷启动。

### 2.4 状态说明

| 状态 | 含义 | 出现版本 |
|---|---|---|
| `关闭（原厂画质）` | 未应用，12 个半字为原厂值 | 两者 |
| `等待重启后生效` | 已保存请求，等待下次开机应用 | 两者 |
| `已生效（本次开机）` | 本次开机已写入补丁 | 两者 |
| `已生效（重启后恢复原厂）` | 已生效，但开关已关，下次开机还原 | 两者 |
| `已生效（录制中，暂不还原）` | 录制中跳过卸载还原 | standalone 状态行 |
| `已生效（取景中，下次开机还原）` | 取景中热卸载跳过还原 | standalone 状态行 |
| `未生效：固件不匹配` | 机型/锚点不对，未写入 | 两者 |
| `写入失败，请重启检查` | 写入后校验失败 | 两者 |

> merged 版同样有“录制中跳过还原、取景中热卸载跳过”的保护，但 `v_patch` 的状态行不显示这两条独立状态。

---

## 3. 技术路线

补丁来自 **S5 Unlocker（MIT）** 的 S5 V2.90 `CINEMA_U16` 表，共：

- **6 个站点**
- **12 个半字**

| 地址 | 原厂 | 补丁 |
|---|---|---|
| `0x06514FBC` | `D006` | `E006` |
| `0x0652DA84` | `201D` | `200B` |
| `0x067CD284` | `201E` | `200B` |
| `0x065256B4` | `4879 F24D 433C` | `2301 E7F9 BF00` |
| `0x067C936A` | `488B F64D 734E` | `2001 E0B5 BF00` |
| `0x06524AA8` | `4891 F64E 61F4` | `2001 E006 BF00` |

standalone 执行流程：

1. `on_register()`：只注册 UI 和状态，不写代码；
2. `on_config_ready()`：核对 `MC801` 机型字符串与 12 个半字，按开关应用或还原；
3. `on_deinit()`：关机/热卸载还原；录制中跳过；取景中仅在热卸载时跳过，等下次开机还原。

merged 执行流程：

- `v_patch` 的 `on_config_ready()` 调用同一套 `nrof_core_apply()` / `nrof_core_restore()`；
- `on_deinit()` 调用 `vp_nroff_restore()`，录制/取景门控与 standalone 相同；
- 不复制第二份补丁表。

写入顺序：

- 3 半字站点：应用 `中间 → 最后 → 第一个`；还原 `最后 → 第一个 → 中间`；
- 每个半字：低别名写入 → `dcache_clean_inv` → 高别名写入 → `icache_sync_smp`；
- 每个站点写完后执行 `dsb sy; isb sy`。

---

## 4. 文件结构

standalone：

```text
plugins/
├─ nroff.c                    插件 UI / 生命周期
└─ nroff_inc/
   ├─ nroff_core.h            6 站点 / 12 半字 / 锚点 / 写入 / 还原
   └─ README.md               本文
```

merged：

```text
plugins/
├─ v_patch.c                  原有视频解锁 + 3 行 NR/锐化菜单
└─ nroff_inc/
   ├─ nroff_core.h            6 站点 / 12 半字 / 锚点 / 写入 / 还原
   └─ README.md               本文
```

相关文件：

```text
THIRD_PARTY_NOTICES.md          S5 Unlocker MIT 完整声明
tools/test_nroff_qemu.py        standalone 专项 QEMU（7 项）
tools/test_vpatch_nroff_qemu.py merged 专项 QEMU（4 项）
tools/test_all_plugins_qemu.py  standalone 共载测试已加入 nroff.s5p
tools/run_qemu_suite.py        standalone 注册 nroff；merged 注册 vpnroff
docs/user/plugins.md           第 18 节使用说明
```

---

## 5. 安全边界

- 只适用于 **DC-S5 / DC-S5D（MC801，V2.90）**；
- 6 个地址都不在 `s5_redlines.h` 的 49 个保护区内；
- 不碰 `20_osdover` / `0x0F000000..0x0F9FFFFF`；
- 不写 NAND/EEPROM，不创建 `MC801e.upd`；
- 严格 FAT32 8.3：`nroff.s5p`；
- 任何未知半字 => 不写、报 `ANCHOR_BAD`；
- 录制中不改代码；取景中热卸载不改代码；
- 默认关闭，不默认启用。

---

## 6. 构建与测试

```bash
python3 tools/doctor.py
python3 tools/check_docs.py
python3 tools/build_devkit.py --mod-only

# standalone
python3 tools/run_qemu_suite.py --only nroff,allplg

# merged
python3 tools/run_qemu_suite.py --only vpnroff,vpatch,allplg
```

当前构建结果：

| 项目 | standalone `nroff.s5p` | merged `v_patch.s5p` |
|---|---|---|
| 大小 | 2,732 B | 20,876 B |
| SHA-256 | `4C1E1D8CEDEBF55E5BA53DF61CFE279C7AAEB672C0D084C7D2CCB6025405B0B7` | `0F80DF71875999E245C2490C4DB6E28EEC08AA1E9DB7784469736CBD9A8A0A19` |
| 构建门禁 | 5/5 PASS | 5/5 PASS |
| 专项 QEMU | `nroff` 7/7 PASS | `vpnroff` 4/4 PASS；`vpatch` 16/16 PASS |
| 插件共载 | 19/19 PASS | 18/18 PASS |
| 全 L2 | 20/21（仅既有 `hdrgm` 夹具超时） | 未单独跑全 L2 |
| 真机 | **实测有效** | 仅 QEMU |

> `--sanitize-host` 在本机因缺少 libasan/libubsan 未跑；L3 `pvc03v` 需 Linux 环境。

---

## 7. 如维护者选择并入 `v_patch`

`v_patch.c` 可以直接包含：

```c
#include "nroff_inc/nroff_core.h"

static NrofCoreCtx s_nroff_core;

/* 在 v_patch 的初始化里设置： */
s_nroff_core.dcache_clean_inv = s_api->dcache_clean_inv;
s_nroff_core.icache_sync_smp = s_api->icache_sync_smp;

/* 在 v_patch 的启动收尾 / on_config_ready 里： */
if (nrof_core_model_ok() && nrof_core_check(&s_nroff_core)) {
    if (s_nroff_enabled)
        (void)nrof_core_apply(&s_nroff_core);
    else if (nrof_core_any_patched())
        (void)nrof_core_restore(&s_nroff_core);
}
```

注意：

- 不要复制第二份补丁表；
- 不要和 `v_patch` 的 `item_id`（当前 1–8）冲突；建议用 9/10/11；
- 不要改变 `v_patch` 原有的 `s_enabled` 语义；
- 仍然保持“开机应用 / 重启生效”，不要因为合并又引入热切换；
- 还原要放在 `v_patch` 现有的“录制中不写”保护下，并保留取景中热卸载门控。

---

## 8. 出处与许可证

- **S5 Unlocker**：MIT License，`Copyright (c) 2026 Riley Deacon (rileydeacon.com)`；本插件使用其公开的 S5 V2.90 `CINEMA_U16` 地址/值表，代码为 Luminol 风格重写。完整 MIT 声明见 [`THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md)。
- **Lightbulb**：GPL-2.0-or-later；只借鉴产品思路与安全方法，未复制代码。
- **Luminol**：MIT；本插件按 S5P3 ABI v3 编写。
