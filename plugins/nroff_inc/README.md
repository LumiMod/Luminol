# `nroff_inc` — 视频 NR/锐化补丁共享核心

这个目录只有一份头文件：

```text
nroff_core.h
```

它是 S5 V2.90 视频 NR/锐化补丁的**唯一真相源**：

- 6 个站点、12 个半字；
- `MC801` 机型检查；
- “原厂值或补丁值”锚点检查；
- 安全写入顺序；
- D-cache clean/invalidate + SMP I-cache sync；
- apply / restore / all_are / any_patched。

## 当前用途

`plugins\nroff.c` 包含它，做成独立插件 `nroff.s5p`：

- 默认关闭；
- 菜单打开后，正常关机再开机生效；
- 录制中不还原；
- 失败不写；
- 不写 EEPROM/NAND。

## 以后并入 `v_patch` 时

`v_patch.c` 可以直接：

```c
#include "nroff_inc/nroff_core.h"

static NrofCoreCtx s_nrof_core;

/* 在 v_patch 的初始化里设置： */
s_nrof_core.sys = s_sys;

/* 在 v_patch 的启动收尾 / on_config_ready 里： */
if (nrof_core_model_ok() && nrof_core_check(&s_nrof_core)) {
    if (s_nrof_enabled)
        (void)nrof_core_apply(&s_nrof_core);
    else if (nrof_core_any_patched())
        (void)nrof_core_restore(&s_nrof_core);
}
```

注意：

- 不要复制第二份补丁表；
- 不要和 `v_patch` 的 `item_id`（当前 1–8）冲突；
- 不要改变 `v_patch` 原有的 `s_enabled` 语义；
- 仍然保持“开机应用 / 重启生效”，不要因为合并又引入热切换；
- 合并前按 `04_Research\repo_reviews\NROFF_VPATCH_MERGE_PLAN_20261210.md` 的清单逐项检查。

## 安全边界

- 只适用于 DC-S5 / DC-S5D（MC801，V2.90）；
- 不碰 `20_osdover` / `0x0F000000..0x0F9FFFFF`；
- 不写 NAND/EEPROM；
- 任何未知半字 => 不写、报 `ANCHOR_BAD`；
- 录制中不改代码。
