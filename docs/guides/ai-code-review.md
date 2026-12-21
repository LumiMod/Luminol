# Luminol 代码提交与新增模块 AI Code Review 指南（DC-S5 / MC801 V2.90 · ABI v3）

> **定位（代码安全审阅权威指南）**：面向**所有代码提交与 PR**——涵盖新增/修改插件（`plugins/*.c` / `plugins/*_inc/*.h`）、公共 SDK（`sdk/`）、Core 运行时（`core/`）、构建测试工具（`tools/`）以及 CPU3 跨核模块（`linux/`）——的标准化 AI Code Review 流程、分级红线清单与开箱即用 Review Prompt。  
> **文档路由**：项目首页见 [`README.md`](../../README.md)，AI Agent 根路由见 [`AGENTS.md`](../../AGENTS.md)，贡献规范见 [`CONTRIBUTING.md`](../../CONTRIBUTING.md)，ABI v3 规范见 [`abi-v3.md`](../reference/abi-v3.md)。

> **强制准入原则**：真机固件运行在裸机 ARMv7 μITRON RTOS 上，无进程隔离兜底；**任何一条未拦截的 UAF、栈溢出、越界读、优先级反转死锁或保护区越界都可能导致实机死机、照片损坏甚至严重故障**。因此，**所有代码提交在提 PR、合入或上实机前，必须完成基于真实源码与实证测试结果的 AI Code Review，并解决审阅报出的全部非「设计如此（By Design）」问题**；严禁跳过或静默忽略审阅发现。

---

## 一、AI Review 标准执行流程（4 步法）

1. **对齐最新规范与 Core 真实实现**
   - 必读：[`AGENTS.md`](../../AGENTS.md)、[`plugins/AGENTS.md`](../../plugins/AGENTS.md)、[`docs/reference/abi-v3.md`](../reference/abi-v3.md)。
   - 按改动领域按需增读对应文档：照片插件读 [`photo-pipeline.md`](photo-pipeline.md)，Core/Hook/补丁读 [`core-engineering.md`](core-engineering.md)，跨核网络/蓝牙读 [`net-and-bt.md`](../reference/net-and-bt.md)，CPU3 改动读 [`linux/AGENTS.md`](../../linux/AGENTS.md)。
   - 对照改动调用的每一个 Core 服务，核实 [`core/core_main.c`](../../core/core_main.c)、[`sdk/src/s5_plugin_mgr.c`](../../sdk/src/s5_plugin_mgr.c)、[`sdk/src/s5_heap.c`](../../sdk/src/s5_heap.c)、[`sdk/src/s5_sched.c`](../../sdk/src/s5_sched.c)、[`sdk/src/s5_sdk_core.c`](../../sdk/src/s5_sdk_core.c) 等真实源码，**不轻信代码注释中的契约声明**。
2. **拉取完整变更上下文**
   - 用 `git diff --stat origin/main...HEAD` 确认全部增删改文件，并检查分支是否落后于 `origin/main`（避免遗漏最新 ABI v3 运行时加固）。
   - 通读全部新增/改动文件与对应测试，重点审查：**并发路径、错误处理路径、异常/畸形输入路径、停用/热卸载/关机拆卸路径**。
3. **运行本机可执行的实证门禁**
   ```bash
   # 1. 无固件快速构建 + Gate 1-3 静态门禁（8.3 / SoftFP-ABI / Zero-ARM-BLX / max_stack<=1024B / Reloc / .bss）
   python3 tools/build_devkit.py --no-firmware
   # 若环境具备安全底座与宿主 Sanitizer，优先执行：
   python3 tools/build_devkit.py --mod-only --sanitize-host

   # 2. 编译并运行模块自带的 Host 单测（如有），优先带 -fsanitize=address,undefined
   # 3. 校验文档完整性与体检
   python3 tools/check_docs.py
   python3 tools/doctor.py

   # 4. 若环境具备 QEMU，运行全插件共载 + 专属回归套件
   python3 tools/run_qemu_suite.py --only allplg,<your_suite>
   ```
4. **按分级标准输出审阅报告**
   - 先给明确结论（**可安全合入 / 需修改后复审 / 阻断合入**），再按 `P0 → P1 → P2` 逐条列出：**精确文件与行号、触发路径与实机危害、可直接落地的修复方案**。

---

## 二、通用安全审查清单（所有模块 100% 必查）

### 2.1 硬红线与二进制卫生（任一违背即 P0）

| 序号 | 检查项 | 强制标准与审查要点 |
| :---: | :--- | :--- |
| **R1** | **FAT32 严格 8.3 命名** | `plugins/<stem>.c`、输出 `.s5p` 及**所有运行时构造的 SD 路径**均须为纯 ASCII `[A-Za-z0-9_-]`（目录段 `1..8` 无后缀，文件名主名 `1..8` + 后缀 `0..3`）。动态拼接写盘路径前应调 `api->file_validate_83()`；绝不创建 `MC801e.upd`。 |
| **R2** | **保护区与内存版图红线** | 不得绕过 Hook 引擎写入 68 个运行时保护区（含 Safe-Updater v2.2 `@ 0x070F8000`、Stage-1 `@ 0x070FA000`）、不得写 `20_osdover`（`0x0F000000..0x0F9FFFFF`）、不得硬编码 `07_postboot3` 洞穴地址（须统一经 [`sdk/include/s5_memmap.h`](../../sdk/include/s5_memmap.h) / `S5HeapSvc::alloc`）。 |
| **R3** | **SoftFP FPU / NEON 规范** | Core 与全部插件默认启用 `-mfpu=neon-vfpv4 -mfloat-abi=softfp`（严禁 `hard` 与 `libm` 外部符号）；仅 Stage-1 Loader 与 CPU3 Linux 内核模块 (`s5_sae.ko`) 保持 Zero-FPU。 |
| **R4** | **栈预算与非对齐安全** | 单函数栈 `<= 1,024 B`，严禁 VLA；严格满足 `-mno-unaligned-access`，二进制反序列化须逐字节拼装。 |
| **R5** | **分层内存放置** | `.bss` 保持精简（建议 `<= 64 KiB`）；`>= 16 KiB` 缓冲一律懒分配走 `api->heap_alloc(size, align)`，停用/卸载即 `heap_free()`；严禁直接裸调官方 `0x067E2E80`。 |
| **R6** | **零外部符号与无 C UB** | 插件仅 `#include "s5_plugin_abi.h"` 与公共头文件，辅助函数写 `static`；严查 C 未定义行为（对负数有符号左移、32 位整数加乘溢出、无符号减法下溢、越界访问、未初始化内存读取）。 |

### 2.2 ABI v3 三阶段生命周期与关机/热卸载静默（高频出事区）

> [!CAUTION]
> **必须结合 [`core/core_main.c`](../../core/core_main.c) 与 [`sdk/src/s5_plugin_mgr.c`](../../sdk/src/s5_plugin_mgr.c) 的真实拆卸顺序推演**：
> - **关机路径（`S5_DEINIT_POWER_OFF`）**：`s5_plugin_deinit_all(S5_DEINIT_POWER_OFF)` 返回后，Core **立即调用 `s5_heap_shutdown()`**（`s5_fw_dram_free()` 归还 16 MiB 官方 DRAM）并随后进入 `dram_sleep`。
> - **热卸载/热重载路径（`S5_DEINIT_UNLOAD`）**：`on_deinit()` 返回后，Core 的 `S5_PLG_QUIESCING` 只感知 UI 渲染/回调与 `s5_sched`，**无法感知插件私建的裸 uITRON 线程**，随后就会执行 `s5_heap_free_owner()` 并 **`memset(..., 0)` 清零插件 Arena 代码页与 `.bss` 栈区**！

逐项核对：
1. **`on_register(ctx)`**：
   - 纯内存初始化（`< 1 ms`）：**零 SD 文件/目录扫描、零大资产烘焙、零 `dly_tsk()`**。
   - `s5_plugin_entry()` 位于 `.text.s5_plugin_entry`，返回 `S5_PLUGIN_DESC_MAGIC` / `S5_PLUGIN_ABI_MAJOR` 描述符。
   - 若中途初始化失败返回非 0，已修改的固件状态/全局指针不能残留脏值。
2. **`on_config_ready(ctx)`**：
   - 启动时 `s5_ui_finalize_boot()` 批量回放 KV `set_val()` 早于 `on_config_ready()`；核查 `set_val()` 在启动回放期是否误触发了同步 SD I/O（须通过 `s_boot_ready` 区分开机回放与用户交互）。
   - 投递给 `S5SchedSvc::post_deferred()` 的任务**必须遵守 `s5_sched` 单拍 `<= 4 ms` 硬预算**（大操作须分片让出，严禁在 `s5_sched` 回调里做整目录枚举或大文件拷贝）。
3. **`on_deinit(ctx, reason)`**：
   - 标准拆卸顺序：**① 置停标 + `s5_dsb_sy()` → ② 摘除回调/服务/Hook → ③ 排空全部在途工作线程/回调 → ④ 还原固件表/原地补丁 → ⑤ 仅在确认 100% 静默后 `heap_free()`**。
   - `S5_DEINIT_POWER_OFF` 严禁写 SD 或长阻塞 sleep，同时也**绝不允许**留下仍在读写 `s5_heap` 或 SD 的异步线程存活到 `s5_heap_shutdown()` 之后。
   - 排空等待函数**必须返回是否真正静默**；一旦超时，**严禁**强行 `heap_free()`。

### 2.3 并发、RTOS 任务与同步原语

1. **多核/后台任务纪律**：
   - 多核计算统一复用 [`sdk/include/common/s5_smp_pool.h`](../../sdk/include/common/s5_smp_pool.h)（内置 `TTS_DMT` 复用、重载 PC/栈重叠冲突校验、核亲和性与热卸载排空）。
   - 若确有特殊原因需独立后台任务，强制核查：
     - **任务栈深度**：`4 KiB` 栈仅适用于纯 CPU 像素循环，**严禁在 4 KiB 栈上调用 Panasonic 原生 VFS/FS IPC**（`dir_list`/`file_open`/`file_write`）。
     - **优先级反转**：Core 的 `s_fs_io_lock`、`s_heap_lock` 等均为无优先级继承的 `S5TaskMutex`（[`sdk/include/s5_sync.h`](../../sdk/include/s5_sync.h)）；严禁 `pri=222` 最低优先级任务持 Core 互斥锁执行耗时 I/O。
     - **TCB 冲突校验与 TID 泄漏**：须检查重载栈重叠/活跃 TCB 冲突、校验 `tcb_tbl` 指针范围（`0x06000000..0x40000000` 且 4B 对齐）、保留至少 1 个原厂空闲 TID，并防止 `set_tsk_affinity` 失败或重定位热重载泄漏 TID。
2. **共享状态与无锁状态机**：
   - 列出可并发进入插件的全部执行上下文（CDU CH0/CH1、UI/心跳、物理按键 Hook、`s5_sched`、SMP/后台线程、关机/DevLink 热卸载）。
   - 跨上下文共享的 `.bss` 缓冲、堆指针、LUT 表、路径暂存与 FIFO 状态必须有明确锁保护或原子状态机 + `dmb`/`dsb` 屏障。
   - 严查 **TOCTOU**（检查 `s_busy` 后无原子占位）与 **Lost Wakeup**（消费者判空到清 `active`/进 `TTS_DMT` 之间的唤醒丢失窗口）。
   - `S5IrqSpinlock` 临界区须 `< 20 us` 且不可睡眠；`S5TaskMutex` 严禁在 ISR 中使用。

### 2.4 动态 Hook、DMA 与 Cache 一致性

- **Hook 规则**：严禁直挂 `0x06475E62`（统一走 `S5SchedSvc`）；`next_fn_slot` 必须为 `static` 全局变量（禁传栈变量）；`hook_inline` 前 4B 不得含 PC 相对指令或 `IT` 块；挂接延迟加载分区（`05_postboot1`/`07_postboot3`/`09_postboot5`）须先校验加载魔数与原厂指纹并支持自愈。
- **DMA 与对齐**：参与 SDMMC/音频/GPU/显示 DMA 的缓冲区必须显式标注 **`__attribute__((aligned(64)))`**（DMP GPU/音频 DMA 为 **`128 B`**）。特别核查**大结构体内部成员偏移**——即使整体 `heap_alloc(..., 64)` 对齐，排在非 64B 倍数成员后的 `io_buf`/`hdr_buf` 也会失齐！
- **Cache 一致性**：Bank-0 Cached 共享 RAM / YUV / 音频缓冲读前按条带 `dcache_clean_inv`、写后 `dcache_clean`；改写代码页后调 `icache_sync_smp`；Bank-1 物理地址（`0x40000000..0x7FFFFFFF`）经 `+0x80000000` Uncached 别名访问。

### 2.5 文件系统与外部输入解析安全

- **FS 规则**：统一经 `S5FsSvc` 访问（裸调 `s5_fw_fs_open` 只读必用 `0x0001`，绝不可用 `0x0401`）；`dir_list` 回调内严禁重入 `dir_list`，推荐“两阶段枚举：内存收集 → 出回调后打开文件”；兼容双卡槽（`A:\` 优先，合理回退或兼容 `B:\`）；写盘失败或中途取消时不破坏原文件、不留破损半截文件。
- **二进制/文本解析防御（JPEG/EXIF/MPF/WAV/VLT/CUBE/S5L/JSON/BLE/HTTP）**：
  - 所有 `off + len <= total` 须写为 `off <= total && len <= total - off`；`count * elem_size` 先限 `count` 上限再乘，彻底杜绝 32 位整数溢出。
  - 截断文件（实际字节数小于声明头/块长度）、0 尺寸、非法枚举、无 NUL 字符串、重复/缺失标记均须安全返回错误码。

### 2.6 UI / KV / 按键卫生

- 全部菜单与 HUD 严格落在 `960×640` 可见视口内；后台刷新调用 `ui_invalidate()` 前须用 `ui_is_open()` 守卫。
- 严禁在 UI 回调（`set_val` / `on_action`）中同步做秒级 SD 拷贝或重计算（冻结界面并阻塞热卸载静默）。
- 修改持久化项语义时须更换 `item_id` 或 KV key；停用/恢复默认行为一致。
- **统一调试日志门禁**：所有日志写入必须使用 `S5_LOG*`（Core/SDK）或 `S5_SYS_LOG*` / `S5_API_LOG*`（插件）宏，统一受「全局设置 → 配置管理 → 调试日志」（默认关闭）控制；**严禁**任何插件自行创建独立 `*.LOG` 文件或新增手动导出日志 UI 按钮，全部诊断统一汇总至 `A:\S5_DK.LOG` 与 4 KiB 环形日志。

### 2.7 回归测试与文档门禁

- 新插件必须加入 [`tools/test_all_plugins_qemu.py`](../../tools/test_all_plugins_qemu.py) 的 `ALL_PLUGINS`，确保全插件共载不触顶 Arena 与 UI 槽位。
- 具备覆盖核心状态机、边界条件与异常输入的 Host 单测（接入 `build_devkit.py` Gate 2/2+）与专属 L2 QEMU 套件（验证 `on_register` / `on_config_ready` / 主路径 / `on_deinit(UNLOAD & POWER_OFF)`）。
- 同步更新部署与用户文档，通过 `python3 tools/check_docs.py`。

---

## 三、分领域专项审查清单（按模块类型加查）

### 模块 A：照片处理管线插件（如 `lut17` / `spktr` / `hdrgm` 等）
- [ ] 通过 Core `S5PhotoSvc`（`photo_register`）接入，不自行 Hook CDU/DAG。
- [ ] **纯 JPEG 双 Pass 完整性**：Pass 1（`decimated=1`, `est_k=2..8`, Phase 0）与 Pass 2（`S5_PHOTO_ACT_BAKE_REMAINDER`, Phase 1..k-1 + 尾行）无缝衔接；严禁跳过 Pass 1 又依赖 Pass 2 采全图导致每 `k` 行漏 1 行。
- [ ] 正确使用 `phys_row = sl->phys_row0 + row * sl->phys_step`、`(row * sl->dith_mul + sl->dith_add) & 1`，处理非 8/16 倍数宽高尾列与 NV12 色度行；局部改写正确置 `pass->touched_partial = 1u`。
- [ ] 高分辨率模式（`S5_PHOTO_FLAG_96MP_JPEG` / `S5_PHOTO_FLAG_HIGHRES_JPEG`）标志与内部缓冲容量严格匹配（最高 `12000×8000`）。
- [ ] 多插件共存不盲目假设 `dag_refcnt >= 2` 即对方必处理当前帧，明确 `LIST.TXT` 顺序约束。
- [ ] 若涉 Live View 9³ `0xBEEF`：复用 `s5_lv_lut.h` 三钩状态机，回放态（`[0x08AA0CA7] == 2`）恢复原厂 Slot 1 并正确抑制双层 LUT，处理 `[0x08AA45B5] != 0`，卸载/关机必还原。

### 模块 B：视频 / 固件表修改 / 硬件控制插件（如 `v_patch` / `flash` / `shutoff` / `dualiso` / `wfm` / `lidareye`）
- [ ] 修改任何固件指令/表项/常量池前完成多点原厂指纹校验，任一不匹配整项拒绝并全量回滚。
- [ ] 完整保留原厂硬件/录制态（`0x0B3939D8`）/电源开关/电压门控护栏，且不在固件 RAM 残留任何插件回调指针。
- [ ] 共享状态字部分位修改使用 `LDREX/STREX` 原子 CAS，严禁非原子 RMW 踩坏邻位。
- [ ] `on_deinit(UNLOAD & POWER_OFF)` 100% 原子无损还原全部改动，并同步 I/D-Cache。

### 模块 C：图形 / HUD / 壁纸 / 硬件叠加插件（如 `cinhud` / `menu_bg` / `wfm`）
- [ ] LVF/LCD/HDMI 切换、回放/菜单切态与退化尺寸（如 `vw/vh < 64`）均有门控；待机空闲态零功耗退避；批量恢复合并单次 `fw_commit_ui()`。
- [ ] 挂接 `05_postboot1` 时处理冷启空框与延迟加载自愈。

### 模块 D：音频 / 流式媒体插件（如 `sfx` 等）
- [ ] 严格校验 RIFF/WAV 头、采样率/声道上限与**实际文件长度覆盖声明的 `data` 块长度**（拒绝截断文件）。
- [ ] PCM 缓冲 `128 B` 对齐 + `dcache_clean` + 尾部静音填充（`>= 2 KiB`）防环形 DMA 爆音；卸载先恢复原厂描述符表再释放堆。

### 模块 E：网络 / 蓝牙 / USB 跨核插件（如 `netssh` / `lumixlab`）
- [ ] `net_set_enabled` / `bt_set_enabled` 引用计数在全部错误分支、重试路径与 `on_deinit` 中严格配对；监听/连接/BLE 回调 100% 释放。
- [ ] 零拷贝 SHM 槽位（`net_zc_tx_alloc` / `net_zc_rx_retain`）在每个提前返回分支成对释放；零写 EEPROM；无线控制具备鉴权与防爆破退避。

### 模块 F：物理按键拦截（`s5_key`）与 CPU3 Linux 跨核模块（`linux/`）
- [ ] **物理按键**：通过 `S5KeySvc` 注册动作/拦截，卸载时注销句柄并取消学习态（`key_learn_cancel`），不吞噬关机/菜单退出关键按键，不穿透底层原生菜单。
- [ ] **CPU3 `s5ldr` / `s5netd` / `s5_sae.ko`**：严守 `0x879FFFF8..0x879FFFFF` (`s5ldr` 状态字)、`0x87A00000..0x87A5FFFF`（384 KiB）SHM 与 `/dev/icc2` (`s5ldr`) / `/dev/icc3` (`s5netd`) 边界、双端全屏障、MT6630 断电前 `linux_ready == 0` 排空、`O_CLOEXEC`/`SOCK_CLOEXEC`、`s5_sae.ko` 符号白名单与 `tools/verify_s5_sae.py --strict` 验证，且 `DEVKIT_NET` 仅改 `[3]` 与 `[30]` 分区并通过 Safe-Updater v2.2 `--strict`。

---

## 四、高频反模式速查表（Red Flag Patterns）

| 代码特征 | 常见隐藏危害 |
| :--- | :--- |
| `if (reason != S5_DEINIT_POWER_OFF) wait_worker();` | 关机跳过排空，Core 紧接着 `s5_heap_shutdown()` 释放 DRAM，后台线程 UAF 或写已卸载 SD。 |
| `wait_dormant()` 忽略超时返回值后无条件 `heap_free()` | 超时后线程仍在运行，堆块被释放/复用，热卸载时 Core 还会直接清零代码页与栈。 |
| 插件内手动 `cre_tsk` 并在 `pri=222` / 4 KiB 栈里调 `file_*` / `dir_list` | 小栈跑原生 VFS 易栈溢出；低优线程持 `s_fs_io_lock` 致优先级反转；缺冲突检测且易漏 TID。 |
| `sched_post_deferred` 回调里扫全目录或拷贝大文件 | 突破 `s5_sched` 单拍 `<= 4 ms` 心跳预算，冻结机身 UI。 |
| `if (off + len <= total)` 或 `if (cnt * elem <= total)` | 32 位无符号整数溢出回绕 → 越界读触发 ARM Data Abort。 |
| `if (s_busy) return;` 后无锁写共享 `.bss` / `s_slab` | 跨核 TOCTOU 竞态，双核互踩工作缓冲与路径字符串。 |
| 大结构体中 DMA `io_buf` 排在非 64B 倍数成员之后 | 丧失 64B 对齐，退化 Core 零拷贝 DMA 或缓存行误伤。 |
| 照片插件跳过 `pass->decimated`，仅在 Pass 2 采 `phys_row` | 纯 JPEG 模式漏掉 Pass 1 已烤的 Phase 0 行，留下周期性未初始化条纹。 |
| `(signed_val) << n`（且值可为负） | C 未定义行为，在 CI `--sanitize-host` UBSan 下必败。 |
| 单测只测纯算法头文件、不测 `plugins/<mod>.c` 且未加进 `allplg` | 生命周期、并发、UI 上限与双 Pass 管线缺陷完全逃逸 CI。 |

---

## 五、缺陷分级与合入准入标准

- **🔴 P0（阻断合入，严禁上真机，不可豁免）**：违背硬红线；关机/热卸载/停用存在 UAF、野指针或固件表未还原；整数溢出/下溢越界读写、栈溢出、优先级反转/死锁、严重并发踩踏；可能损坏用户原片或危及机身稳定。
- **🟠 P1（须全部修复后复审）**：违背 ABI v3 规范（阻塞启动或突破 `s5_sched` 4 ms 预算）；显著功能正确性缺陷（如纯 JPEG 漏行、FIFO 错位、双卡槽/合法边界误拒）；写失败留破损文件。
- **🟡 P2（非设计如此项同样须在提交前解决）**：DMA 对齐退化、非致命性能损耗、局部 UBSan 卫生、边界防护遗漏、提示/日志/文档与测试补强。

**合入硬门槛（零容忍关闭原则）**：
1. **全提交必检**：所有代码提交与 PR 均须执行 AI Code Review 并完成复审闭环。
2. **非「设计如此」问题全部清零**：AI CR 报出的所有非「设计如此」问题（含 P0、P1、P2）均须在合入前修复完毕，且 Gate 1–3 与对应宿主/QEMU 回归全绿。
3. **「设计如此（By Design）」显式留痕**：仅非安全红线项允许标记为「设计如此」（**P0 安全红线永不可豁免**）；凡标记为「设计如此」的条目，必须在 PR 描述或代码注释中写明技术取舍依据与安全边界，禁止无说明忽略。

---

## 六、标准 AI Code Review Prompt 模板（可直接复制）

```markdown
请以 Luminol（Panasonic LUMIX DC-S5 / MC801 V2.90，ABI v3）资深固件安全审阅者身份，严格按 `docs/guides/ai-code-review.md` 对当前分支/PR 的新增模块与代码改动进行逐行安全与规范 Review。

### 执行要求
1. 先阅读 `AGENTS.md`、`plugins/AGENTS.md`、`docs/reference/abi-v3.md`、`docs/guides/ai-code-review.md` 及相关领域文档；对照改动调用的 Core 服务，核实 `core/` 与 `sdk/src/` 的真实实现，不轻信注释。
2. 检查 `git diff --stat origin/main...HEAD`，运行本机可执行的验证命令（至少 `python3 tools/build_devkit.py --no-firmware`、相关 Host 单测与 `python3 tools/check_docs.py`；如支持，追加 `--sanitize-host` 与 QEMU 套件），记录真实编译指标。
3. 逐项覆盖 6 大审查维度：
   - 红线与编译卫生（FAT32 8.3 含 `file_validate_83`、68 保护区、SoftFP-ABI/无 `hard`/无 `libm`、栈<=1024B、无对齐问题、.bss/heap 分层、无 C UB）；
   - ABI v3 三阶段生命周期（`on_register` < 1ms、`on_config_ready` / `s5_sched` <= 4ms、`on_deinit(UNLOAD & POWER_OFF)` 在 `s5_heap_shutdown()` 与代码页清零前 100% 静默）；
   - 并发/RTOS/锁（禁滥用裸 `cre_tsk`、小栈调 VFS、优先级反转、TCB 冲突/TID 泄漏、共享缓冲锁保护、TOCTOU、屏障、丢唤醒）；
   - DMA 64B/128B 对齐（含结构体内部偏移）与 I/D-Cache 一致性；
   - 领域专项安全（照片纯 JPEG 双 Pass/共存/LV 抑制、固件补丁指纹/护栏/原子 CAS/全量还原、二进制解析防 32 位整数溢出/截断拒绝、网络/BT 引用计数与 SHM 槽位释放、按键/CPU3 边界）；
   - UI 卫生（`960x640`、`ui_is_open()`、禁阻塞 UI）与回归测试门禁（`allplg` / Gate 2 / 专属 QEMU）。

### 输出要求
1. 先给明确结论：【可安全合入 / 需修复后复审 / 阻断合入】，附真实编译与测试指标。
2. 按 P0 → P1 → P2 列出全部代码可证实的问题，每条必须给出：精确文件与行号、触发路径与实机危害、具体可落地的修复建议（不写无依据的泛泛猜测）。
3. 明确列出所有非「设计如此（By Design）」的待闭环项（所有非设计如此问题均须在合入前修复完毕；仅非 P0 项可在给出明确技术依据与安全边界后标注为设计如此）。
4. 附一段可直接粘贴到 PR 的中文 Review Comment 摘要。
```
