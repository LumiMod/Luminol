# Lumix DC-S5 (MC801 V2.90) DevKit 工程开发手册

> **定位（唯一权威来源）**：权威内存版图、15 条实机硬件铁律、Core 子系统工程（Hook / OpenVG / 原生 FDL 字库 / 休眠与关机 / KV）、专项插件实战（视频 / Open Gate / LUT / CDU 直出 JPEG / 3 核 SMP & NEON / 音频）与 16 条历史踩坑总录。  
> **文档路由**：总览见 [`README.md`](../README.md)，AI Agent 速查见 [`AGENTS.md`](../AGENTS.md)，ABI/vtable 见 [`FIRMWARE_FEATURES.md`](../FIRMWARE_FEATURES.md)，新机刷机与救砖步骤见 [`NEW_CAMERA_DEPLOY_GUIDE.md`](NEW_CAMERA_DEPLOY_GUIDE.md)。  
> **证据标注**：`[实机]` = DC-S5 V2.90 真机实测/日志；`[反汇编]` = 官方解密固件 ARMv7 反汇编；`[QEMU]` = QEMU Cortex-A7 仿真。

---

## 一、DevKit 整体架构、内存版图与 5 门禁工具链

### 1.1 三层解耦架构（47/48 分区与原厂 0 字节差异）

| 层级 | 部署载体 | 核心组件与职责 | 刷写 / 迭代频率 |
| :--- | :--- | :--- | :--- |
| **L1：防变砖底座** | 机身 NAND（仅改 `[3]program`，其余 47/48 分区原封不动） | `0x070F8000`（8 KB 锁定）：Safe-Updater v2.1 机内硬门禁（`5,224 B`）<br/>`0x070FA000`（8 KB）：Stage-1 极简纯 C 引导器（`984 B`，零业务 Hook，仅挂 `0x064759C6` / `0x06642F5C` 透传） | **仅刷一次**，永不因业务迭代重刷 NAND |
| **L2：Stage-2 核心运行时** | SD 卡 `A:\S5_DK.BIN`（回退 `B:\`） | 加载至 `0x07100000`（`256 KiB` 槽位，实占 ~134 KB）：尾插双向链表 Hook 引擎、显式 `LIST.TXT` 插件加载器、**Core 托管 `16 MiB` 官方动态 DRAM 堆（`s5_heap`）**、USB-C PTP DevLink、全屏纯黑 OpenVG UI 框架 + **原生官方 FDL 矢量字库**（0 TTF 依赖）、统一 A/B KV 存储、关机热启清理 | 拷入 SD 卡或 DevLink 推送即可升级，拔卡 100% 退回纯净原厂 |
| **L3：独立可重定位插件** | SD 卡 `A:\MODS\*.s5p` + `LIST.TXT` | `"S5P1"` 零基址重定位二进制（`R_ARM_ABS32`），由 **Best-Fit + 卸载立即合并空闲段** 分配器装入 **3 段式 `1,012 KiB` 插件竞技场**（Arena 0 `0x07205000` 392K + Arena 1 `0x07140000` 512K + Arena 2 `0x070DD000` 108K，上限 16 个），大缓冲区一律经 `api->heap_alloc()` 落入 `16 MiB` 官方 Bank-0 DRAM 堆，**零外部链接依赖** | 单插件秒级 DevLink 热推送或拷贝；调整 `LIST.TXT` 行序即可变更 Hook 与 UI 优先级 |

### 1.2 权威地址规划（单一真源 `registry/s5_v29.json`）

| 虚拟地址区间 | 大小 | 归属 | 关键约束 |
| :--- | :---: | :--- | :--- |
| `0x070DD000..0x070F7FFF` | 108 KB | **Plugin Arena 2**（`03_program` 门禁前尾洞） | 距 `.data` 终点 `0x070DC95C` 留 1.7 KB 护城河，活体 `pvc03v` 实测 100% `0xFF` |
| `0x070F8000..0x070F9FFF` | 8 KB | **LOCKED** Safe-Updater v2.1 门禁 | 实占 `5,224 B`，尾余全 `0xFF`，严禁 Hook 或占用 |
| `0x070FA000..0x070FBFFF` | 8 KB | Stage-1 极简引导器 | `bss=0`，`max_stack<=104 B`，严禁 Hook |
| `0x070FC000..0x070FFFFF` | 16 KB | `S5BootstrapEnv` + 锁 + 2 KB Stage-1 DMA | 共享引导环境（`+0x0000`）、自旋锁（`+0x0100`）、2 KB 引导 DMA 缓冲（`+0x0400`，64B 对齐） |
| `0x07100000..0x0713FFFF` | 256 KB | Stage-2 核心 `S5_DK.BIN` | RWX，载荷 ~39 KB + BSS ~94 KB = ~134 KB（余 ~128 KB，含 `s5_heap` / DevLink / 16 KB 复用 DMA 缓冲） |
| `0x07140000..0x071BFFFF` | 512 KB | **Plugin Arena 1**（Core 尾洞回收） | 0 新官方地址，与 `S5_DK.BIN` 硬隔离，支持大体积单插件 |
| `0x071C0000..0x071FFFFF` | 256 KB | **DevLink 暂存区** (`devlink_stage`) | 专供 USB-C PTP 热加载 `.s5p` 与流式文件写入分块 |
| `0x07200000..0x07201FFF` | 8 KB | Core 持久化状态区 (`S5_APP_STATE_ADDR`) | `+0x0000`: **`S5HeapPersistRec` (`"S5HP"` 官方 DRAM 句柄热重启防泄漏守卫)**；`+0x1000`: **`VpPersistTables` (`"SVPT"`, 2,368 B 写一次不可变视频码控表，热卸载后悬空指针安全)** |
| `0x07202000..0x07203FFF` | 8 KB | **持久暂存区** (`S5BootGuard` + 4 KB 环形日志) | 替代旧文档错误的 `0x0F300000`！连续崩溃 2 次自动熔断入 `safe_mode` |
| `0x07204000..0x07204FFF` | 4 KB | Low-VA 动态 Hook 蹦床池 | 128 槽 × 32 B（匹配 `S5_HOOK_MAX_SITES = 128`），服务 `03_program` / `05_postboot1` |
| `0x07205000..0x07266FFF` | 392 KB | **Plugin Arena 0** 主竞技场（3 段合计 **`1,012 KB`**） | Best-Fit + 卸载立即合并，128 B 对齐，最多 16 个插件，零重刷 NAND |
| `0x879F7900..0x879FB8FF` | 16 KB | High-VA 动态 Hook 蹦床池 | 借用 `07_postboot3` 尾部空洞（NAND 0 字节改动） |
| `0x079FC000..0x07EE6FFF` | 4.92 MB | `s5_heap` **PB3 尾洞兜底池** | 仅在 QEMU `-M none` 或官方 1.75 GiB 池未就绪时由 `s5_heap` 自动接管（守卫 `0x07707000 == "LOAD"`） |
| `0x0FC00000..0x3FFFFFFF` | 16 MB（按需批发） | **`s5_heap` 主动态 DRAM 堆（实机）** | 经官方 `0x067E2E80(16 MiB, tag=1, 0)` 一次性批发 1 块 Bank-0 Cached RWX 内存（仅占 1/1,000 官方句柄），实机已验证稳定分配如 `0x10E00180` |
| **`0x0F000000..0x0FA00000`** | 10 MB | **高危禁区**（`20_osdover.bin` 映射） | **`0x0F300000` 为英文字符串指针表！严禁写入或放可执行代码** |

### 1.3 编译参数与强制 5 门禁流水线（`tools/build_devkit.py`）

- **默认安全编译模式（Zero-FPU）**：
  ```text
  arm-none-eabi-gcc -mcpu=cortex-a7+nofp -mthumb -mfloat-abi=soft -mno-unaligned-access \
    -mword-relocations -ffreestanding -fno-builtin -fno-stack-protector \
    -ffunction-sections -fdata-sections -fstack-usage -Wall -Wextra -Werror -Os
  ```
- **NEON / VFPv4-D32 按需启用模式（Opt-in）** `[实机][反汇编]`：
  - 实机验证（`neontst.c` 15/15 PASS）与 RTOS 内核反汇编（`0x068E4684..0x068F9CFC`）均证实 DC-S5 Cortex-A7 完整支持 **VFPv4-D32 + NEONv2 (`d0..d31` / `q0..q15`)**，且 IRQ 抢占与任务切换均完整保存/恢复全部 `d0..d31` 与 `FPSCR`。
  - 若图像/DSP 类插件确实需要 SIMD 加速，在源文件**前 1024 字节内**加入注释标记 `/* S5_ALLOW_NEON */`，`build_devkit.py` 将自动切换为：
    ```text
    -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=softfp
    ```
  - **绝对禁止 `-mfloat-abi=hard`**（会破坏与 `S5CoreApi` 及原厂 Thumb-2 函数的浮点传参 ABI）。
- **5 道强制自动化门禁**：
  1. **Gate 1**：解包 Safe-Updater v2.1 基线，核验 SSOT 注册表 **`69` 函数符号 + `8` RAM 变量 + `20` Hook 指纹**与内存版图零重叠（原生官方 FDL 字库，0 TTF 构建步骤）。
  2. **Gate 2**：Host 原生单元测试（Thumb-16/32 序言分类器、链式 Hook 增删/回滚、UI 框架、A/B KV 存储、DevLink PTP、托管动态 DRAM 堆 `s5_heap`）。
  3. **Gate 3**：ARMv7 交叉编译 + 5 项二进制审计——**FAT32 8.3 文件名**、**Zero-FPU（除非 Opt-in `S5_ALLOW_NEON`）**、**Zero-ARM-BLX**、**单函数静态栈 `<= 1024 B`（禁 VLA）**、**重定位白名单（仅 PC 相对 + 4B 对齐 `R_ARM_ABS32`/`R_ARM_TARGET1`，零未定义符号）**，以及 `.bss` 起始偏移零填充与 `> 64 KiB` 静态 `.bss` 膨胀警告。
  4. **Gate 4**：零依赖 5 轮 AES-128-CBC 重打包 + `safe-updater v2.1 --strict`（`FAIL=0, WARN=0`）硬门禁。
  5. **Gate 5**：真实 `qemu-system-arm` (Cortex-A7) 14 场景仿真 + 11 个专项 L2 套件（`fdl_cjk`/`neon`/`vpatch`/`lut17`/`sfx`/`flash`/`menubg`/`wfm`/`custom`/`lidareye`/`devlink` 含官方 1.75 GiB DRAM 后端验证）与 L3 `pvc03v` / `deploy`（详见 [`TESTING_AND_QEMU_GUIDE.md`](TESTING_AND_QEMU_GUIDE.md)）。

---

## 二、必须刻在墙上的 15 条实机开发铁律

| # | 铁律 | 底层硬件 / 固件根因 | 正确工程实践 |
| :-: | :--- | :--- | :--- |
| **1** | **严格 FAT32 8.3 文件名** | 松下 FAT32 解析器 `0x067DBF38 -> 0x06678908` **不支持 VFAT LFN**（`cmp r4, #8` / `cmp r3, #4`），任意超长路径段在 `<= 32 GB` SDHC 卡必返 **`0xA402`**；exFAT (`>= 64 GB`) 走另一分支会掩盖该 Bug `[反汇编][实机]` | 所有经相机 FS 访问的目录名、文件名、插件名（`plugins/<stem>.c` -> `<stem>.s5p`）、LUT/日志/配置文件必须为 ASCII `[A-Za-z0-9_-]`，主名 `1..8`、扩展名 `0..3`（禁止 `.CUBE`、空格、中文） |
| **2** | **只读 `FS_OPEN` 必传 `0x0001` & 目录枚举非重入** | FAT32 (`0x067DBE96`) 与 exFAT (`0x067DB204`) 均检查 `if ((mode & 1) && (mode & 0x0D00)) return 0xA403`；目录遍历 `0x065D3C72 / 0x065D3D62` (`api->dir_list`) 持有非可重入 `fs_io_lock` `[反汇编][实机]` | 只读一律用 `mode = 0x0001`（绝不可用 `0x0401`）；调用 `api->dir_list`（ABI 见 [s5_fs_abi.h](../sdk/include/s5_fs_abi.h)）时，回调内**严禁再调 `file_*`/`dir_list`**，须采用两阶段收集后再打开文件 |
| **3** | **写前 `FS_SEEK` + 真机 `whence=1/2/4` + 64B DMA + 锁** | SDMMC DMA 非缓存一致；反汇编 `0x067AD506`（FAT32）与 `0x067ACD3C`（exFAT）确认松下 `FS_SEEK` 的 `whence` 定义为 **`1=SEEK_SET, 2=SEEK_CUR, 4=SEEK_END`**（传 POSIX `0` 必返 **`0xA401`**）；Cortex-A7 L1 D-Cache 线宽为 **64 B** `[实机][反汇编]` | 写文件前必调 `FS_SEEK(fd, 0, 1)`；随机寻址统一使用 `api->file_seek()`（自动映射 `S5_SEEK_SET/CUR/END -> 1/2/4`）；静态 DMA 缓冲必须 **`aligned(64)`**，读后 Invalidate / 写前 Clean D-Cache 并加自旋锁 |
| **4** | **严禁在渲染/编码热路径写 SD** | `eglSwapBuffers` 与 CDU 编码期间调用阻塞 SD 写盘会与回放切卡线程形成文件系统死锁，导致实机回放卡死 `[实机]` | 渲染/拍照/中断热路径只写内存环形日志（如 `0x07202040`），仅由用户点击 UI 动作按钮或退出时在安全上下文落盘 |
| **5** | **零非对齐访问 & 逐字节序列化** | ARMv7 部分场景/Device 内存触发 Data Abort `[QEMU][反汇编]` | 编译必带 `-mno-unaligned-access`；二进制容器/协议解析与读取奇/半字对齐 RAM 结构（如 RTC `0x08AA047A`）一律逐字节小端拼装 |
| **6** | **ELF `STT_FUNC` 防错生 ARM `BLX`** | 链接脚本裸写 `PROVIDE(fn = 0x06426DA7)` 缺函数类型，GNU `ld` 会误生成切 ARM 态且 4B 取整的 `blx 0x06426DA4` 崩溃 `[QEMU]` | 固件外部符号统一由 `sdkgen.py` 生成带 `.type fn, %function` 的 `s5_fw_syms.S`，Gate 3 强检 Zero-ARM-BLX |
| **7** | **单函数栈 `<= 1024 B` + 托管动态堆** | RTOS 大多数任务栈仅 ~4 KB，裸机无标准 `malloc`，且官方 1.75 GiB 句柄表全局仅 1,000 槽 `[反汇编][QEMU][实机]` | 禁用 VLA 和大栈数组（Gate 3 强检 `.su <= 1024 B`）；小状态进 `static .bss`，**`>= 16 KiB` 大缓冲统一经 `api->heap_alloc/heap_free`** 从 Core 托管 `16 MiB` Bank-0 DRAM 堆按需申请，严禁直接裸调 `0x067E2E80` 或硬编码 `07_postboot3` 洞址 |
| **8** | **静态 `next_fn_slot` + 4 核 I-Cache 同步** | 链式 Hook 增删节点会动态改写 `*next_fn_slot`；4 核 Cortex-A7 改写代码后必须全核广播同步 `[反汇编][QEMU]` | 传给 `hook_bl`/`hook_inline` 的 `&s_next` 必须为 `static` 全局变量；改写代码后必做 `DCCMVAC` + `DSB` + `ICIALLUIS` + `ISB` |
| **9** | **严格区分 Cached Low-VA 与 Uncached High-VA** | `0x00000000..0x3FFFFFFF`（Bank 0）为 Cached 1:1 映射，`+0x80000000` 为 Uncached 别名；**Bank 1 (`0x40000000..0x7FFFFFFF`) 无低 VA 映射（`0x06FF11B0` 标 `0x0000DEAD`）** `[反汇编][实机]` | 向正在执行的 Cached 代码（如 `07_postboot3` 实跑在 `0x07707000`）写补丁必须写 Cached VA 并清缓存；访问物理 `>= 0x40000000` 图像缓冲必须经 `+0x80000000` (`0xC0000000+`) |
| **10** | **绝不触碰 49 区间红线 & `0x0F300000`** | 47 个安全/校准/内核/通道 4 保护区 + 门禁 + Stage-1 为救砖与固件命脉；`0x0F300000` 是 `20_osdover` 英文指针表 `[反汇编][实机]` | Hook 必须避开全部 49 保护区（引擎返 `-2` 强拦）；持久数据一律放 `0x07202000` 或 SD KV |
| **11** | **EGL/OpenVG 单线程 + 上下文生命周期绑定** | EGL 仅绑定于 `uiTSK018`；休眠/模式切换销毁重创上下文后 DMP 从 slot 0 重分句柄，`vgSetPaint` 先减旧引用再验新句柄 `[反汇编][实机]` | 后台线程只改状态 + `commit_ui()`；GPU 句柄必须绑定 `(dpy, ctx, epoch)`，Hook `eglTerminate`/`eglDestroyContext` 失效旧句柄且绝不 `vgDestroy*` |
| **12** | **DMP 位图 128B 对齐 + Zero-Copy 同步** | `vgCreateImageStandardDataDMP` (`0x065E7BFE`) 强检 `addr & 0x7F == 0`，否则返回 0；且 GPU 异步零拷贝读该缓冲（注：Core 文本已切至原生 FDL 矢量字库，此铁律仍适用于自定义 DMP 位图插件）`[反汇编][实机]` | 任何 DMP 纹理像素缓冲必须 `__attribute__((aligned(128)))`、16×8 尺寸对齐、改像素后 `dcache_clean`；覆写旧槽前必调 `vgFinish()` |
| **13** | **区分显存 `1024×768` 与可见区 `960×640`** | 后屏 LCD (Mode 0) Surface 瓦片对齐为 `1024×768`，但硬件扫描输出仅左上角 `960×640`（`0x0B352DE8`）`[反汇编][实机]` | `vgClear` 与 OpenVG Y 翻转用 `surf_w × surf_h`，所有可见 UI 排版/右对齐/弹窗居中/HUD 严格约束在 `vp_w × vp_h` (`960×640`) 内 |
| **14** | **警惕 `postboot` 异步加载与热重载** | `05_postboot1` 开机异步 DMA 载入可能晚于 Core 初始化；`07_postboot3` 切回放/模式可能重载覆写代码 `[实机][反汇编]` | 优先把业务 Hook 全部落在常驻 `03_program`；若必须挂 `05_postboot1` 须验序言并周期自愈；挂 `07_postboot3` 须容错延迟重试，切勿导致插件回滚 |
| **15** | **关机 `dram_sleep` 纯内存自清理** | 拨开关机经 `0x0644F9BE` 让 LPDDR4 自刷新，下次开机 `loader3` 跳过重读 `03_program` 导致旧 Core/插件滞留 `[反汇编][实机]` | 关机 Hook 内（此时 SD 已卸载，禁任何 SD I/O）执行纯内存原子卸载全 Hook + 清 `env->loaded` + D-Cache Clean，实现「免拔电池开关机热更新」 |

---

## 三、核心基础设施实战

### 3.1 动态链式 Hook 引擎（`s5_hook`）

- **尾插双向链表执行序**：对同一目标地址，多个插件按 `A:\MODS\LIST.TXT` 行序依次挂接，执行流严格为 `目标函数 -> Mod 1 -> Mod 2 -> ... -> 原厂`。
- **`hook_inline` vs `hook_bl` 选择准则**：
  - 优先对调用点使用 **`hook_bl(callsite, ...)`**：无序言风险、作用域精准（例如只拦 Live View 的 `0x066AE7C4`，不污染全局 `0x066A07F4`）。
  - 使用 **`hook_inline(func_addr, ...)`** 时，目标前 4B/6B 序言不得包含 `ADR`、`LDR [pc]`、`B/BL/CBZ/CBNZ`、`IT`、`TBB/TBH`、`POP {PC}`，否则返回 `S5_HOOK_ERR_UNSAFE_PROLOGUE (-5)`。
- **红线避让技巧**：若直接目标落在 47 个保护区内（例如视频码控 `0x06547BA4` / `0x06547F4C` 落在 `0x065439C0..0x06549620`），向上或向下追溯 1 级调用链寻找红线外的数据生产者（如 `0x065AF25C` 与 `0x065A6742`）挂钩。
- **常用错误码**：`-2` 命中 49 区间保护红线；`-3` 非 32-bit Thumb-2 `BL`；`-4` 超 ±16 MiB 且无同域蹦床；`-5` 序言不安全；`-6` 槽满；`-7` 同址混用或字节重叠。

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
2. **电源开关关机（LPDDR4 自刷新热启）清理** `[反汇编][实机][QEMU]`：
   - 拨动电源开关经 `0x0644F9BE` 进入 `dram_sleep(1)` 保持 LPDDR4 不断电；下次开机 `loader3` 读 SRAM `*(u8*)0x70029CF4 == 1` 直接跳过重载 `03_program`，导致旧运行时与旧 Hook 滞留。
   - Core 在 `0x0644F9BE` 安装尾插清理钩子（插件若需关机善后推荐注册 `api->register_deinit()`，将由 `s5_plugin_deinit_all()` 统一先于 Core 拆卸执行）：**严禁任何 SD 卡 I/O（此时 FS 已卸载）**，只做纯内存日志落黑匣子 → 关 UI → `s5_plugin_deinit_all()`（排空 SMP/CDU、恢复 ISP/音频/视频表）→ `s5_hook_remove_all()` 原子还原全代码并同步 4 核 I-Cache → `s5_heap_shutdown()` 归还官方 `16 MiB` DRAM 句柄并清零 `0x07200000` → 清 `env->loaded` 并 Clean D-Cache → 跳原厂。

### 3.4 统一 A/B 乒乓 KV 用户数据持久化（`s5_kv`）

- **设计依据**：机身 EEPROM 属硬锁校准红线，原生 FS 又缺少 `readdir`/`unlink` 且受 8.3 限制。Core 因此提供单一双槽容灾容器 **`A:\S5_UD_A.BIN` / `A:\S5_UD_B.BIN`**（`"S5KV"` + 单调递增 `generation` + IEEE CRC32 + 逐字节小端序列化）。
- **核心用法**：
  - `s_kv = api->kv_open_self();` 自动按 `LIST.TXT` 规范化插件名（去 `.s5p` 转小写）分配隔离命名空间，跨插件零越权。
  - 支持 `i32 / u32 / i64 / str / blob`（单值上限 `1024 B`，单插件配额 `4 KB`，全局静态池 `16 KB`），同时自动托管勾选 `S5_UI_FLAG_PERSIST` 的 UI 控件（键名 `_ui.<item_id>`）。
  - 写入为**纯同步 `api->kv_flush()`**（切忌后台异步落盘），交替写入旧槽防断电损坏。
  - **策略 A 自动清理**：从 `LIST.TXT` 移除/注释的插件，下次开机 `s5_kv_prune_disabled()` 自动同步双刷 A/B 两槽实现磁盘 **0 字节残留**；列表内但临时 CRC 损坏的插件数据会被安全保留。

### 3.5 Core 托管动态 DRAM 堆（`s5_heap`：官方 1.75 GiB 批发 + PB3 兜底） `[反汇编][QEMU][实机]`

- **批发-零售协同架构（与官方固件 100% 和平共处）**：
  - 官方固件在早启动由 `uiTSK001` (`0x063C8982 -> 0x067E2E5C -> 0x0646ADF0`) 一次性初始化覆盖 `0x0FC00000..0x7FFE0000`（`1,795.875 MiB` / 39 超级块）的全局线程安全 DRAM 分配器（就绪标志 `*(u32*)0x08AB0F98 == 1`，句柄表 `0x090504A8` 上限 `1,000` 槽，全部 API 在 49 保护区外）。
  - Core 在首次收到 `api->heap_alloc()` 时按需调用 `s5_fw_dram_alloc(16 MiB, tag=1, flags=0)` (`0x067E2E80`) **仅批发 1 个官方句柄（占池 `< 0.9%`）**，强校验返回地址必须严格落在 **Bank 0 Cached RWX (`0x0FC00000..0x3FFFFFFF`)**——绝不接受无低 VA 映射的 Bank 1 (`>= 0x40000000`，命中立即调 `0x067E2F40` 退回）。若 `0x08AB0F98 != 1`（如 `-M none` QEMU）或官方池紧张，自动透明回退到已核验的 `4.92 MiB` `07_postboot3` 尾洞（`0x079FC000..0x07EE6FFF`，守卫 `0x07707000 == "LOAD"`）。
- **实机零泄漏保障**：
  - **外置元数据 + 64B 对齐 Best-Fit 合并**：所有分配表与空闲段表均在 Core `.bss` 内（防越界写踩头），最小 `64 B` 对齐（Cortex-A7 L1 缓存行），释放即左右合并。
  - **调用者 PC 自动记账**：无论在 `s5_plugin_init()` 还是运行期 UI/Hook 回调中调用 `api->heap_alloc()`，Core 自动识别归属 `owner_slot`，热卸载或 `init` 失败时由 `s5_heap_free_owner(slot)` 100% 兜底回收。
  - **异常热重启防泄漏守卫（`0x07200000` `"S5HP"`）**：正常关机由 `s5_heap_shutdown()` 调用 `s5_fw_dram_free (0x067E2F40)` 归还官方句柄并清空 `0x07200000`；若异常崩溃跳过了关机清理，下次开机 `s5_heap` 会校验 `0x07200000` CRC32 并复认原句柄，避免反复热重启耗尽官方 DRAM。

---

## 四、专项业务插件开发实战指南（真机实证范式）

### 4.1 视频 / 码率 / Open Gate / 时长解锁类插件（参考 `plugins/v_patch.c`）

#### (1) 原生视频配置与码控核心数据流 `[反汇编][QEMU][实机]`
```text
菜单构建 0x066930B6 (依频率 0x08CC59EC: 0=NTSC/1=PAL & HDMI RAW 0x08CC59E6)
  └─ BL 0x06651F7E (@ 0x06693104) 拷贝模板 -> 菜单缓冲 0x08A6836C (上限 154×8B)
  └─ 白名单 0x0646287E / APS-C 检查 0x0645DCE0 / UI 行表 0x08AA45E0 (40B/行, row[5]=Mbps)
  └─ 格式分类 0x067E6DA4 -> 频率域清洗 0x066B777E (不匹配 fps_code 强制打回 1080p 100M!)
  └─ QID -> rec_mode (0x06825296) -> 主码率 0x0656DDAA
  └─ enc_mode -> 116B RCP Profile (0x065AF25C) -> 0x06547BA4 (w[17]==1 时 96M/核硬钳位!)
              -> 12B 硬件码控 rc12 (0x065A6742) -> 0x06547F4C
  └─ 下发 07_postboot3 VCL (setInitVideoParam 0x077C96B0, 固定池上限 0x0773E3A0)
```

#### (2) 融合版 `v_patch.c` 架构：6 处红线安全 Hook + 零 Hook `0x067E6DD8` 格式表直写（零触碰 `07_postboot3`）
> **切勿挂接**：`0x06547BA4` / `0x06547F4C` 位于保护红线区 `0x065439C0..0x06549620`；`07_postboot3 @ 0x077C1110` 仅用于元数据展示且切换模式会重载。`0x067E6DA4` 无需挂钩，改为零 Hook 原地写 13 处 `0x067E6DD8` 格式跳转表（`0x03FA -> 0x03FC`）。

| 目标地址 | 类型 | 作用与关键要点 |
| :--- | :---: | :--- |
| `0x06826102` | Inline 4B | **解除录制时长限制**：先调原函数保留初始化，再将欧版状态字 `0x08CC2048 == 0x707` 改为 `0x00057E3F` (99h59m59s)，最后返回 `0` |
| `0x0646287E` | Inline 4B | **菜单白名单放行**：完整复现原厂 `0x06462892..0x06462960` 全部 6 道前置硬件/模式护栏（10-bit/4K Mode-7、APS-C/Ex-Tele 裁切、特殊模式、Live Cropping、VFR/S&Q）及 `0x06462962` HDMI RAW 门禁，严格按 NTSC/PAL 分频过滤 |
| `0x06693104` | BL 4B | **无损追加菜单项 + 同步缓存**：往 `0x08A6836C` 追加不超 92 项（严格 `< 0x08A68654` 下一张原厂表）并执行 `dcache_clean_inv` |
| `0x065AF25C` | Inline 4B | **突破 96M/核硬钳位与预填不可变码控表**：默认 `200M (原厂)` 与 91 MiB 红线模式（`0x1058`/`0x1059`）直接透传原厂 ROM 指针；启动时一次性预填 8 槽写一次不可变 RCP 表，仅对 5.9K `0x1056`/`0x1057` 在用户手动切至 `250M`/`265M` 时返回缩放配置并置 `w[17] = 0`（录制中锁死） |
| `0x065A6742` | Inline 4B | **同比缩放硬件 12B 码控窗口 `rc12`**：使用启动预填的 8 槽不可变表同步放大 5.9K `0x1056`/`0x1057` 的 `{max_kbps, avg_kbps, flags}`（并零 Hook 同步 2 处 `struct_74C[+0x654]` VBV2），`0x1058`/`0x1059` 永久保持原厂 |
| `0x0656DDAA` | Inline 4B | **同步 `rec_mode` 标称码率**：当有效码率 `> 200M` 时同步 `0x02AC` 返回值，确保缓存与文件估算一致 |

#### (3) 视频类插件 2 个实机硬件铁壁
1. **NTSC / PAL 频率域清洗器（`0x066B777E`）** `[实机][反汇编]`：
   - NTSC (`0x08CC59EC == 0`) 仅放行 `fps_code ∈ {0=23.98p, 3=29.97p, 7=59.94p}`，塞入 `24.00p (fps_code=1)` 会被强制回落 `0x00BE (1080p 59.94p 100M)`；
   - PAL (`0x08CC59EC == 1`) 仅放行 `fps_code ∈ {2=25.00p, 6=50.00p}`，塞入 NTSC ALL-I 会被强制回落 `0x00BF (1080p 50p 100M)`。
2. **6K Open Gate (`5952×3968`) VCL 池红线与 5.4K Open Gate (`0x00F0`/`0x00EF`) 原厂传感表缺失** `[实机][反汇编]`：
   - `07_postboot3 @ 0x0773E3A0` 硬编码 HEVC 内存池上限：`pool 0x4D = 91 MB`，`pool 0x4F (40M×2) + pool 0x50 (44M×2) = 84 MB/核`，`pool 0x16 = 50 MB`。
   - **5.9K (`0x1056..59`)** 需求 `34M + 50M = 84M/核`、`pool 0x16 = 50M`，**刚好贴顶可稳录**；**5.4K Open Gate (`0x00F0`/`0x00EF`, `0x1054`/`0x1055`)** 虽满足 91 MiB 池预算，但原厂 MC801 V2.90 主 CMOS 驱动表 `0x06FB0770` 缺失传感器键 `0x2D..0x2F`，开录必死锁（#55），已在 `v_patch.c` 中移除；
   - **6K Open Gate (`0x1052/53`, 非对称 tile `3072+2880`)** 需求 `39M + 61M = 100M/核`（双核溢出 `+32 MB`）且 `pool 0x16 = 61M`（溢出 `+11 MB`），按录制即 OOM Crash 重启。除非重构 `07_postboot3` DRAM 内存池，否则严禁直接向用户暴露 6K OG。

---

### 4.2 ISP 监看 LUT / 静态直出 JPEG / 照片管线 SDK（参考 [`PHOTO_PIPELINE_GUIDE.md`](PHOTO_PIPELINE_GUIDE.md) 与 `plugins/lut17.c`）

> 完整 8 大实机深坑、MCU-8 境界、Core 照片管线服务（`api->photo_register` + 拓扑重排 Still DAG）与 `s5_lv_lut.h` / `s5_smp_pool.h` 零开销公共 SDK 接入模板已沉淀至 **[`PHOTO_PIPELINE_GUIDE.md`](PHOTO_PIPELINE_GUIDE.md)**。

#### (1) 静态直出 JPEG 的唯一真机入口：CDU 硬件编码器 `03_program @ 0x068243C0` `[实机][反汇编]`
- **彻底废弃旧入口 `07_postboot3 @ 0x877537A2`**：实机实证静态拍照 0 次触发该地址，且 `07_postboot3` 实跑于 Cached Low-VA `0x07707000`。
- **真实 100% 命中入口**：**Site B `0x06890D38` (`BL 0x068243C0`)** 与 **Site A `0x0677A6E6`**（`03_program` 常驻不重载！一次完整拍照的 `6000×4000` 主图、`1920×1280` MPF 预览、`1620×1080` RAW 内嵌预览与 `160×120` EXIF 缩略图全部经此入口）。
- **`cdu_jpeg_param` 结构体关键字段**：
  | 偏移 | 类型 | 含义与硬件格式 |
  | :---: | :---: | :--- |
  | `+0x00` | `u32` | CDU 硬件通道 (`0` / `1`) |
  | `+0x04` | `u32` | `y_addr`（物理地址，`uint8_t` 亮度） |
  | `+0x08` | `u32` | `c_addr`（物理地址，**Milbeaut 有符号补码 `int8_t [Cb, Cr]` 交错，`0x00` = 中性灰，转无符号 `u8 = (int8_t)c + 128`**！） |
  | `+0x20 / +0x24` | `u32` | `width` / `height` |
  | `+0x28 / +0x2C` | `u32` | `y_stride` / `c_stride`（**硬件强制 128 字节向上对齐**：`(raw + 127) & ~127`，24MP k=3 试压可达 `18,048`） |
  | `+0x3C` | `u32` | `packed`（`0` = Semi-Planar） |
  | `+0x48` | `u32` | 色度高度标志：`!= 0` 为 **NV16 4:2:2** (`c_h = h`)，`== 0` 为 **NV12 4:2:0** (`c_h = h >> 1`) |
  | `+0x74` | `u32` | `0xFFFFFFFF` 唯一标记硬件码控估算 Pass（注意 `+0x58` 在正式编码也会置 1，不可作为试压判据） |

#### (2) 直出像素处理避坑与性能最佳实践 `[实机][反汇编][QEMU]`
1. **Core 托管 Still DAG 拓扑串行化防 MPF 二次叠染与 `0x063FD3B8` 死锁**：`S5_DK.BIN`（[`s5_photo.c`](../sdk/src/s5_photo.c)）按 `s_dag_refcount > 0` 统一挂接 `0x065406CA` / `0x065406A4` 并调用带 Kahn 拓扑重排的 `s5_still_dag_serialize_cdu()`，将 MPF/Postview Resizer (`kind=1`) 移至 CDU (`kind=4/5`) 之前并同步重映射 `ctx->cfg[0x1F0..0x208]`，同时满足 `0x063FD3B8` 单遍正向扫描 `bit < i` 不变量，插件通过 `api->photo_register(&spec)` 即可 100% 无感接入。
2. **8 槽跨通道 LRU + 纯 JPEG 隔行试压精确一次（Exact-Once）**：
   - **绝不可在遇到 `160×120` EXIF 缩略图或 `ERR_GEOM` 时清空去重缓存**（`160×120` 缩略图常在同通道的 Pass 1 与 Pass 2 之间插队）。统一采用 `s5_photo_cdu.h` 的 **8 槽跨通道 LRU + 行 0 FNV-1a 指纹 + `baked_step` + `S5CduLock` 票据锁**。
   - **纯 JPEG 隔行试压**：按 `(stride × k, MCU-8 ±16)` 识别隔行估算视图（24MP `stride=18048`），对紧凑 `Y|C` 布局钳位在 `c_va` 之前，试压仅烘焙 Phase 0（不盖水印），Pass 2 补烤剩余行相与 Phase 0 尾行并按物理行保持 2×2 Bayer 奇偶相位；局部算子（如纯水印）采样 `post_fp` 须传 `do_inv=1`。
3. **Bank 0 vs Bank 1 安全地址转换与行级 Cache 维护**：
   - `PA < 0x40000000`（Bank 0）：直接用 Cached VA `PA`，**按行（或每 16 行条带）** 读前 `dcache_clean_inv`、写后 `dcache_clean`，保持 L1-Hot（切忌整帧 48MB 一次刷洗抖动 L2）。
   - `PA >= 0x40000000`（Bank 1，低 VA 为 `0x0000DEAD`）：必须加 `0x80000000` 走 Uncached VA (`0xC0000000+`) + 32-bit 突发访问 + `dsb sy`。
4. **取景 9³ 硬件 LUT、抑制态与回放 AVIO 解耦（`common/s5_lv_lut.h`）**：
   - 监看 LUT 槽位指针表 `0x08A9D47C[1..4]`（每槽 `{0xBEEF, 1}` + 729 节点 6-bit RGB 按 `0x06E39EB4` 八分体乱序，32B 对齐）；**严禁 `hook_inline(0x066A07F4)`**，必须三钩齐挂 `0x066AE702`（HLG 门控）+ `0x066AE7C4`（V-Log 门控）+ `0x066AE7DC`（唯一 `lv_lut_apply` 调用点），同时在 `[0x08AA45B5] != 0` 抑制态延迟推送、在回放/拍后回顾（`[0x08AA0CA7] == 2`）压制 AVIO V-Log View Assist，防止双层 LUT 与回放缩放卡顿。
   - 推荐通过 [`tools/bake_s5l.py`](../tools/bake_s5l.py) 将 `.cube` 烘焙为 `.S5L`（`"S5L1"`，8.3 命名，带 IEEE CRC32）：封装 9³ 监看块 + **17³（`22,660 B`）或 33³ Direct-YCbCr 8-bit 直出块**。
5. **零锁直读相机实时时钟 RTC（`0x08AA047A`）**：
   - 布局（2B 对齐）：`+0x00 u16 year`, `+0x02 u8 month`, `+0x03 u8 day`, `+0x04 u8 hour`, `+0x05 u8 min`, `+0x06 u8 sec`。
   - 用按字节双读 + `dmb sy` 前后一致校验即可无锁、`-mno-unaligned-access` 安全读取实机时间（可用于胶片日期水印等，且仅对水印覆盖的局部行做 Cache 清洗）。

### 4.3 3 核 SMP uITRON 多核加速、NEON 与音频插件要点

- **为什么不用 DMP GPU 做 24MP 滤镜**：DC-S5 的 **DMP SMAPH-H GPU** 为固定管线 OpenVG 1.1 / OpenGL ES-CM 1.1（**无 Shader、无 Compute**），且受 UI 线程单上下文与纹理尺寸限制，**24MP 图像处理应使用 CPU 3 核 SMP + Opt-in NEON (`softfp`)** `[反汇编][实机]`。
- **3 核 SMP uITRON 并行原语**（`03_program`，`[反汇编][QEMU]`）：
  - `cre_tsk (0x063BF4AD)`（传静态 `.bss` 栈跳过堆分配）、`set_tsk_affinity (0x06479F67)`、`sta_tsk (0x0647ED1D)`、`wup_tsk (0x0674E755)`、`tslp_tsk (0x066F2485)`、`get_pri (0x0675B789)`；1ms Tick 计数器 `0x08AB6398`。
  - 典型模式：主拍照任务与 2 个绑核 Worker 线程采用 16 行静态原子 work-stealing 分片，配合行级 `dcache_clean_inv`/`dcache_clean`，显著压缩 24MP 处理耗时。
- **自定义提示音 / 音频 DMA 护栏** `[反汇编][实机]`：
  - 28 项内置提示音表位于 `0x06E35100`（32B/项，44100 Hz 单声道 16-bit signed LE PCM）。
  - 播放 ID 1/2/3 时驱动将环形 DMA 设为 `2 × size` 并靠异步 Timer 停止，**自定义 PCM 数据末尾必须额外填充 `>= 2 KiB` 全零静音区**，否则 DMA 越界读取紧邻内存产生爆音。

---

## 五、刷机、防变砖、无串口排障与应急救砖手册

### 5.1 安全刷机与 USB 服务模式（`04DA:2370`）解锁规范

1. **刷前强制校验**：任何固件包写入 SD 卡前必须经 `node safe-updater/tools/verify_s5_v29_flash_safety.mjs <file.bin> --strict` 校验（核验 48 分区元数据、23 硬锁分区、9 头魔数、48 核心保护区 `1,965,678 B`、`hdr[0x20..0x23] == 0x00010004`、`0x0681E9DE ∈ {0xD009, 0xE00A}`）。
2. **FAT32 刷机文件名**：`<= 32 GB` FAT32 卡菜单刷机务必使用 8.3 短名（默认底座包外壳 Ver 3.0 对应 `S5___V30.BIN`，刷完机身显示 Ver 2.0，由 `tools/deploy_sd.py stage-first-flash` 自动命名并做全量读回 SHA-256），否则菜单不识别（`0xA402`）。
3. **首次从官方原厂解锁刷机（USB `04DA:2370`，完整分步命令见 [NEW_CAMERA_DEPLOY_GUIDE.md](NEW_CAMERA_DEPLOY_GUIDE.md)）**：
   - 通道 3 服务模式（单拍 + `AF-ON` + `PLAY`）→ 先备份 512 KiB 活体 EEPROM（尤其 `eep_adj @ 0x862E0000` 128 KiB 机身唯一校准）→ 纯 RAM 门禁解锁（写 `0x8631801A=1`、`0x8631801C=1`、清 7 灰显标志 + 2B 对齐 RMW 改 `0x88A749BE=4` / `0x866924F4=0x2104`）→ **不断电拔 USB 线**进菜单刷机。
   - 首次 `0x8631801A=1` 会同时跳过原厂逐组件 SHA-256，必须先用 `deploy_sd.py stage-first-flash` 做 90 MB 读回 SHA-256 校验并使用 **≥ 80% 满电原厂电池**。刷入 DevKit 底座后已永久去 ECDSA（保留 48/48 SHA-256）+ Safe-To-Flash v2.1 门禁，后续无需再进服务模式。

### 5.2 无串口实机排障与 QEMU 反“循环自证”方法论

- **实机三层诊断日志**：
  1. **`A:\S5_DK.LOG`**：Stage-2 启动自检、驱动槽位、已加载插件数、Hook 数、UI/`postboot1` 状态、热启次数 `bt=` 与关机清理标记 `po=1`。
  2. **`A:\S5_UI.LOG`**（非渲染上下文节流导出）：EGL Surface/视口 (`0x0B352DE8`)、矩阵、按键包及 24 条时间戳事件环（`ETRM/EDST/GINI/GCTX/GERR/VGER/SKIP/COVF/PB1H`）。
  3. **持久 RAM 环形黑匣子 `0x07202040`**（4 KB, `"S5LG"`）：崩溃/重启后不断电保留，配合 `S5BootGuard`（连续异常重启 2 次自动进入 `safe_mode` 退回原厂）。
- **QEMU 防“循环自证”原则** `[实机][QEMU]`：
  - 绝不可由测试脚本自编 Mock 规则去验证自己写的代码（历史上曾因此掩盖 `0x0401 -> 0xA403`、FAT32 8.3 `0xA402`、按键掩码错位、LCD `960×640` 裁切四大实机 Bug）。
  - 凡涉及硬件/固件契约的桩（`fs_open`、按键包、显示视口、DMP 128B 对齐、Safe-To-Flash 门禁），必须严格按官方固件反汇编逻辑建模，并尽可能直接实跑从发布镜像解密出的原厂机器码。

### 5.3 通道 4 应急盲刷救砖铁律

1. **物理操作**：将通过校验的官方 `S5___V29.bin` 重命名为 **`MC801.upd`** 放入 **卡槽 1** 根目录 → 装满电原厂电池 → 左肩拨盘转至 **自拍计时** → 同时按住 **`AF-ON` + `PLAY`** 开机。
2. **四大不可违背的救砖铁律**：
   - **卡槽 1 优先且无回退**：若卡槽 1 插有普通拍照卡（哪怕不含 `MC801.upd`），通道 4 会直接退出**绝不查卡槽 2**！必须插卡槽 1，或彻底拔空卡槽 1 再插卡槽 2。
   - **根目录严禁出现 `MC801e.upd`**：通道 4 先查 `MC801e.upd (mode=3)`。普通包改名 `MC801e.upd` 会报错红灯 6 闪并遮蔽 `MC801.upd`；工程包触发 `mode=3` 更会**跳过 Phase C 永久抹除 128 KB `eep_adj` 工厂校准**！
   - **通道 4 依赖全部 5 个 `postboot1..5` 的 `"LOAD"` 头**：`uiTSK001` 在进入通道 4 刷机前会无限等待 TID 254 加载全部 `postboot1..5` 后发出的 Event 125，破坏任意一个即永久死锁通道 4。
   - **Safe-To-Flash v2.1 已原生直通通道 4（`LR=0x063CA895`）与附件 UPD v2（`LR=0x068C749B`）**：可直接用通道 4 离线无痛刷回 100% 官方原厂固件。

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
| 15 | 固件 48 分区里只有 `loader`/EEPROM 不能动，其余皆可通道 4 救回 | **`[32] usbcharge`** 是外部 STM32 Cortex-M0 充电芯片固件，Phase D 在写 NAND 前烧录，坏即硬件砖；`hdr[0x20..23]` 改错会跳 Phase C 抹校准 | 严格执行 Safe-Updater v2.1 23 硬锁分区 + 48 保护区（`1,965,678 B`）+ 头硬锁 |
| 16 | DC-S5 RTOS 不保存 VFP，绝不能用 NEON | 反汇编内核 + 实机 15/15 验证 RTOS 完整保存 `d0..d31` + `FPSCR` | 默认保持 Zero-FPU；重算力插件可 Opt-in `/* S5_ALLOW_NEON */` (`softfp`) |
