# Luminol 权威内存版图（Memory Map SSOT）

> **单一真相源（SSOT）**：本页地址与尺寸严格对应 [`sdk/include/s5_memmap.h`](../../sdk/include/s5_memmap.h)（含 22 条编译期 `_Static_assert` 防重叠守卫）与 [`registry/s5_v29.json`](../../registry/s5_v29.json)。  
> 修改任何内存分区时，**必须**同步更新 `sdk/include/s5_memmap.h`、`registry/s5_v29.json` 并运行 `python3 tools/sdkgen.py`。

---

## 一、`03_program.bin` 尾洞 RWX 空间（`0x070DD000..0x07266FFF`，`1,576 KiB`）

紧邻 `03_program.bin` `.data` 终点（`0x070DC95C`，预留 `1.7 KiB` 护城河），经活体 `pvc03v` 与实机核验 100% 为空闲 `0xFF`：

| 区域宏（`s5_memmap.h`） | 虚拟地址区间 | 大小 | 归属与用途 | 锁定/约束 |
| :--- | :--- | ---: | :--- | :--- |
| `S5_MM_PLG_ARENA2` | `0x070DD000..0x070F7FFF` | `108 KiB` | **Plugin Arena 2**（门禁前尾洞） | 128 B 对齐，Best-Fit 可合并 |
| `S5_MM_SAFE_GATE` | `0x070F8000..0x070F9FFF` | `8 KiB` | **Safe-Updater v2.2 机内硬门禁**（实占 `5,384 B`，52 核心保护区） | **LOCKED**，运行时防火墙红线 |
| `S5_MM_LOADER_CODE` | `0x070FA000..0x070FBFFF` | `8 KiB` | **Stage-1 引导器**（实占 `~1.3 KiB`，`bss=0`） | **LOCKED**，运行时防火墙红线 |
| `S5_MM_BOOT_ENV` | `0x070FC000..0x070FFFFF` | `16 KiB` | `S5BootstrapEnv` (`+0x0000`)、锁 (`+0x0100`)、`14 KiB` Stage-1 DMA (`+0x0400`) | 64 B 对齐 |
| `S5_MM_CORE_MOD` | `0x07100000..0x0713FFFF` | `256 KiB` | **Stage-2 Core (`A:\S5_DK.BIN`)** | 载荷 + `.bss <= 256 KiB`（含 Wi-Fi STA/OSK/Benchmark 后实占 `~185 KiB`，余量 `~76 KiB`；文件尾另附 `S5BD` 跨核包不进 Core RAM） |
| `S5_MM_PLG_ARENA1` | `0x07140000..0x071BFFFF` | `512 KiB` | **Plugin Arena 1**（Core 尾洞回收） | 128 B 对齐，供大体积单插件与多插件共存 |
| `S5_MM_DEVLINK_STAGE` | `0x071C0000..0x071FFFFF` | `256 KiB` | **DevLink USB-C PTP RX 暂存区** | 独占非竞技场区（单包热推送上限 `256 KiB - 32 B`） |
| `S5_MM_APP_STATE` (`S5_APP_STATE_ADDR`) | `0x07200000..0x07201FFF` | `8 KiB` | **跨休眠持久控制区** (`+0x0000` `S5HP` 堆句柄守卫 / `+0x1000` `SVPT` 2,368 B 写一次不可变视频码控表) | 跨 `dram_sleep` 保留 |
| `S5_MM_BOOT_GUARD` | `0x07202000..0x07203FFF` | `8 KiB` | **`S5BootGuard`** (`+0x00`) & **`4 KiB` 环形诊断日志** (`+0x40`) | 连续失败 2 次自动进 `safe_mode` |
| `S5_MM_LOW_TRAMP` | `0x07204000..0x07204FFF` | `4 KiB` | **Low-VA Hook 跳板池**（`128 × 32 B`，匹配 `S5_HOOK_MAX_SITES = 128`） | 服务 `03_program` / `05_postboot1` |
| `S5_MM_PLG_ARENA0` | `0x07205000..0x07266FFF` | `392 KiB` | **Plugin Arena 0**（主竞技场） | **3 段插件竞技场合计 `1,012 KiB`**（`1,036,288 B`），上限 `24` 插件 |

---

## 二、`07_postboot3.bin` 尾洞（`0x079F7900..0x07EE6FFF`，NAND `0 B` 改动）

由 `TID 254` 运行期动态装入 DRAM，拥有低地址 Cached (`0x07xxxxxx`) 与高地址 Uncached (`0x87xxxxxx`, `+0x80000000`) MMU 双映射（使用前强制校验 `*(uint32_t *)0x07707000 == "LOAD"`）：

| 区域宏（`s5_memmap.h`） | Low-VA (Cached) | High-VA (Uncached) | 大小 | 归属与用途 |
| :--- | :--- | :--- | ---: | :--- |
| `S5_MM_HIGH_TRAMP` | `0x079F7900..0x079FB8FF` | `0x879F7900..0x879FB8FF` | `16 KiB` | **High-VA Hook 跳板池**（`512 × 32 B` 槽位，引擎上限 128 站） |
| `S5_MM_CPU3_LDR_STATE` | `0x079FFFF8..0x079FFFFF` | `0x879FFFF8..0x879FFFFF` | `8 B` | **LOCKED CPU3 `s5ldr` 状态字**（`{state, err}`，RTOS 探测 `s5ldr` 就绪与 `S5BD` 热加载状态） |
| `S5_MM_NET_SHM` | `0x07A00000..0x07A5FFFF` | `0x87A00000..0x87A5FFFF` | `384 KiB` | **LOCKED 跨核 `s5_net` / `s5_bt` SHM**（`128 KiB` 双环 + `256 KiB` Plan-A 零拷贝池） |
| `S5_MM_PB3_HEAP` | `0x07A60000..0x07EE6FFF` | — | `4.53 MiB` | **`s5_heap` PB3 兜底池**（仅在 `-M none` QEMU 或官方 DRAM 池未就绪时自动启用） |

---

## 三、Core 托管动态 DRAM 堆（`s5_heap`）与三层预算模型

### 1. 主动态堆后端（实机）
- **区间**：`S5_MM_DRAM_ALLOC_LO..HI` = **`0x0FC00000..0x3FFFFFFF`**（Bank 0 Cached RWX，实机典型返回如 `0x10E00180`）。
- **机制**：首次 `S5HeapSvc::alloc()` 时按需向松下官方 1.75 GiB 线程安全 DRAM 分配器（`0x067E2E80`, `tag=1`）一次性批发 **1 块 `16 MiB`**（紧缩回退 `8 MiB`，仅占 1/1,000 官方句柄），拒绝任何 `>= 0x40000000` 的 Bank 1 无低 VA 地址；分配元数据外置 Core `.bss`，带 `0x07200000` `"S5HP"` 异常重启防泄漏守卫与按调用者 PC 记账的卸载自动回收。

### 2. 插件与核心三层内存预算

| 层级 | 载体 | 容量上限 | 适用对象与硬约束 |
| :--- | :--- | ---: | :--- |
| **Tier 0** | 3 段可合并插件竞技场 | `1,012 KiB`（最多 `24` 插件） | 代码与小型静态状态；单插件 `.bss` 建议 `<= 64 KiB`（超出构建告警） |
| **Tier 1** | Core 托管动态 DRAM 堆 (`s5_heap`) | `16 MiB` 实机 / `4.53 MiB` PB3 兜底 | 所有 `>= 16 KiB` 大数据缓冲（LUT、音频 PCM、壁纸、帧缓冲、Core 动态 UI/KV 扩表）；强制 `>= 64 B` 对齐（GPU/音频 DMA 用 `128 B`） |
| **Tier 2** | RTOS 任务栈 (`uiTSK001`) | `<= 1,024 B` / 函数 | 严禁 VLA 与大局部数组（Gate 3 `.su` 静态审计强门禁） |

---

## 四、绝对禁区（写入或 Hook 即崩溃 / 变砖）

1. **`0x0F000000..0x0F9FFFFF`（`20_osdover.bin` 10 MiB 映射）**：含原厂字库与英文字符串指针表（`0x0F300000`），**严禁任何写入或放置代码**。
2. **`0x062A0000..0x063AFFFF`（活体 EEPROM / 历史 / `lens_hist` 镜像）**：含 `eep_ow_a/b`、`eep_adj`、`eep_fix`、`eep_act`（`0x06320000`）、`[17] history`（`0x06320400..0x063503FF`，192 KiB）及 **`[18] lens_hist` 实时 DMA 镜像（`0x06360000..0x063AFFFF`，320 KiB，每次 `0x068324CA` 均写回 NAND）**——**严禁当作代码洞使用**。
3. **68 个运行时 Hook 保护红线（`sdk/include/generated/s5_redlines.h`）**：含 66 个官方固件/内核/MMU/OSD/通道 4 保护区（含 Safe-Updater v2.2 52 核心保护区、`0x00000000..0x00020FFF` 向量/ThreadX、`0x06270000..0x0627FFFF` L1 MMU 页表、`0x066BFE9A` 关机 EEPROM 刷写、`0x073111F0..0x07311E40` PB1 788 项跳转岛、`21_osddata`、`20_osdover` 等）+ `0x070F8000` Safe-Updater v2.2 门禁 + `0x070FA000` Stage-1 引导器（内置 Bank-0 高/低 VA 规范化与 u32 溢出防护）。
4. **Bank 1 物理地址（`>= 0x40000000`）**：无低 VA 直接映射，高分辨率拍照等场景访问高 Bank 物理帧必须经 `+0x80000000` Uncached High-VA 别名并配合 `dsb sy`。
