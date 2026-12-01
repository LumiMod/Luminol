# Luminol ABI 规范、系统接口与内置能力清单

> **定位**：本文档是 **ABI 线格式（`S5DK` v3 / `S5P1` v2）、`S5CoreApi` 全量 vtable、状态/错误码与内置插件规格** 的唯一权威参考。
> 内存布局与硬件铁律见 [`docs/DEVKIT_ENGINEERING_GUIDE.md`](docs/DEVKIT_ENGINEERING_GUIDE.md)；插件实战与 SD 目录见 [`docs/PLUGIN_LIFECYCLE_GUIDE.md`](docs/PLUGIN_LIFECYCLE_GUIDE.md)；新机刷机与救砖见 [`docs/NEW_CAMERA_DEPLOY_GUIDE.md`](docs/NEW_CAMERA_DEPLOY_GUIDE.md)。

---

## 1. 当前主干基线快照（V2.90 / `main`）

| 组件 | 关键量化指标（已实机 + QEMU 验证） |
| :--- | :--- |
| **SSOT 注册表** (`registry/s5_v29.json`) | `69` Thumb-2 函数符号（含官方 1.75 GiB DRAM 分配器 4 API）+ `8` RAM 变量/数组 + `20` Hook 指纹（含 `ui_heartbeat_call` 与 `pb1_page_compose_0/1`）+ `47` 固件保护区间 |
| **底座固件** (`S5___V29_DEVKIT_BASE.bin`) | `90,238,464 B`；UPD 外壳 `0x0300` (Ver 3.0 → `S5___V30.BIN`) / 机身显示 `0x0200` (Ver 2.0 @ `0x063B0000/02`)；47/48 分区与官方 0 字节差异 |
| **机内硬门禁** (Safe-Updater v2.1) | `0x070F8000` (`5,224 B`，SHA-256 `592421bf...`)；**48 个核心保护区（`1,965,678 B`）** + 23 不可解锁硬锁分区；通道 4 与附件 UPD v2 自动直通 |
| **核心运行时** (`A:\S5_DK.BIN`) | `payload ≈ 39,104 B` + `bss ≈ 88,212 B` = `127,316 / 262,144 B`（含 `s5_heap` 与 USB-C PTP DevLink 运行时，余量 `~134 KiB`）；官方原生 FDL 矢量字库（0 TTF 依赖）；`Zero-FPU` / `Zero-ARM-BLX` / `max_stack <= 1,024 B` |
| **插件竞技场与托管动态 DRAM 堆** | 3 段 Best-Fit **可合并**插件竞技场总容量 **`1,012 KiB`** = Arena 0 `0x07205000` (`392K`) + Arena 1 `0x07140000` (`512K`) + Arena 2 `0x070DD000` (`108K`)；独立 **`256 KiB` DevLink 暂存区**（`0x071C0000`，详见 [`docs/DEVLINK_USB_PTP.md`](docs/DEVLINK_USB_PTP.md)）；**Core 托管 `16 MiB` Bank-0 Cached 动态 DRAM 堆**（按需向官方 `0x067E2E80` 批发 1 句柄，带 `0x07200000` `"S5HP"` 热重启防泄漏守卫，QEMU/早启动自动回退 `4.92 MiB` `07_postboot3` 尾洞 `0x079FC000..0x07EE6FFF`）；最多 `16` 个并发插件 |
| **运行时防火墙** (`s5_redlines.h`) | **`49` 个不可 Hook 红线区间**（47 固件红线 + `0x070F8000` 门禁 + `0x070FA000` Loader）；动态 Hook 上限 `32` 站 / `64` 节点 |
| **自动化验证矩阵** | `doctor.py` 12 项体检 + 9 大 QEMU 套件（L2: `core` 14 / `neon` 15 / `vpatch` 6 / `lut17` 8 / `sfx` 6 / `devlink` 10 / `menubg` 5；L3: `pvc03v` 6 实机锚点 + `deploy`） |

---

## 2. 二进制线格式规范

### 2.1 Stage-2 核心头：`S5DK`（`A:\S5_DK.BIN`，ABI v3，32 字节）

```text
Offset  Size  Field          说明
0x00    4     magic          0x4B443553 ("S5DK")
0x04    4     abi_major      3 (必须严格匹配 Stage-1 Loader)
0x08    4     load_addr      0x07100000 (固定加载基址)
0x0C    4     entry_addr     s5_devkit_main 的绝对 Thumb VA (|1)，位于 .text.s5_devkit_main
0x10    4     payload_size   紧随头部之后的有效机器码+数据字节数 (4B 对齐)
0x14    4     bss_size       加载后清零的 .bss 长度 (payload + bss <= 0x40000 槽位)
0x18    4     crc32          IEEE 802.3 CRC32(payload[0..payload_size))
0x1C    4     flags          保留 (0)
```

Stage-1 Loader (`0x070FA000`) 挂接 `0x064759C6`（软键）与 `0x06642F5C`（物理键），首次触发时执行 **卡槽优先探测（`A:` → `B:`）→ 32B 头校验 → CRC32 校验 → 连续启动崩溃熔断保护（`0x07202000`，`S5_BOOT_GUARD_MAX_FAILS = 2`，连续失败达 `2` 次自动入 `safe_mode`）→ 清 `.bss` & I/D-Cache SMP 同步 → 移交 `S5BootstrapEnv*`**。

### 2.2 可重定位插件头：`S5P1`（`A:\MODS\*.s5p`，ABI v2，32 字节）

文件布局：`[S5PluginHeader (32 B)] [payload (4B 对齐)] [reloc_offsets (reloc_count * 4 B)]`，其中 `crc32 = IEEE_CRC32(payload || reloc_offsets)`。

```text
Offset  Size  Field          说明
0x00    4     magic          0x31503553 ("S5P1")
0x04    4     abi_major      2 (S5_PLUGIN_ABI_MAJOR)
0x08    4     entry_off      相对 load_base 的 Thumb 入口偏移 (|1)
0x0C    4     payload_size   4 字节对齐的 progbits 长度（即 .bss 起点）
0x10    4     bss_size       需清零的 .bss 长度
0x14    4     reloc_count    紧随 payload 后的 R_ARM_ABS32 字节偏移条目数
0x18    4     crc32          payload + reloc 表的整段 IEEE CRC32
0x1C    4     flags          保留 (0)
```

入口签名：`int s5_plugin_init(const S5CoreApi *api);`（返回 `0` 成功，非 0 记为 `S5_PLG_ERR_INIT` 并记录到 `g_plugin_ledger`）。

---

## 3. `S5CoreApi` 全量 vtable（`sdk/include/s5_plugin_abi.h`）

所有插件零外部符号链接依赖，统一通过 `api` 函数表访问核心服务：

| 分组 | 函数指针 | 职责与约束 |
| :--- | :--- | :--- |
| **元数据** | `abi_major`, `struct_size` | 当前 `abi_major == 2`，用于前向版本校验 |
| **动态 Hook** | `hook_bl`, `hook_inline`, `hook_remove`, `hook_active_count` | 尾插式多插件链（严格按 `LIST.TXT` 顺序）；自动跨 `07_postboot3` 高地址跳板池（`0x879F7900`）；受 49 区间防火墙保护 |
| **Cache / RTOS** | `dcache_clean`, `dcache_clean_inv`, `icache_sync_smp`, `yield_ms` | 4 核 Cortex-A7 SMP 缓存一致性与让出时间片 |
| **安全文件系统** | `file_read_all`, `file_write_all` | 内部统一复用 Core 16 KiB `aligned(64)`（Cortex-A7 L1 缓存行对齐）DMA 分片缓冲、查表 CRC32 与正确打开标志（只读 `0x0001`），严禁传非 8.3 路径 |
| **Zero-FPU 图形与原生 FDL 字库** | `gfx_rect_rgba8`, `gfx_fill_rrect`, `gfx_draw_text`, `gfx_measure_text`, `fw_egl_query_surface`, `fw_commit_ui` | 整数 OpenVG 封装；文本直调官方 `05_postboot1` FDL 矢量字库（`2,411` 基础/ASCII/标点 + `20,902` 简体汉字，100% 覆盖 GB2312 与 Unicode CJK） |
| **声明式 UI 框架** | `ui_add_l1_tab`, `ui_add_l2_tab`, `ui_create_page`, `ui_register_item`, `ui_unregister_item`, `ui_register_hud`, `ui_set_hud_visible`, `ui_invalidate`, `ui_mark_cfg_dirty`, `ui_toast`, `ui_show_dialog`, `ui_close_dialog`, `ui_is_open`, `ui_open`, `ui_close` | 三层原生风格菜单（`Luminol`）、**6 种控件**（`TOGGLE`/`ENUM`/`INT`/`ACTION`/`SUBPAGE`/`INFO`）、3 级刷新策略（事件/轮询/每帧）、模态确认框与全屏 HUD |
| **日志与追踪** | `log_str`, `trace_push` | 写入 `0x07202040` 4 KiB 环形崩溃日志与 `g_plugin_ledger.trace_buf`（上限 64 字符） |
| **持久化 KV 服务** | `kv_open_self`, `kv_mod_name`, `kv_get/set_i32`, `kv_get/set_u32`, `kv_get/set_i64`, `kv_get/set_str`, `kv_get/set_blob`, `kv_exists`, `kv_del`, `kv_clear_self`, `kv_flush` | 按规范化插件名自动隔离命名空间；SD 卡 A/B 双槽 Ping-Pong + 校验和原子持久化，防断电丢配置 |
| **生命周期与托管 DRAM 堆** | `register_deinit`, `heap_alloc`, `heap_free`, `heap_get_stats` | `register_deinit()` 注册热卸载/关机善后回调；`heap_*` 按需从 `16 MiB` 官方 Bank-0 DRAM 批发池（或 `4.92 MiB` PB3 兜底）分配 `>= 64 B` 对齐大缓冲，按调用者 PC 自动记账并在热卸载 / `init` 失败时 100% 自动回收 |

---

## 4. 状态码与错误码速查

### 4.1 动态 Hook 引擎返回码（`sdk/include/s5_hook.h`）

| 宏 | 值 | 含义 |
| :--- | :---: | :--- |
| `S5_HOOK_OK` | `0` | 成功 |
| `S5_HOOK_ERR_INVAL` | `-1` | 空指针或非法地址/ID |
| `S5_HOOK_ERR_PROTECTED` | `-2` | 命中 49 区间运行时安全防火墙，拒绝修改 |
| `S5_HOOK_ERR_NOT_BL` | `-3` | 目标不是合法 32-bit Thumb-2 `BL` 指令 |
| `S5_HOOK_ERR_RANGE` | `-4` | 超出 `±16 MiB` 跳转范围且无可用域内跳板池 |
| `S5_HOOK_ERR_UNSAFE_PROLOGUE` | `-5` | 函数序言含 PC 相对寻址 / 分支 / `IT` 块，不可安全内联重定位 |
| `S5_HOOK_ERR_FULL` | `-6` | 站点表（32）/ 节点表（64）/ 跳板池已满 |
| `S5_HOOK_ERR_CONFLICT` | `-7` | 字节区间部分重叠或 `BL` 与 `INLINE` 类型冲突 |

### 4.2 插件账本状态码（`g_plugin_ledger`，Magic `"SPLG"`）

| 宏 | 值 | 含义 |
| :--- | :---: | :--- |
| `S5_PLG_OK` | `0` | 加载、重定位并初始化成功 |
| `S5_PLG_ERR_OPEN` | `1` | 打开 `.s5p` 文件失败（优先检查 FAT32 8.3 文件名与路径） |
| `S5_PLG_ERR_HDR` | `2` | 魔数不是 `"S5P1"` 或 `abi_major != 2` |
| `S5_PLG_ERR_CRC` | `3` | CRC32 校验失败（文件损坏或未完整同步） |
| `S5_PLG_ERR_OOM` | `4` | 3 段 Best-Fit 竞技场（`1,012 KiB`）剩余连续块不足 |
| `S5_PLG_ERR_RELOC` | `5` | 重定位偏移越界或未 4 字节对齐 |
| `S5_PLG_ERR_INIT` | `6` | `s5_plugin_init()` 返回非 0（具体返回值见 `record.init_rc`） |
| `S5_PLG_UNLOADED` | `7` | 已通过 DevLink 热卸载并回收全部 Hook 与 UI |

---

## 5. 内置插件规格（`plugins/` → `out/mods/`）

| 插件 | 默认启用 | 核心功能与挂载方式 |
| :--- | :---: | :--- |
| **`lut17.s5p`** | 是 | **17³ & 33³ Direct-YCbCr 3D LUT 直出机内 JPEG**（Opt-in NEON + 3 核 SMP + 2×2 Bayer 抖动）+ 9³ 硬件 ISP 监看同步 + 复古石英红日期水印；`146.8 KiB` S5L 3D 表按需从 Core 动态 DRAM 堆分配（自身 `.bss` 仅 `32.1 KiB`，支持 `register_deinit` 排空 SMP 线程与 ISP 复原）；通过 [`tools/bake_s5l.py`](tools/bake_s5l.py) 烘焙严格 8.3 `.S5L` 放入 `A:\LUT\` |
| **`v_patch.s5p`** | 是 | 原地内存视频解锁（0 视频函数 Hook，仅 1 处 `dram_sleep` 关机钩子 + `register_deinit` 热卸载还原，带 Luminol `视频解锁` 一级标签页供机内实时开关、锚点/写入状态查看与重新校验，开关持久化至统一 A/B KV）：校验 13 处 MC801 V2.9 固件锚点后原地写入 79 处（4 份等长联动表 + 录制不限时 `0x068261B6` + 6 处 `0x067E6DD8` MOV 格式跳转表），在 NTSC MOV 下开放 **6K Open Gate (`5952×3968 23.98p`) / 5.9K (`5888×3312 23.98p`) 200M HEVC** 与 **6 组 4K/C4K/4K-A 400M 4:2:2 10-bit ALL-I**（保留全部原厂 10-bit 模式，零触碰 47 保护区；详见 [`docs/VPATCH_OPENGATE_PITFALLS.md`](docs/VPATCH_OPENGATE_PITFALLS.md)） |
| **`sfx.s5p`** | 可选 (`--enable-sfx`) | **28 槽原生 48 kHz 流式机身提示音管理与 DMA 安全对焦音静音**：内置纯整数 RIFF/WAV 解析与 4 KiB 流式 16.16 定点在线重采样（静音缓冲与各槽 PCM 均按需经 `api->heap_alloc()` 落入 `16 MiB` 官方动态 DRAM 堆，自身 `.bss` 仅 `5.4 KiB`），从 `A:\SFX\00.WAV..27.WAV`（回退 `DEF.WAV` / `B:\`）加载自定义 16-bit WAV（自动附加 `>= 2 KiB` 静音尾防 2× 环形 DMA 爆音），支持单槽试听、KV 持久化与一键还原 |
| **`fmtfac.s5p`** | 可选 | **机内后台流式格式工厂**（详见 [`plugins/FMTFAC_README.md`](plugins/FMTFAC_README.md)）：支持 HLG `.HSP` 无损封装 `.HIF/.HEIC`、S5 `.RW2` 无损转码 S5M2 `.RW2`（含 HSP 检测提醒与同号 JPG 预览复用）、视频转实况照片（iOS 原生实况 / 安卓 Google Motion Photo + OPPO ColorOS 16 `FastStart` + `moov/lpex` + 3 秒硬限录），独立 Core 1 uITRON 后台线程、左侧边缘竖向进度条与 `160×120` 彩色预览卡片 |
| **`menu_bg.s5p`** | 可选 | **官方松下菜单 `960×640` RGB565 NEON 动态背景**：挂接 `05_postboot1` 页面合成器（`0x072895F8`/`0x0728962E`），启用时按需经 `api->heap_alloc()` 申请 `1.17 MiB` 壁纸缓冲（关闭或热卸载立即归还堆内存），从 `A:\BG\01.S5B..08.S5B`（[`tools/make_bg.py`](tools/make_bg.py) 生成）加载壁纸，提供 NEON 8 像素缓存条带混合（`15~22 ms`）、半透明磨砂斑马纹（`0x111111`）、精确 `alpha=0xFE` 哨兵防重染与 4 角 LiveView 零功耗门控 + LVF/非 `960×640` 自动停用 |
| **`lidareye.s5p`** | 可选（不稳定测试版） | **LidarEye S5D 激光对焦解锁（不稳定测试版，待实机联调）**：链式 BL 挂接 `09_postboot5` 唯一调用点 `0x07F6163E`（`bl 0x07F60C68`），绕过 `0x07F60C80..0x07F60C96` 的 S5D 机型门禁，将 USB-C PTP `0x9416` 下的 `0x03010031`/`0x03010032` 直接转发至 `03_program @ 0x065D2710`（`cat=4, cmd=0x68/0x69`）；并可选仅重定向 `09_postboot5` 内 5 处常量池指针（`0x07F70134/07F74174/07F80768/07F80C5C/07F810A0`）至只读影子块实现零改 `eep_fix` 的 USB/PTP `DC-S5D` 型号伪装，提供实时指令计数/参数遥测与热卸载/关机全量还原 |
| **`neontst.s5p`** | 自测专用 | Cortex-A7 4 核 VFPv4-D32 + NEONv2 寄存器保存/恢复与 `~478 KiB` 多段竞技场压力测试，写入 `A:\NEON.LOG`（实机 `15/15 PASS`） |

---

## 6. 5 道 PC 端静态防变砖红线门禁

每次执行 `build_devkit.py` 自动串行通过以下 5 关，任一失败即中止构建：
1. **Gate 1 — 注册表指纹核验**：20 处 Hook 位点原厂字节与官方 `S5___V29.bin` 100% 匹配。
2. **Gate 2 — 保护区越界审计**：全部 ROM 补丁严格避开 48/49 个核心保护区（含通道 4、校准、RTOS 内核）。
3. **Gate 3 — 二进制代码卫生审计**：强制校验 `Zero-FPU`（Core/Loader 零浮点指令）、`Zero-ARM-BLX`、`max_stack <= 1,024 B` 及槽位体积上限。
4. **Gate 4 — Safe-Updater v2.1 全量审计**：调用 `safe-updater/tools/verify_s5_v29_flash_safety.mjs --strict` 校验全部 48 分区、23 硬锁分区、外层 CRC32 与 `0x070F8000` 门禁哈希。
5. **Gate 5 — QEMU 虚拟主板闭环验证**（默认执行；`--all-tests` 追加 L2/L3 套件）：详见 [`docs/TESTING_AND_QEMU_GUIDE.md`](docs/TESTING_AND_QEMU_GUIDE.md)。
