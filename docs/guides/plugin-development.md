# Lumix DC-S5 (V2.90) DevKit 插件开发全生命周期指南

> **定位（唯一权威来源）**：编译环境配置、6 阶段插件开发流程、`my_mod.c` 完整实战模板、声明式 UI/弹窗/KV 用法、SD 卡目录与 `LIST.TXT` 规则、以及构建/加载错误码速查。  
> **文档路由**：总览见 [`README.md`](../../README.md)，AI Agent 速查见 [`AGENTS.md`](../../AGENTS.md)，ABI/vtable 见 [`abi-v3.md`](../reference/abi-v3.md)，核心铁律与视频/LUT/CDU/NEON 实战见 [`core-engineering.md`](core-engineering.md)，新机刷机与救砖见 [`install-and-rescue.md`](../user/install-and-rescue.md)。

---

## 一、编译与验证环境依赖

| 层级 | 依赖项 | 要求 / 用途 | 探测 / 安装 |
| :--- | :--- | :--- | :--- |
| **最小插件编译** | **ARM GNU Toolchain** (`arm-none-eabi-gcc`/`objcopy`) | GCC `14.2+`，编译 ARMv7-A Cortex-A7 Thumb-2 `.s5p` 插件与 `S5_DK.BIN` | 自动探测 `S5_ARM_BIN` / `PATH`（可用 `--arm-bin` 覆盖） |
| **最小插件编译** | **Python 3** + `capstone` / `pyelftools` | Python `3.10+`，构建脚本、反汇编审计（SoftFP-ABI / Zero-ARM-BLX / 8.3）与 `S5P3` 封装 | `pip install -r requirements.txt`（**零外部 TTF 字体依赖**，Core 文本直调相机原生 FDL 矢量字库） |
| **完整门禁与仿真** | **Node.js** (`>= 20.15`，零 npm 依赖) + 宿主 **`gcc`** | 5 轮 AES-128-CBC 拆包/打包、Safe-Updater v2.1 `--strict` 与 Gate 2 Host 单测 | 系统 `PATH` 中的 `node` / `gcc` |
| **完整门禁与仿真** | **QEMU ARM** (`qemu-system-arm` `8.2+`) + `Pillow`/`numpy`（可选） | L2 HLE 5 套件（46 项）及 L3 `pvc03v` 全启动链（`./qemu/build_qemu.sh`）；`Pillow`/`numpy` 仅用于可视化/LUT 测试 | 自动探测 `S5_QEMU` / `qemu/build/qemu-system-arm` / `PATH` |

**一键环境体检**：

```bash
python3 tools/doctor.py
```

---

## 二、插件全生命周期总览

```mermaid
flowchart LR
    S1["1. 规划与寻址<br/>查 s5_v29.json<br/>定 UI 形态/Hook 点"] --> S2["2. 编码实现<br/>plugins/my_mod.c<br/>纯 C + S5CoreApi"]
    S2 --> S3["3. 编译与静态审计<br/>8.3 / SoftFP-ABI / 栈<=1KB<br/>Reloc 白名单 -> .s5p"]
    S3 --> S4["4. 自动化验证<br/>Host 单测 + QEMU<br/>(L2 + L3)"]
    S4 --> S5["5. SD 卡部署<br/>deploy_sd.py 或手动拷入<br/>显式写入 LIST.TXT"]
    S5 --> S6["6. 维护与演进<br/>全局设置查状态 / 调序<br/>停用自动清理 KV"]
    S6 -.->|"日常迭代仅重编 .s5p<br/>0 次擦写 NAND"| S2
```

统一底座（`out/S5___V29_DEVKIT_NET.bin`，仅改 `[03] program` 与 `[30] rootfs1`，46/48 分区与官方 0 字节差异）仅需刷一次；插件从开发、升级到卸载全程只读写 SD 卡，拔卡 100% 退回纯净原厂（菜单入口自动还原为原厂「在线使用手册」）。

---

## 三、阶段 1：规划 UI 形态、核查地址与资源预算

### 1. 自主决定插件 UI 形态

控制面板（机身入口：**「设置 → 其他 → Luminol」**）运行在全屏纯黑模式（`#000000`，可见区 `960×640`）：左侧为类官方一/二级纵向条，右侧主列表每页 `7` 行。插件在 `on_register(ctx)` 中完全自主选择形态：

| 插件 UI 形态 | 注册方式 | 左侧纵向条表现 | 「全局设置 → 插件管理」可见？ |
| :--- | :--- | :--- | :---: |
| **无菜单（纯后台）** | 不调用 `ui_add_l1_tab` / `ui_register_item` | 不占任何槽位 | 是（`SET` 开关 / `DISP` 查基址与占用） |
| **仅一级菜单** | `l1 = ui_add_l1_tab("名称", FOURCC)` → 直接 `ui_register_item(l1, &item)` | 选中时自动隐藏二级条、展宽右侧区 | 是 |
| **一级 + 二级菜单** | `l1 = ui_add_l1_tab(...)` → `l2 = ui_add_l2_tab(l1, "子分类")` → `ui_register_item(l2, &item)` | 选中时自动展开二级纵向条 | 是 |
| **直挂根页（兼容）** | `ui_register_item(S5_UI_PAGE_ROOT, &item)` | 有条目时自动生成「插件功能」一级条 | 是 |
| **HUD / 模态弹窗** | `ui_register_hud()` / `ui_show_dialog()` | 弹窗带 72% 压暗遮罩居中浮层 | 是 |

框架会在左侧一级条末尾自动追加内置 **`全局设置`**，含 **`插件管理`**（进入时自动扫描 `MODS\*.s5p`；已启用插件按当前加载顺序排在前面，未启用插件按字母序排在后面；`SET` 一键开关、前后拨轮调整已启用插件顺序并写入 `LIST.TXT`，重启相机后生效，`DISP` 看代码/BSS/基址）与 **`配置管理`**（立即保存 / 恢复默认二次确认 / 已启用数与剩余内存）。

### 2. 核查目标地址与三层内存资源预算

- 查阅唯一真相源 [`registry/s5_v29.json`](../../registry/s5_v29.json)（`128` 函数符号 + `26` RAM 变量/数组 + `30` Hook 指纹；子系统地址见 [`hardware-and-fw.md`](../reference/hardware-and-fw.md)）。
- **Hook 双硬红线**：不得落入 **55 个运行时保护区**（命中返 `-2`）；`hook_inline()` 目标前 4B 序言不得含 PC 相对指令/`IT` 块（命中返 `-5`，改对其调用点用 `hook_bl()`）。
- **三层内存预算**（完整地址边界与防泄漏守卫见 [`memory-map.md`](../reference/memory-map.md)）：
  - **Tier 0 — 3 段插件竞技场（`1,012 KiB`，仅放代码与小状态）**：上限 `24` 并发插件，Best-Fit + 卸载即合并；单 `.s5p` 链接上限 `384 KiB`（DevLink 热推送 `256 KiB - 32 B`），建议 `.bss <= 64 KiB`。
  - **Tier 1 — Core 托管动态 DRAM 堆（`16 MiB` 实机 / `4.53 MiB` PB3 兜底）**：`>= 16 KiB` 缓冲统一走 `api->heap_alloc(size, align)` / `heap_free(ptr)`，强制 `>= 64 B` 对齐、按调用者 PC 记账、卸载或初始化失败自动兜底回收。
  - **Tier 2 — 栈 / UI / KV**：单函数栈 `<= 1,024 B`（禁 VLA）；UI 上限 `64` 页 / `320` 条目 / `16` HUD；单插件 KV `4 KiB`（全局 `32 KiB` / `320` 条目）。

---

## 四、阶段 2：编写插件源码

### 1. 必须遵守的 8 条编码与生命周期约束

1. **严格 FAT32 8.3 文件名**：`plugins/<stem>.c`、`<stem>.s5p` 及读写的所有 SD 路径段必须为 ASCII `[A-Za-z0-9_-]`，主名 `1..8`、扩展名 `0..3`（防止 `<= 32 GB` FAT32 卡返 `0xA402`）。
2. **零外部链接符号**：仅 `#include "s5_plugin_abi.h"`，全部能力经 `const S5CoreApi *api` 调用；字符串/内存辅助函数请写 `static`。
3. **默认硬件 FPU / NEON (`softfp`，严禁 `hard` 与 `libm`/`libgcc`)**：所有插件默认以 `-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=softfp` 编译，可直接使用 `float`/`double` 基础运算（`+ - * /`、比较及 32 位整型互转）与 `<arm_neon.h>`（无需添加任何 `/* S5_ALLOW_NEON */` 注释）；但裸机 `-nostdlib -fno-builtin` 无 `libm`/`libgcc`，平方根请用内联 `vsqrt.f32`/`vsqrt.f64`（勿直接调 `sqrtf`），超越函数（`sinf`/`powf` 等）须自行实现，避免 64 位整型与浮点直转（会引入 `__aeabi_l2f`/`__aeabi_d2lz`），且严禁 `-mfloat-abi=hard`。
4. **分层内存放置（小态进 `.bss`，大缓冲走 `api->heap_alloc`）**：小型控制状态与 `< 16 KiB` 缓冲放 `static` 全局变量（加载器自动清零）；**`>= 16 KiB` 大数据缓冲（LUT、壁纸、音频 PCM、帧缓存等）一律使用 `api->heap_alloc(size, align)` 按需分配并在不用时 `api->heap_free(ptr)`**，严禁手写 `07_postboot3` 硬编码地址或直接裸调官方 `0x067E2E80`！
5. **DMA 缓冲 64B L1 缓存行对齐**：任何参与 SDMMC/音频/显示 DMA 的静态缓冲必须标注 `__attribute__((aligned(64)))`（Cortex-A7 L1 D-Cache 线宽 64 B，避免与相邻变量共享缓存行被 `dcache_clean_inv` 误伤）；使用 `api->heap_alloc` 时默认已满足 `>= 64 B` 对齐（DMP 位图/音频 DMA 请传 `align = 128u`）。
6. **零非对齐访问**：强制 `-mno-unaligned-access`，二进制反序列化逐字节拼装。
7. **持久化 `next_fn_slot` 与安全 FS**：传给 `hook_bl`/`hook_inline` 的 `&s_next_fn` 必须为 `static` 全局变量，**严禁传栈局部变量**；SD 读写统一走 `api->file_read_all/write_all`，写共享 RAM / YUV / 音频缓冲后必调 `api->dcache_clean(addr, len)`。
8. **强制实现 `S5PluginDesc::on_deinit(ctx, reason)` 善后契约**：凡是创建了 RTOS 工作线程、修改了硬件/固件指针表（如 ISP LUT 槽、声效描述符表、原地 RAM 补丁）或持有 DMA 缓冲的插件，必须在 `S5PluginDesc` 中声明 `.on_deinit`。Core 会在 **DevLink 热卸载**（`S5_DEINIT_UNLOAD`）、**热重载** 以及 **电源开关热重启（`S5_DEINIT_POWER_OFF`）** 前统一回调 `on_deinit(ctx, reason)`——标准拆卸顺序为：**① 置停标并排空在途回调/工作线程 → ② 还原固件指针表/原地补丁/移除 Hook → ③ 仅在 `S5_DEINIT_UNLOAD` 时 `heap_free()` 释放动态缓冲**（严禁在 `S5_DEINIT_POWER_OFF` 路径执行阻塞 sleep 或 SD I/O，因为关机路径文件系统已卸载）。

> **Core 自动兜底回收机制**：即使插件因 `on_register()` 返回非 0 失败或被 DevLink 强制热卸载，Core 也会在执行 `on_deinit()` 后自动依次执行：原子释放服务 → 摘除定时/网络/按键/Photo/UI/Hook → 等待 UI 渲染、UI 回调与调度器静默（超时进入 `S5_PLG_QUIESCING` 保护代码页不被覆盖）→ `s5_heap_free_owner(slot)` 自动回收全部未释放堆块 → 合并回收插件 Arena 空闲段。

### 2. 完整实战模板（`plugins/my_mod.c`）

```c
#include <stddef.h>
#include "s5_plugin_abi.h"

#define VA_LV_STYLE_CALLSITE 0x066AE7C4u /* Live View 专属调用点（勿 inline 0x066A07F4） */
#define FOURCC_MYMOD         0x444F4D59u /* "YMOD" — 唯一 4 字节插件标识 */
#define MY_WORK_BUF_BYTES    (64u * 1024u)

typedef int (*lv_style_fn)(uint32_t style);

static const S5CoreApi *s_api        = 0;
static S5KvHandle       s_kv         = S5_KV_INVALID_HANDLE;
static lv_style_fn      s_next_style = 0;
static S5HookId         s_id_style   = S5_HOOK_INVALID_ID;
static uint8_t         *s_work_buf   = 0; /* >=16 KiB 大缓冲走 Core 动态 DRAM 堆，不占 Arena */

static int32_t          s_enabled    = 0;
static int32_t          s_strength   = 50;
static uint32_t         s_hit_count  = 0u;

/* 0. 生命周期善后回调：DevLink 热卸载 / 重载 / 关机热启前自动触发（禁阻塞 SD I/O！） */
static void my_on_deinit(void) {
    s_enabled = 0;
    if (s_work_buf && s_api &&
        s_api->struct_size >= (uint32_t)(offsetof(S5CoreApi, heap_free) + sizeof(s_api->heap_free)) &&
        s_api->heap_free) {
        s_api->heap_free(s_work_buf);
        s_work_buf = 0;
    }
}

/* 1. 链式 Hook：执行后传递给 s_next_style（LIST.TXT 下一插件或原厂） */
static int my_lv_style_gate(uint32_t style) {
    s_hit_count++;
    int ret = s_next_style ? s_next_style(style) : 0;
    if (s_enabled && ret == 0 && style == 0x20u)
        return 1;
    return ret;
}

/* 2. UI 控件回调 */
static int32_t my_get_i32(void *ctx) { return *(int32_t *)ctx; }
static void    my_set_bool(void *ctx, int32_t v) { *(int32_t *)ctx = v ? 1 : 0; }
static void    my_set_pct(void *ctx, int32_t v) {
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    *(int32_t *)ctx = v;
}
static int32_t my_hits_get(void *ctx) { (void)ctx; return (int32_t)s_hit_count; }

/* 3. 模态弹出框：btn_idx = 0(左) / 1(右) / -1(按 Q/PLAY/BACK 取消) */
static void my_reset_dialog_cb(void *ctx, int32_t btn_idx) {
    (void)ctx;
    if (!s_api) return;
    if (btn_idx == 1) {
        s_strength = 50;
        if (s_kv != S5_KV_INVALID_HANDLE) {
            (void)s_api->kv_set_i32(s_kv, "strength", s_strength);
            (void)s_api->kv_flush();
        }
        s_api->ui_toast("已重置为默认强度 50%", 1500u);
    } else {
        s_api->ui_toast("已取消重置", 1200u);
    }
}

static void my_open_reset_dialog(void *ctx) {
    (void)ctx;
    if (!s_api) return;
    static const S5UiDialogSpec dlg = {
        .title       = "重置参数确认",
        .message     = "确定将插件强度重置为 50% 吗？\n左右键切换按钮，SET 确认，Q 取消。",
        .btn_left    = "取消",
        .btn_right   = "确认",
        .default_btn = 0u,
        .on_result   = my_reset_dialog_cb,
    };
    (void)s_api->ui_show_dialog(&dlg);
}

/* 4. 插件 ABI v3 生命周期与唯一入口（放 .text.s5_plugin_entry 段；on_register 返回非 0 自动回滚全部资源） */
static S5CoreApi s_api_store;

static int my_on_register(const S5PluginCtx *ctx) {
    if (s5_plugin_bind_api(ctx, &s_api_store) != 0)
        return -1;
    const S5CoreApi *api = &s_api_store;
    s_api = api;

    /* 按需从 Core 16 MiB 托管 DRAM 堆申请大缓冲区（64B/128B 对齐，卸载自动兜底回收） */
    if (api->heap_alloc) {
        s_work_buf = (uint8_t *)api->heap_alloc(MY_WORK_BUF_BYTES, 64u);
    }

    s_kv = api->kv_open_self();
    if (s_kv != S5_KV_INVALID_HANDLE) {
        int32_t saved_str = 50;
        if (api->kv_get_i32(s_kv, "strength", &saved_str) == S5_KV_OK)
            s_strength = saved_str;
    }

    if (api->hook_bl(VA_LV_STYLE_CALLSITE, (void *)my_lv_style_gate,
                     &s_id_style, (void **)&s_next_style) != S5_HOOK_OK) {
        return -2;
    }

    S5UiHandle l1_my  = api->ui_add_l1_tab("示例插件", FOURCC_MYMOD);
    if (l1_my < 0) return -3;
    S5UiHandle l2_ctl = api->ui_add_l2_tab(l1_my, "常用设置");
    S5UiHandle l2_adv = api->ui_add_l2_tab(l1_my, "进阶参数");
    if (l2_ctl < 0 || l2_adv < 0) return -4;

    static const S5UiItemSpec item_sw = {
        .plugin_fourcc = FOURCC_MYMOD, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "示例解锁开关",
        .ctx = &s_enabled, .get_val = my_get_i32, .set_val = my_set_bool,
    };
    static const S5UiItemSpec item_pct = {
        .plugin_fourcc = FOURCC_MYMOD, .item_id = 10u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "效果强度",
        .int_min = 0, .int_max = 100, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
        .ctx = &s_strength, .get_val = my_get_i32, .set_val = my_set_pct,
    };
    static const S5UiItemSpec item_live = {
        .plugin_fourcc = FOURCC_MYMOD, .item_id = 11u, .kind = S5_UI_INFO,
        .flags = S5_UI_FLAG_LIVE, .label = "命中计数", .refresh_ms = 100u,
        .get_val = my_hits_get,
    };
    static const S5UiItemSpec item_rst = {
        .plugin_fourcc = FOURCC_MYMOD, .item_id = 12u, .kind = S5_UI_ACTION,
        .label = "重置为默认值", .on_action = my_open_reset_dialog,
    };
    if (api->ui_register_item(l2_ctl, &item_sw) < 0)   return -5;
    if (api->ui_register_item(l2_ctl, &item_pct) < 0)  return -6;
    if (api->ui_register_item(l2_adv, &item_live) < 0) return -7;
    if (api->ui_register_item(l2_adv, &item_rst) < 0)  return -8;

    S5_API_LOG(api, "[my_mod] initialized\n");
    return 0;
}

static void my_on_deinit_v3(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    (void)reason;
    my_on_deinit();
}

static const S5PluginDesc g_my_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "my_mod",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = my_on_register,
    .on_config_ready = 0,
    .on_deinit       = my_on_deinit_v3,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_my_desc;
}
```

### 3. UI 交互、原生 FDL 矢量字库与 KV 持久存储要点

- **弹窗 & Toast**：`ui_toast(msg, ms)` 轻量不夺焦点；`ui_show_dialog(&spec)` 支持单/双按钮（`btn_right=NULL` 为单按钮）、`\n` 与按列宽自动换行（最多 4 行），显示期间自动 74% 压暗遮罩并独占全部物理按键。
- **3 级刷新**：L1（按键事件驱动，空闲 0 开销）、L2（后台改态后调 `api->ui_invalidate()`，内置 50ms 防抖）、L3（`S5_UI_FLAG_LIVE` + `refresh_ms` 默认 100ms / 最快 50ms，FNV-1a 文本哈希未变不重绘）。
- **物理按键语义**：上/下/拨轮移光标，左/右在 `一级条 ↔ 二级条 ↔ 右侧列表` 间切列（存在三列菜单且进入最右侧列表时，最左侧一级主菜单自动折叠为竖线指示栏），前后拨盘在列表内 `-1/+1`，`SET`/`AF-ON`/摇杆中键确认，`Q.MENU`/`PLAY`/`BACK` 关弹窗或保存退出，`DISP.` 查看被省略为 `...` 的条目全文（恢复默认位于 **「全局设置 → 配置管理」**）。
- **原生官方 FDL 矢量字库（无需补字、零 TTF 依赖）**：`S5_DK.BIN` 直接调用相机 `05_postboot1` 原生 FDL 矢量字库引擎，复用 `2,411` 基础/ASCII/全角标点字形 + `20_osdover` 内置 `21,107` 简中字形（含 **`20,902/20,902` 全部 Unicode 基本汉字 `U+4E00..U+9FA5`**，100% 覆盖 GB2312 一二级汉字）。插件文案可任意使用中英文与标点，**永远不需要重新生成字库或重编 `S5_DK.BIN`**。
- **统一单文件安全暂存 KV 存储（`A:\S5_UD_A.BIN`，`KV3 ` v1）**：`api->kv_open_self()` 按规范化插件名自动隔离；支持 `i32/u32/i64/str/blob`（单值 `<= 1024 B`）及 `S5_UI_FLAG_PERSIST` 控件托管；写入期经临时 `A:\S5_UD_T.BIN` 安全暂存后提交并清理（升级自动迁移清理旧 `S5_UD_B.BIN`）；任意 `kv_set_*` / `kv_del` / `kv_clear_self` 与 UI 修改自动走 `s5_sched` 600 ms 防抖合并异步落盘并在正常关机前排空，插件无需手动刷盘（`api->kv_flush()` 仅保留给显式同步刷新）；停用插件（或注释 `LIST.TXT`）时其 KV 命名空间会持久化保留（不自动清零），重新启用后自动恢复原有配置。
- **可扩展键值表国际化（`sdk/include/s5_i18n.h` · `UI3 ` v2）**：
  - 用户可在 **「全局设置 → 配置管理 → 界面语言（UI Language）」** 选择 **跟随系统（默认，简/繁中 OSD 映射为中文，其余语言映射为英文）/ 简体中文 / English**，持久化于 `__core__/_ui.61441`，切换即时生效无需重启。
  - **在文件顶部声明翻译表（强命名规范）**：使用 `TRANSLATION(key, lang_id, text)`（`lang_id` 为可扩展枚举 `S5LangId`：`S5_LANG_EN`、`S5_LANG_ZH`，后续可直接扩展新语言）定义 `static const S5TrEntry k_<mod>_tr[]`（纯 `.rodata`，零堆拷贝，每键必须同时提供 `S5_LANG_ZH` 与 `S5_LANG_EN`）。**键名规范**：Core 层统一以 `CORE.<key>` 命名（如 `CORE.settings`），每个插件以独享的 `<简短插件名>.<key>` 命名（2–8 位小写字母/数字/下划线，如 `wfm.tab`、`fl.ttl_mode`、`spktr.tab`，严禁使用 `CORE.`/`core.` 或跨插件冲突）。
  - **在 `on_register()` 开头一次性注册**：调用 `S5_UI_REG_TR(s_ui, k_<mod>_tr)`（直用 `S5UiSvc`）或 `S5_API_REG_TR(s_api, k_<mod>_tr)`（使用 `S5CoreApi`）；插件热卸载或初始化失败时由 Core 自动回滚注销并重建索引。
  - **绘制与注册 UI 直接传 `key`**：所有 UI 接口（`add_l1_tab` / `add_l2_tab` / `create_page` / `S5UiItemSpec.label` / `enum_labels[]` / `int_unit` / `S5KeyActionSpec.label` / `toast` / `show_dialog` / `gfx_draw_text` / `gfx_measure_text`）均直接传键名（如 `"wfm.tab"`），动态拼接场景（`format_val` / `strcat` / `snprintf`）调用 `S5_UI_TR(s_ui, "key")` 或 `S5_API_TR(s_api, "key")`；查表顺序为 `(key, 当前语言) → (key, S5_LANG_EN) → 原始字符串透传`。编译 Gate 1 自动运行 `tools/check_i18n.py` 强检中英完备性、键名无拼错、无重键与弹窗像素/字节预算。
- **统一调试日志规范（严禁散落 `*.LOG` 文件与手动导出按钮）**：
  - 全部日志统一受 **「全局设置 → 配置管理 → 调试日志」**（默认 **关**，KV `__core__/_ui.61445` 持久化）控制，统一写入 4 KiB 持久 RAM 环形日志与单一 SD 文件 **`A:\S5_DK.LOG`**（回退 `B:\S5_DK.LOG`）。
  - **严禁**任何插件直接调用 `file_write_all()` / `file_open()` 在 SD 卡创建独立的 `*.LOG` 文件，**严禁**在插件菜单内添加「导出日志」按钮。
  - 统一使用 `sdk/include/s5_plugin_abi.h` 提供的日志宏（开关关闭时零格式化开销、零 RAM/SD 写入）：
    - 直用 `S5SysSvc` 的插件：`S5_SYS_LOG_ENABLED(s_sys)`、`S5_SYS_LOG(s_sys, "[mod] msg\n")`、`S5_SYS_LOG_BLOCK(s_sys, { /* 格式化与 log_str */ })`、`S5_SYS_LOG_FLUSH(s_sys)`
    - 使用 `S5CoreApi` 的插件：`S5_API_LOG_ENABLED(s_api)`、`S5_API_LOG(s_api, "[mod] msg\n")`、`S5_API_LOG_BLOCK(s_api, { /* 格式化与 log_str */ })`、`S5_API_LOG_FLUSH(s_api)`
  - 单条 `log_str()` 消息上限 `256 B`（保障 IRQ 自旋锁 `< 20 us`），多行遥测请拆分为多条短行并用 `[<plugin>] ` 前缀标识来源；仅在需要即时落盘（如崩溃安全逐项测试）时才调 `*_LOG_FLUSH`，切勿在高频拍摄/渲染回调中触发 SD 落盘。

---

## 五、阶段 3 & 4：编译、静态审计与验证

```bash
# 日常插件迭代：重编 S5_DK.BIN + 全部 plugins/*.c -> out/mods/*.s5p + 静态安全审计
python3 tools/build_devkit.py --mod-only

# 构建并跑全部 L2 + L3 QEMU 自动化测试（详参 docs/guides/testing-and-qemu.md）
python3 tools/build_devkit.py --mod-only --all-tests
```

`build_devkit.py` 为每个 `plugins/<stem>.c` 使用 `-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=softfp` + `-mword-relocations` + `-fno-optimize-sibling-calls` + 零基址链接脚本 `s5_plugin.ld` (`-Wl,--emit-relocs`) 编译封装为 `S5P3` v3（二进制结构见 [`abi-v3.md`](../reference/abi-v3.md)），并强制通过 **5 项静态门禁**：FAT32 8.3 文件名、SoftFP-ABI（禁 `hard`）、Zero-ARM-BLX、单函数栈 `<= 1024 B`、重定位白名单（仅 PC 相对 + 4B 对齐 `R_ARM_ABS32`/`R_ARM_TARGET1`，零未定义外部符号）。

### 常见构建门禁失败速查

| 构建门禁错误 | 含义 | 常见原因与修复 |
| :--- | :--- | :--- |
| `FAT32 8.3 Gate FAILED` | 文件名超出 8.3 上限 | 将 `plugins/<stem>.c` 缩至 `<= 8` ASCII 字符，防止实机 FAT32 返 `0xA402` |
| `SoftFP-ABI Gate FAILED` | 检测到 `hard-float` ELF | 严禁 `-mfloat-abi=hard`（会破坏原厂固件及 `S5CoreApi` ABI），始终使用 `softfp` |
| `Stack Gate FAILED` | 单函数栈 `> 1024 B` 或 VLA | 禁用 VLA；小数组放 `static .bss`，大缓冲改走 `api->heap_alloc()` |
| `WARN: large static .bss (> 64 KiB)` | 插件 `.bss` 过大挤占 Arena | 将 `>= 16 KiB` 数据缓冲迁至 `api->heap_alloc()` / `api->heap_free()` |
| `Reloc Gate FAILED: undefined external symbol` | 引用未定义外部符号 | 误调 `memcpy`/`strlen`/`s5_fw_*`，改走 `api->*` 或写 `static` 实现 |
| `Reloc Gate FAILED: unsupported ARM reloc` | 非白名单重定位（如 `MOVW/MOVT`） | 检查编译参数是否保留 `-mword-relocations` |

> 运行期插件加载错误码（`S5_PLG_ERR_*`）与 Hook 引擎错误码（`S5_HOOK_ERR_*`）完整清单见 [`abi-v3.md`](../reference/abi-v3.md)。

---

## 六、阶段 5 & 6：SD 卡部署、诊断与版本演进

### 1. SD 卡部署布局与 `LIST.TXT` 规则

Stage-1 优先从 `A:\`（卡槽 1）加载 `S5_DK.BIN` 与 `MODS\LIST.TXT`，缺失时回退 `B:\`；所有路径严格遵循 FAT32 8.3。完整内置插件目录与默认启用项见 [`../user/plugins.md`](../user/plugins.md)。

```text
# A:\MODS\LIST.TXT（行序 = init 序 = Hook 链序 = UI 序；# 开头为注释）
lut17.s5p
v_patch.s5p
my_mod.s5p
```

推荐使用一键同步脚本（保留现有 KV/LUT/DCIM 并写后校验）：

```bash
python3 tools/deploy_sd.py sync-mods --target /path/to/sd_card
```

### 2. 实机激活、机内诊断与演进规则

1. **开机激活**：开机按任意实体键触发 Stage-1 加载 `S5_DK.BIN` 与 `LIST.TXT` 插件；进入机身 **「设置 → 其他 → Luminol」** 打开控制面板。
2. **机内诊断与熔断**：在「全局设置 → 插件管理」查看各插件状态、`SET` 一键开关、拨轮调序、`DISP` 查加载基址；排障时在 **「全局设置 → 配置管理 → 调试日志」** 开启开关，全部启动/UI/插件日志将统一落盘至 `A:\S5_DK.LOG`（回退 `B:\S5_DK.LOG`，默认关闭以保持 SD 卡零日志文件、零额外 I/O）。若新插件导致连续异常重启达 `2` 次，Stage-1 自动进入 `safe_mode` 退回原厂（拔卡或注释 `LIST.TXT` 即可恢复）。
3. **停用 / 调序 / 演进**：机内关闭插件或在 `LIST.TXT` 加 `#` 注释均会持久化保留该插件的 KV 配置；机内拨轮或调整 `LIST.TXT` 行序即可修改 UI 与 Hook 优先级（写入 `LIST.TXT` 后重启相机生效，免重编）；Core 与所有内置插件随仓库同步构建，ABI 接口可按需直接精简重构，无需保留废弃字段或向后兼容包袱。
4. **首刷底座与通道 4 应急救砖**：完整步骤见 [`install-and-rescue.md`](../user/install-and-rescue.md)。
