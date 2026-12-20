# Luminol Architecture V3.5 / V4 重审与重构蓝图 (RFC)

> **文档类型**：历史架构设计 RFC 与演进基准归档（**Status: Implemented**，现行权威规范请以 [`docs/reference/abi-v3.md`](../reference/abi-v3.md)、[`docs/reference/memory-map.md`](../reference/memory-map.md) 与源码为准）  
> **分支**：`arch/v3-runtime-fastboot`（基线 `main @ 25cbc6b`，已通过 PR #99 合入 `main`）  
> **定位**：记录 Luminol v3 运行时（Memory Map SSOT、Plugin ABI v3、统一调度器 `s5_sched`、统一并发原语 `s5_sync`、动态 UI/KV 表与启动加速）的设计动机、架构裁定与 M0–M5 实机基准数据。

---

## 一、现状量化体检与问题定性

Luminol 已完成了从 0 到 1 的高难度硬件逆向与 14 个功能插件落地，但底层运行时仍停留在早期“同步脚本式启动 + 固定静态数组 + 扁平 vtable”形态。以下为 `main @ 25cbc6b` 实测编译与静态审计硬指标：

| 维度 | 当前实测值 | 硬边界 | 风险评估 |
| :--- | :---: | :---: | :--- |
| **Core 256 KiB 槽** (`0x07100000..0x0713FFFF`) | `73,408 B` payload + **`116,020 B` `.bss`** = `189,428 B` | `262,144 B` | **72.3%（仅余 72.7 KiB）**；仅 `s_kv` (`46.25 KiB`) + `s_ui` (`~25 KiB`) + `s_dma_buf` (`16 KiB`) 就吞掉 75% 的 `.bss` |
| **插件槽数量** (`S5_PLUGIN_MAX_COUNT`) | **14 个** | `16` 个 | **87.5%**，仅剩 2 槽余量 |
| **插件 RWX Arena**（3 段合计） | `421.4 KiB`（含 **`100.3 KiB` 插件 `.bss`**） | `1,012 KiB` | 4 个大插件将 `~87.4 KiB` 普通数据缓冲塞在稀缺 RWX 代码洞中（`netssh` 29.5K、`lut17` 20.2K、`lumixlab` 19.0K、`spktr` 18.7K） |
| **`S5CoreApi` 扁平接口数** | **115 个函数指针** | 无域隔离 | 无法支持插件导出服务或将非核心大模块抽离出 Core |
| **`uiTSK` 心跳直勾数** (`0x06475E62`) | **5 处独立 `hook_bl`** | 100 Hz 单线程 | `s5_ui_mgr`、`cinhud`、`menu_bg`、`lidareye`、`lumixlab` 各自链式挂载，无统一预算与节流 |
| **无退避自旋锁** (`__sync_lock_test_and_set` + `yield`) | **4 个核心/插件模块** | μITRON 抢占式 | `s5_hook.c`、`s5_heap.c`、`s5_net.c`、`plugins/flash.c` 在严格优先级抢占下存在单核优先级反转活锁隐患 |
| **开机/唤醒同步阻塞链** | 全链路同步阻塞 `uiTSK` | 原厂 `dram_sleep` ~0.4s | 每次 `dram_sleep` 唤醒触发全量重载 + `lut17`/`spktr`/`sfx`/`menu_bg`/1 MiB CJK 字体/`netssh` 2s 握手 + 3 处开机 SD 写日志 |

### 必须保留的 5 条架构不变量（护城河）

1. **三层安全隔离不可破**：`0x070F8000` Safe-Updater v2.1 门禁、极简无特性硬编码 Stage-1 Loader、SD 卡热插拔 Core 与显式 `LIST.TXT` 插件模型保持不变。
2. **FAT32 8.3 路径铁律**：所有机身侧 SD 路径严格遵守 `<=8.3`（兼容 `<=32 GB` FAT32 SDHC）。
3. **Zero-FPU 默认红线**：Core 与未声明 `/* S5_ALLOW_NEON */` 的插件严禁生成 VFP/NEON 指令。
4. **确定性顺序保证**：插件加载顺序、同点链式 Hook 顺序、UI 注册顺序严格遵循 `LIST.TXT`。
5. **可验证性**：每次架构演进均须通过 Host Sanitizer (`--sanitize-host`) + QEMU L2 回归 + 实机 1 ms Boot/Wake Profiler 数据闭环。

---

## 二、内存布局单一真源（Memory Map SSOT）与预算治理

### 2.1 消除内存契约漂移：`sdk/include/s5_memmap.h`

当前 `loader/s5_devkit_abi.h` 注释仍将 `0x079FC000..0x07EE6FFF` 标注为 SFX/MenuBG 静态池，而实际运行时 `s5_net.c` 占用 `0x07A00000..0x07A5FFFF` (384 KiB)、`s5_heap.c` 占用 `0x07A60000..0x07EE6FFF` (4.53 MiB PB3 回退堆)。

**整改规范**：
- 新增唯一真源头文件 `sdk/include/s5_memmap.h`，集中定义全部 `03_program` 尾洞与 `07_postboot3` 尾洞区间宏，并用编译期 `_Static_assert` 强制保证相邻区间严格不重叠。
- 废弃 `s5_devkit_abi.h` 中过期的静态媒体池注释，统一指向 `s5_memmap.h`。

```text
03_program 尾洞 (0x070DD000..0x07266FFF, 1,576 KiB RWX):
  0x070DD000..0x070F7FFF (108 KiB) : Plugin Arena 2
  0x070F8000..0x070F9FFF (  8 KiB) : LOCKED Safe-Updater Gate v2.1
  0x070FA000..0x070FBFFF (  8 KiB) : Stage-1 Minimal Bootstrapper
  0x070FC000..0x070FFFFF ( 16 KiB) : BootEnv (+0x000), Spinlock (+0x100), Stage-1 DMA (+0x400, 可扩至 14 KiB)
  0x07100000..0x0713FFFF (256 KiB) : Stage-2 Core (S5_DK.BIN)
  0x07140000..0x071BFFFF (512 KiB) : Plugin Arena 1
  0x071C0000..0x071FFFFF (256 KiB) : DevLink USB-C PTP RX Staging
  0x07200000..0x07201FFF (  8 KiB) : Warm-Persist Control Block (HeapPersistRec + BootPerfHeader)
  0x07202000..0x07203FFF (  8 KiB) : S5BootGuard (+0x00) & 4 KiB Persistent Ring Log (+0x40)
  0x07204000..0x07204FFF (  4 KiB) : Low-VA Hook Trampoline Pool
  0x07205000..0x07266FFF (392 KiB) : Plugin Arena 0

07_postboot3 尾洞 (0x079F7900..0x07EE6FFF, 0B NAND patch):
  0x879F7900..0x879FB8FF ( 16 KiB) : High-VA Hook Trampoline Pool
  0x87A00000..0x87A5FFFF (384 KiB) : s5_net Cross-CPU SHM (Low-VA alias 0x07A00000 仅作 cache 维护)
  0x07A60000..0x07EE6FFF (4.53 MiB): s5_heap PB3 Fallback Pool (主池为 16 MiB 官方 Bank-0 DRAM)
```

### 2.2 Core `.bss` 瘦身（目标：`116 KiB → < 60 KiB`）与上限扩容

| 改造项 | 当前静态 `.bss` | 优化方案 | 回收量 |
| :--- | :---: | :--- | :---: |
| `s5_kv.c` `s_wire[24576]` | `24.0 KiB` | 仅在 `init`/`flush` 瞬态使用，改为从 `s5_heap` 临时租用（失败时降级栈/分块流式编解码） | **-24.0 KiB** |
| `s5_kv.c` `s_pool[16384]` | `16.0 KiB` | 迁入 `s5_heap`（`s5_heap_init()` 提前于 `s5_kv_init()`） | **-16.0 KiB** |
| `s5_ui_mgr.c` `s_diag_buf` + `s5_ui_flush_diag_log` | `3.0 KiB` + `4.0 KiB .text` | 统一复用持久 RAM Ring Log (`0x07202040`)，移除重复缓冲与默认 SD 刷盘路径 | **-7.0 KiB** |
| `s5_sdk_core.c` `s_dma_buf` | `16.0 KiB` | 保留 `16 KiB` 静态应急池，当 `s5_heap` 就绪后流式读路径可选用 `64 KiB` 64B 对齐堆缓冲提速 SD DMA | 吞吐提升 2~4× |
| `S5_PLUGIN_MAX_COUNT` | 上限 16 | 扩容至 **`24`**（仅增加 `< 1 KiB` ledger `.bss`） | 解除插件数瓶颈 |
| 4 大插件大数组 `.bss` | `87.4 KiB` RWX | 迁移至 `s5_heap`（按需分配、随 `deinit`/卸载体自动回收） | **释放 ~80+ KiB RWX** |

> **关键初始化顺序调整**：`s5_devkit_main()` 中将 `s5_heap_init()` 提前至 `s5_kv_init()` 之前执行，使 Core 内部各子系统（KV、UI、插件加载器）都能第一时间享受 16 MiB 官方 Bank-0 DRAM 堆。

---

## 三、干净的 Plugin ABI v3：Service Registry + 阶段化生命周期

趁全部 14 个插件均在单一仓库受控维护，执行一次干净彻底的 **ABI v3 (`"S5P3"`)** 升级，解决 115 项扁平 `S5CoreApi` 膨胀与单阶段阻塞初始化问题。

### 3.1 模块化 Service Registry（取代 115 项扁平 vtable）

插件不再接收一个不断膨胀的巨型 `S5CoreApi`，而是接收极简的 **`S5PluginCtx`**，按需查询强类型、带版本号的子系统服务表：

```c
typedef struct S5PluginCtx {
    uint32_t    abi_major;      /* 3 */
    uint32_t    abi_minor;      /* 0 */
    int32_t     plugin_slot;    /* 0..S5_PLUGIN_MAX_COUNT-1 */
    const char *plugin_name;    /* normalized name */

    /* 核心服务发现（按 FourCC + 最低版本查询，返回只读 const 服务表指针） */
    const void *(*query_service)(uint32_t fourcc, uint32_t min_ver);

    /* 允许系统插件/功能插件向生态导出共享服务（例如 LUT 服务、网络服务） */
    int         (*register_service)(uint32_t fourcc, uint32_t ver, const void *vtable);
    int         (*unregister_service)(uint32_t fourcc);
} S5PluginCtx;
```

**Core 内置基础服务分域（11 个小而稳定的接口表）**：
- `S5_SVC_SYS` (`"SYS3"`)：Cache/Barrier、`tick_ms`、`yield_ms`、Ring Log、SHA-256、冷重启
- `S5_SVC_SYNC` (`"SYN3"`)：统一并发原语（Task Mutex / IRQ Spinlock）
- `S5_SVC_SCHED` (`"SCH3"`)：统一周期定时器、延迟工作队列、固件模块就绪订阅（PB1/PB3/PB5）
- `S5_SVC_HOOK` (`"HOK3"`)：链式 `hook_bl` / `hook_inline` / `hook_remove`
- `S5_SVC_HEAP` (`"HEP3"`)：托管 DRAM 堆
- `S5_SVC_FS` (`"FS3 "`)：流式/整读/目录枚举/8.3 校验
- `S5_SVC_KV` (`"KV3 "`)：作用域持久化 KV
- `S5_SVC_UI` (`"UI3 "`)：声明式菜单、HUD、弹窗、Toast、GFX 原语
- `S5_SVC_KEY` (`"KEY3"`)：物理按键拦截、Action 绑定、按键学习
- `S5_SVC_PHOTO` (`"PHO3"`)：CDU / Still-DAG / EXIF 管线
- `S5_SVC_NET` (`"NET3"`) & `S5_SVC_BT` (`"BT3 "`)：跨核异步 TCP/UDP/ZC/Wi-Fi/BLE（未来可零改造抽离为独立 System Plugin）

### 3.2 严格四阶段插件生命周期（消除启动阻塞）

ABI v3 插件入口函数签名改为返回静态描述符：
`const S5PluginDesc *s5_plugin_entry(void);`

```c
typedef enum {
    S5_DEINIT_UNLOAD    = 0, /* 热卸载：可按需清理并释放资源 */
    S5_DEINIT_POWER_OFF = 1, /* dram_sleep / 关机：严禁耗时 SD 写与阻塞 sleep */
} s5_deinit_reason_t;

typedef struct {
    uint32_t    magic;          /* "S5D3" */
    uint32_t    abi_major;      /* 3 */
    const char *name;           /* 如 "lut17" */
    uint32_t    flags;          /* S5_PLG_FLAG_ALLOW_NEON 等声明 */

    /* 阶段 1 (同步，开机必跑)：只做纯内存注册（UI 项、KV 读取、必要 Hook、导出服务）
     * 红线：0 SD I/O、0 大算力烘焙、0 dly_tsk、单插件 < 1 ms */
    int  (*on_register)(const S5PluginCtx *ctx);

    /* 阶段 2 (同步，全局批量 KV 回放完成后统一调用 1 次)：
     * 根据最终恢复完毕的配置决定是否投递延迟工作（Deferred Job），消除逐项回调风暴 */
    void (*on_config_ready)(const S5PluginCtx *ctx);

    /* 阶段 3 (退出)：显式区分热卸载与快速下电
     * (注：目录扫描/配方读取等菜单懒加载在具体 UI 回调或 DeferredJob 内按需触发，不额外增设第 4 钩子) */
    void (*on_deinit)(const S5PluginCtx *ctx, s5_deinit_reason_t reason);
} S5PluginDesc;
```

### 3.3 单次读加载格式（`S5P3`）

将当前 `s5_plugin_mgr.c` 对每个 `.s5p` 的 3 次 `fs_read`（32B 头 + payload + relocs）合并为：
- 小文件（`<= 64 KiB`）：**1 次 `fs_read` 整文件读入目标槽**，就地校验头、CRC32、重定位、清 `.bss`，把 14 个插件的 SD IPC 次数从 `42` 次降至 `~16` 次。

---

## 四、统一调度器 (`s5_sched`) 与并发原语 (`s5_sync`)

### 4.1 统一调度器：`sdk/src/s5_sched.c`

由 Core **唯一一次** `s5_hook_bl(0x06475E62)` 接管 `uiTSK` ~100 Hz 心跳，取代当前 5 处分散直勾：

1. **周期定时器 (`S5SchedTimer`)**：支持指定 `interval_ms`（如 `10 ms` / `50 ms` / `200 ms` / `1000 ms`），支持动态暂停/恢复，禁用状态的插件零轮询开销。
2. **有预算的延迟工作队列 (`S5DeferredJob`)**：
   - 开机返回后，在每次心跳中按优先级执行待办 Job，**单次心跳时间片总预算硬限 `<= 4 ms`**，超时即交还 `uiTSK` 等待下一帧，保证相机按键与 LiveView 永远跟手。
   - 重型初始化（如 `enabled==1` 时的 `spktr` 3-core 烘焙、`lut17` 单文件加载、`sfx` 预载、`menu_bg` 预热、`netssh` 自动启网）全部改为 `S5DeferredJob` 分帧或异步推进。
3. **固件模块就绪事件总线**：Core 统一检测 `05_postboot1` / `07_postboot3` / `09_postboot5` 加载与热重载事件并通知订阅者，消除 `s5_ui_mgr`、`s5_devlink`、`s5_photo`、`menu_bg` 各自轮询魔数。

### 4.2 统一并发原语：`sdk/include/s5_sync.h`

根治当前 4 处无退避自旋锁在 μITRON 严格优先级抢占下的单核活锁风险：

| 原语 | 实现机制 | 适用场景 | 约束 |
| :--- | :--- | :--- | :--- |
| **`S5TaskMutex`** | 原子 `CAS` + 短自旋（≤64 次 `yield`）+ `s5_fw_rtos_dly_tsk(1)` 退避 + `dmb sy` | `s5_hook`、`s5_heap`、`s5_kv`、`s5_fs`、`s5_net` TX、`flash` 查表等任务态共享数据 | **严禁在 ISR 中调用**；临界区内允许安全让出调度 |
| **`S5IrqSpinlock`** | 保存并关闭本核 IRQ (`cpsid i`) + 原子锁 + `dmb sy`，释放时恢复原 `CPSR` | Ring Log 写入、跨核共享内存头指针极短更新、ISR 共享状态 | 临界区必须 **`< 20 µs`**，严禁调用任何 RTOS/FS/sleep API |
| **`S5TryLock`** | 单次非阻塞 `__sync_lock_test_and_set` | 渲染防重入 (`s_render_busy`)、`net_poll` 防重入 | 获取失败立即返回，绝不阻塞调用栈 |

---

## 五、开机与 `dram_sleep` 唤醒速度架构（Option A 极致化 + Option B 定量门控）

### 5.1 架构取舍：为什么先将 Option A 推到极致，再由实测数据决定 Option B？

- **Option A（保留 `dram_sleep` 清晰重载 + 彻底消灭同步阻塞）** 保留了极高的系统确定性（每次唤醒干净无残余状态、开发者拔卡热更无心智负担）。
- **理论下限测算**：`S5_DK.BIN` (`73 KiB`) + 14 个 `.s5p` (`328 KiB`) 合计仅 **`~400 KiB`**。在 DC-S5 SD 卡顺序读带宽（~10–30 MB/s）下，纯读取 + CRC32 + 重定位的理论硬件下限仅 **`40–100 ms`**！当前之所以体感数秒，**90% 以上消耗在插件与 Core 的同步阻塞风暴**，而非重载机制本身。
- **定量准入门槛**：
  1. 先用 **M0 Boot/Wake Profiler** 测出实机冷启与 `dram_sleep` 唤醒的真实毫秒拆解。
  2. 完成 **Option A（M1–M3）+ 可选 Stage-1 14 KiB DMA（M4）** 后复测：
     - 若总增量耗时 **`<= 250 ms`**（叠加原厂 ~400 ms，唤醒仍接近瞬时）：**坚持 Option A，不引入复杂驻留状态机**。
     - 若受 SD 卡启动重初始化本身限制导致总增量仍 **`> 250 ms`**，再启动 **Option B 混合驻留方案**（保留 `0x06280000..0x07267000` 镜像，唤醒时仅校验 `S5_DK.BIN` + `LIST.TXT` 文件大小/时间戳或快速读头，未变更则跳过重读直接重挂易失 Hook 与重建易失态；按住组合键强制冷重载）。

### 5.2 Option A 全量瓶颈消除清单（P0 / P1）

| 优先级 | 模块 | 现有阻塞根因 | 重构目标方案 |
| :-: | :--- | :--- | :--- |
| **P0** | `plugins/lut17.c` | 开机无条件遍历 `A:/B:\LUT` 并逐个打开读头（最多 256 文件）+ 无条件 `apply_current_mode()` + `set_strength` 重复 35,937 点重算 | 禁用时 **0 SD I/O**；目录扫描延后至用户进入菜单/选 LUT 或 `DeferredJob`；启用时仅 `DeferredJob` 读当前 `active_lut` 单文件；`set_strength` 判等防重算 |
| **P0** | `plugins/spktr.c` | 开机无条件分 `4.28 MiB` + 读 3 个 SD 资产 + 3 核 SMP 烘焙 `33³=35,937` 节点 + 解析 `RECIPES.JSN` | 禁用时 **0 分配、0 SD I/O、0 烘焙**；`RECIPES.JSN` 延后至打开配方菜单；启用时在低优先级 `DeferredJob`/独立后台任务异步烘焙 |
| **P0** | `sdk/src/s5_ui_render.c` | 首帧心跳无条件分配 `1.015 MiB` + 同步读 NAND CJK 字体 + 写 `A:\S5_UI.LOG` | 改为 **Lazy-on-Demand**：仅在首次打开 Luminol UI 或首次需要渲染非 ASCII HUD 文本时加载 |
| **P0** | `plugins/sfx.c` | `slots!=0 && s_auto_load==1` 双重加载触发每槽 **`120 ms` 同步 `dly_tsk`**；4 KiB 小块读 | 修复重复加载 bug；扩大流读块至 32 KiB；开机改为 `DeferredJob` 后台加载 WAV |
| **P0** | `plugins/menu_bg.c` | 回放时同步 4 KiB×300 次读 `1.17 MiB` `.S5B` 或 CPU 逐像素生成 614,400 像素 | 延后至首次进入官方暗色菜单或 `DeferredJob` 异步加载，读块扩至 32/64 KiB |
| **P0** | `sdk/src/s5_net.c` + `netssh.c` | `net_en=1` 在 `init` 同步读 `SSH.CFG` 且 `dram_sleep` 残余 `linux_ready` 触发 **2,000 ms 同步阻塞** | `s5_net` 改为纯异步状态机 (`OFF→STARTING→READY→STOPPING`) + `boot_epoch` 防脏 SHM；`netssh` 改为 `DeferredJob` 启动 |
| **P1** | `core_main.c` / `v_patch.c` / `s5_ui_mgr.c` | 每次开机无条件向 SD 卡同步写 3 个日志文件（`S5_DK.LOG`/`VPAT.LOG`/`S5_UI.LOG`） | 默认仅写零 I/O 持久 RAM Ring Log (`0x07202040`)；仅在加载失败或用户显式开启 Diag 开关时落盘 |
| **P1** | `sdk/src/s5_kv.c` | 总是读 Slot A + Slot B，且约 50% 概率**第 3 次全量重读 Slot A** | 先读 32B 头比对 `seq`/CRC，或避免覆盖获胜槽缓冲，最多 2 次读 |
| **P1** | `sdk/src/s5_plugin_mgr.c` | 每插件 3 次 `fs_read`（42 次 IPC） | `S5P3` 合并为 1 次顺序读 + 64 KiB 堆 DMA 缓冲 |
| **P1** | `plugins/lumixlab.c` / `v_patch.c` / `wfm.c` | `lumixlab` 开机 `dir_list("B:\\")`；`v_patch` 13 次 `icache_sync_smp`；`wfm` 回放 7 次 `fw_commit_ui()` | 懒探测 `B:\`；批量打完补丁后合并为 1 次 `icache_sync_smp`；批量恢复后合并为 1 次 `fw_commit_ui()` |
| **P1** | `loader/s5_devkit_loader.c` *(轨道 B)* | `2 KiB` DMA 缓冲（读 `S5_DK.BIN` 需 37 次 IPC）、逐字节拷贝、逐位 CRC32 | 扩充 DMA 缓冲至 `14 KiB`（`0x070FC400..0x070FFBFF`）、32-bit 拷贝、Nibble CRC32，并在 `S5BootstrapEnv` 透传 `stage1_ms` |

---

## 六、分阶段实施计划与验收门禁

| 里程碑 | 范围 | 是否需刷底包 | 状态 & 实机验收结果 |
| :---: | :--- | :-: | :--- |
| **M0** | 1 ms Boot/Wake Profiler（`0x08AB6394` → RAM Ring Log `0x07202040`，0 SD 写） | 否 | **已完成**：实机基线 `bt=2`：`s5_devkit_main() = 1,258 ms`（`cfg=922, plg=292, log=24, kv=20`） |
| **M1** | P0/P1 极速止血（64 KiB 直读、插件单次合并读、`s5_kv` 去重读、`menu_bg`/`lut17`/`spktr`/`sfx`/`v_patch`/`lumixlab`/CJK/s5_net 懒加载与去重） | 否 | **已完成**：实机 `bt=3` 降至 `193 ms`（`-84.7%`）；`cfg: 922 → 0 ms`，7 插件 I/O `219 → 94 ms` |
| **M2** | Core 底层重构：`s5_memmap.h` SSOT（18 条 `_Static_assert`）、`s5_sync.h` 统一锁、`s5_sched.c` 统一调度器、Core `.bss` `-44 KiB`、24 插件容量扩容 | 否 | **已完成**：Core 剩余空间 `70.8 → 110.7 KiB`，Host + ASan/UBSan + 全量 QEMU + 实机 `bt=8` 全绿 |
| **M3** | 干净切换 Plugin ABI v3（`"S5P3"` + 11 域 Service Registry + 3 阶段生命周期）+ 14 插件全量迁移 + 全插件 `0x06475E62` 心跳钩子清零 + `netssh` `.bss` `-55%` | 否 | **已完成**：14/14 插件同载通过；实机 `bt=10` `ABI Core v3 / Plg v3`、`pwr_off: 41 → 0 ms`、全局 Hook `41 → 38`、Arena `265.2 KiB` |
| **M3.5** | `S5_DK.LOG` / `VPAT.LOG` 与 `lut17` 开启态目录扫描全部迁入 `s5_sched` 异步延迟任务 | 否 | **已完成**：实机 `bt=4` 压至 **`145 ms`（`-88.5%`, `8.7×` 提速）**；7 插件初始化总和 **`1 ms`**、`cfg=0 ms`、`log=0 ms`、`pwr_off=0 ms` |
| **M4** | Stage-1 Loader 优化（`14 KiB` DMA 缓冲 + 32-bit 字宽拷贝/清零 + 16 项 Nibble CRC32 + `S5BootstrapEnv.stage1_ms` `ABI v3.1` 透传） | 是（可选） | **已完成**：Loader 仅 `1,160 B` (`bss=0, stack=104 B`)；`DEVKIT_BASE` & `DEVKIT_NET` 均通过 Safe-Updater v2.1 `[SAFE TO FLASH]` 与 14/14 QEMU |
| **M5** | 按 M1–M4 实机唤醒数据拍板 Option A vs Option B | 否 | **已完成（正式裁定采用 Option A）**：见第七节实机基准与架构签收结论 |

---

## 七、M0 → M5 实机全周期数据与 M5 最终架构签收

### 7.1 实机性能演进（Panasonic DC-S5 `MC801` V2.90，7 插件同载：`lut17 / v_patch / sfx / menu_bg / flash / lumixlab / netssh`）

| 阶段 | Plugin ABI | `kv` | 7 插件 `io` | 7 插件 `init` | `cfg` | `log` | **`s5_devkit_main()` 总计** | **`pwr_off` 关机卸载** | 相对基线 |
| :--- | :---: | :-: | :-: | :-: | :-: | :-: | :---: | :---: | :---: |
| **M0 基线 (`bt=2`)** | `v2 / v2` | 20 ms | 219 ms | 73 ms | 922 ms | 24 ms | **1,258 ms** | 41 ms | 1.0× |
| **M1 极速止血 (`bt=3`)** | `v2 / v2` | 10 ms | 94 ms | ~36 ms | 0 ms | 23 ms | **193 ms** | 41 ms | **6.5× (-84.7%)** |
| **M3 ABI v3 (`bt=10`)** | `v3 / v3` | 19 ms | 116 ms | 74 ms | 0 ms | 23 ms | **251 ms** | **0 ms** | 5.0× (-80.0%) |
| **M3.5 终版 (`bt=4`)** | **`v3 / v3`** | **20 ms** | **111 ms** | **1 ms** | **0 ms** | **0 ms** | **`145 ms`** | **`0 ms`** | **8.7× (-88.5%)** |
| **v3 动态表 + 加固 (`bt=7`)** | **`v3 / v3`** | **15 ms** | **124 ms** | **1 ms** | **1 ms** | **0 ms** | **`141 ms`** | **`0 ms`** | **8.9× (-88.8%)** |
| **v3 终版合入前 (`bt=9`)** | **`v3 / v3`** | **10 ms** | **94 ms** | **1 ms** | **1 ms** | **0 ms** | **`106 ms`** | **`0 ms`** | **11.9× (-91.6%)** |

> 关键结论：在 `145 ms` 终版数据中，`kv (20 ms) + LIST.TXT (12 ms) + 7 个 .s5p 顺序读 (111 ms) = 143 ms`，**98.6% 已触及物理 SD 卡 FAT32 总线读盘下限**；所有软件初始化（子系统 + 7 插件 `on_register` + KV 回放 + Hook 安装 + 日志调度）合计仅 **`2 ms`**，关机卸载 `< 1 ms`。

### 7.2 M5 最终架构裁定：正式采用 Option A（拒绝复杂化的 Option B 驻留状态机）

1. **量化门禁远超预期**：RFC 原定决策阈值为 `250 ms`（仅当实机唤醒仍 `> 250 ms` 才考虑引入 Option B `dram_sleep` 常驻免重载），而零刷机轨道（M1–M3.5）已实测达到 **`145 ms` 开机 + `0 ms` 关机**，且叠加可选 M4 `14 KiB` Stage-1 Loader 后读取 `S5_DK.BIN` 的 SD IPC 次数再减 84%（39 次 → 6 次）。
2. **零妥协保留全部工程优势**：
   - **完整的热更新与可恢复性**：用户在 `dram_sleep` 待机期间拔卡更新 `S5_DK.BIN` / `.s5p` / `LIST.TXT`，下次开机自动重载生效，无需抠电池；
   - **100% 干净关机态**：每次进入 `dram_sleep` 前 `0 ms` 卸载全部 Hook 并恢复原厂内存，彻底杜绝跨休眠脏指针/悬挂句柄/外设状态漂移；
   - **架构极简、可长期维护**：11 域模块化 Service Registry + `S5P3` 3 阶段生命周期 + 统一 `s5_sched` + `s5_sync` + `s5_memmap.h` SSOT 全部经由 Host ASan/UBSan、Safe-Updater v2.1、15 套 Cortex-A7 QEMU E2E 及真机验证签收。
