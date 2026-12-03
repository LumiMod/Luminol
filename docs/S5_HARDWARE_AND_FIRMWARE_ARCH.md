# Panasonic Lumix DC-S5 (MC801 / V2.90) 硬件特性与原生固件实现全景参考

> **定位（唯一权威来源）**：DC-S5 (`MC801`，与 `DC-S5D` 48 分区固件逐字节 0 差异) 硬件 SoC、MMU 页表、外设 MMIO、UPD-v2 48 分区、启动链与原生子系统/符号地址参考。基准固件：`S5___V29.bin`（SHA-256 `b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1`）。  
> **文档路由**：总览见 [`README.md`](../README.md)，AI Agent 速查见 [`AGENTS.md`](../AGENTS.md)，DevKit 工程铁律见 [`DEVKIT_ENGINEERING_GUIDE.md`](DEVKIT_ENGINEERING_GUIDE.md)。  
> **证据标注**：`[实机]` / `[反汇编]` / `[QEMU]`；尚未被实机或硬件手册独立证实的边界均显式注明。

---

## 一、硬件架构全景（SoC 与异构处理器集群）

```mermaid
flowchart TB
    subgraph SoC["Panasonic Venus Engine SoC (panasonic,pvc03v)"]
        subgraph ARM["4-Core ARMv7-A Cortex-A7 r0p2 (VFPv4-D32 + NEONv2)"]
            C0["CPU0~CPU2<br/>uITRON 兼容 RTOS<br/>287 任务 / 实时相机控制<br/>SDIO / USB / ISP / OpenVG"]
            C3["CPU3 (MPIDR=3)<br/>ARM Linux 3.18.18 SMP<br/>Wi-Fi / BT / NWA / HTTP<br/>47 MiB 独占 RAM"]
        end
        GPU["DMP SMAPH-H GPU<br/>固定管线 OpenVG 1.1 / GLES 1.1<br/>无 Shader / 无 Compute"]
        CDU["硬件 CDU / JPU<br/>JPEG 编码器<br/>0x7C156000..0x7C1578xx"]
        XM4["CEVA-XM4 视觉 DSP<br/>CDNN AI 主体识别 / AF<br/>0x84268000+"]
        P7B["0x7B 未知 ISA 协处理器<br/>192 KiB 片上 SRAM<br/>0x7B000000..0x7B02FFFF"]
        IMG["专用图像协核微码<br/>IPU (高像素) / RC / NR / HR"]
        C0 <-->|"SGI2 + 共享邮箱 + cpu_iccdrv/icsm"| C3
        C0 <--> GPU
        C0 <--> CDU
        C0 <--> XM4
        C0 <--> P7B
        C0 <--> IMG
    end
    CMOS["24MP 全画幅 CMOS<br/>有效 6000×4000<br/>最高 6K / 5.9K 读出"] --> SoC
    MCU["外部 STM32 Cortex-M0<br/>USB-PD / 电池充电 MCU<br/>[32] usbcharge 独立固件"] <--> SoC
    NAND["128 MB NAND Flash<br/>1024 块 (1000 FTL + 24 坏块池)"] <--> C0
    SD["双 SD 卡槽 A:\ / B:\<br/>FAT32 (仅 8.3) / exFAT"] <--> C0
    MT["MT6630 Wi-Fi/BT<br/>SDIO 0x7C304000"] <--> C3
```

### 1.1 主应用处理器（SoC：`panasonic,pvc03v`）
- **CPU 核心** `[反汇编][实机]`：4 核 **ARMv7-A Cortex-A7 r0p2**（`MPIDR = 0x80000000..0x80000003`，SVC 模式启动；Linux 预设 BogoMIPS `1242.72`，`lpj=6213632`）。
- **SIMD / 浮点实测硬件能力** `[实机][反汇编]`：
  - 实机 `neontst.c` 15/15 全通过，读出协处理器寄存器：`CPACR = 0x00F00000`、`FPEXC = 0x40000000`、`FPSID = 0x41023072`、`MVFR0 = 0x10110222`、`MVFR1 = 0x11111111`。
  - 确认具备完整 **VFPv4-D32（`d0..d31` / `q0..q15`）+ NEONv2 + `VFMA.F32`**；且 RTOS 内核（`0x068E4684..0x068F9CFC`）在 IRQ 抢占与主动任务切换时均完整保存/恢复全部 `d0..d31` 与 `FPSCR`。
- **非对称 3+1 多核分工** `[反汇编][QEMU]`：
  - **CPU0 / CPU1 / CPU2**：运行松下原生 **μITRON 兼容 RTOS**（`03_program.bin` + `postboot1~5`），独占传感器/ISP、SDIO、NAND、USB、音频、OpenVG UI 与快门控制。
  - **CPU3（物理 `MPIDR=3`）**：独立运行 **ARM Linux 3.18.18 SMP**（构建时间 `Thu Jun 12 14:54:26 JST 2025`），DTB 仅暴露 `/cpus/cpu@3`，Linux 将其视为自身的 logical CPU0，承载 Wi-Fi/BT (`MT6630`)、`nwa`/`nws`、`lighttpd` 与网络远程控制。

### 1.2 片上专用加速器与外部芯片
1. **2D/3D 图形 GPU（DMP SMAPH-H）** `[反汇编][实机]`：
   - Digital Media Professionals (DMP) 固定管线 GPU，支持 **OpenVG 1.0.1/1.1 + OpenGL ES-CM 1.1 + EGL 1.4**，**无 Shader、无 Compute**。
   - 提供 DMP 专有扩展：`vgDrawPathDataDMP`、`vgCreateImageStandardDataDMP`（强制 **128 字节指针对齐** + Zero-Copy DMA + 宽 16 / 高 8 对齐）、`vgDrawSubImageDMP`、`eglQueryFrameDMP`、`EGL_DMP_YUV_semiplanar_buffer`。默认 EGL Config ID 6（`RGBA8888_PRE` sRGB 32bpp，depth/stencil=0）。
2. **硬件 JPEG 编码器（CDU / JPU）** `[反汇编][实机]`：
   - 寄存器位于 `0x7C156000..0x7C1578xx`（启动 `0x7C156004 bit0`；输入 Y/C 指针 `0x7C157078` / `0x7C157084`；完成状态 `0x7C157808 bit1` & `0x7C15603C bit6`；输出长度由 `0x7C156050/2C/30/34` 四字节大端拼接减 `0x0E`）。
   - 硬件要求 Semi-Planar **Milbeaut 有符号补码 `int8_t [Cb, Cr]`** 色度与 **128 字节向上对齐 stride**（如 `6000 -> 6016`）。
3. **AI 主体识别 / AF 视觉 DSP（CEVA-XM4）** `[反汇编]`：
   - 加载 `41_hm_c_ddr`（3 MiB @ `0x84268000`）与 `42_hm_d_ddr`（前 128 KiB @ `0x84568000`）及 `39/40_hm_*_prog`，RTTI（`XM4ConvKernel`/`XM4ProposalKernel`）与路径明确指向 **CEVA-XM4 + CEVA CDNN** 运行时，运行双 4 MiB 模型（`43_hm_d_nw` 6 类多主体、`44_hm_d_nw_sng` 2 类人像）。
4. **`0x7B` 未知 ISA 伴随协处理器** `[反汇编]`：
   - 拥有 192 KiB 片上 SRAM：数据区 `0x7B000000`（128 KiB，ARM 源 `0x06A3D918`）、代码区 `0x7B020000`（64 KiB，ARM 源 `0x06A2D918`）；控制/复位寄存器 `0x7C14071C/20`，入口 `0x7C140778 = 0x1000`。
   - **指令存储序已破译**：每 64-bit 块内 4 个 LE16 halfword 逆序存储（`word[i] = LE16(code[2*(i^3)])`）；确切 ISA 尚未确认（已排除 Xpert-Teak / Teakra 与标准 GNU MeP）。通过双阶段共享邮箱 `0x7B004000..0x7B004010` 与 ARM 同步。
5. **其他专用图像微码分区**：`ipu_code/data`（高像素 96MP 合成，结构体 `0x865BC0BC` 含未开放的 `HandHeldModeSW` 与 16 帧输入指针）、`rc_code/data`、`nr_code/data`（降噪）、`hr_c_prog/d_prog/c_ddr`。
6. **外部电源/充电 MCU（STM32 Cortex-M0）** `[反汇编]`：
   - 对应固件分区 **`[32] usbcharge`**（128 KiB，有效载荷 `38,722 B`，`SP=0x200010E8, Reset=0x0800A165`）。刷机 Phase D 在写机身 NAND 之前即烧录该外置芯片，损坏会导致通道 4 无法救回的供电硬件砖。
7. **图像传感器与 NAND 物理边界** `[反汇编][实机]`：
   - **全画幅 CMOS**：有效分辨率 **`6000 × 4000`**（24 MP）；视频表虽残留 S1R 47MP 的 8K (`7680×4320`) 条目，但受物理像素限制最高仅支持 6K Open Gate (`5952×3968`) / 5.9K (`5888×3312`)。
   - **机身 NAND Flash**：整片 **`128 MB`**（`0x400` 块，FTL 可用 1000 块 = `0x07D00000`，24 块坏块池）；运行时存储区逻辑虚拟地址 `SVA = 0x40000000 + (flash_addr - 0x01240000)`，经全盘审计确认**无未编目的隐藏校准分区**。

---

## 二、物理内存、MMU 页表与全局地址空间布局

### 2.1 `02_loader3` 4 核 1 MiB Section 页表与双地址别名 `[反汇编][实机]`

`02_loader3.bin`（ARM `0x4CC..0x10CC`）为 4 颗核分别建立 4 张内容完全一致的 16 KiB L1 页表（位于 `0x86270000 / 4000 / 8000 / C000`，`DACR = 0xFFFFFFFF`，使 RTOS 代码段全域 RWX），并由地址转换核 `0x06680838` 查表 `0x06FF11B0` 协同管理双地址域：

| 虚拟地址区间 | L1 属性偏移 | 物理 / 别名关系与访问约束 |
| :--- | :---: | :--- |
| **`0x00000000..0x3FFFFFFF`** (1 GiB, Bank 0) | `+0x15C06` | **Cached WBWA Shareable RWX（1:1 映射）**。主程序 `03_program`、`05_postboot1`、`07_postboot3` 及 24MP 静态拍照缓冲（如 `y=0x20000000`）均运行于此 |
| **`0x40000000..0x7FFFFFFF`** (1 GiB) | `+0x02002` | **Device / Strongly-ordered 外设 MMIO、片上 SRAM 与逻辑存储空间**。Bank 1 DRAM 在此区**无低 VA 映射**（`0x06FF11B0` 标 `0x0000DEAD`，直接访问必 Data Abort） |
| **`0x80000000..0xBFFFFFFF`** (1 GiB, Bank 0 别名) | `+0x11C02` | **Bank 0 高 VA / Uncached 别名**（`HighVA = LowVA + 0x80000000`）。注意向 Uncached `0x87...` 写代码补丁会绕过 L2 Cache，与运行在 Cached `0x07...` 的 CPU 产生缓存不一致 |
| **`0xC0000000..0xFFFFFFFF`** (1 GiB, Bank 1) | `+0x11C02` | **Bank 1 唯一合法访问窗口**（物理 `0x40000000..0x7FFFFFFF` + `0x80000000`），大缓冲分配器 `0x0646ADF0` 分配的 `>= 0x40000000` 物理块必须经此域访问 |

### 2.2 全系统 RAM / SRAM 区域全景表

| 地址范围（低 VA / 高 VA） | 大小 | 归属与核心内容 |
| :--- | :---: | :--- |
| `0x00000000..0x0000BFFF` / `0x80000000` | 48 KiB | `02_loader3.bin` 常驻异常向量表（`VBAR=0`，IRQ `0x18 → 0x4C → 0x06280000 → 0x068F9A0C`） |
| `0x000209C0..0x000209CC` | 16 B | 每核中断嵌套计数与 CPU1/2 启动屏障（初值 `0xF0F0F0F0`） |
| `0x80120000` / `0x80128000` | — | `27_zboot` (2 KiB) / RTOS → CPU3 启动邮箱（等待态 `0xFFFFFFFF`） |
| `0x80200000..0x83100000` | 47 MiB | **CPU3 Linux 独占 RAM**：内核解压于 `0x80208000`（VA `0xC0008000`）、原始 DTB `0x822FF000`、`zImage` `0x82300000` |
| `0x83100000..0x83E00000` | 13 MiB | `30_rootfs1` (3 MiB, `slram0`) + `31_rootfs2` (10 MiB, `slram1` → `/mnt/rfs2`)，末尾 4 B 缓存版本 `0x0290` |
| `0x84268000..0x84580000` | 3.125 MiB | CEVA-XM4 CDNN 运行时代码 (`41_hm_c_ddr`) 与数据 (`42_hm_d_ddr`) |
| `0x062A0000..0x0632FFFF` / `0x862A0000+` | 512+ KiB | 活体 EEPROM 内存镜像：`eep_ow_a` (`0x062A0000`)、`eep_ow_b` (`0x062C0000`)、**`eep_adj` (`0x062E0000`, 128 KiB 机身唯一校准)**、`eep_fix` (`0x06300000`)、`eep_act` (`0x06320000`) |
| **`0x06280000..0x07267000`** / `0x86280000` | 15.90 MiB | **`03_program.bin` 主程序**（含 `0x070879B8..0x070DC95C` `.data` 初始镜像；尾部 `0x070DC95C..0x07267000` 有 **1.54 MiB 全 `0xFF` RWX 空洞**） |
| **`0x07267000..0x076E7000`** / `0x87267000` | 4.50 MiB | **`05_postboot1.bin`**（GUI/EGL/OSD 视口与多语言查字层，约 15,647 函数） |
| **`0x07707000..0x07EE7000`** / `0x87707000` | 7.875 MiB | **`07_postboot3.bin`**（VCL 视频/CFS/JPU 封装；尾部 `0x879F7900+` 有 5.17 MiB 全 `0xFF` 空洞） |
| `0x07F07000..0x08A67000` | ~11.4 MiB | `09_postboot5.bin`（`GOT_*` 更新组件）与 `21_osddata.bin` |
| `0x08A67000..0x0DFFFFFF` | ~85 MiB | RTOS `.data` (`0x08A67000`, `0x54FA4` B)、`.bss` (`0x08ABBFA4+`)、287 TCB、ISP/LUT 状态、双 3 MiB OSD 帧缓冲（`0x0DA0A800` / `0x0DD0A800`） |
| **`0x0F000000..0x0FA00000`** / `0x8F000000` | 10 MiB | **`20_osdover.bin` 映射区**（`0x0F300000` 为英文指针表！电源热启保留、拔电池清零，潜在 XN，禁放可执行代码） |
| `0x70028000..0x7002BFFF` | 16 KiB | 片上低功耗 SRAM（含 `10_dram_sleep` 6 KB、休眠栈 `0x7002A3F0`、热启标志 **`0x70029CF4`**） |
| `0x7B000000..0x7B02FFFF` | 192 KiB | `0x7B` 协处理器片上 SRAM（128 KiB Data + 64 KiB Code） |

---

## 三、外设总线、中断矩阵与 MMIO 寄存器映射

| 外设子系统 | MMIO 基址与关键寄存器 | GIC 绝对中断号 | 关键硬件特性与驱动实证 |
| :--- | :--- | :--- | :--- |
| **GICv2** | Dist: `0x70001000 + cpu*0x8000`<br/>CPU IF: `0x70002000 + cpu*0x8000` | `0..447`（448 路）<br/>PPI Timer: `30, 27, 26, 29` | `loader3 + 0x6978` 存 416 条 IRQ 路由/触发配置表；Linux 不重置全局 Dist，只接管路由至 CPU3 的 SPI |
| **SP804 定时器**（13 对 = 26 路） | `0x7F020000..0x7F02C000`（步进 `0x1000`，timer1 在 `+0x20`） | **36..61**（SPI 4..29） | 输入时钟 **27 MHz**。`0x7F020000` (ID 36, Load=`0x6978`=1ms) 为 RTOS Tick（Ctrl bit4 自动脉冲免写 INTCLR）；`0x7F020020` (÷16 = **1.6875 MHz**) 为 32-bit 自由计数器；`0x7F02A000` (ID 56/57) 为 Linux clocksource |
| **PL011 UART**（5 路） | `0x7F050000..0x7F054000`（步进 `0x1000`） | **85, 86, 294, 295, 296** | 仅 RTOS 使用（Linux 无驱动）；通道 4 挂起几乎全任务时仍保活 UART TID 8/9 (`0x0648F4EC/400`) |
| **PL022 SSP/SPI**（7 路） | `0x7F040000..0x7F046000`（表 `0x08AB472C`） | — | 8-bit 传输。**SPI3** (`0x7F043000`, CS `0x7F081C0C`) 接 **RTC 与系统保留状态芯片**（3B 包，含 BCD 时间 `0x0402..0x040C` 与 16B 状态）；**SPI4** 接 EVF；**SPI6** 接 LCD 初始化（数据源 `eep_fix + 0x1A000`） |
| **专用串行 TX** | `0x7B193400..0x7B19344B` | 轮询 | 发 `0x81` 开头 4~32B 命令包；完成位 `0x7B193444 bit8`，ACK 写 `0x7B193430 = 0x10` |
| **I²C 控制器**（5 路） | `0x7F058000..0x7F058400`（步进 `0x100`，表 `0x06FF1188`） | **282..286** | 类 Exynos 寄存器但错误位为 **Status bit3**（非 bit0）；Bus 0 `0x30` 接耳机放大器（复位 GPIO `0x7F081C14`） |
| **同步 ADC**（3 Bank, 23 路） | `0x7F030000` / `1000` / `2000`（结果 `+0x14 + 4*ch`） | 同步轮询 | 原始 16-bit 无缩放；**ch8/ch11** 为电池电压检测（低电休眠阈值 `0x25E`）；左肩驱动拨盘 ADC 存于 `0x08E21132`（**自拍 `0..0x38`、连拍 II ≈ `319`、单拍 ≈ `670`**） |
| **GPIO / 按键 / 卡槽** | `0x7F08xxxx` | — | 低有效检测：`0x7F080410` / `0x7F080094` bit4（双 SD 卡槽，10 次去抖）、`0x7F081000` bit4（电源/USB）、`0x7F080420` bit4 (`AF-ON`)、`0x7F080050` bit4 (`PLAY`)、`0x7F082814` bit4 (`KEY_CENTER`) |
| **系统复位与显示同步** | `0x7C0151F0..5203`、`0x7C160000+`<br/>`0x7C00011C/134`, `0x7C050EF0/1C00` | 帧同步 **192, 193**<br/>LCD **196, 224, 226, 230..233** | 硬重启写 `0x7C0151F4=0x100, 0x7C0151F0=1`；`0x7C0151FC` 为跨核组件加载位图；LCD 提交写 `0x7C051C00` |
| **NAND / SDMMC / USB** | NAND 控制器 `0x70021000`；MT6630 SDIO `0x7C304000` | — | NAND 逻辑读 `0x068609B6`；SDMMC 驱动 `0x06415B30..0x06423400`；USB 正常 `04DA:2382` (PTP) / 服务模式 **`04DA:2370`** (`ff/a0/b0`，`0x5C` 1KiB 读 ~250 KB/s，`0x9C` 半字写 ~2ms/次，空闲 4~7 分钟自动关机) |

---

## 四、原生固件容器（UPD-v2）与 48 分区全景

### 4.1 UPD-v2 加密打包格式与高危头字段 `[反汇编]`
- **总长**：精确 `90,238,464 B`（`0x0560EE00`）；外层头 `0x000..0x1FF`（`0x040` 为 `IEEE CRC32(file[0x200:])`）；外层单条目 `panasonic` `0x200..0x29F`（含 ECDSA 签名槽）；内层头 `0x2A0..0x2EB`（前 64B 必须与外层头逐字节一致）；48 条 `0x5C`B 目录项 `0x2EC..0x142B`；分区数据 `0x1600..EOF`。
- **5 轮 AES-128-CBC 加密**（非标准 10 轮）：
  - 主固件密钥 `194364775255595d04e48de2b15e5c2c`（位于 `03_program` `.data` `0x070D5840`，开机拷贝至 `0x08AB4E88`），每分区自带 16 B IV；`flags=3`（41 分区）加密，`flags=2`（7 分区）明文占位；
  - 附件 UPD v2 解包器 `0x068C73D0` 使用独立密钥 `32ac1adbb2c7539add48ecf018b51a6e`（RAM `0x08AB4E98`）。
- **必须硬锁的高危头字段**：
  - `0x008..0x00B = 0x00000200`（若 `< 0x200` 在 `0x068C72CE` 走旧版 v1 验签路径可绕过 `0x068C6DFA`）；
  - **`0x020..0x023 = 0x00010004`**：低 4 位 `u_type != 4` 破坏 Phase C 校准保活；**`hdr[0x22] & 0x02` (bit17)** 直接触发 `0x068096DA()` 擦除 142 块程序区 + 828 块存储区；
  - `0x02C..0x02F = 3`（置 0 关外层 CRC32）、`0x034..0x037 = 3`（置 0 关解密，置 2 切 10 轮 AES）、`0x2E8 = 48`。
- **机身显示版本号来源**：并非来自 UPD 容器头 `0x01C/0x01E`，而是硬编码于 `03_program @ 0x063B0000 / 0x063B0002`（`= 0x0290`）`[反汇编][实机]`。

### 4.2 全部 48 分区分类与硬件安全矩阵（Safe-Updater v2.1）

| 安全级别 | 数量 | 分区索引、名称、`flash_addr` 与大小 | 硬件 / 固件角色与风险说明 |
| :--- | :-: | :--- | :--- |
| **硬锁：引导与布局锚点** (`BOOT`) | 4 | `[0] loader1` (`0x00000000`, 4K)、`[1] loader2` (`0x00001000`, 38K)、`[2] loader3` (`0x0000A800`, 48K)、`[4] storage` (`0x01240000`, 0B) | 启动链与 43 个存储分区扇区基准偏移（Block `0x92`），改坏即硬砖 |
| **硬锁：外部芯片** (`HW_MCU`) | 1 | **`[32] usbcharge`** (`0x04AA0000`, 128K) | 外部 STM32 Cortex-M0 充电 MCU 固件，Phase D 先于 NAND 烧录，损坏无法救砖 |
| **硬锁：校准/休眠/DTB/空桩** (`HW_CAL`) | 12 | `[6,8] postboot2/4` (各 128K 空 `LOAD` 桩)、`[10] dram_sleep` (6K)、`[11..16] eep_ow_a/b, eep_adj, eep_fix, eep_act_a/b`、`[24] koutei_kao` (112K, `DYC0`)、`[27] zboot` (2K)、`[28] dtb` (4K) | `eep_*` 含每机唯一工厂校准与 Phase C 哨兵；`postboot2/4` 损毁死锁通道 4；`dtb` 划定 Linux 与 RTOS/DSP 物理边界 |
| **硬锁：机身持久库** (`PERSIST_DB`) | 6 | `[17] history` (256K)、`[18] lens_hist` (384K)、`[22] fileinfo` (896K)、`[23] ninsho_db` (640K, 人脸注册)、`[25] wifi_info` (128K)、`[26] menu_save` (128K) | 全部为 `enc=2` 持久库，受 Phase C 保活逻辑和 `eep_fix[0x18018]` 掩码保护 |
| **主程序** (`CORE`) | 1 | **`[3] program`** (`0x00080000`, 16,674,816 B) | 主 RTOS 固件；Safe-Updater v2.1 锁定 **48 个不可触碰保护区**（合计 `1,965,678 B`，在 `0x063B0000/02` 精确豁免 4 B 机身显示版本并强检 `<= 0x0290`），尾部 `0x070DC95C+` 为纯净空洞 |
| **受限区（含 9 项头强检）** (`RESTRICTED`) | 24 | 扩展程序：`[5,7,9] postboot1/3/5`（强检 28B `LOAD` 头）<br/>媒体/OSD：`[19] music`、`[20] osdover` (`FDL Font\0`)、`[21] osddata`<br/>Linux：`[29] zimage` (`0x016F2818`)、`[30,31] rootfs1/2` (`hsqs`)<br/>协核/AI：`[33..42]` (`ipu/rc/nr/hm_*`)、`[43,44] hm_d_nw*` (`CDNN`)、`[45..47] hr_*` | 协核/AI/OSD/Linux 分区不含机身校准微码，通道 4 可救；但破坏 `postboot1/3/5` `"LOAD"` 头仍会死锁通道 4 |

---

## 五、启动链、双系统交接与休眠/关机实现

### 5.1 冷启动链与无开机验签实证 `[反汇编]`
1. **三级 Bootloader（无开机验签，BootROM 边界保留）**：对 `loader1~3` 全量扫描 SHA/CRC/AES/ECDSA 常量均 **0 命中**。
   - `loader1` 初始化非 0 核 `GICC`，经 NAND 控制器 `0x70021000` 载 `loader2` 至 `0x70028000` 跳转；
   - `loader2` 开 `GICD` 与 `1.6875 MHz` 自由计数器 `0x7F020020`，载 `loader3` 至 `0x7B100000` 跳转；
   - `loader3` 在 `0x86270000` 建 4 核页表、配置 416 条 GIC IRQ，仅检 NAND OOB `'Y'` 与 `[0x70021042]` 硬件 ECC 后将 `03_program` 载入 `0x06280000`（若 SRAM 热启标志 `*(u8*)0x70029CF4 == 1` 则跳过重读！），CPU0 跳 **`0x06280004`**，CPU3 置邮箱 `0x80128000 = 0xFFFFFFFF` 进入 `WFI`。
2. **RTOS 启动、TID 254 与通道 3/4 分派**：
   - `0x06280004` → `0x06280090` scatter-load 重建 `.data` (`0x08A67000`, `0x54FA4` B) 并清零 `.bss` (`0x08ABBFA4+`) → CPU1/2 清 `0x000209C4/C8` 屏障 → 创建约 **287 个 μITRON 任务**。
   - `uiTSK001` (`0x063C88AE`) 在 `0x063C8992` 启动 **TID 254 (`0x0654908E`)**，再调 `0x063C8BE2` 检测按键：
     - **通道 3（USB 服务模式）**：单拍 + `AF-ON` + `PLAY` → `0x063C8C46` 置 `*(u16*)0x062B5C26 = 2`；
     - **通道 4（应急盲刷）**：自拍 (`ADC ∈ [0, 0x38]`) + `AF-ON` + `PLAY` + 有 SD 卡 → `0x063C8C10` 置 Event 124，并在 **`0x063C8C18` 无限等待 Event 125**。**TID 254 必须先依次读取全部 5 个 `postboot1..5` 并验证 `"LOAD"` 魔数后才会发出 Event 125**，否则 `slp_tsk()` 永久死锁！放行后 `0x063CA7A6` 挂起几乎全任务进入盲刷。
3. **RTOS → CPU3 Linux 启动交接**：
   - RTOS `0x0644CE34` 载入 `zboot`/`dtb`/`zimage`/`rootfs1`/`rootfs2` → 写邮箱 `0x80128000 = 0x80120000` → 写 `GICD_SGIR = 0x00080002`（**SGI2**）唤醒 CPU3。
   - CPU3 经 `zboot` 关 MMU/Cache 进 `zImage`，以 `slram0/1` 只读挂 SquashFS，加载 **`cpu_iccdrv` (`/dev/icc0`)** 与 **`icsm` (major 124)** 核间通信驱动，启动 36 个进程（`nwa`, `net`, `picm`, `link`, `psm`, `lvdp`, `nws`, `bt`, `lighttpd` 等）。

### 5.2 休眠（Sleep）与电源开关关机（LPDDR4 `dram_sleep`）实现 `[反汇编][实机]`
- **相机休眠 / 唤醒**：`05_postboot1 @ 0x072F5198` 触发 `eglTerminate (0x064C111C)` 断电重建 DMP GPU 显存堆，新上下文 OpenVG 句柄分配器（`0x064F1EC0`）重新从 slot 0 分配 ID。
- **电源开关 / 自动关机**：全部汇入 **`03_program @ 0x0644F9BE`**（`s5_fw_power_off_dram_sleep`），卸载 SD 文件系统后将 6 KB `[10] dram_sleep` 拷入 SRAM `0x70028000` 并进入 **LPDDR4 Self-Refresh**（保留 DRAM 内容并置 SRAM `0x70029CF4 = 1`）。下次拨开机仅用 ~0.4s 跳过重读 NAND，而 `crt0` 只重建 `0x08A67000+`，**保留 `0x06280000..0x07267000` 完整内容**。

---

## 六、核心原生子系统实现详解

### 6.1 机内更新引擎（`0x0686749E`）、校准保活与菜单 7 门控 `[反汇编][实机]`
- **唯一两处刷机调用者**：常规菜单 `0x0681E8EC` (`LR=0x0681E8F1`, `mode=2`) 与通道 4 `0x063CA890` (`LR=0x063CA895`, `MC801.upd` 传 `mode=2`, `MC801e.upd` 传 `mode=3`)。
- **七阶段执行**：
  - **Phase A**：读外层头 → `0x06867CC4` 验机型/版本/模式 → `0x068C6DFA` 算外层 CRC32、比对内外头、ECDSA 验签（`0x068C704E`；注意原厂 RAM 开关 `*(u16*)0x0631801A == 1` 会同时跳到 `0x068C7094` 清零 SHA-256 开关；永久补丁 `0x068C704E = 0xE023` 跳至 `0x068C7098` 仅去 ECDSA 而保留 48/48 SHA-256）、原地 AES-5 解密、48/48 SHA-256 → **`0x068C7274` 机内 Safe-To-Flash v2 门禁**（附件 `0x068C749B` 与通道 4 `0x063CA895` 两级栈帧精准直通）。
  - **Phase B**：按 `strcmp`（后匹配覆盖前匹配）索引 `loader1~3`/`program`/`storage`。
  - **Phase C（`0x06867796..0x0686793C`）**：**校准保活核心**！仅当 `mode != 3 && u_type == 4` 时，将活体 RAM 中的 `eep_ow_a/b`（142/256 扇区）、`eep_adj`（整 128 KB）、`eep_fix`（机型名与扇区 `0xBF/0xFF`）、`eep_act_a/b`（前 `0x200` B）与 6 个 `enc=2` 持久库（需 `eep_fix[0x18018]` 对应位为 0）合入内存 UPD 缓冲。**`mode == 3` (`MC801e.upd`) 会整段跳过 Phase C 导致永久抹除机身校准！**
  - **Phase D**：按版本号/`eep_fix[0x18008]` 先烧录外部 STM32 `[32] usbcharge`。
  - **Phase E/F/G**：按需整擦 → **先写 `loader1~3` → 再写 `program` → 无条件覆写全部 43 个存储分区（索引 `5..47`）** → 写 `0x7C0151F0` 硬重启。
- **菜单「固件更新」灰显 7 道门控（`0x066924F2..0x06692554`）**：菜单对象 `0x08A749BC`，状态字节 **`0x08A749BE`**（`2`=灰，`4`=白可点）；入口 `0x066924F4` 默认 `movs r1, #2`，依次检查 7 个标志：`0x08AA0DE4`（服务模式/USB VBUS 锁死主因）、`0x08CC0DCC`、`0x08CC0DCB`、`0x08CC1C80`、`0x08CC1C7C`（Wi-Fi/BT）、`0x08CA96AC & 0x300`（`0x066416C8`）、`0x08CC1DA0`。

### 6.2 文件系统子系统（FAT32 vs exFAT）`[反汇编][实机]`
- 路径解析 `0x06426DA6` → `FS_OPEN (0x067DC0D4)` 双分支分派：
  - **FAT32**（`<= 32 GB` SDHC）：走 `0x067DBF38` → 短名校验器 **`0x06678908`**（**无 VFAT LFN**，`cmp r4, #8` / `cmp r3, #4` 超长返 **`0xA402`**）；`0x067DBE96` 禁 `(mode & 1) && (mode & 0x0D00)`（传 `0x0401` 返 **`0xA403`**）。
  - **exFAT**（`>= 64 GB` SDXC）：走 `0x067DC15C -> 0x067DB28A`（支持长文件名，同样受 `0x067DB204` `0xA403` 检查）。
- 另存多层存储封装：`postboot3` `CFS_*` 流分发器（`0x877AADE0`）、`postboot5` `GOT_File_*`（`0x87F4C602`）、底层块驱动 `SDD_Open/Read/Ioctl`（`0x863C0312`）。

### 6.3 显示、GUI 服务循环与按键输入系统 `[反汇编][实机][QEMU]`
- **渲染架构**：`uiTSK018` (`0x0647E83E`) 绑定唯一主 EGL/OpenVG 上下文；原生窗口 `DWD\0` 物理帧缓冲 **`1024×768`**（stride `4096`，双 3 MiB 缓冲 `0x0DA0A800` / `0x0DD0A800`），而 `05_postboot1` 在运行期显示描述表 **`0x0B352DE8`** 中定义后屏 LCD 可见扫描区为左上角 **`960×640`**（EVF `1024×768`，HDMI `1280×720` / `1920×1080`）。
- **服务循环与硬件同步**：动态消息队列指针表 `0x08E1B94C + (qid-1)*4`；GUI 经 `queue 0x76` 与 `task66` (`0x0675EF84`) 握手回发 `queue 0x115`；`mode 0x35` 依赖 **IRQ 192/193** → `queue 0x77` → `task67` (`0x06705544`)；LCD 画面提交由 **IRQ 196 / 230 / 232** 推进。静态菜单态由 `commit_ui (0x0683291C)` 置位脏标志驱动重绘。
- **OSD 与原生 FDL 矢量字库**：`05_postboot1 @ 0x170BA4` 内置 `2,411` 个基础 FDL 矢量字形（含 `95/95` 可见 ASCII 与全部 CJK 全角标点）；`20_osdover.bin @ 0x12B4EC`（`FDL Font\0`）内置 `21,107` 个简体中文 FDL 矢量字形（含 `20,902/20,902` 完整 Unicode CJK `U+4E00..U+9FA5` 与 100% GB2312 一二级汉字），加 13,622 项/语言 UTF-16LE 字符串表（按语言 DMA `0x40000` B 到 `0x0D131800`）。原生字体渲染引擎位于 `05_postboot1 @ 0x072A09B6/09BE/09F0`（全局上下文指针 `*(void**)0x0B14BF4C`），字符串由 `0x073636AC/F2` 读取；`21_osddata.bin` 存菜单结构与图标。
- **软硬双通道按键**：串口/脚本按键走 `queue 115` (`0x11F002`) → `task285` (`0x064759C6 -> 0x06643680`)；实机物理按键/摇杆/拨轮汇总为 `0x58`B 输入包经 **`0x06642F5C` (`0x066BFD22`)** 分发至 `0x0663EB5A/E87E/FE34/E3A6`（位掩码表 `0x06F10054`）。

### 6.4 影像直出、ISP 监看 LUT、10-bit HLG 照片（`.HSP`）、视频编码与 AF CDNN 管线 `[反汇编][实机]`
- **静态拍照直出 JPEG & Still DAG**：100% 经 `03_program @ 0x0677A6E6` (Site A) / `0x06890D38` (Site B) 调用硬件 CDU 编码器 **`0x068243C0`**（由 CH 0 `0x06890C2C` 与 CH 1 `0x063BE8D0` 驱动，纯 JPEG 模式先以 `stride×k` 隔行试压 `+0x74 == 0xFFFFFFFF` 再正式编码），输入 Semi-Planar NV16/NV12（Milbeaut 有符号 `int8_t [Cb,Cr]`，128B 对齐 stride）。静态 DAG 构建点 **`0x065406CA` (`BL 0x0653F322`)** 与 **`0x065406A4` (`BL 0x0653FD8C`)** 负责编排 Resizer (`kind=1`) 与 CDU (`kind=4/5`) 阶段，须对同 `y_addr` 节点补写 `dep_mask` 防止 MPF 预览与主图编码竞态。`07_postboot3` `StcWrapperVclJpegRec` 在静态拍照时不被调用。EXIF APP1 与 XMP APP1 由 `07_postboot3` 表驱动生成（JPEG IFD0 表位于可写 RAM `0x0B3CC530`，19 项，与 RW2 表 `0x0B3CCAA0` 隔离；IFD 写入入口 `0x078B061E`，XMP 构建调用点 `0x078044AA -> 0x078B26B8`）。
- **照片风格与 HLG 判定（`ADDR_PHOTO_STYLE @ 0x08CC1864`）**：`is_vlog_style (0x066A07F4)` 匹配 `0x0A/0x0B`；`is_hlg_style (0x066A2034)` 同时匹配 `0x0C`（Like2100）以及经 `0x066A07E6` 判定的 **`0x11..0x1B`（17..27，HLG 照片模式下的各风格变体，如 Standard-HLG = `0x11`，对应 MakerNote `0x0089 = 0x1001`）**。开启 HLG 照片并连拍伴随 JPG 时，机身输出的伴随 `.JPG` 同样使用 HLG 曲线（ISO 400+，LCG 1× 基底）。
- **10-bit HLG 照片（`.HSP` / HEVC Main10）管线与 `yc_compress` 机制** `[反汇编][实机]`：
  - **`.HSP` 文件容器**：标准 Little-Endian TIFF 容器（`II*\0`，IFD0 含 15 项，`StripOffsets` 如 `0x000E7000` 处封装 CTA-2072 HEVC Main10 裸流）。
  - **硬件 YC 总线压缩（`yc_compress`）作用**：Venus Engine v10（Milbeaut）内置面向 LPDDR4 的 64B 块对齐无损/近无损帧缓冲压缩（FBDC），可将 24MP 10-bit 4:2:0 帧从 `~44.8 MB` 压缩至 `~24–30 MB`（实机 `5984×4000` 行步长 `0x2F80 = 12,160 B = 190 × 64 B`）以节省连拍/6K 视频的内存带宽；但压缩态像素对 CPU 不可直接按像素读写。
  - **完整 3 级执行链（`05_postboot1` → `07_postboot3`）**：
    1. **`05_postboot1 @ 0x072E90C6 -> 0x072E804C(conv_cfg, buf_desc, out_desc)`**：硬件格式/缩放转换器（`0x065C6316`）。`conv_cfg[+0x34] = 10`（位深），`conv_cfg[+0x36] = yc_compress`（原厂在 `0x072E90B2` 置 `1` → 输出压缩格式 `0x8AB1`；若置 **`0`**，函数在 `0x072E81BE` 自动切至未压缩格式 **`0x0A31` = 10-bit 8+2 Split-Plane 4:2:0**，调用 `0x072E83BC` 校验输出缓冲容量并排布连续 4 平面 `Y_MSB | C_MSB | Y_LSB | C_LSB` 写入 `out_desc[+0x0C..+0x28]`）。
    2. **`05_postboot1 @ 0x072E916A -> 0x072E82B0 -> 0x072E838E (BL 0x065B627A)`**：构造 `HlgEncParam`（`+0x14=1` 10-bit、`+0x1C=yc_compress`、`+0x20..+0x34` 平面指针/步长、`+0x40/+0x44` 宽高 `5984×4000`、`+0x50` 码流输出、`+0x54` Uncached 头缓冲）并派发给 `07_postboot3`。原厂 `0x072E831E` 硬编码 `+0x1C = 1`（实机 `HSP_PRB.BIN` 实测 `buf=0x1CD93700` Bank 0 Cached，`comp_stride=0x2F80`）。
    3. **`07_postboot3::ScoCmd_EncodeYcToHlg`（`0x078D3546` → `0x078D3B42` → `0x078D3DC8`）**：双核 HEVC Main10 硬件编码入口。`0x078D3B42`（`0x078D3BAA`）与 `0x078D3DC8`（`0x078D3DFC -> 0x078D3E66`）**原生完整支持 `yc_compress == 0` 未压缩 8+2 Split-Plane 4 平面输入**（双核 tile 偏移 `0x078D02B6..0x078D02E2` 证实：`+0x20 Y_MSB (+tile_x)`、`+0x24 C_MSB (+tile_x)`、`+0x28 Y_LSB (+tile_x>>2)`、`+0x2C C_LSB (+tile_x>>2)`、`+0x30 msb_stride`、`+0x34 lsb_stride`）。
- **实时监看 3D-LUT**：仅位于 AVIO 输出/监看层（`0x066AE6BC`），槽位指针表 `0x08A9D47C[1..4]`，每槽 9³（729 节点 × 4B，6-bit RGB，`{0xBEEF, 1}` 头 + `0x06E39EB4` 八分体乱序）。`0x066AE6EC` 内的三个 BL 调用点为 `0x066AE702` (`is_hlg_style`)、`0x066AE7C4` (`is_vlog_style`) 与 `0x066AE7DC` (`lv_lut_apply`)；抑制标志 `0x08AA45B5`、显示模式 `0x08AA0CA7`（`2` = 回放/Auto Review）与脏标志 `0x08A9D471`/`0x08AA0CB6`/`0x08AA0CB9` 共同控制 AVIO View Assist 推送。
- **视频配置与编码管线**：
  - 菜单表 `0x08A6836C`（154 槽）+ UI 行表 `0x08AA45E0`（40B/行）+ 频率域清洗 `0x066B777E` → `rec_mode` 表 `0x06E3B090`（60B/项）→ `enc_mode`（`0x00xx/01xx` H.264 8-bit 4:2:0 双核、`0x10xx` HEVC 10-bit 4:2:0 双核、`0x20xx` H.264 10-bit 4:2:2 单核）；
  - 116B RCP Profile（`0x065AF25C`，`w[17]=1` 在 `0x06547BF4` 触发 96M/核硬钳位）+ 12B 硬件码控 `rc12`（`0x065A6742`）→ 下发 `07_postboot3` `setInitVideoParam (0x077C96B0)`；
  - `07_postboot3 @ 0x0773E3A0` 硬编码 HEVC 池上限：`pool 0x4D = 91M`，`pool 0x4F + 0x50 = 84M/核`，`pool 0x16 = 50M`（5.9K 稳录；5.4K OG 因原厂 `0x06FB0770` 缺传感器键 `0x2E` 开录必死锁 #55 已移除；6K OG 严守 200M 原厂红线）。
- **AF 主体识别（CDNN on CEVA-XM4）**：输入 `256×384` → 下采样至 `8×12` + 上采样 `16×24`（ceil-mode 3×3/s2 池化，特征融合 544ch / RPN 448ch，9600 anchors，Proposal 算子 24，NMS `0.3`，pre/post top-N `3000/30`）。

### 6.5 音频引擎、RTC 与跨模块系统调用桩 `[反汇编][实机]`
- **提示音引擎**：28 项内置提示音表位于 `0x06E35100`（32B/项：`+0x00 id`, `+0x04 addr`, `+0x08 addr2`, `+0x0C/+0x10` 副缓冲, `+0x14 size`, `+0x18 cfg_ptr`, `+0x1C flags`；44,100 Hz 单声道 16-bit signed LE PCM；`19_music` 仅含 8-bit 背景音乐）。播放入口 `AUDIO_PlaySound (0x06479B38)` 与高层带检包装 `0x0647994C(id, arg)`；播 ID 1/2/3 时环形 DMA 长度设为 `2 × size` 靠 Timer #3 异步停止，若尾部无 `>= 2 KiB` 全零静音垫会越界读出爆音。**真机静音铁律**：严禁将 `size` 置 `0`（零长度 DMA 不触发完成定时器导致 UI 冻死）或将 `addr` 置 `0`（直写物理地址 0 触发总线异常）；必须将 `addr`/`addr2` 指向 32B 对齐的全零静态静音缓冲并保留原厂 `size`，修改声表后仅做数据缓存清洗 `dcache_clean()`（切忌在 UI 线程发 `ICIALLUIS`）。
- **RTC 实时时钟**：后台 `0x067950C0` 维护常驻结构体 **`0x08AA047A`**（`u16 year, u8 mon, day, hour, min, sec`），官方读接口 `0x06795EBE`。
- **跨模块调用桩与日志**：`0x868E5948..0x868E59C8`（33 项 `b.w` 跳转桩）供 `postboot1/3/5` 调用 `program`（含 `0x868E59A0 -> 0x864D4414` 消息 ID 日志分发）；`postboot1` 另在 `0x87311B00` 维护 100+ 项导入表。

---

## 七、已核验原生固件符号与关键地址速查表

> 所有 Thumb-2 函数调用地址为 `偶数地址 | 1`；表 A 为已入单一真源 [s5_v29.json](../registry/s5_v29.json) 的核心符号，表 B 为各历史会话反汇编/实机实证的扩展子系统地址。

### 表 A：SSOT 真源核心符号（`registry/s5_v29.json`）

| 分类 | 符号 / 功能 | 域 | 地址 |
| :--- | :--- | :---: | :---: |
| **文件系统** | `fs_parse_path` / `fs_open` / `fs_seek` / `fs_read` / `fs_write` / `fs_close` / `fs_mkdir` | prog | `0x06426DA6` / `0x067DC0D4` / `0x067ADAC8` / `0x06432F00` / `0x067302D4` / `0x067DA160` / `0x065C6CFC` |
| **EGL 1.4** | `GetError` / `Terminate` / `QuerySurface` / `QueryAPI` / `DestroyContext` / `GetCurrentCtx` / `GetCurrentSurf` / `SwapBuffers` | prog | `0x064C0D74` / `111C` / `2180` / `2386` / `33EE` / `38F6` / `3952` / `3CDA` |
| **OpenVG / DMP** | `vgGetError` / `Flush` / `Finish` / `LoadIdentity` / `LoadMatrix` / `GetMatrix` / `Translate` / `Scale` / `Setf/i/fv` / `Getf/i/fv` / `Clear` / `DrawPath` / `CreatePaint` / `SetPaint` / `GetPaint` / `DestroyPaint` / `DestroyImage` / `DrawSubImageDMP` / `DrawPathDataDMP` / `CreateImageStandardDataDMP` | prog | `0x065D9280` / `92A2` / `92CA` / `92F2` / `9306` / `931E` / `934E` / `936A` / `93BA,D6,F2` / `9432,50,8C` / `9B0C` / `9D4E` / `9DA4` / `9DE8` / `9E04` / `9DBE` / `9EA0` / `A76E` / `A884` / `A992` |
| **UI、FDL 字库与 OSD** | `commit_ui` / `online_manual_open` / `text_create_path` / `text_release_path` / `text_draw_path` / `fdl_set_prop` / `fdl_open_font_mem` / `fdl_close_font` / `osd_get_lang` / `osd_get_char` / `osd_get_str` | prog / pb1 | `0x0683291C` / `0x068A35A6` / `0x072A09B6` / `0x072A09BE` / `0x072A09F0` / `0x072A38A8` / `0x072A50BA` / `0x072A5206` / `0x073636A6` / `0x073636AC` / `0x073636F2` |
| **输入与按键** | `key_dispatch` / `phys_key_gate` / `phys_dispatch_{main,rep,alt,dial}` | prog | `0x06643680` / `0x066BFD22` / `0x0663EB5A, E87E, FE34, E3A6` |
| **ISP / 照片管线 / 系统** | `lv_lut_apply` / `lv_style_gate` / `lv_hlg_gate` / `cdu_jpeg_enc` / `still_dag_{norm,alt}` / `rtos_{cre,set_aff,sta,wup,tslp,get_pri,ter,dly}_tsk` / `audio_play{,_ex}` / `adc_read` / `power_off_dram_sleep` / `memcmp` / `sha256` | prog | `0x066AE6BC` / `0x066A07F4` / `0x066A2034` / `0x068243C0` / `0x0653F322, 0653FD8C` / `0x063BF4AC, 06479F66, 0647ED1C, 0674E754, 066F2484, 0675B788, 0658E418, 066C23E8` / `0x06479B38, 994C` / `0x0659ED98` / `0x0644F9BE` / `0x0672D660` / `0x068C3384` |
| **RAM 状态变量** | `photo_style` / `lut_slot` / `va_{lcd,hdmi}_en` / `lut_slot_ptrs[8]` / `lut_force_dirty[2]` / `lv_disp_mode` / `{lcd,hdmi}_lut_dirty` / `lv_suppress` / `{lcd,hdmi}_va_type` / `rtos_{max_tid,tcb_tbl}` / `drive_dial_adc` / `sound_table[224]` / `focus_beep_len` | bss / prog | `0x08CC1864` / `0x08CC576A` / `576B, 576C` / `0x08A9D47C` / `0x08A9D471` / `0x08AA0CA7` / `0x08AA0CB6, 0CB9` / `0x08AA45B5` / `0x08BDC310, 14` / `0x08AA7FD4, 0x08E15798` / `0x08E21132` / `0x06E35100` / `0x06E35134` |

### 表 B：各会话实证扩展子系统关键地址

| 子系统 | 关键地址与说明 |
| :--- | :--- |
| **刷机与安全** | 主更新引擎 `0x0686749E`；通道 4 入口 `0x063C8BE2` / `0x063CA7A6`；TID 254 `0x0654908E`；解密验签 `0x068C6DFA`；ECDSA 跳转 `0x068C704E`；Safe-To-Flash 钩点 `0x068C7274`；附件解包 `0x068C73D0`；版本/菜单按钮 `0x0681E9A2` / `0x06867D12` / `0x0681E9DE`；灰显重算 `0x066924F2` / 状态字节 `0x08A749BE`；RAM 验签开关 `0x0631801A`；机身版本号 `0x063B0000` |
| **文件系统** | FAT32 分支 `0x067DBF38`；8.3 短名校验 `0x06678908`；exFAT 分支 `0x067DB28A` |
| **视频与码控** | 录制时长 `0x06826102`（欧版字 `0x08CC2048`）；MOV 分类 `0x067E6DA4`；白名单 `0x0646287E`；APS-C 检 `0x0645DCE0`；菜单构建 `0x06693104`（缓冲 `0x08A6836C` / UI 表 `0x08AA45E0`）；FPS 清洗 `0x066B777E`；`rec_mode` 码率 `0x0656DDAA`；RCP Profile `0x065AF25C`；`rc12` `0x065A6742`；系统频率 `0x08CC59EC`；VCL 池配置 `0x0773E3A0` |
| **直出 JPEG / LUT / RTC** | CDU 硬件 JPEG 编码 `0x068243C0`（Site B `0x06890D38`）；Live View 格调调用点 `0x066AE7C4`；HLG 风格判定 `0x066A2034` / `0x066A07E6`（`0x0C` & `0x11..0x1B`）；EXIF IFD0 写入 `0x078B061E`（JPEG 表 `0x0B3CC530` / RW2 表 `0x0B3CCAA0`）；XMP 构建调用 `0x078044AA`；MMU 转换表 `0x06FF11B0`；RTC RAM 结构 `0x08AA047A`；LCD 显示描述表 `0x0B352DE8`；语言 ID `0x0B1C3D68` |
| **10-bit HLG (`.HSP`)** | `05_postboot1` 10-bit YC 转换调用 `0x072E90C6 -> 0x072E804C`（4 平面排布 `0x072E83BC`，未压缩格式 `0x0A31` vs 压缩 `0x8AB1`）；`HlgEncParam` 派发 `0x072E82B0 -> 0x072E838E (BL 0x065B627A)`；`07_postboot3` `ScoCmd_EncodeYcToHlg` 编码入口 `0x078D3DC8`（未压缩 8+2 分支 `0x078D3E66`，双核 tile 偏移 `0x078D02B6`）；`03_program` 静态抓拍 `mid_yc.yc_compress` `0x06703C26 -> 0x067039FA` |
| **SMP RTOS / 音频** | 1ms Tick `0x08AB6398`；`cre_tsk` `0x063BF4AD`；`set_tsk_affinity` `0x06479F67`；`sta_tsk` `0x0647ED1D`；`wup_tsk` `0x0674E755`；`tslp_tsk` `0x066F2485`；`get_pri` `0x0675B789`；28 项提示音表 `0x06E35100` |
