# Lumix DC-S5 (MC801 V2.90) DevKit 工程开发手册

> **定位（唯一权威来源）**：权威内存版图、15 条实机硬件铁律、Core 子系统工程（Hook / OpenVG / 原生 FDL 字库 / 休眠与关机 / KV）、专项插件实战（视频 / Open Gate / LUT / CDU 直出 JPEG / 3 核 SMP & NEON / 音频）与 16 条历史踩坑总录。  
> **文档路由**：总览见 [`README.md`](../../README.md)，AI Agent 速查见 [`AGENTS.md`](../../AGENTS.md)，ABI/vtable 见 [`abi-v3.md`](../reference/abi-v3.md)，新机刷机与救砖步骤见 [`install-and-rescue.md`](../user/install-and-rescue.md)。  
> **证据标注**：`[实机]` = DC-S5 V2.90 真机实测/日志；`[反汇编]` = 官方解密固件 ARMv7 反汇编；`[QEMU]` = QEMU Cortex-A7 仿真。

---

## 一、DevKit 整体架构、内存版图与 5 门禁工具链

### 1.1 三层解耦架构（对外统一 NET 底座，46/48 分区与原厂 0 字节差异）

| 层级 | 部署载体 | 核心组件与职责 | 刷写 / 迭代频率 |
| :--- | :--- | :--- | :--- |
| **L1：防变砖底座** | 机身 NAND（统一底座 `out/S5___V29_DEVKIT_NET.bin` 仅改 `[3]program` + `[30]rootfs1`，其余 46/48 分区原封不动；内部中间产物 `build/S5___V29_DEVKIT_BASE.bin` 仅改 `[3]program`） | `0x070F8000`（8 KB 锁定）：Safe-Updater v2.1 机内硬门禁（`5,224 B`）<br/>`0x070FA000`（8 KB）：Stage-1 极简纯 C 引导器（零业务 Hook，仅挂 `0x064759C6` / `0x06642F5C` 透传）<br/>`[30] rootfs1`：零开销 CPU3 `s5netd` + `s5_sae.ko`（未开网络时 0% CPU） | **仅刷一次**，永不因业务迭代重刷 NAND |
| **L2：Stage-2 核心运行时** | SD 卡 `A:\S5_DK.BIN`（回退 `B:\`） | 加载至 `0x07100000`（`256 KiB` 槽位，实占 ~199 KB）：尾插双向链表 Hook 引擎、显式 `LIST.TXT` 插件加载器、**Core 托管 `16 MiB` 官方动态 DRAM 堆（`s5_heap`）**、USB-C PTP DevLink、全屏纯黑 OpenVG UI 框架 + **原生官方 FDL 矢量字库**（0 TTF 依赖）、统一单文件安全暂存异步 KV 存储、关机热启清理 | 拷入 SD 卡或 DevLink 推送即可升级，拔卡 100% 退回纯净原厂 |
| **L3：独立可重定位插件** | SD 卡 `A:\MODS\*.s5p` + `LIST.TXT` | `"S5P3"` ABI v3 零基址重定位二进制（`R_ARM_ABS32`），由 **Best-Fit + 卸载立即合并空闲段** 分配器装入 **3 段式 `1,012 KiB` 插件竞技场**（Arena 0 `0x07205000` 392K + Arena 1 `0x07140000` 512K + Arena 2 `0x070DD000` 108K，上限 24 个），大缓冲区一律经 `S5HeapSvc::alloc()` 落入 `16 MiB` 官方 Bank-0 DRAM 堆，**零外部链接依赖** | 单插件秒级 DevLink 热推送或拷贝；调整 `LIST.TXT` 行序即可变更 Hook 与 UI 优先级 |

### 1.2 权威地址规划（SSOT）

> 完整 `03_program` 尾洞（`1,576 KiB`）、`07_postboot3` 尾洞（High-VA 跳板池 / `s5_net` 384K SHM / `4.53 MiB` PB3 兜底池）、`16 MiB` 官方 Bank-0 动态堆及 `0x0F000000` 禁区的单一权威地址表已统一收敛至 **[`docs/reference/memory-map.md`](../reference/memory-map.md)**（对应 [`sdk/include/s5_memmap.h`](../../sdk/include/s5_memmap.h) 18 条 `_Static_assert`），本文不再重复维护副本。

### 1.3 编译参数与强制 5 门禁流水线（`tools/build_devkit.py`）

- **默认编译模式（VFPv4-D32 + NEONv2 `softfp`）** `[实机][反汇编]`：
  - 历史实机 NEON/VFPv4-D32 15 项自测（15/15 PASS）与原厂 RTOS 内核反汇编（`0x068E49E8..0x068E4A24` / `0x068F8E94..0x068F8EA4` / `0x068F9A10..0x068F9B80`）及官方固件本身（`03_program` 约 3.5 万条、`05_postboot1` 约 9.5 千条 VFP 指令）均证实：DC-S5 Cortex-A7 全程启用 **VFPv4-D32 + NEONv2 (`d0..d31` / `q0..q15`)**，**IRQ 抢占（`0x068F9A14`）**完整保存/恢复全部 `d0..d31 + FPSCR`，**主动任务切换（`0x068F8E98` / `0x068E4A0C`）**按 AAPCS 完整保存/恢复被调用者保存寄存器 **`d8..d31 + FPSCR`**（调用约定统一为 **`softfp`**，原厂 OpenVG `vgTranslate`/`vgScale`/`vgSetf` 均经 `r0..r3` 传浮点参数）。
  - Core (`S5_DK.BIN`) 与全部 `.s5p` 插件默认直接启用硬件 FPU/NEON（无需 `/* S5_ALLOW_NEON */` 注释标记）：
    ```text
    arm-none-eabi-gcc -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mthumb -mfloat-abi=softfp -mno-unaligned-access \
      -mword-relocations -ffreestanding -fno-builtin -fno-stack-protector \
      -ffunction-sections -fdata-sections -fstack-usage -fno-optimize-sibling-calls -Wall -Wextra -Werror -Os
    ```
  - **绝对禁止 `-mfloat-abi=hard`**（会破坏与原厂 Thumb-2 浮点函数及 `S5CoreApi` 的传参 ABI；Gate 3 通过 ELF `EF_ARM_ABI_FLOAT_HARD` 与 `.ARM.attributes` `TAG_ABI_VFP_ARGS` 强检拦截）；`float`/`double` 基础四则运算（`+ - * /`）、比较与 32 位整型互转直接生成零外部依赖 VFPv4 硬件指令；但裸机 `-nostdlib -fno-builtin` 无 `libm`/`libgcc`，平方根请用内联 `vsqrt.f32`/`vsqrt.f64`（勿直接调 `sqrtf`），超越函数（`sinf`/`powf`/`expf` 等）须自行查表/多项式实现，且避免 64 位整型与浮点直转（会引入 `__aeabi_l2f`/`__aeabi_d2lz` 等外部符号）。
  - **Stage-1 Loader（`loader/` `@ 0x070FA000`）与 CPU3 Linux 内核模块（`s5_sae.ko`）**继续保持 **`Zero-FPU`**（`-mcpu=cortex-a7+nofp -mfloat-abi=soft`）。
- **5 道强制自动化门禁**：
  1. **Gate 1**：解包 Safe-Updater v2.1 基线，核验 SSOT 注册表 **`128` 函数符号 + `26` RAM 变量 + `30` Hook 指纹**（与 `53+2` 保护红线）及内存版图零重叠（原生官方 FDL 字库，0 TTF 构建步骤）。
  2. **Gate 2**：Host 原生单元测试（Thumb-16/32 序言分类器、链式 Hook 增删/回滚、UI 框架、单文件安全暂存异步 KV 存储、DevLink PTP、托管动态 DRAM 堆 `s5_heap`）。
  3. **Gate 3**：ARMv7 交叉编译 + 5 项二进制审计——**FAT32 8.3 文件名**、**SoftFP-ABI 强检（禁 `hard`，Stage-1 Loader 强检 Zero-FPU）**、**Zero-ARM-BLX**、**单函数静态栈 `<= 1024 B`（禁 VLA）**、**重定位白名单（仅 PC 相对 + 4B 对齐 `R_ARM_ABS32`/`R_ARM_TARGET1`，零未定义符号）**，以及 `.bss` 起始偏移零填充与 `> 64 KiB` 静态 `.bss` 膨胀警告。
  4. **Gate 4**：零依赖 5 轮 AES-128-CBC 重打包内部中间 ROM（`build/S5___V29_DEVKIT_BASE.bin`，`--strict`）+ 注入 `[30] rootfs1` 产出对外唯一底座 `out/S5___V29_DEVKIT_NET.bin`（`safe-updater v2.1 --strict --allow-partition rootfs1`，`FAIL=0, WARN=0`；无 `squashfs-tools` 时可传 `--no-net` 仅产出内部中间产物）。
  5. **Gate 5**：真实 `qemu-system-arm` (Cortex-A7) 14 场景仿真 + **20 个 L2 套件**（含 `cnlang` 及官方 1.75 GiB DRAM 后端验证）与 L3 `pvc03v` / `deploy`（详见 [`testing-and-qemu.md`](testing-and-qemu.md)）。

---

## 二、必须刻在墙上的 15 条实机开发铁律

| # | 铁律 | 底层硬件 / 固件根因 | 正确工程实践 |
| :-: | :--- | :--- | :--- |
| **1** | **严格 FAT32 8.3 文件名** | 松下 FAT32 解析器 `0x067DBF38 -> 0x06678908` **不支持 VFAT LFN**（`cmp r4, #8` / `cmp r3, #4`），任意超长路径段在 `<= 32 GB` SDHC 卡必返 **`0xA402`**；exFAT (`>= 64 GB`) 走另一分支会掩盖该 Bug `[反汇编][实机]` | 所有经相机 FS 访问的目录名、文件名、插件名（`plugins/<stem>.c` -> `<stem>.s5p`）、LUT/日志/配置文件必须为 ASCII `[A-Za-z0-9_-]`，主名 `1..8`、扩展名 `0..3`（禁止 `.CUBE`、空格、中文） |
| **2** | **只读 `FS_OPEN` 必传 `0x0001` & 目录枚举非重入** | FAT32 (`0x067DBE96`) 与 exFAT (`0x067DB204`) 均检查 `if ((mode & 1) && (mode & 0x0D00)) return 0xA403`；目录遍历 `0x065D3C72 / 0x065D3D62` (`api->dir_list`) 持有非可重入 `fs_io_lock` `[反汇编][实机]` | 只读一律用 `mode = 0x0001`（绝不可用 `0x0401`）；调用 `api->dir_list`（ABI 见 [s5_fs_abi.h](../../sdk/include/s5_fs_abi.h)）时，回调内**严禁再调 `file_*`/`dir_list`**，须采用两阶段收集后再打开文件 |
| **3** | **写前 `FS_SEEK` + 真机 `whence=1/2/4` + 64B DMA + 锁** | SDMMC DMA 非缓存一致；反汇编 `0x067AD506`（FAT32）与 `0x067ACD3C`（exFAT）确认松下 `FS_SEEK` 的 `whence` 定义为 **`1=SEEK_SET, 2=SEEK_CUR, 4=SEEK_END`**（传 POSIX `0` 必返 **`0xA401`**）；Cortex-A7 L1 D-Cache 线宽为 **64 B** `[实机][反汇编]` | 写文件前必调 `FS_SEEK(fd, 0, 1)`；随机寻址统一使用 `api->file_seek()`（自动映射 `S5_SEEK_SET/CUR/END -> 1/2/4`）；静态 DMA 缓冲必须 **`aligned(64)`**，读后 Invalidate / 写前 Clean D-Cache 并加自旋锁 |
| **4** | **严禁在渲染/编码热路径写 SD** | `eglSwapBuffers` 与 CDU 编码期间调用阻塞 SD 写盘会与回放切卡线程形成文件系统死锁，导致实机回放卡死 `[实机]` | 渲染/拍照/中断热路径只写内存环形日志（如 `0x07202040`），配置落盘统一经 `s5_sched` (`S5_SCHED_PRIO_LOW`) 防抖异步落盘、手动保存动作或预关机排空在安全上下文执行 |
| **5** | **零非对齐访问 & 逐字节序列化** | Cortex-A7 仅在 Normal Cached DRAM 允许单字非对齐，而在 **Device / Uncached High-VA（`0x80000000+`）及 `LDM`/`STM`/`LDRD`/`STRD`/`LDREX`/`STREX`** 上必触发 Alignment Fault（Data Abort）`[QEMU][反汇编]` | 作为统一工程护栏，编译必带 `-mno-unaligned-access`；二进制容器/协议解析与读取奇/半字对齐 RAM 结构（如 RTC `0x08AA047A`、`4n+2` Thumb-2 调用点）一律逐字节或对齐半字拼装 |
| **6** | **ELF `STT_FUNC` 防错生 ARM `BLX`** | 链接脚本裸写 `PROVIDE(fn = 0x06426DA7)` 缺函数类型，GNU `ld` 会误生成切 ARM 态且 4B 取整的 `blx 0x06426DA4` 崩溃 `[QEMU]` | 固件外部符号统一由 `sdkgen.py` 生成带 `.type fn, %function` 的 `s5_fw_syms.S`，Gate 3 强检 Zero-ARM-BLX |
| **7** | **单函数栈 `<= 1024 B` + 托管动态堆** | RTOS 大多数任务栈仅 ~4 KB，裸机无标准 `malloc`，且官方 1.75 GiB 句柄表全局仅 1,000 槽 `[反汇编][QEMU][实机]` | 禁用 VLA 和大栈数组（Gate 3 强检 `.su <= 1024 B`）；小状态进 `static .bss`，**`>= 16 KiB` 大缓冲统一经 `api->heap_alloc/heap_free`** 从 Core 托管 `16 MiB` Bank-0 DRAM 堆按需申请，严禁直接裸调 `0x067E2E80` 或硬编码 `07_postboot3` 洞址 |
| **8** | **静态 `next_fn_slot` + 4 核 I-Cache 同步** | 链式 Hook 增删节点会动态改写 `*next_fn_slot`；4 核 Cortex-A7 改写代码后必须全核广播同步 `[反汇编][QEMU]` | 传给 `hook_bl`/`hook_inline` 的 `&s_next` 必须为 `static` 全局变量；改写代码后必做 `DCCMVAC` + `DSB` + `ICIALLUIS` + `ISB` |
| **9** | **严格区分 Cached Low-VA 与 Uncached High-VA** | `0x00000000..0x3FFFFFFF`（Bank 0）为 Cached 1:1 映射，`+0x80000000` 为 Uncached 别名；**Bank 1 (`0x40000000..0x7FFFFFFF`) 无低 VA 映射（`0x06FF11B0` 标 `0x0000DEAD`）** `[反汇编][实机]` | 向正在执行的 Cached 代码（如 `07_postboot3` 实跑在 `0x07707000`）写补丁必须写 Cached VA 并清缓存；访问物理 `>= 0x40000000` 图像缓冲必须经 `+0x80000000` (`0xC0000000+`) |
| **10** | **绝不触碰 55 区间红线 & `0x0F300000`** | 53 个固件/内核/MMU/OSD/通道 4 保护区 + 门禁 + Stage-1 为救砖与固件命脉；`0x0F300000` 是 `20_osdover` 英文指针表 `[反汇编][实机]` | Hook 必须避开全部 55 保护区（引擎返 `-2` 强拦）；持久数据一律放 `0x07202000` 或 SD KV |
| **11** | **EGL/OpenVG 单线程 + 上下文生命周期绑定** | EGL 仅绑定于 `uiTSK018`；休眠/模式切换销毁重创上下文后 DMP 从 slot 0 重分句柄，`vgSetPaint` 先减旧引用再验新句柄 `[反汇编][实机]` | 后台线程只改状态 + `commit_ui()`；GPU 句柄必须绑定 `(dpy, ctx, epoch)`，Hook `eglTerminate`/`eglDestroyContext` 失效旧句柄且绝不 `vgDestroy*` |
| **12** | **DMP 位图 128B 对齐 + Zero-Copy 同步** | `vgCreateImageStandardDataDMP` (`0x065E7BFE`) 强检 `addr & 0x7F == 0`，否则返回 0；且 GPU 异步零拷贝读该缓冲（注：Core 文本已切至原生 FDL 矢量字库，此铁律仍适用于自定义 DMP 位图插件）`[反汇编][实机]` | 任何 DMP 纹理像素缓冲必须 `__attribute__((aligned(128)))`、16×8 尺寸对齐、改像素后 `dcache_clean`；覆写旧槽前必调 `vgFinish()` |
| **13** | **区分显存 `1024×768` 与可见区 `960×640`** | 后屏 LCD (Mode 0) Surface 瓦片对齐为 `1024×768`，但硬件扫描输出仅左上角 `960×640`（`0x0B352DE8`）`[反汇编][实机]` | `vgClear` 与 OpenVG Y 翻转用 `surf_w × surf_h`，所有可见 UI 排版/右对齐/弹窗居中/HUD 严格约束在 `vp_w × vp_h` (`960×640`) 内 |
| **14** | **警惕 `postboot` 异步加载时序** | `05_postboot1`/`07_postboot3`/`09_postboot5` 由 `TID 254` 开机异步 DMA 载入可能晚于 Core 初始化（注：`07_postboot3` 加载点 `0x06549440` 仅开机调用一次，运行期不重载）`[实机][反汇编]` | 优先把业务 Hook 全部落在常驻 `03_program`；挂 `postboot1/3/5` 前必须验 `"LOAD"` 魔数与序言并允许周期自愈，切勿因早启动未就绪导致插件回滚 |
| **15** | **关机 `dram_sleep` 纯内存自清理** | 拨开关机经 `0x0644F9BE` 让 LPDDR4 自刷新，下次开机 `loader3` 跳过重读 `03_program` 导致旧 Core/插件滞留 `[反汇编][实机]` | 关机 Hook 内（此时 SD 已卸载，禁任何 SD I/O）执行纯内存原子卸载全 Hook + 清 `env->loaded` + D-Cache Clean，实现「免拔电池开关机热更新」 |

---

## 三、核心基础设施实战

### 3.1 动态链式 Hook 引擎（`s5_hook`）

- **尾插双向链表执行序**：对同一目标地址，多个插件按 `A:\MODS\LIST.TXT` 行序依次挂接，执行流严格为 `目标函数 -> Mod 1 -> Mod 2 -> ... -> 原厂`。
- **`hook_inline` vs `hook_bl` 选择准则**：
  - 优先对调用点使用 **`hook_bl(callsite, ...)`**：无序言风险、作用域精准（例如只拦 Live View 的 `0x066AE7C4`，不污染全局 `0x066A07F4`）。
  - 使用 **`hook_inline(func_addr, ...)`** 时，目标前 4B/6B 序言不得包含 `ADR`、`LDR [pc]`、`B/BL/CBZ/CBNZ`、`IT`、`TBB/TBH`、`POP {PC}`，否则返回 `S5_HOOK_ERR_UNSAFE_PROLOGUE (-5)`。
- **红线避让技巧**：若直接目标落在 47 个保护区内（例如视频码控 `0x06547BA4` / `0x06547F4C` 落在 `0x065439C0..0x06549620`），向上或向下追溯 1 级调用链寻找红线外的数据生产者（如 `0x065AF25C` 与 `0x065A6742`）挂钩。
- **常用错误码**：`-2` 命中 55 区间保护红线；`-3` 非 32-bit Thumb-2 `BL`；`-4` 超 ±16 MiB 且无同域蹦床；`-5` 序言不安全；`-6` 槽满；`-7` 同址混用或字节重叠。

### 3.2 自定义 UI、DMP OpenVG、字库与按键交互

1. **三层刷新与免线程节拍器**：
   - 静态菜单态为脏标志事件驱动，不调 `s5_fw_commit_ui (0x0683291C)` 则 `eglSwapBuffers` 为 **0 fps**。
   - L1（按键触发即时重绘）、L2（后台改状态后调 `api->ui_invalidate()`，内置 50ms 防抖）、L3（`S5_UI_FLAG_LIVE` 复用 `0x06642F5C` 轮询做节拍器，默认 10 Hz / 最快 20 Hz + FNV-1a 文本哈希 Diff，未变不刷 GPU）。
2. **必须保存并恢复的 18 项 OpenVG 状态**（见 `sdk/src/s5_ui_render.c`）：
   - `VG_MATRIX_MODE (0x1100)` + 4 个矩阵（`PATH_U2S 0x1400`, `IMAGE_U2S 0x1401`, `FILL_P2U 0x1402`, **`STROKE_P2U 0x1403`**）；
   - **`VG_MASKING (0x1130)`**（不关会导致原厂残余遮罩随机裁切背景导致「穿透未遮住原菜单」）；
   - **`VG_SCISSORING (0x1131)`**（注意 `0x1102` 是 `VG_IMAGE_QUALITY`，历史曾写错！）；
   - **`VG_COLOR_TRANSFORM (0x1170)`**、`VG_CLEAR_COLOR (0x1121)`、`VG_BLEND_MODE (0x1104)`、`VG_IMAGE_MODE (0x1105)`、`VG_RENDERING_QUALITY (0x1103)`、`VG_IMAGE_QUALITY (0x1102)`、`VG_FILL_RULE (0x1101)`、`VG_STROKE_LINE_WIDTH (0x1110)`、**`VG_STROKE_JOIN_STYLE (0x1112)`**；
   - 原厂 Fill / Stroke 两个 `VGPaint` 句柄（注意 FDL 绘制可能临时切换 Paint，出帧前必须恢复原厂 Paint）。
3. **官方原生 FDL 矢量字库、海外非简中机身自动回退与文本防越界**：
   - 文本渲染直接调用松下官方 `05_postboot1` FDL 矢量字体引擎（`0x072A09B7` 创建路径 / `0x072A09F1` 绘制 / `0x072A09BF` 释放，运行期先守卫 `*(void **)0x0B14BF4C != NULL`），原生复用 `05_postboot1 @ 0x170BA4`（`2,411` 个基础/ASCII/全角标点字形）+ `20_osdover @ 0x12B4EC`（`21,107` 个简中字形，含 `20,902/20,902` 完整 Unicode 基本汉字 `U+4E00..U+9FA5` 与 100% GB2312 一二级汉字，主文字 `26px` / 辅文字 `20px`），**0 字节内嵌字库 `.rodata`、0 字节位图缓存 `.bss`、0 TTF 构建依赖**，且与圆角矩形同属一次 `eglSwapBuffers` OpenVG 命令流。
   - **非简中语言/海外机身（英/欧/美/日/繁/韩等）自动补全简体中文 FDL 字库** `[反汇编][QEMU]`：当原厂激活字库号 `*(uint32_t *)0x0B14BF50 != 2`（例如英版/欧版机身默认英文仅加载 Bank 0 基础字库导致汉字呈 `■` 方块）时，Core 在 `eglSwapBuffers` 外（`s5_ui_open()` / `uiTSK` 心跳 `s5_ui_ensure_cjk_font()`）通过官方 NAND 读取接口 `0x068099B6` 按 512B 扇区对齐从 `[20] osdover`（`0x4138B400`，`0x000FDC00` B，字库头偏移 `+0xEC`）一次性读入 `s5_heap` 64B 对齐缓冲，在官方 FDL 信号量 `0x06F4968C` 保护下调用 `0x072A50BA` + `0x072A38A8` 打开独立 Mode-1 简中上下文（主字库 `SC` + 回退 `0x073D7BA4` 基础字库，不碰原厂 `0x0D180800` 暂存区、不改 `0x0B14BF50`、不影响原厂 UTF-16 OSD）；仅在绘制含非 ASCII 字符的 UTF-8 文本瞬间临时切换 `0x0B14BF4C` 并立即还原；休眠 `eglTerminate` 通过 `0x072A5206` 关闭旧上下文且保留 RAM 字库实现唤醒 `< 0.1 ms` 零 NAND 重开，`dram_sleep` 则执行纯内存零阻塞清理；原厂已设简体中文（`bank == 2`）时零内存分配、零 NAND 读取。
   - 右对齐文字绘制必须使用带右字形边界计算的截断函数（保留左右最小间距 `16 px`，按 UTF-8 字符边界安全截断 `...`），且绝不越出 `vp_w = 960`。
4. **实机物理按键真值表与四路防穿透**（`03_program @ 0x06F10054` + 真机日志验证）：

   | 物理按键 | `0x58`B 输入包 `pkt` 位掩码 | 软键 ID | DevKit 面板推荐交互语义 |
   | :--- | :--- | :---: | :--- |
   | **LEFT / 摇杆左** | `b0=0x01` / `b2=0x01\|0x20` | `3` | 向左切菜单层级（`子页 → 列表 → L2 → L1`） |
   | **RIGHT / 摇杆右** | `b0=0x02` / `b2=0x02\|0x40` | `4` | 向右切菜单层级（`L1 → L2 → 列表 → 子页`） |
   | **UP / 摇杆上** | `b0=0x04` / `b2=0x04\|0x80` | `5` | 当前列光标上移 |
   | **DOWN / 摇杆下** | `b0=0x08` / `b2=0x08\|0x100` | `6` | 当前列光标下移 |
   | **SET / AF-ON / 摇杆中** | `b0=0x10` | `7` | 列表内触发动作/翻转开关/回绕枚举；纵向条向右进列表 |
   | **前/后拨盘** | `pkt[5]` Bank 1 | — | 列表内精细 `-1/+1` 步进；纵向条切换上下项 |
   | **DISPLAY** | `b0=0x40`（注意 `0x8000` 是 `KEY_FILM`） | `12` | 恢复默认 / 辅助功能 |
   | **BACK / Q.MENU / PLAY** | `BACK: b0=0x80`（伴 `b1=0x1000`） | `15` | 关弹窗 / 退子页 / 保存退出面板 |

   - **四路纯 C 防穿透**：面板打开时除了在 `0x06642F5C` 截获输入包，还需挂接四路分发入口 `0x0663EB5A` (main) / `0x0663E87E` (rep) / `0x0663FE34` (alt) / `0x0663E3A6` (dial) 直接吞掉无关按键，并在 `ui_open()` 后设 **`200 ms` 屏蔽窗（或等全松开 `pkt==0`）** 吸收进入时的残留按键。
5. **菜单入口与 `20_osdover` 零改动动态改名**：
   - 挂接「设置 → 其他 → 在线使用手册」（`0x0685942A: BL 0x068A35A6`），无电量拦截且保留「像素更新」（`0x068596AE`）。
   - 严禁修改 NAND 中的 `20_osdover.bin`；改用运行时挂接 `05_postboot1 @ 0x073636F2 (s5_fw_osd_get_str)` & `0x073636AC (s5_fw_osd_get_char)` 拦截 `str_id == 0x084A` 返回多语言 UTF-16LE（语言号 `*(u8*)0x0B1C3D68`：简中=6/繁中=7/英=1），并每 8 tick 巡检序言 `0x4604B570` 自动自愈异步 DMA 加载竞态。

### 3.3 休眠/唤醒与电源关机生命周期管理

休眠后「中文字体消失 + 自定义 UI 黑屏」与「不拔电池不更新插件」是 DC-S5 架构特有的两大生命周期陷阱，**Core 已内置框架级防护，插件自定义 HUD/底层渲染也必须遵循**：

1. **休眠/模式切换 GPU 重建防护（6 条铁律）** `[反汇编][实机][QEMU]`：
   - 相机休眠或切换部分工作模式时，`05_postboot1` 调用 `eglTerminate (0x064C111C)` / `eglDestroyContext (0x064C33EE)` 断电重建 DMP GPU 显存堆；新上下文从 **slot 0** 重新顺序分配句柄 ID，若沿用旧句柄不仅会撞坏原生 FDL 字体，更会触发 DMP `vgSetPaint (0x064FD954)` **先释放旧 Paint 引用计数、后校验新 Paint 合法性** 的驱动缺陷导致渲染引擎崩溃。
   - **必须做到**：
     1. 挂接 `eglTerminate`（递增 `egl_epoch`、置空全部句柄、复位面板可见态、**严禁重入 `commit_ui()`**）与 `eglDestroyContext`（仅匹配当前 `gpu_ctx` 时失效）；
     2. 句柄与 `(gpu_dpy, gpu_ctx, gpu_epoch)` 三元组强绑定；上下文失效后**只清零本地记录，绝不对旧句柄调 `vgDestroy*`**；
     3. 渲染入口四重门禁：`s_render_busy` 重入锁 + `eglQueryAPI() == 0x30A1 (OpenVG)` + `eglGetCurrentContext() != 0` + `eglGetCurrentSurface(EGL_DRAW) == surf`；
     4. 全套 Paint/Image 必须全部创建成功且无 `vgGetError()` 之后才允许执行 `vgClear()`（失败时回收半成品直接退出，绝不先清黑再崩）；
     5. 零拷贝缓存淘汰覆写前必调 `vgFinish()`；
     6. 遇 `VG_BAD_HANDLE_ERROR (0x1000)` 自动复位缓存并记事件环日志。
2. **电源开关关机（EEPROM 预刷写顺序与 LPDDR4 自刷新热启）清理** `[反汇编][实机][QEMU]`：
   - **重要时序边界**：原厂关机状态机（`0x08AA10FC`，State 4 `0x066C0D9C` / State 6 `0x066C113C`）会**先**调用 `0x066BFE9A` 将 RAM 中的 EEPROM 镜像刷写回 NAND（`mode==1` 时含 `eep_adj + eep_fix`），**之后**才进入 `0x0644F9BE` (`dram_sleep`)！因此，凡在运行期修改过 `eep_fix` 内存镜像（如 `0x063029D0`）或需在 SD 卸载前介入关机流程（如 `shutoff.s5p`）的插件，必须在 `0x066C0D9C`/`0x066C113C` 提前恢复，切勿等到 `dram_sleep`。
   - 拨动电源开关最终经 `0x0644F9BE` 进入 `dram_sleep(1)` 保持 LPDDR4 不断电；下次开机 `loader3` 读 SRAM `*(u8*)0x70029CF4 == 1` 直接跳过重载 `03_program`，导致旧运行时与旧 Hook 滞留。
   - Core 在 `0x0644F9BE` 安装尾插清理钩子（插件通用纯内存善后注册 `S5PluginDesc::on_deinit`，将由 `s5_plugin_deinit_all()` 统一先于 Core 拆卸执行）：**严禁任何 SD 卡 I/O（此时 FS 已卸载）**，只做纯内存日志落黑匣子 → 关 UI → `s5_plugin_deinit_all()`（排空 SMP/CDU、恢复 ISP/音频/视频表）→ `s5_hook_remove_all()` 原子还原全代码并同步 4 核 I-Cache → `s5_heap_shutdown()` 归还官方 `16 MiB` DRAM 句柄并清零 `0x07200000` → 清 `env->loaded` 并 Clean D-Cache → 跳原厂。

### 3.4 统一单文件安全暂存 KV 用户数据持久化（`s5_kv`）

- **设计依据**：机身 EEPROM 属硬锁校准红线，SD 卡 FAT32 受 8.3 文件名约束且直接覆写原文件易因断电损坏（注：Core 已接入原生 `dir_list 0x065D3C72/D62`，底层 VFS 亦已核验 `unlink 0x065C6CD2` / `file_exists 0x065C6C68` 与 64-bit VFS `0x0685C661..C905`）。Core 提供单一稳态容器 **`A:\S5_UD_A.BIN`**（`"S5KV"` + 单调递增 `generation` + IEEE CRC32 + 逐字节小端序列化）：写入期先落盘临时文件 **`A:\S5_UD_T.BIN`**，待主文件 **`A:\S5_UD_A.BIN`** 写入完成后立即删除 `S5_UD_T.BIN`（若第 2 步失败则通过 `s_primary_uncommitted[]` 保护 `S5_UD_T.BIN` 不被重试覆写/误删，下次启动自动恢复并收敛回单文件）；升级遇到旧双槽 **`A:\S5_UD_B.BIN`** 时自动取最高 `generation` 一次性迁移并清理。
- **核心用法与异步落盘**：
  - `s_kv = api->kv_open_self();` 自动按 `LIST.TXT` 规范化插件名（去 `.s5p` 转小写）分配隔离命名空间，跨插件零越权。
  - 支持 `i32 / u32 / i64 / str / blob`（单值上限 `1024 B`，单插件配额 `4 KB`，全局堆池 `32 KB`），同时自动托管勾选 `S5_UI_FLAG_PERSIST` 的 UI 控件（键名 `_ui.<item_id>`）。
  - 任意 `kv_set_*` / `kv_del` / `kv_clear_self` 变更（以及 UI 修改生效后即时写入的 RAM KV）均自动经内部 `s5_kv_flush_async()` 走 `s5_sched` (`S5_SCHED_PRIO_LOW`) 做 **600 ms 滑动防抖合并异步落盘**（写盘期间释放 `s_kv_lock`，不阻塞 UI/KV 内存读写；关闭菜单时 `delay_ms=0` 提前触发，绝不在退出键上同步阻塞）。插件无需手动刷盘，`S5KvSvc` 保持简洁 v1 接口，仅保留 `api->kv_flush()` 用于显式手动同步刷新。
  - Core 在 `S4 (0x066C0D9C)`、`Non-S4/S6 (0x066C0038)` 与 `S6 (0x066C114E)` 预关机路径挂接统一收集与排空（放行 `0x08` Eco Sleep / `qsleep` 正常落盘；紧急低电/紧急/强关/故障/系统错 `0x4D4` 自动跳过 SD 写入并抑制 `LIST.TXT` / 异步 KV）。
  - **停用配置持久化保留**：关闭插件或从 `LIST.TXT` 注释/移除时，开机不再自动清零其 KV 命名空间（`S5_KV_MAX_MODS = 33`），以便用户后续在「全局设置 → 插件管理」重新启用时无损恢复配置。

### 3.5 Core 托管动态 DRAM 堆（`s5_heap`：官方 1.75 GiB 批发 + PB3 兜底） `[反汇编][QEMU][实机]`

- **批发-零售协同架构（与官方固件 100% 和平共处）**：
  - 官方固件在早启动由 `uiTSK001` (`0x063C8982 -> 0x067E2E5C -> 0x0646ADF0`) 一次性初始化覆盖 `0x0FC00000..0x7FFE0000`（`1,795.875 MiB` / 39 超级块）的全局线程安全 DRAM 分配器（就绪标志 `*(u32*)0x08AB0F98 == 1`，句柄表 `0x090504A8` 上限 `1,000` 槽，全部 API 在 55 保护区外）。
  - Core 在首次收到 `heap_alloc()` 时按需调用 `s5_fw_dram_alloc(16 MiB, tag=1, flags=0)` (`0x067E2E80`) **仅批发 1 个官方句柄（占池 `< 0.9%`）**，强校验返回地址必须严格落在 **Bank 0 Cached RWX (`0x0FC00000..0x3FFFFFFF`)**——绝不接受无低 VA 映射的 Bank 1 (`>= 0x40000000`，命中立即调 `0x067E2F40` 退回）。若 `0x08AB0F98 != 1`（如 `-M none` QEMU）或官方池紧张，自动透明回退到已核验的 `4.53 MiB` `07_postboot3` 尾洞（`0x07A60000..0x07EE6FFF`，守卫 `0x07707000 == "LOAD"`）。
- **实机零泄漏保障**：
  - **外置元数据 + 64B 对齐 Best-Fit 合并**：所有分配表与空闲段表均在 Core `.bss` 内（防越界写踩头），最小 `64 B` 对齐（Cortex-A7 L1 缓存行），释放即左右合并。
  - **调用者 PC 自动记账**：无论在 `on_register()` 还是运行期 UI/Hook 回调中调用 `heap_alloc()`，Core 自动识别归属 `owner_slot`，热卸载或 `on_register` 失败时由 `s5_heap_free_owner(slot)` 100% 兜底回收。
  - **异常热重启防泄漏守卫（`0x07200000` `"S5HP"`）**：正常关机由 `s5_heap_shutdown()` 调用 `s5_fw_dram_free (0x067E2F40)` 归还官方句柄并清空 `0x07200000`；若异常崩溃跳过了关机清理，下次开机 `s5_heap` 会校验 `0x07200000` CRC32 并复认原句柄，避免反复热重启耗尽官方 DRAM。

---

## 四、专项业务插件开发实战指南（真机实证范式）

### 4.1 视频 / 码率 / Open Gate 类插件（参考 `plugins/v_patch.c` 与 [`vpatch-pitfalls.md`](../design/vpatch-pitfalls.md)）

#### (1) 原生视频配置与码控核心数据流 `[反汇编][QEMU][实机]`
```text
菜单构建 0x066930B6 (依频率 0x08CC59EC: 0=NTSC/1=PAL & HDMI RAW 0x08CC59E6)
  └─ BL 0x06651F7E (@ 0x06693104) 拷贝模板 -> 菜单缓冲 0x08A6836C (上限 154×8B，硬界 < 0x08A68654)
  └─ 白名单 0x0646287E (含 0x06462962 HDMI RAW 门禁) / APS-C 0x0645DCE0 / UI 行表 0x08AA45E0
  └─ 格式分类 0x067E6DA4 -> 频率域清洗 0x066B777E (跨频强制回落 0x00BE / 0x00BF 1080p 100M!)
  └─ QID -> rec_mode (0x06825296) -> 主码率 0x0656DDAA (0x02AC)
  └─ enc_mode -> 116B RCP Profile (0x065AF25C) -> 0x06547BA4 (w[17]==1 时 96M/核硬钳位!)
              -> 12B 硬件码控 rc12 (0x065A6742) -> 0x06547F4C -> 07_postboot3 VCL (0x0773E3A0)
```

#### (2) 融合版 `v_patch.c` 6 处红线安全 Hook + 零 Hook `0x067E6DD8` 格式表直写
> 严禁挂钩保护红线区 `0x065439C0..0x06549620`（`0x06547BA4` / `0x06547F4C`）；`07_postboot3` 开机由 `TID 254` 异步载入（需校验 `"LOAD"` 魔数）；`0x067E6DA4` 无需挂钩，直接原地改写 13 处 `0x067E6DD8` 格式跳转表（`0x03FA -> 0x03FC`）。

| 目标地址 | 类型 | 作用与关键要点 |
| :--- | :---: | :--- |
| `0x06826102` | Inline 4B | **解除录制时长限制**：先调原函数，再将欧版状态字 `0x08CC2048 == 0x707` 改为 `0x00057E3F`（99h59m59s）并返回 `0` |
| `0x0646287E` | Inline 4B | **菜单白名单放行**：复现原厂 `0x06462892..0x06462960` 6 道护栏及 `0x06462962` HDMI RAW 门禁，按 NTSC/PAL 分频过滤 |
| `0x06693104` | BL 4B | **无损追加菜单项**：向 `0x08A6836C` 追加不超 92 项（严格 `< 0x08A68654` 下一张原厂表）并 `dcache_clean_inv` |
| `0x065AF25C` | Inline 4B | **突破 96M/核硬钳位**：默认 `200M` 与 91 MiB 红线模式（`0x1058`/`0x1059`）透传原厂；启动预填 8 槽写一次不可变 RCP 表，仅对 5.9K `0x1056`/`0x1057` 在 `250M`/`265M` 时置 `w[17]=0`（录制中锁死） |
| `0x065A6742` | Inline 4B | **同比缩放 12B 硬件码控 `rc12`**：与 8 槽不可变表联动缩放 5.9K `0x1056`/`0x1057` 的 `{max_kbps, avg_kbps, flags}` 及 2 处 `struct_74C[+0x654]` VBV2 |
| `0x0656DDAA` | Inline 4B | **同步 `rec_mode` 标称码率**：有效码率 `> 200M` 时同步 `0x02AC` 返回值，确保缓存与文件估算一致 |

#### (3) 视频类插件 2 条硬件铁壁（完整 6K OG / 400M ALL-I 踩坑复盘见 [`vpatch-pitfalls.md`](../design/vpatch-pitfalls.md)）
1. **NTSC / PAL 频率域清洗（`0x066B777E`）**：NTSC (`0x08CC59EC == 0`) 仅放行 `23.98p / 29.97p / 59.94p`（非法帧率强回落 `0x00BE` `1080p 59.94p 100M`）；PAL (`== 1`) 仅放行 `25.00p / 50.00p`（非法帧率强回落 `0x00BF` `1080p 50p 100M`）。
2. **VCL 池红线与传感器表缺失**：`07_postboot3 @ 0x0773E3A0` 硬编码池上限 `91 MB`（`84 MB/核`、`pool 0x16 = 50 MB`）——**5.9K (`0x1056..59`)** 刚好贴顶可稳录；**6K Open Gate (`0x1052/53`)** 双核超池必 OOM Crash；**5.4K Open Gate (`0x00F0/EF`)** 缺失主 CMOS 驱动表 `0x06FB0770` 传感器键 `0x2D..0x2F`，开录必死锁（#55）。

---

### 4.2 ISP 监看 LUT / 静态直出 JPEG / RTC（参考 [`photo-pipeline.md`](photo-pipeline.md) 与 `plugins/lut17.c`）

- **照片与监看管线 SSOT**：静态直出唯一入口 `03_program @ 0x06890D38 -> 0x068243C0`（CDU，`cdu_jpeg_param` 字段与有符号 `int8_t [Cb,Cr]` 格式）、Core `api->photo_register` 托管 Kahn 拓扑重排 Still DAG、8 槽跨通道 LRU 去重、Bank 0/1 行级 Cache 维护及 `s5_lv_lut.h` 三钩监看（严禁 `hook_inline(0x066A07F4)`）与 `.S5L` 烘焙规范，全部详参 **[`photo-pipeline.md`](photo-pipeline.md)**。
- **零锁直读相机实时时钟 RTC（`0x08AA047A`）** `[反汇编][实机]`：
  - 布局（2B 对齐）：`+0x00 u16 year`, `+0x02 u8 month`, `+0x03 u8 day`, `+0x04 u8 hour`, `+0x05 u8 min`, `+0x06 u8 sec`。
  - 使用按字节双读 + `dmb sy` 前后一致校验即可无锁、`-mno-unaligned-access` 安全读取实机时间（如胶片日期水印，仅对局部覆盖行做 Cache 清洗）。

### 4.3 3 核 SMP uITRON 多核加速、NEON 与音频插件要点

- **为什么不用 DMP GPU 做 24MP 滤镜**：DC-S5 的 **DMP SMAPH-H GPU** 为固定管线 OpenVG 1.1 / OpenGL ES-CM 1.1（**无 Shader、无 Compute**），且受 UI 线程单上下文与纹理尺寸限制，**24MP 图像处理应使用 CPU 3 核 SMP + 硬件 VFPv4/NEON (`softfp`)** `[反汇编][实机]`。
- **3 核 SMP uITRON 并行原语**（`03_program`，`[反汇编][QEMU]`）：
  - `cre_tsk (0x063BF4AD)`（传静态 `.bss` 栈跳过堆分配）、`set_tsk_affinity (0x06479F67)`、`sta_tsk (0x0647ED1D)`、`wup_tsk (0x0674E755)`、`tslp_tsk (0x066F2485)`、`get_pri (0x0675B789)`；非阻塞/超时信号量 `twai_sem (0x0677BAE2)`（超时返 `-50` `E_TMOUT`，优先于无限阻塞 `0x066C23AC` 防 UI 死锁）；**1 ms SYSTIM Tick 计数器 `0x08AB6394`**（注：`0x08AB6398` 为 ThreadX `_tx_thread_preempt_disable`，真实每核 IRQ 嵌套深度在 `0x000209C0[0..2]`）。
  - 典型模式：主拍照任务与 2 个绑核 Worker 线程采用 16 行静态原子 work-stealing 分片，配合行级 `dcache_clean_inv`/`dcache_clean`，显著压缩 24MP 处理耗时。
- **自定义提示音 / 音频 DMA 护栏** `[反汇编][实机]`：
  - 28 项内置提示音表位于 `0x06E35100`（32B/项，**48,000 Hz** 单声道 16-bit signed LE PCM；`+0x0C/+0x10` 为 Bank B；主动取消/停止可用 `0x064783DA` / `0x06479ACE` / `0x064A5D94`）。
  - 播放 ID 1/2/3 时驱动将环形 DMA 设为 `2 × size` 并靠异步 Timer #3 按 `1 × size` 停止，**自定义 PCM 数据末尾必须额外填充 `>= 2 KiB` 全零静音区**，否则 DMA 越界读取紧邻内存产生爆音。

---

## 五、刷机、防变砖、无串口排障与应急救砖手册

### 5.1 安全刷机门禁与通道 4 固件不变量

首次解锁、SD 卡 `S5___V30.BIN` 刷机与通道 4 物理救砖分步手册见 **[`install-and-rescue.md`](../user/install-and-rescue.md)**，Safe-Updater v2.1 完整规范见 **[`safe-updater/docs/SPEC.md`](../../safe-updater/docs/SPEC.md)**。核心工程师须守住 4 条刷机与救砖固件不变量：

1. **刷前强制 `--strict` 校验**：`node safe-updater/tools/verify_s5_v29_flash_safety.mjs <file.bin> --strict`（48 分区、23 硬锁分区、48 核心保护区 `1,965,678 B`、`hdr[0x20..0x23] == 0x00010004`、`0x0681E9DE ∈ {0xD009, 0xE00A}`）。
2. **通道 4 依赖全部 5 个 `postboot1..5` 的 `"LOAD"` 头**：`uiTSK001` 进通道 4 前无限等待 TID 254 加载全部 `postboot1..5` 并触发 Event 125；破坏任意一个即永久死锁通道 4。
3. **严禁 `MC801e.upd` 与卡槽 1 优先规则**：通道 4 只查卡槽 1（有卡不回退卡槽 2）且优先检测 `MC801e.upd`（`mode=3` 工程包会跳过 Phase C 永久抹除 `eep_adj` 128 KiB 工厂校准）。
4. **Safe-To-Flash v2.1 直通**：机内门禁已原生直通通道 4（`LR=0x063CA895`）与附件 UPD v2（`LR=0x068C749B`），随时可盲刷官方 `MC801.upd` 退回原厂。

### 5.2 无串口实机排障与 QEMU 反“循环自证”方法论

- **实机统一调试日志体系（全局开关默认关闭）**：
  - **唯一开关入口**：**「全局设置 → 配置管理 → 调试日志」**（`item_id = 0xF005`，KV `__core__/_ui.61445` 持久化，默认 **关闭 `0`**；「恢复默认设置」始终强制复位为 `0`）。Core 在 `s5_kv_init()` 之后、插件加载之前即调用 `s5_log_load_cfg()` 预加载该开关，确保启动期日志同样严格受控。
  - **Core/SDK 日志宏（`sdk/include/s5_sdk.h`）**：统一使用 `S5_LOG_ENABLED()`、`S5_LOG(msg)`、`S5_LOG_BLOCK({ ... })`、`S5_LOG_FLUSH()`；`s5_log_str()` 与 `s5_log_flush_sd()` 内部亦内置二次门禁，关闭时零格式化开销、零 RAM/SD 写入。
  - **两级统一落点（严禁散落多文件）**：
    1. **持久 RAM 环形黑匣子 `0x07202040`**（4 KiB, `"S5LG"`，单次上限 `256 B`）：仅在开关开启时记录 Core / SDK / 全插件日志，热重启不丢失，配合 `S5BootGuard` 熔断排障。
    2. **单一统一 SD 日志文件 `A:\S5_DK.LOG`**（回退 `B:\S5_DK.LOG`，由 `s5_log_flush_sd()` 8 KiB 临时堆缓冲一次性写出）：整合 **Core 启动遥测头**（`S5_CORE_V3_UI_OK` / `bt=` / `po=` / `plg=` / `hk=` / `ui=` / `rst=` / `fpc=`）、**UI 诊断段**（`=== S5_UI_DIAG ===`，合并原 `S5_UI.LOG` 的 EGL/FDL/按键/24 事件环）与 **全量环形日志段**（`=== S5_RING_LOG ===`，合并原 `VPAT.LOG` / `LUT17.LOG` / `BURST.LOG` / `NEON.LOG` / `NEONPB3.LOG` 等全部插件日志）。
  - **USB 与网络日志同步受控**：关闭调试日志时，USB DevLink `OP_LOG_READ (0x9D03)` 直接返回 `0x200F` (`ACCESS_DENIED`) 且 `PING.ring_log_seq=0`；`netssh` 的 `log` / `log_file` / `log_clear` 命令拒绝执行并提示开启全局调试开关；`s5_net` / `lumixlab` / `netssh` 全部内部日志静默。
  - **TODO（待后续重刷底座时处理）**：CPU3 Linux 内核模块 `linux/s5_sae.c` 中的 28 处 `printk` 仅输出至 CPU3 Linux 内存 `dmesg`（不写 SD 卡、不写 RTOS 环形缓冲）；由于修改 `s5_sae.ko` 需重新打包并刷写 `DEVKIT_NET` 底座 `[30] rootfs1` 分区，暂未改动。后续重构底座时可在 `0x87A00000` SHM 头中新增 `debug_log_en` 标志位，由 `s5_net` 同步给 `s5netd` / `s5_sae.ko` 实现跨核联控。
- **QEMU 防“循环自证”原则** `[实机][QEMU]`：
  - 绝不可由测试脚本自编 Mock 规则去验证自己写的代码（历史上曾因此掩盖 `0x0401 -> 0xA403`、FAT32 8.3 `0xA402`、按键掩码错位、LCD `960×640` 裁切四大实机 Bug）。
  - 凡涉及硬件/固件契约的桩（`fs_open`、按键包、显示视口、DMP 128B 对齐、Safe-To-Flash 门禁），必须严格按官方固件反汇编逻辑建模，并尽可能直接实跑从发布镜像解密出的原厂机器码。

---

## 六、历史踩坑与被证伪假设总录（16 条血泪速查表）

| # | 踩坑 / 被证伪的旧假设 | 真实根因（实机/反汇编实证） | 正确做法 / 规避方案 |
| :-: | :--- | :--- | :--- |
| 1 | `FS_OPEN` 只读传 `0x0401` | 原厂 FAT32/exFAT 检查 `(mode & 1) && (mode & 0x0D00)` 必返 `0xA403` | 只读一律传 **`0x0001`** |
| 2 | 长文件名（如超 8.3 主名 / `.CUBE`）在 SD 卡可用 | FAT32 `0x06678908` 无 LFN 支持，主名 `>8` 或扩展名 `>3` 必返 `0xA402`（exFAT 掩盖） | 全路径严格 ASCII 8.3；Gate 3 与 QEMU 强检 |
| 3 | 只 Hook `0x064759C6` 就能拦实机按键 | `0x064759C6` 仅处理串口/脚本模拟键；实机物理键走 `0x06642F5C` (`0x58`B 包) | 同时挂 `0x06642F5C` + 四路防穿透 `0x0663EB5A/E87E/FE34/E3A6` |
| 4 | 相机屏幕有效区域是 `eglQuerySurface` 返回的 `1024×768` | 后屏 LCD (Mode 0) 显存对齐 `1024×768`，硬件扫描输出仅左上角 **`960×640`** (`0x0B352DE8`) | `vgClear`/Y 翻转用 `surf`，全部可见 UI 严格限在 `960×640` 内 |
| 5 | `VG_SCISSORING = 0x1102` / 不关 `VG_MASKING` | `0x1102` 是 `VG_IMAGE_QUALITY`，真值 `VG_SCISSORING=0x1131`；残余 `VG_MASKING (0x1130)` 随机裁剪背景 | 必保 18 项状态，用 `0x1131` 关 Scissor、`0x1130` 关 Mask 后再 `vgClear` |
| 6 | 32B 对齐缓冲传给 `vgCreateImageStandardDataDMP` | `0x065E7BFE` 强检 **128B 对齐** (`addr & 0x7F == 0`)，否则返回 0 致纹理/画面消失 | `aligned(128)` + Zero-Copy 淘汰前调 `vgFinish()`（Core 文本已改用原生 FDL 矢量字库） |
| 7 | 休眠后中文字体消失、UI 黑屏、甚至非休眠崩渲染引擎 | 休眠/切模式 `eglTerminate`/`eglDestroyContext` 后 DMP 从 slot 0 重分句柄；`vgSetPaint` 先减旧引用后验新句柄 | 绑定 `(dpy, ctx, epoch)`，挂 EGL 拆毁钩子，全句柄非零再 `vgClear` |
| 8 | 拨开关机重启就能热更新 SD 卡上的 Core / 插件 | 电源关机走 `0x0644F9BE` (`dram_sleep`) LPDDR4 自刷新，热启跳过重载 `03_program` | 挂 `0x0644F9BE` 纯内存卸载全 Hook 并清 `env->loaded` |
| 9 | 持久暂存区可以放在 `0x0F300000` | `20_osdover.bin` 映射到 `0x0F000000..0x0FA00000`，`0x0F300000` 正是英文指针表！ | `S5BootGuard` 与环形日志已迁至 **`0x07202000`** |
| 10 | 静态拍照直出 JPEG 走 `07_postboot3 @ 0x877537A2` | 真机静态拍照 0 命中；且 `07_postboot3` 实跑于 Cached Low-VA `0x07707000` | 改挂 **`03_program @ 0x06890D38 -> 0x068243C0` (CDU)** + Pass-1/2 去重 |
| 11 | `hook_inline(0x066A07F4)` 解锁全格调 LUT | `0x066A07F4` 是全局 `is_vlog_style()`，内联挂钩会污染回放/测光/ISO | 仅挂 Live View 调用点 **`hook_bl(0x066AE7C4)`** |
| 12 | 仅改 RCP `w[6]/w[7]` 就能解锁 300M 码率 & 6K Open Gate | `0x06547BF4` 有 96M/核硬钳位；`rc12` 未缩放；**6K OG 提速超 91 MiB 池必 Crash；5.4K OG 缺原厂传感器键 `0x2E` 开录必死锁 (#55)** | 清 `w[17]=0` + 同步缩放 `rc12`/`rec_mode`/UI 表；仅对 5.9K (`0x1056`/`0x1057`) 提速，6K OG 严守 200M 原厂并移除 5.4K OG |
| 13 | 通道 4 盲刷早于 `postboot`，改坏 `postboot` 也能救砖 | `uiTSK001` 进通道 4 前无限等 TID 254 加载全部 `postboot1..5` 并校验 `"LOAD"` 后发 Event 125 | `postboot2/4` 硬锁、`postboot1/3/5` 强检完整 28B `"LOAD"` 段表 |
| 14 | 通道 4 任意卡槽均可；`0x0681E9DE` 可改 `0xE009` | 槽 1 有卡即不查槽 2；`0xE009` 带着 `r0=0` 返回打废全部镜头升级 | 救砖卡放槽 1 且禁 `MC801e.upd`；`0x0681E9DE` 仅允许 `0xD009` 或 `0xE00A` |
| 15 | 固件 48 分区里只有 `loader`/EEPROM 不能动，其余皆可通道 4 救回 | **`[32] usbcharge`** 是外部 STM32L0xx (Cortex-M0+) 充电芯片固件，Phase D 在写 NAND 前烧录，坏即硬件砖；`hdr[0x20..23]` 改错会跳 Phase C 抹校准 | 严格执行 Safe-Updater v2.1 23 硬锁分区 + 48 保护区（`1,965,678 B`）+ 头硬锁 |
| 16 | DC-S5 RTOS 不保存 VFP，绝不能用 FPU/NEON | 反汇编内核（`0x068E49E8`/`0x068F8E94`/`0x068F9A10`）+ 实机 15/15 验证 IRQ 抢占保存 `d0..d31` + `FPSCR`，主动切换保存 callee-saved `d8..d31` + `FPSCR` | Core 与全部插件默认启用 VFPv4/NEON (`softfp`，严禁 `hard`)；内联汇编跨越阻塞 OSAL 调用勿假定 `d0..d7` 保留；仅 Stage-1 Loader 与 CPU3 内核模块保持 Zero-FPU |

---

## 七、已知限制、架构权衡与待实机核验清单

下表集中记录当前版本有意保留的架构边界，以及已通过反汇编与 L2/L3 QEMU 验证、但仍待实机最终闭环的新增能力（避免后续误判或重复踩坑）：

| 项目 | 类别 | 当前状态与技术依据 / 待实机核验点 |
| :--- | :---: | :--- |
| **单文件流式 `4 GiB` 上限** | 已知限制 / 权衡 | `S5FsSvc` v2 的 `file_size64` 底层调用原生 FAT32/exFAT `fstat (0x063EBA6E, +0x208)`，可正确读出 `>4 GiB` 文件长度；但 `file_seek` 仍绑定 32-bit `0x067ADAC8`，故 `lumixlab` / `netssh get_file` 单文件流式传输上限仍为 `4 GiB`。64-bit VFS 族（`0x0685C660..0x0685C904`）已收入 SSOT 注册表，待后续需要大视频直传时再扩展句柄层封装。 |
| **`koutei` 硬件 JPEG 编解码** | 有意延后 | `0x067C0F7A` / `0x0654EB86` / `0x067C08A0` 已收入 SSOT，暂未接入 `menu_bg` / `lumixlab`；接入前须在实机确认显示管理器并发锁与缓冲生命周期（`DYC0` 头 `+0x0C` 的 `0x00F00140` 为 `{u16 w=320, u16 h=240}` 分辨率字段）。 |
| **实验性插件实机闭环** | 局部待实机 | `lidareye.s5p` 已在 DC-S5 V2.90 + 实体 DJI Focus Pro LiDAR 实机验证通过（`0x062B5C00=1`、`dest=0x0131`、`0x03010031` 实发对焦 + 有符号偏移与 `AF-ON`+拨轮微调）；`spktr.s5p`（Beta，持续实机回归中）。 |
| **P0/P1 新增能力实机回测** | 局部待实机 | 已在实机 DC-S5 V2.90（64 GB SDXC，USB-C DevLink）验证通过：`A:\S5_DK.LOG` `0x7C0151F4`/`0x7C015200` 遥测（`rst=00000000 fpc=00000000`）、`ui_fdl_sem_lock` `twai_sem(50)` FDL 中文字库渲染、`sfx.s5p` Bank A+B 静音与 `0x064783DA` 取消还原、`dualiso.s5p` + `shutoff.s5p` S4/S6 链式挂接与热卸载还原、`cam_info` 硬件地址与 `0x070D58E4` GL 符号表。仍待实机连网/下电回测：`netssh` Wi-Fi 侧 `rm`/`stat`（`0x063EBA6E` exFAT 大文件）与 `dualiso` 锁高/低增益状态下的完整拨开关机 EEPROM 实测。 |
