# Luminol ABI 规范、系统接口与内置能力清单

> **定位**：本文档是 **ABI 线格式（`S5DK` v3 / `S5P3` v3）、11 域 Service Registry、`S5CoreApi` 便捷聚合表、状态/错误码与内置插件规格** 的唯一权威参考。
> 内存布局与硬件铁律见 [`docs/guides/core-engineering.md`](../guides/core-engineering.md)；插件实战与 SD 目录见 [`docs/guides/plugin-development.md`](../guides/plugin-development.md)；新机刷机与救砖见 [`docs/user/install-and-rescue.md`](../user/install-and-rescue.md)。

---

## 1. 当前主干基线快照（V2.90 / `main`）

| 组件 | 关键量化指标（已实机 + QEMU 验证） |
| :--- | :--- |
| **SSOT 注册表** (`registry/s5_v29.json`) | `128` Thumb-2 函数符号 + `26` RAM 变量/数组（`22` 变量 + `4` 数组）+ `30` Hook 指纹 + `53` 固件/内核保护区间 |
| **统一底座固件** (`S5___V29_DEVKIT_NET.bin`) | `90,238,464 B`；UPD 外壳 `0x0300` (Ver 3.0 → `S5___V30.BIN`) / 机身显示 `0x0200` (Ver 2.0 @ `0x063B0000/02`)；仅改 `[03] program` + `[30] rootfs1`（46/48 分区与官方 0 字节差异，内部中间产物 `build/S5___V29_DEVKIT_BASE.bin` 为 47/48） |
| **机内硬门禁** (Safe-Updater v2.1) | `0x070F8000` (`5,224 B`，SHA-256 `592421bf...`)；**48 个核心保护区（`1,965,678 B`）** + 23 不可解锁硬锁分区；通道 4 与附件 UPD v2 自动直通 |
| **核心运行时** (`A:\S5_DK.BIN`) | `payload ≈ 80 KiB` + `bss ≈ 49 KiB` = `~130 / 256 KiB`（余量 `> 125 KiB`，UI/KV 采用按需两级动态表，含 11 域 Service Registry、`s5_sched`、`s5_sync`、`s5_heap`、`s5_net`/`s5_bt`、`s5_key` 与 USB-C PTP DevLink）；官方原生 FDL 矢量字库（0 TTF 依赖）；`NEON-VFPv4 (softfp)` / `Zero-ARM-BLX` / `max_stack <= 1,024 B` |
| **插件竞技场与托管动态 DRAM 堆** | 3 段 Best-Fit **可合并**插件竞技场总容量 **`1,012 KiB`** = Arena 0 `0x07205000` (`392K`) + Arena 1 `0x07140000` (`512K`) + Arena 2 `0x070DD000` (`108K`)；独立 **`256 KiB` DevLink 暂存区**（`0x071C0000`，详见 [`docs/guides/devlink-debugging.md`](../guides/devlink-debugging.md)）；**Core 托管 `16 MiB` Bank-0 Cached 动态 DRAM 堆**（按需向官方 `0x067E2E80` 批发 1 句柄，带 `0x07200000` `"S5HP"` 热重启防泄漏守卫，QEMU/早启动自动回退 `4.53 MiB` `07_postboot3` 尾洞 `0x07A60000..0x07EE6FFF`，与 `0x87A00000..0x87A5FFFF` 384 KiB `s5_net` 共享区完全隔离）；最多 `24` 个并发插件 |
| **运行时防火墙** (`s5_redlines.h`) | **`55` 个不可 Hook 红线区间**（53 固件/内核/MMU/OSD 红线 + `0x070F8000` 门禁 + `0x070FA000` Loader）；动态 Hook 上限 `128` 站 / `256` 节点 |
| **自动化验证矩阵** | `doctor.py` 12 项体检 + **24 大 QEMU 套件**（L2 22 套件：`core` 14 / `fdl_cjk` 12 / `vpatch` 16 / `vpnroff` / `lut17` 17 / `hdrgm` 3 / `sfx` 6 / `flash` 5 / `timelapse` / `shutoff` 6 / `burst` 7 / `sdfix` 6 / `menubg` 5 / `cnlang` 4 / `wfm` 8 / `custom` 6 / `lidareye` 5 / `devlink` 10 / `allplg` 19 / `netssh` 6 / `lumixlab` 7 / `hzoom` 15；L3 2 套件：`pvc03v` 6 实机锚点 + `deploy`） |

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

### 2.2 可重定位插件头：`S5P3`（`A:\MODS\*.s5p`，ABI v3，32 字节）

文件布局：`[S5PluginHeader (32 B)] [payload (4B 对齐)] [reloc_offsets (reloc_count * 4 B)]`，其中 `crc32 = IEEE_CRC32(payload || reloc_offsets)`。

```text
Offset  Size  Field          说明
0x00    4     magic          0x33503553 ("S5P3")
0x04    4     abi_major      3 (S5_PLUGIN_ABI_MAJOR)
0x08    4     entry_off      相对 load_base 的 Thumb 入口偏移 (|1)，指向 s5_plugin_entry()
0x0C    4     payload_size   4 字节对齐的 progbits 长度（即 .bss 起点）
0x10    4     bss_size       需清零的 .bss 长度
0x14    4     reloc_count    紧随 payload 后的 R_ARM_ABS32 字节偏移条目数
0x18    4     crc32          payload + reloc 表的整段 IEEE CRC32
0x1C    4     flags          保留 (0)
```

入口签名：`const S5PluginDesc *s5_plugin_entry(void);`（放 `.text.s5_plugin_entry` 段，返回 `"S5D3"` 描述符，包含 `on_register(ctx)` / `on_config_ready(ctx)` / `on_deinit(ctx, reason)`；`on_register` 返回 `0` 成功，非 0 记为 `S5_PLG_ERR_INIT` 并自动回滚全部已注册资源）。

---

## 3. 11 域 Service Registry 与插件侧 `S5CoreApi`（`sdk/include/s5_service_abi.h` / `s5_plugin_abi.h`）

所有插件零外部符号链接依赖，经 `ctx->query_service(fourcc, min_ver)` 按需获取 11 个独立版本化服务表（`SYS3`/`SCH3`/`HOK3`/`HEP3`/`FS3 `/`KV3 `/`UI3 `/`KEY3`/`PHO3`/`NET3`/`BT3 `）；大型多头文件插件亦可在插件侧调用 `s5_plugin_bind_api(ctx, &s_api_store)` 一次性聚合为 `S5CoreApi`（带每表 `struct_size` 校验）：

| 分组 | 函数指针 | 职责与约束 |
| :--- | :--- | :--- |
| **元数据** | `abi_major`, `struct_size` | 当前 `abi_major == 3`，每张服务表自带 `version` 与 `struct_size` 前向校验 |
| **统一调度器 (`SCH3`)** | `sched_add_timer`, `sched_del_timer`, `sched_set_timer_enabled`, `sched_post_deferred`, `sched_get_stats` | 复用 Core 单一 `0x06475E62` 心跳（24 定时槽 + 32 延迟任务，单拍硬限 `<= 4 ms`，严格按 `owner_slot` 隔离与自动回收） |
| **动态 Hook** | `hook_bl`, `hook_inline`, `hook_remove`, `hook_active_count` | 尾插式多插件链（严格按 `LIST.TXT` 顺序）；自动跨 `07_postboot3` 高地址跳板池（`0x879F7900`）；受 55 区间防火墙保护 |
| **Cache / RTOS** | `dcache_clean`, `dcache_clean_inv`, `icache_sync_smp`, `yield_ms` | 4 核 Cortex-A7 SMP 缓存一致性与让出时间片 |
| **安全文件系统 (`FS3 ` v2)** | `file_read_all`, `file_write_all`, `file_open/read/write/seek/close`, `dir_list`, `validate_83`, **`file_unlink`, `file_exists`, `dir_exists`, `file_size64`** | 内部统一复用 Core 16 KiB `aligned(64)`（Cortex-A7 L1 缓存行对齐）DMA 分片缓冲、查表 CRC32 与正确打开标志（只读 `0x0001`），带 `fs_io_lock()` 串行化（`dir_list` 回调期间自动解锁防死锁），全接口强检严格 8.3 路径并拦截 `MC801E.UPD`；`file_size64` 走原生 FAT32/exFAT `fstat (0x063EBA6E)`，当前 `file_seek (0x067ADAC8)` 仍为 32-bit（单文件流式上限 `4 GiB`） |
| **图形与原生 FDL 字库** | `gfx_rect_rgba8`, `gfx_fill_rrect`, `gfx_draw_text`, `gfx_measure_text`, `fw_egl_query_surface`, `fw_commit_ui` | 整数 OpenVG 封装；文本直调官方 `05_postboot1` FDL 矢量字库（`2,411` 基础/ASCII/标点 + `20,902` 简体汉字，100% 覆盖 GB2312 与 Unicode CJK） |
| **声明式 UI 与统一按键服务 (`UI3 ` v2)** | `ui_add_l1_tab`, `ui_add_l2_tab`, `ui_create_page`, `ui_register_item`, `ui_unregister_item`, `ui_register_hud`, `ui_set_hud_visible`, `ui_invalidate`, `ui_mark_cfg_dirty`, `ui_toast`, `ui_show_dialog`, `ui_close_dialog`, `ui_is_open`, `ui_open`, `ui_close`, **`ui_get_lang`, `ui_get_lang_mode`, `ui_set_lang_mode`, `ui_register_translations`, `ui_tr`**, `key_register_action`, `key_action_get/set_binding` | 三层原生风格菜单（`Luminol`，三列聚焦 L3 时 L1 主菜单自动折叠为竖线指示栏）、**6 种控件**（`TOGGLE`/`ENUM`/`INT`/`ACTION`/`SUBPAGE`/`INFO`）、3 级刷新策略（事件/轮询/每帧）、模态确认框（含 `DISP.` 截断全文查看与「全局设置」恢复默认确认）、独立关面板 Toast、全屏 HUD、统一物理键自定义/学习与 **可扩展键值表多语言国际化**（`TRANSLATION(key, lang_id, text)` 声明式 `.rodata` 翻译表（命名规范：Core 为 `CORE.<key>`，插件为 `<简短插件名>.<key>`）+ `S5_UI_REG_TR`/`S5_API_REG_TR` 启动注册 + 渲染/UI 传 `key` 无锁查表，缺失目标语言自动回退 `S5_LANG_EN`、未注册字面量原样透传，插件卸载自动回滚；「全局设置 → 配置管理 → 界面语言」支持 **跟随系统（默认，简/繁中映射中文，其余映射英文） / 简体中文 / English**，KV `__core__/_ui.61441` 持久化，热切换即时生效，`tools/check_i18n.py` 编译期强检中英完备性） |
| **统一调试日志、热加载、电源控制与配对鉴权 (`SYS3` v2–v5)** | `log_str`, `log_is_enabled`, `log_flush`, `trace_push`, `plugin_hot_load/unload/hot_run/get_ledger` (v3), `pwr_sleep/wake_standby/keep_awake/get_state` (v4), `log_read_linear/log_clear/auth_verify_secret/auth_get_epoch` (v5) | 统一受 **「全局设置 → 配置管理 → 调试日志」**（默认 **关**，KV `__core__/_ui.61445` 持久化）管控：关闭时 RAM 环形缓冲 (`0x07202040`)、SD 统一日志 (`A:\S5_DK.LOG`)、USB DevLink (`LOG_READ`) 及 SSH (`log`/`log_file`) 全部零写入/拦截输出；插件必须使用 `S5_SYS_LOG*` / `S5_API_LOG*` 宏，严禁自建独立 `*.LOG` 文件。`v4` 提供受原生安全门（Eco FSM 3/4/5/7、POFF、UI_OPEN、LV、busy、can_sleep）保护的 `S5_PWR_MODE_STANDBY (0)`、`S5_PWR_MODE_SLEEP_IMM (1)` 与 `S5_PWR_MODE_SLEEP_5S (2)` 电源原语（严禁在 ISR 或 `S5_DEINIT_POWER_OFF` 调用）。`v5` 暴露轻量环形日志读取与 Core 硬件配对密钥鉴权桥供独立 `netssh.s5p` 复用 |
| **持久化 KV 服务** | `kv_open_self`, `kv_mod_name`, `kv_get/set_i32`, `kv_get/set_u32`, `kv_get/set_i64`, `kv_get/set_str`, `kv_get/set_blob`, `kv_exists`, `kv_del`, `kv_clear_self`, `kv_flush` | 按规范化插件名自动隔离命名空间；SD 卡 A/B 双槽 Ping-Pong + 校验和原子持久化，防断电丢配置 |
| **跨核网络、蓝牙与 Wi-Fi AP** | `net_set_enabled`, `net_is_enabled`, `net_tcp_*`, `net_udp_*`, `net_zc_*`, `net_send_phys`, `net_wifi_ap_*`, `bt_set_enabled`, `bt_register_cb`, `bt_send_hci`, `bt_set_adv_raw` | 经 `384 KiB` SHM (`0x87A00000`) 与 `/dev/icc2` 复用统一底座 CPU3 Linux `s5netd` + `s5_sae.ko`：多插件引用计数、TCP/UDP/零拷贝/BLE HCI H4 与独立 Wi-Fi AP，插件卸载自动释放引用与监听 |
| **生命周期与托管 DRAM 堆** | `S5PluginDesc::on_deinit`, `heap_alloc`, `heap_free`, `heap_get_stats` | `on_deinit(ctx, reason)` 区分 `S5_DEINIT_UNLOAD` 与 `S5_DEINIT_POWER_OFF`；`heap_*` 按需从 `16 MiB` 官方 Bank-0 DRAM 批发池（或 `4.53 MiB` PB3 兜底）分配 `>= 64 B` 对齐大缓冲，按调用者 PC 自动记账并在热卸载 / `on_register` 失败时 100% 自动回收 |

---

## 4. 状态码与错误码速查

### 4.1 动态 Hook 引擎返回码（`sdk/include/s5_hook.h`）

| 宏 | 值 | 含义 |
| :--- | :---: | :--- |
| `S5_HOOK_OK` | `0` | 成功 |
| `S5_HOOK_ERR_INVAL` | `-1` | 空指针或非法地址/ID |
| `S5_HOOK_ERR_PROTECTED` | `-2` | 命中 55 区间运行时安全防火墙，拒绝修改 |
| `S5_HOOK_ERR_NOT_BL` | `-3` | 目标不是合法 32-bit Thumb-2 `BL` 指令 |
| `S5_HOOK_ERR_RANGE` | `-4` | 超出 `±16 MiB` 跳转范围且无可用域内跳板池 |
| `S5_HOOK_ERR_UNSAFE_PROLOGUE` | `-5` | 函数序言含 PC 相对寻址 / 分支 / `IT` 块，不可安全内联重定位 |
| `S5_HOOK_ERR_FULL` | `-6` | 站点表（128）/ 节点表（256）/ 跳板池（128）已满 |
| `S5_HOOK_ERR_CONFLICT` | `-7` | 字节区间部分重叠或 `BL` 与 `INLINE` 类型冲突 |

### 4.2 插件账本状态码（`g_plugin_ledger`，Magic `"SPLG"`）

| 宏 | 值 | 含义 |
| :--- | :---: | :--- |
| `S5_PLG_OK` | `0` | 加载、重定位并初始化成功 |
| `S5_PLG_ERR_OPEN` | `1` | 打开 `.s5p` 文件失败（优先检查 FAT32 8.3 文件名与路径） |
| `S5_PLG_ERR_HDR` | `2` | 魔数不是 `"S5P3"` 或 `abi_major != 3` |
| `S5_PLG_ERR_CRC` | `3` | CRC32 校验失败（文件损坏或未完整同步） |
| `S5_PLG_ERR_OOM` | `4` | 3 段 Best-Fit 竞技场（`1,012 KiB`）剩余连续块不足 |
| `S5_PLG_ERR_RELOC` | `5` | 重定位偏移越界或未 4 字节对齐 |
| `S5_PLG_ERR_INIT` | `6` | `on_register()` 返回非 0 或 `S5PluginDesc` 校验失败（具体返回值见 `record.init_rc`） |
| `S5_PLG_UNLOADED` | `7` | 已通过 DevLink 热卸载并回收全部 Hook、调度、网络与 UI 资源 |
| `S5_PLG_QUIESCING` | `8` | 卸载静默等待超时，已摘除入口但保持代码页不覆盖，待回调排空后可重试卸载 |


### 4.3 UI 表容量与「插件全开」上限（`sdk/include/s5_ui_abi.h`）

UI 注册接口（`add_l1_tab` / `add_l2_tab` / `create_page` / `register_item` / `register_hud`）采用两级按需动态表（常驻极小内联表 `16` 页 / `32` 项，超出时无缝平滑升阶至 `s5_heap` 满容量表）：

| 常量 | 当前值 | 说明 |
| :--- | ---: | :--- |
| `S5_UI_MAX_PAGES` | `64` | L1/L2/子页合计；默认 `16` 槽内联，按需动态升阶 |
| `S5_UI_MAX_ITEMS` | `320` | 菜单条目合计；默认 `32` 槽内联，按需动态升阶（`total_item_count` 为 `uint32_t`） |
| `S5_UI_MAX_HUDS` | `16` | 全屏 HUD 叠加层 |

**插件数量不是唯一约束，UI 槽位才是。** `plugins/` 下全部 17 个内置插件同时启用时合计约需 `35+` 页 / `200+` 项；动态表架构将其无缝扩容至 `64` 页 / `320` 项，同时将 Core `.bss` 压降至 `~49 KiB`。若超出上限，`on_register()` 内 `add_l2_tab()` / `register_item()` 返回负值，被账本记为 `S5_PLG_ERR_INIT (6)`。

排障要点：

- 开启 **「全局设置 → 配置管理 → 调试日志」** 后，所有诊断统一落盘到单一文件 `A:\S5_DK.LOG`（回退 `B:\S5_DK.LOG`）：顶部 `plg=` / `ui=` 段给出启动汇总，`=== S5_UI_DIAG ===` 的 `plg list=` 段给出逐插件 `st`/`rc`（`st=6` + `rc=-11/-12` 指向 UI 注册失败），`=== S5_RING_LOG ===` 段汇总 Core 与全部插件运行日志。
- 回归由 `python3 tools/run_qemu_suite.py --only allplg`（`tools/test_all_plugins_qemu.py`）守护：一次性从单个 `LIST.TXT` 加载全部内置插件，断言 `failed=0` 且竞技场用量在预算内。

---

## 5. 内置插件规格（`plugins/` → `out/mods/`）

| 插件 | 默认启用 | 核心功能与挂载方式 |
| :--- | :---: | :--- |
| **`lut17.s5p`** | 是 | **17³ & 33³ Direct-YCbCr 3D LUT 直出机内 JPEG**（`softfp` 交错 NEON + 黑白单通道 L1 快路径 + `pri=222` 干净退出 3 核 SMP + Core-0 16 ms 礼让 + 64B 条带 `DCCIMVAC`/`DCCMVAC` + 2×2 Bayer 抖动）+ 9³ 硬件 ISP 监看同步 + EXIF `0x0131` 写入 + 原生 `dir_list` 发现与 `.VLT`/`.CUB`/`.CUBE` 在机烘焙缓存 + 复古石英红日期水印；`146.8 KiB` S5L 3D 表按需从 Core 动态 DRAM 堆分配（`.bss <= 64 KiB`，支持热卸载/休眠全量排空） |
| **`v_patch.s5p`** | 是 | **融合版全功能视频解锁 + 5.9K 码控**（**6 处 Hook + 零 Hook `0x067E6DD8` 格式表直写** + 零 Hook VBV2/实时菜单同步，KV 命名空间保持 `v_patch`，遥测统一写入 `A:\S5_DK.LOG`）：先校验 11 处核心锚点 + 13 处格式表锚点 + 4 处 VBV2 锚点，默认保守 **`200M (原厂)`** 码控（可选手动切换 `250M` / `265M` VBV2 提速，仅作用于 5.9K `0x1056`/`0x1057`；5.9K 24p/23.98p `0x1058`/`0x1059` 与 6K OG `0x00ED` 永久严守 91 MiB 原厂红线；**已移除 5.4K OpenGate `0x00F0`/`0x00EF` 以修复 #55**，因原厂 MC801 V2.90 缺失传感器驱动键 `0x2E` 致开录必死锁）；完整保留原厂 6 道硬件/模式前置护栏（`0x06462892..0x06462960` + HDMI RAW）、8 槽启动预填不可变码控表、录制态（`0x0B3939D8`）禁改码率/VBV2 锁、无损追加 63 项 NTSC / 27 项 PAL MOV 菜单（含 6 组 4K/C4K/4K-A 400M ALL-I 与 3 组 FHD ALL-I）与不限时录制，支持热卸载与 `dram_sleep` 100% 原子还原（详见 [`docs/design/vpatch-pitfalls.md`](../design/vpatch-pitfalls.md)） |
| **`sfx.s5p`** | 可选 (`--enable-sfx`) | **28 槽原生 48 kHz 流式机身提示音管理与 DMA 安全对焦音静音**：内置纯整数 RIFF/WAV 解析与 4 KiB 流式 16.16 定点在线重采样（静音缓冲与各槽 PCM 均按需经 `api->heap_alloc()` 落入 `16 MiB` 官方动态 DRAM 堆，自身 `.bss` 仅 `5.4 KiB`），从 `A:\SFX\00.WAV..27.WAV`（回退 `DEF.WAV` / `B:\`）加载自定义 16-bit WAV（自动附加 `>= 2 KiB` 静音尾防 2× 环形 DMA 爆音），支持单槽试听、KV 持久化与一键还原 |
| **`flash.s5p`** | 可选 | **闪光灯四合一优化**（详见 [`docs/user/flash-guide.md`](../user/flash-guide.md)）：TTL 延迟优化（自适应 v4.5 / 稳妥单闪 / 双闪提速）、120Hz 传感器帧率策略（FLASH120）、M 档机械高速连拍修复（MBURST v1.4）、Fn2 环境光实时预览与机内曝光参数调校，通过 `api->register_deinit()` 与 `0x0644F9BE` 双保险在热卸载/关机前自动逐字节还原原厂指令 |
| **`shutoff.s5p`** | 可选 | **关机关闭机械快门帘（换镜头防尘，关机零 SD I/O）**：在 Luminol 菜单新增 `关机快门帘` 子菜单，提供单一三态选项（`关` / `仅下一次关机` / `每次关机` 默认，通过 `S5_UI_FLAG_PERSIST` 持久化且启动/热重载回放仅自动武装 `每次关机`、绝不重装 `仅下一次关机`）与 2 行只读状态/硬件安全快照；启动初始化校验 9 处 MC801 V2.90 序言指纹后链式 BL 挂接关机状态机 State 4 (`0x066C0D9C`) / State 6 (`0x066C113C`)，以零栈帧 Thumb 尾调用（`bx ip`）无损透传 `r0..r3`；仅在允许原因码（`0x01`/`0x03`）且实时物理电源开关确认为 OFF（`0x08CA96AC` bit 0 == 0）时，以 `cb_thumb=0`（零插件指针驻留固件 RAM）同步驱动原厂 MSHUT 二段式关帘（`0x0657A54E` + `0x0657A618`），内置 `6.80 V..12.00 V` 电压门控、校准时序与 `0x08AB0EB5` 校验、单调时钟确认 PI 预热与 `0x067B0A18` + 绕过锁定直写急停，下次开机由原厂 `task67` 自动重上弦；纯整数逻辑、`.bss = 64 B`、支持热卸载与 `dram_sleep` 完整还原 |
| **`burst.s5p`** | 可选 | **电子快门 H 档连拍解锁与高精度帧率遥测**：初始化校验 11 处 MC801 V2.90 序言指纹后链式 BL 挂接 `0x064A847C`（`BL 0x064A7FFA` 帧间额外等待 VD 查找）、`0x064A7428`（单帧开始）与 `0x064A64D6`（单帧结束/VD 重载）；在不修改 `14_eep_fix` 红线 RAM 的前提下，仅对电子快门 + H 档 + AFS/MF 将原厂 `wait_vds = 4` 解锁至 `0 / 1 / 2 / 原厂 4` VD，严格透传机械快门、EFC、AFC、M/L 档并保留 1000 张热保护护栏；集成 SP804 1.6875 MHz / 1 ms SYSTIM 交叉校验计时、`S5_UI_FLAG_PERSIST` 配置持久化、统一 `A:\S5_DK.LOG` 遥测记录（开启全局调试日志时写入）及热卸载/关机 100% 原子还原 |
| **`hzoom.s5p`** | 可选 | **混合变焦与无级裁切变焦（1.00×–3.00×，ABI v3 零兼容层，`S5P3`）**：8 处纯 32-bit Thumb-2 BL Hook（`03_program` 4 处 Ex.Tele + 2 处双 JPEG 描述符 + `07_postboot3` 2 处 EXIF `0xA405` 35mm 等效焦距，0 Inline Hook，9 点 `03_program` + 6 点 `07_postboot3` 原厂指令指纹强校验与 `S5SchedSvc` PB3 延迟自愈）；支持 `S5_UI_FLAG_PERSIST` 跨关机状态保留（KV 回放延迟至 `on_config_ready()` 统一安装 Hook）、S5M2 风格 4 路实时焦距线性联动（4K 及以下视频录制中实时跟踪变焦环；>4K 满宽视频 6K OG / 5.9K / 5.4K / HDMI RAW 自动退回 `1.00×` 并显示 `[>4K]` 防止 ISP 死锁，含拍照档红点键 `S5_KEY_PASS` 3s 前置安全窗）、`0x0653D6E0` 拍照调用方 `lr` 过滤消除 `r²` 叠加、原生 `48×32` 三对宽高同步、单手拨轮调倍 + 双通道一键秒回 `1.00×`、双语 i18n 键表 (`hz.`)、右上角第二行 HUD 角标（与 `dualiso.s5p` 及 WFM 零重叠）及 `S5_DEINIT_UNLOAD`/`S5_DEINIT_POWER_OFF` 双路径 100% 原子还原 |
| **`menu_bg.s5p`** | 可选 | **官方松下菜单 `960×640` RGB565 NEON 动态背景**：挂接 `05_postboot1` 页面合成器（`0x072895F8`/`0x0728962E`），启用时按需经 `api->heap_alloc()` 申请 `1.17 MiB` 壁纸缓冲（关闭或热卸载立即归还堆内存），从 `A:\BG\01.S5B..08.S5B`（[`tools/make_bg.py`](../../tools/make_bg.py) 生成）加载壁纸，提供 NEON 8 像素缓存条带混合（`15~22 ms`）、半透明磨砂斑马纹（`0x111111`）、精确 `alpha=0xFE` 哨兵防重染与 4 角 LiveView 零功耗门控 + LVF/非 `960×640` 自动停用 |
| **`wfm.s5p`** | 可选 (`--enable-wfm`) | **硬件波形图与矢量示波器（`AVIO_SetWfm`）**：共 **3 处链式 BL Hook**（`05_postboot1 @ 0x0727BEC2` 每帧调度 + `03_program @ 0x0678DA14` WFM / `0x0678D9AC` VSC 硬件透明度钩子，0 裸写 SMC、`.bss` 仅 `64 B`），内置 PB1 延迟加载自愈与冷启空框门控，直驱 Venus Engine 硬件叠加层 `0x0678DA82` 并支持 **100%/75%/50% 硬件透明度调节**（仅改透明度时自动 `AVIO_SetWfm(0,0,0,0,0)` 脉冲绕过原厂 5 参数去重；`OFF` 态原厂透传），覆盖亮度波形图与矢量示波器（LCD/EVF 圆形自适应、HDMI 精确对齐实发硬件矩形）、4 角停靠、拍照/菜单/回放自动避让、可选 OpenVG 外部 1px 边框 + IRE/十字刻度、KV 持久化与纯 RAM 热卸载/关机复原 |
| **`cinhud.s5p`** | 可选 | **电影录制监控 HUD**：基于 `ui_register_hud()` + 1 处轻量 `0x06475E62` 心跳钩子（拍照待机空闲时暂停 2 Hz GPU 重绘省电）提供录制红框指示、多画幅辅助线（自适应 3:2 Open Gate / 4:3 变形 / 17:9 C4K / 16:9，带 `vw/vh < 64` 护栏）与**顶部状态栏**（默认顶部，可选底部；含电池电压、主板 NTC Table-B 实时温度、高温 `HOT` 告警、10h+ 录制计时与自动隐藏），纯整数极简 `.bss` |
| **`dualiso.s5p`** | 可选 | **手动双原生 ISO 锁定**：基于无锁 32-bit ARMv7 `LDREX/STREX` 原子 CAS 直接操作 4B 对齐 `0x063029D0`（仅改 `[7:4]`/`[15:12]`，完整保留原厂动态低半字节 `[3:0]`/`[11:8]` 与高 16 位；`AUTO` 态零写入），在机内切换低/高双原生 ISO 增益档位并提供同时监测 `LV` (`0x08B442BA`) 与 `Rec` (`0x08B442E6`) 电路失配的 `LOW!H`/`HIGH!L` 角标告警；链式挂接关机状态机 State 4 (`0x066C0D9C`) / State 6 (`0x066C113C`) 确保在原厂 EEPROM 刷写 (`0x066BFE9A`) **之前** 即原子还原，并兼顾热卸载与 `dram_sleep` 双保险还原 |
| **`sd_fix.s5p`** | 可选 | **SD 卡驱动限流修复、回放提速与双槽诊断（`4,572 B` / `.bss=64 B` / 纯整数）**：4 处红线外链式 BL Hook（`0x064BBE6A` Group 4 电流限制 `0x40→0x30/0x20/0x10` 裸包装更新 `r5`、`0x063CA3AE` 槽 1 UHS-I 缓存延迟修正 `0x41→0x21`、`0x064335AA` 回放 `OCR[29]` 守卫消除现代 UHS-I 卡 `~600 ms` 误断电重挂、`0x063E5EF4` 可选 Wi-Fi 保持 UHS-II 实验开关），配合 `on_config_ready` 50 ms 延迟任务经 `SDD_Ioctl(0x33)` 安全热切已挂载 UHS-I 卡至 800/600/400 mA，并提供双槽只读状态面板与热卸载/关机全量还原（详参 [`sd-driver-speed-analysis.md`](../design/sd-driver-speed-analysis.md)） |
| **独立无线调试插件 `netssh.s5p`** | 按需加载（默认关闭） | **轻量级 S5Wire v2.0 无线调试服务**（[`plugins/netssh.c`](../../plugins/netssh.c)，详见 [`docs/reference/net-and-bt.md`](net-and-bt.md)）：默认关闭时 0 堆分配 / 0 开销，开启后通过 `S5SysSvc` v5 复用 Core 硬件配对密钥鉴权与 `s5_net`/`s5_bt` 跨核桥接，提供 AP/局域网高速文件传输（`get_file`/`send_file`/`crc32`）、CPU3 Linux 即时 Shell（`c3_sh`）、RTOS 插件热重载与一次性内存 `hotrun`、在线内存读写与红线热补丁、符号化 `trace`、3 核 SMP `hwwp` 硬件数据写断点、蓝牙调试与安全冷重启 |
| **`lumixlab.s5p`** | 可选 | **官方 LUMIX Lab App v3.1.0 零修改兼容层**：零改写 EEPROM，按机身 `eep_adj` 派生稳定 SSID/PSK/序列号，提供 **44 特征（37 活跃 + 7 iOS 占位）** 完整 BLE GATT 配对/控制、USB-C PTP 有线隧道（`"DC-S9"` PID `0x2387`）与独立 2.4/5 GHz Wi-Fi 热点（内置 **100% 自研零依赖 TLS 1.2** `0xCCA9` 自签名 HTTPS `:443` + 17 项 REST 接口 + `AuthToken` 鉴权）；支持图库浏览（含 `.JPG`/`.RW2`/`.HSP`/`.MP4`/`.MOV` 缩略图与原片）、远程照片格调同步以及 LUT 双向传输直写 `A:\LUT\` 并联动 `lut17.s5p` 热刷新（已内置于统一底座 `S5___V29_DEVKIT_NET.bin`） |
| **`spktr.s5p`** | 可选（Beta） | **SpektraFilm 81 波长物理胶片模拟引擎（Beta 测试版，与 `lut17.s5p` 互斥，需 `A:\SPK\` v2 资产包）**：完整移植 81 波长胶片/放大机/相纸/扫描仪物理模型（20 款胶卷 × 8 款相纸、CIECAM16-UCS 色域压缩、乳剂散射/光晕/3×3 染料云颗粒/USM/光学柔光镜），接入 CoreApi 照片处理管线（CDU NV16/NV12 + Still DAG + EXIF `0x0131`/`0x010E`）、10-bit HLG `.HSP`（`yc_compress=0`）管线、9³ 硬件 Live View 监看（含回放抑制）、3 核 SMP + NEON 向量化、v2 JSON 配方库与未开启 V-Log 实时 HUD/Toast 提醒；`~4.3 MiB` 大缓冲按需经 `api->heap_alloc()` 托管，支持热卸载与 `dram_sleep` 完整清理 |
| **`cn_lang.s5p`** | 可选 | **纯内存零 EEPROM 27 国原生语言解锁**：挂接 `05_postboot1` 两处 BL（`0x0727B8F4` 与 `0x073635D8`），调用原生 `0x0736368A` 切换 `20_osdover.bin` 29 语言槽位中的全部 27 种可用完整语言及对应 FDL 矢量字库（跳过 2 处空桩槽位 19/23，零写 EEPROM/NAND，拔卡 100% 恢复原厂）；默认 `Stock` 透传、精简 5 项常用列表 + 可选展开 27 语言，并支持原厂 `设置 → 语言` 优先自动同步与热卸载字节级无损还原 |
| **`lidareye.s5p`** | 可选 | **LidarEye S5D 激光对焦解锁与距离偏移校准（已在 DC-S5 + DJI Focus Pro LiDAR 实机验证）**：链式 BL 挂接 `09_postboot5` 唯一调用点 `0x07F6163E`（`bl 0x07F60C68`），绕过 `0x07F60C80..0x07F60C96` 的 S5D 机型门禁，将 USB-C PTP `0x9416` 下的 `0x03010031`/`0x03010032` 直接转发至 `03_program @ 0x065D2710`（`cat=4, cmd=0x68/0x69`）；支持 `0x03010031` 有符号距离偏移校准（`-1000..+1000`，下限钳位 `>= 1`，KV 持久化）与 Live View 下 `S5KeySvc` `AF-ON`+后/前拨轮（`±1`/`±10`）实时微调及半透明 Toast 回显；并可选仅重定向 `09_postboot5` 内 5 处常量池指针（`0x07F70134/07F74174/07F80768/07F80C5C/07F810A0`）至只读影子块实现零改 `eep_fix` 的 USB/PTP `DC-S5D` 型号伪装，提供实时指令计数/参数遥测与热卸载/关机全量还原 |

---

## 6. 5 道 PC 端静态防变砖红线门禁

每次执行 `build_devkit.py` 自动串行通过以下 5 关，任一失败即中止构建：
1. **Gate 1 — 注册表指纹核验**：`registry/s5_v29.json` 全部 **30 处 Hook 位点**（及 128 函数符号 + 26 变量）原厂字节与官方 `S5___V29.bin` 100% 匹配。
2. **Gate 2 — 保护区越界审计**：全部 ROM 补丁严格避开 53/55 个核心保护区（含通道 4、校准、RTOS 内核）。
3. **Gate 3 — 二进制代码卫生审计**：强制校验 `SoftFP-ABI`（Core 与全部插件默认启用 VFPv4/NEON `softfp`，严禁 `hard`；Stage-1 Loader 强检 `Zero-FPU`）、`Zero-ARM-BLX`、`max_stack <= 1,024 B` 及槽位体积上限。
4. **Gate 4 — Safe-Updater v2.1 全量审计**：调用 `safe-updater/tools/verify_s5_v29_flash_safety.mjs --strict` 校验全部 48 分区、23 硬锁分区、外层 CRC32 与 `0x070F8000` 门禁哈希。
5. **Gate 5 — QEMU 虚拟主板闭环验证**（默认执行；`--all-tests` 追加 L2/L3 套件）：详见 [`docs/guides/testing-and-qemu.md`](../guides/testing-and-qemu.md)。
