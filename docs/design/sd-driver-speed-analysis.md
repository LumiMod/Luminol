# Panasonic Lumix DC-S5 (MC801 / V2.90) SD 驱动深度逆向与“快卡变慢”根因分析及修复方案

> **定位（唯一权威来源）**：针对社区对松下 S5M2/S5M2X `sdd.ko`「声明支持 SDR104 但 Tuning 失败、降档不降时钟导致快卡回放更慢」的分析，对 **DC-S5 (`MC801` / `DC-S5D`, 官方固件 `S5___V29.bin`, SHA-256 `b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1`)** 的完整 SD 驱动栈进行逐指令静态反汇编对照，给出 S5 是否存在同类问题的明确结论、S5 固件中实锤发现的 4 个 SD 性能缺陷/Bug，以及完全遵守 Luminol 红线的热插拔 `.s5p` 修复方案。  
> **文档路由**：总览见 [`README.md`](../../README.md)，AI Agent 速查见 [`AGENTS.md`](../../AGENTS.md)，底层硬件与符号字典见 [`hardware-and-fw.md`](../reference/hardware-and-fw.md)，红线与单真源见 [`registry/s5_v29.json`](../../registry/s5_v29.json)。  
> **证据标注**：本文所有地址、结构体偏移与分支逻辑均来自官方 `S5___V29.bin` 解包后 `03_program.bin`（加载基址 `0x06280000`）与 `.data` 初始镜像（`0x070879B8 → 0x08A67000`）的 Thumb-2 反汇编实证 `[反汇编]`；尚未经真机实测的收益量化均标为 `[待实机验证]`。

---

## 一、核心结论：S5 上是否存在 S5M2/S5M2X 的那个 Bug？

**直接结论：DC-S5（V2.90）上不存在 S5M2/S5M2X `sdd.ko` 的「200 MHz SDR104 + 8 次 CMD19 Tuning 失败 → 降档不降时钟 → 连续 5 次断电重试」Bug；但 S5 原生 RTOS SD 驱动确实存在 4 个导致“更高级的卡没变快、甚至更慢/卡顿”的实锤 Bug 与机制缺陷。**

| 对比维度 | S5M2 / S5M2X（`sdd.ko` 静态分析） | DC-S5 `MC801` V2.90（`03_program.bin` 反汇编实证） |
| :--- | :--- | :--- |
| **SD 驱动归属** | Linux 内核模块 `sdd.ko` | **μITRON RTOS 主程序 `03_program.bin` 内置 `SDD` 驱动**（槽 1 `0x7C300000` UHS-II，槽 2 `0x7C302000` UHS-I）；CPU3 Linux 3.18.18 仅含 Wi-Fi 专用 `pvc_sdio.ko`（`0x7C304000`），不接管 SD 卡槽 |
| **是否支持 SDR104 (200 MHz)** | 支持（内部 mode 5） | **不支持**。`Sdd_IocCardInit`（`0x063C197C`）最高仅请求 **SDR50**（`4`）；`Sdd_IocSetCardFunc`（`0x063C3150` `case 3`）对 SDR104 无条件返回 `0x16` (`NOT_SUPPORT`)；`Sdds_SendCMD6`（`0x064BAAB4`）根本不编码 Group 1 = `3` (SDR104) |
| **是否有 CMD19 动态 Tuning** | 有（8 相位 CMD19） | **全固件 0 处 CMD19**。`Sddr_SetClockMode`（`0x064A9370`）按档位直接写控制器寄存器 `+0x3C8` 固定采样相位（DS=`0x001`、HS=`0x101`、SDR12=`0x002`、SDR25=`0x102`、SDR50=`0x202`） |
| **降档是否遗漏更新当前档位/时钟** | 重试时未更新“当前档位”，第 2~4 次仍按 200 MHz 算时钟 | **不存在该状态残留**：`Sdds_SDInit`（`0x064BBDB0..0x064BBE2A`）先写 `[r4, #0xE8]`、重读 CSD 再算分频与切 PLL；外层每次 `Sdd_IocCardInit`（`0x063C1960`）均先调用 `Sdds_ClearCardInfo`（`0x064BFA8E`）显式清零 `[r4, #0xE8]` |
| **5 秒空闲自动断电** | 闲置断电后每次唤醒重复试错 | 固件虽内置 5 秒空闲断电任务（槽 1 `0x063CA6FE`、槽 2 `0x063BE2E8`，倒计时 `0x1388`=5000 ms），但使能字节数组 `0x08A67058[3]` 在 `.data` 中恒为 `0` 且全固件无任何位置置 `1`，**默认关闭** |
| **S5 实际存在的同类/相关问题** | — | **① UHS-I 电流限制降级漏写 `0x40 → 0x30`，所有 UHS-I 卡锁死 200 mA（实锤 Bug）；② UHS-I 锁死 SDR50 且 100 MHz 通信失败时会连续 4 次整卡断电硬撞；③ 槽 1 插 UHS-I 卡错误缓存 `0x41` 导致重初始化多花 ~85+ ms 盲探 UHS-II；④ Wi-Fi/BT 激活时强制将 UHS-II 降为 UHS-I** |

---

## 二、DC-S5 原生 SD 驱动完整架构与调用链 `[反汇编]`

### 2.1 分层调用拓扑

```mermaid
flowchart TD
    APP["文件系统 / 上层存储管理 (FAT32 0x067DBF38 / exFAT 0x067DB28A)"] --> MGR["卷管理与策略层 (0x063E374A / 0x063E5E1A / 0x064273FC)"]
    WIFI["Wi-Fi/BT 射频共存 (0x0660A320 / 0x0660A3B8)"] -->|"0x065D8F34/58 -> 0x063E5E84"| MGR
    MGR -->|"槽 1 vtable 0x06FB2298"| S1["Slot 1 封装层 (0x063CA2D6 Init / 0x063CA4BE Read / 0x063CA6FE 5s Idle)"]
    MGR -->|"槽 2 vtable 0x06FB2250"| S2["Slot 2 封装层 (0x063BDF10 Init / 0x063BE0F0 Read / 0x063BE2E8 5s Idle)"]
    S1 -->|"重试表 0x06FB22B8"| SDD["SDD 统一入口 (SDD_Ioctl 0x063BFE16 / SDD_Read 0x063C0504)"]
    S2 -->|"重试表 0x06FB2270"| SDD
    SDD -->|"ioctl 0x06 (0x063C1732)"| INIT["Sdd_IocCardInit"]
    INIT -->|"0x41 且 [r4+0x34A]==1"| UHS2["Sdds_UHS2CardInit (0x064BF50E) -> PHY / Enum / Config"]
    INIT -->|"UHS-I / 3.3V 或 UHS-II 回退"| SUB["Sdds_CardInit_sub (0x063C13DC) -> Sdds_SDInit (0x064BB6D0)"]
    SUB --> CLK["Sdds_CheckSetDiv (0x064BF97E) -> Sddr_SetClockDiv (0x064A96E2) -> Sddr_SetClockMode (0x064A9370) -> Sddr_SetSourceClk (0x064A9236)"]
    UHS2 --> MMIO0["Slot 1 SDHI+UHS2 MMIO 0x7C300000 (DMA 0x7C300800)"]
    CLK --> MMIO0
    CLK --> MMIO1["Slot 2 SDHI MMIO 0x7C302000 (DMA 0x7C302800)"]
```

### 2.2 关键固件符号、数据表与结构体偏移速查

| 分类 | 符号 / 角色 | 地址 / 偏移 | 关键说明 |
| :--- | :--- | :---: | :--- |
| **MMIO 基址表** | `g_sd_port_tbl` / `g_sd_mmio_tbl` | `0x06A17F0C` / `0x06A17F14` | `port[0]=0, port[1]=1`；`mmio[0]=0x7C300000` (Slot 1), `mmio[1]=0x7C302000` (Slot 2)；DMA `0x7C300800` / `0x7C302800`；PHY 模拟区 `0x7C30AB00..ABAC` |
| **槽 1 封装层** | `Slot1_Vtable` / `Slot1_RetryTbl` | `0x06FB2298` / `0x06FB22B8` | `Init=0x063CA2D6`, `Open=0x063CA418`, `PowerDown=0x063CA454`, `Read=0x063CA4BE`, `Ioctl=0x063CA576`, `IdleTask=0x063CA6FE`, `SetPowerSave=0x063CA74E` |
| **槽 2 封装层** | `Slot2_Vtable` / `Slot2_RetryTbl` | `0x06FB2250` / `0x06FB2270` | `Init=0x063BDF10`, `Open=0x063BE048`, `PowerDown=0x063BE088`, `Read=0x063BE0F0`, `Ioctl=0x063BE1AC`, `IdleTask=0x063BE2E8`, `SetPowerSave=0x063BE360` |
| **SDD 主入口** | `SDD_Ioctl` / `g_sdd_ioctl_tbl[53]` | `0x063BFE16` / `0x06A17AD4` | `0x06=Sdd_IocCardInit (0x063C1732)`, `0x07=Sdd_IocGetStatus (0x063C1FF2)`, `0x1D=Sdd_IocRead (0x063C2C16)`, `0x23=Sdd_IocSetCardFunc Speed (0x063C2FAC)`, `0x33=Sdd_IocSetCardFunc CurrentLimit (0x063C341E)` |
| **卡初始化核心** | `Sdds_CardInit_sub` / `Sdds_SDInit` | `0x063C13DC` / `0x064BB6D0` | 完整 SD 初始化流程：CMD0 → CMD8 → ACMD41 → CMD11 → CMD2 → CMD3 → CMD9 → CMD7 → CMD16 → ACMD51 → ACMD6 → CMD6 (Speed) → CMD7/9/7 → CheckSetDiv → CMD6 (Current Limit) → ACMD13 |
| **CMD6 切换** | `Sdds_SetCardFunction` / `Sdds_SendCMD6` | `0x064BB53A` / `0x064BAAB4` | 先发 Check (`mode=0`) 再发 Switch (`mode=0x80000000`)；返回 `0x16` 表示卡不支持该功能位 |
| **UHS-II 初始化** | `Sdds_UHS2CardInit` / `PHYInit` / `Config` | `0x064BF50E` / `0x064BDE82` / `0x064BEB1E` | Range A/B 切换 `Sdds_UHS2SetConfigRegister (0x064BF30E)` |
| **时钟与相位** | `CheckSetDiv` / `GetMaxClk` / `CalcDiv` | `0x064BF97E` / `0x064BF916` / `0x064BF8A4` | CSD `TRAN_SPEED` 查表 `0x08A92820`；写分频 `Sddr_SetClockDiv (0x064A96E2)` → 相位与 1:1 旁路 `0x064A9370` → PLL 与驱动强度 `0x064A9236` |
| **供电控制** | `Sdd_PowerOff` / `Sddr_PowerCtl` | `0x063C1714` / `0x064BC896` | `r1=1` (UHS-II 上电延时 **50 ms**)，`r1=0` (UHS-II 断电延时 **35 ms**)，`r1=0x10` (整卡断电重上电 **30 ms** = 10+10+5+5 ms，延时来源 `0x0631C904/06 = 10`) |
| **全局控制块** | `SddHandleForDriver` / `Slot1/2 Ctl` | `0x08AF6018` / `0x08AB0774` / `0x08AB0760` | 槽 1 缓存模式 `[0x08AB0774 + 0x2C]`；空闲倒计时块 `0x08F67BF4` (Slot 1) / `0x08F67BE8` (Slot 2)；空闲断电开关数组 `0x08A67058[3]` |

#### `SddCardCtx`（`*handle`，即代码中的 `r4` / `r5`）关键字段布局

| 偏移 | 类型 | 含义 |
| :---: | :---: | :--- |
| `+0x03` | `u8` | 卡状态/类型标志位 |
| `+0x2C` | `u16` | RCA（Relative Card Address） |
| `+0x4E` | `u8` | CSD `TRAN_SPEED` 字节（`0x32`=25 MHz, `0x5A`=50 MHz, `0x0B`=100 MHz, `0x2B`=200 MHz） |
| `+0xE4` | `u32` | 当前时钟分频档位 `div`（`1..10`，`9` 为 ~400 kHz 初始化时钟） |
| **`+0xE8`** | `u32` | **当前协商模式**：低 4 位 (`& 0x0F`) = 速度档（`0`=DS, `1`=HS, `2`=SDR12, `3`=SDR25, `4`=SDR50, `6`=UHS-II Range A, `7`=UHS-II Range B）；高 4 位 (`& 0xF0`) = 电流限制（`0x00`=200 mA, `0x10`=400 mA, `0x20`=600 mA, `0x30`=800 mA, `0x40`=Group4=4） |
| `+0x340` / `+0x344` | `u32` | 已完成 / 目标协议域（`0x00`=3.3V Legacy, `0x20`=UHS-I, `0x40`=UHS-II） |
| `+0x34A` | `u8` | 宿主机槽位 UHS-II 硬件能力（Slot 1 = `1`，Slot 2 = `0`） |
| `+0x34C` | `u8` | 当前是否运行于 UHS-II 模式（`1`=UHS-II，`0`=SD/UHS-I） |
| `+0x34E` | `u8` | UHS-II 速度范围（`0`=Range A，`1`=Range B） |
| `+0x408` | `u32` | 初始化期望的 UHS-I 速度档（`Sdd_IocCardInit` 硬编码为 `4` = SDR50） |
| `+0x40C` | `u32` | 初始化期望的 CMD6 Group 4 电流限制（`Sdd_IocCardInit` 硬编码为 `0x40`） |
| `+0x410` | `u32` | 时钟分频选择模式（`0x0B` = AUTO） |

---

## 三、五项实证：为何 S5 不存在 S5M2X 的 200 MHz Tuning Bug `[反汇编]`

1. **驱动架构完全不同**：CPU3 Linux（`30_rootfs1` / `31_rootfs2`）仅包含用于 MT6630 Wi-Fi/BT 的 `pvc_sdio.ko`、`mtk_hif_sdio.ko`、`mtk_stp_sdio.ko`；双 SD 卡槽完全由 RTOS `03_program.bin` 的 `SDD` 驱动控制。
2. **S5 未实现 SDR104（200 MHz）**：
   - `Sdd_IocCardInit`（`0x063C197C`）固定写入 `[r4, #0x408] = 4`（SDR50）；
   - `Sdd_IocSetCardFunc`（`0x063C2FAC`，`TBB @ 0x063C3150`）对 `r7 = 0..5` 分派如下：`0`=DS/SDR12，`1`=HS/SDR25，`2`=SDR50，**`3`（SDR104）直接跳 `0x063C3294` 返回 `0x16`**，`4`=UHS-II Range A，`5`=UHS-II Range B；
   - `Sdds_SendCMD6`（`0x064BAAB4`）只支持将 Group 1 设为 `0`（DS/SDR12）、`1`（HS/SDR25）、`2`（SDR50），无 SDR104/DDR50 编码分支。
3. **全固件 0 处 CMD19 动态 Tuning**：
   - 对全部 32 处 `Sdds_SetCmdData (0x064BA2E2)` 调用与 3 处 `Sdds_SendSimpleCmd (0x064BA354)` 调用进行遍历，涵盖 CMD0/1/2/3/6/7/8/9/11/12/13/16/17/18/20/24/25/32/33/35/36/38/55 及 ACMD6/13/22/23/41/42/51，**没有任何位置发送 CMD19 (`0x13`)**。
   - 采样相位由 `Sddr_SetClockMode (0x064A9370)` 根据 `[r5, #0xE8] & 0xF` 直接查分支写入控制器寄存器 `+0x3C8`（固定值 `0x001` / `0x101` / `0x002` / `0x102` / `0x202`），并由 `Sddr_SetSourceClk (0x064A9236)` 切换源时钟与引脚驱动强度：
     - `SDR50 (4)` 或 `UHS-II`：源时钟 ID `0x34`（100 MHz）、引脚驱动 `0x00666666`、`SD_CLK_CTRL (+0x90)` 置位 `0x400`（1:1 旁路）；
     - `HS (1)` / `SDR25 (3)`：源时钟 ID `0x4C`（50 MHz）、引脚驱动 `0x00444444`、`+0x90` 置位 `0x400`（50 MHz）；
     - `DS (0)` / `SDR12 (2)`：源时钟 ID `0x4C`（50 MHz）、`+0x90` 清除 `0x400`（`/2` = 25 MHz）。
4. **时钟计算与状态清除逻辑正确**：
   - `Sdds_SDInit` 在 `0x064BBDB0..0x064BBDC0` 先将成功切换的模式写入 `[r4, #0xE8]`，再经 CMD7(0) → CMD9 重读 CSD（`0x064BBDD0..0x064BBDF0`），再调用 `Sdds_CheckSetDiv`（`0x064BF97E`）→ `Sddr_SetClockDiv`（`0x064A96E2`）→ `0x064A9370` → `0x064A9236`；
   - 每次外层重新调用 `Sdd_IocCardInit`（`0x063C1960`）均先执行 `Sdds_ClearCardInfo (0x064BFA8E)` 将 `[r4, #0xE8]` 清零。
5. **5 秒空闲自动断电在 S5 上并未开启**：
   - 槽 1（`0x063CA6FE`）和槽 2（`0x063BE2E8`）各有一个每 500 ms 轮询一次的空闲断电任务，倒计时 `0x1388`（5000 ms），仅在 `[0x08F67BF4 + 8]` / `[0x08F67BE8 + 8]` 非 0 时触发 `PowerDown`。
   - 唯一写该字节的路径为 `0x063E38AA` 读取 `0x08A67058[drive]` → `0x064335C6` → `0x06427EEE` → `ioctl 0x1050`。经核查 `.data` 初始值与全分区交叉引用，`0x08A67058[0..2]` 恒为 `0`，因此 S5 不会像 S5M2 那样在回放停顿 5 秒后反复给卡断电重连。

---

## 四、S5 固件中实锤发现的 4 个 SD 性能 Bug 与机制缺陷 `[反汇编]`

虽然没有 S5M2X 的 200 MHz Tuning Bug，但 S5 固件中实锤存在以下 4 个问题，共同导致用户在 S5 上出现「买更贵的 UHS-I 卡没提速甚至卡顿、槽 1/蓝牙场景下掉速」的体感：

### Bug 1（高危实锤）：CMD6 Group 4 电流限制降级漏写 `0x40 → 0x30`，所有 UHS-I 卡被锁死在 200 mA

- **位置**：`Sdd_IocCardInit`（`0x063C1982`）与 `Sdds_SDInit`（`0x064BBC2A..0x064BBC36`, `0x064BBE58..0x064BBECA`）
- **根因**：
  1. `Sdd_IocCardInit` 在 `0x063C1982` 将默认电流限制 `[r4, #0x40C]` 初始化为 `0x40`（`Sdds_SendCMD6` 在 `0x064BAAF0 → 0x064BAB1C` 将其编码为 **CMD6 Group 4 = `4`**，该值仅在 SD 4.0+/UHS-II 中用于 2.88 W 扩展档，在标准 SD 3.01 UHS-I 规范中为 Reserved，最高仅定义到 `3` = 800 mA）。
  2. `Sdds_SDInit` 在 `0x064BBE6A` 以 `r5 = 0x40` 调用 `Sdds_SetCardFunction`；标准 UHS-I 卡按规范返回 `0x16` (`NOT_SUPPORT`)，跳转到 `0x064BBE8A` 的降级判断：
     ```asm
     0x064BBE8A: cmp   r5, #0x10       ; 400mA 失败 -> 放弃，清零到 200mA
     0x064BBE8C: beq   #0x64bbe96
     0x064BBE8E: cmp   r5, #0x20       ; 600mA 失败 -> 降到 0x10 (400mA)
     0x064BBE90: beq   #0x64bbec8
     0x064BBE92: cmp   r5, #0x30       ; 800mA 失败 -> 降到 0x20 (600mA)
     0x064BBE94: beq   #0x64bbec4
     ; 【BUG】：缺少 cmp r5, #0x40; beq try_0x30，导致 0x40 直接落入清零！
     0x064BBE96: ldr.w r0, [r4, #0xe8]
     0x064BBE9A: bic   r0, r0, #0xf0   ; 电流限制直接清零 -> 200mA 默认档！
     0x064BBE9E: str.w r0, [r4, #0xe8]
     ```
- **影响**：原厂明明已经写好了 `0x30 (800mA) → 0x20 (600mA) → 0x10 (400mA) → 0x00 (200mA)` 完整降级链，但因为把初值改成了 `0x40` 却忘记加 `0x40 → 0x30` 分支，导致**几乎所有 UHS-I 卡都被直接打回 200 mA 默认电流上限**。高端多通道 TLC/大缓存 V30/V60 UHS-I 卡在 200 mA 预算下无法发挥主控全速并发能力，更容易触发内部功耗限频、垃圾回收卡顿或读写延迟抖动 `[待实机验证]`。

### 缺陷 2（中优先级）：UHS-I 最高锁死 SDR50（100 MHz），且固定相位通信失败时连续 4 次断电硬撞

- **位置**：槽 1/槽 2 重试表 `0x06FB22B8` / `0x06FB2270` + `Sdds_SDInit`（`0x064BBD6C..0x064BBEC2`）
- **机制**：
  - 两张重试表完全一致，均为 8 项：`[0x41, 0x41, 0x21, 0x21, 0x01, 0x01, 0x01, 0x02]`（2 次 UHS-II、2 次 UHS-I、3 次 3.3V HS、1 次 3.3V DS）。
  - 市面上标称 170–200 MB/s 的高级 UHS-I 卡全靠 **SDR104 (200 MHz)**；插到 S5 上最高只能跑 **SDR50 (100 MHz)**，理论上限 50 MB/s（实测约 40–45 MB/s）。
  - 如果个别高容抗/挑主控的 UHS-I 卡接受了 CMD6 SDR50，但在 S5 固定相位 `0x202` 下于 100 MHz 出现后续命令（如 `ACMD13`）CRC/超时失败：`Sdds_SDInit` 只在 CMD6 返回 `0x16` 时才原地降到 SDR25，通信出错时直接报错返回外层；外层执行 `Sdd_PowerOff`（`0x063C1714`，延时 30 ms）后，**前 4 次（`0x41, 0x41, 0x21, 0x21`）全部重新把 `[r4, #0x408]` 设为 `4` (SDR50) 硬撞 100 MHz**，直到第 5 次（`0x01`）才退回 **3.3V High Speed (50 MHz，~22 MB/s)**。这是 S5 上最接近 S5M2 图片中「连续断电试错后退回 50 MHz」的场景（只是触发点在 100 MHz 固定相位，发生概率远低于 S5M2 的 200 MHz SDR104）。

### Bug 3（中优先级）：槽 1 插 UHS-I 卡错误缓存模式 `0x41`，每次重初始化白耗 ~85+ ms 盲探 UHS-II

- **位置**：槽 1 初始化循环 `0x063CA358..0x063CA3F2` + `Sdd_IocCardInit`（`0x063C19BA..0x063C1A24`）
- **根因**：
  - 槽 1 支持 UHS-II（`[r4, #0x34A] == 1`）。插入 UHS-I 卡首次挂载时走 `table[0] = 0x41`：`Sdd_IocCardInit` 先调 `Sddr_PowerCtl(1)`（**50 ms** 延时）→ `Sdds_UHS2PHYInitialization`（等待 UHS-II 物理层握手超时）→ 检测非 UHS-II 后调 `Sddr_PowerCtl(0)`（**35 ms** 延时）→ 同一次调用内回退到 UHS-I 并成功返回 `0`。
  - 但 `0x063CA3EC` 直接将 `table[0] = 0x41` 写入模式缓存 `[0x08AB0774 + 0x2C]`，而不是检查 `[r4, #0x34C]` 并缓存 `0x21`。导致此后每次重初始化槽 1 都要重复浪费 **50 ms + UHS-II PHY 超时 + 35 ms**。

### 策略 4（产品策略）：Wi-Fi / 蓝牙激活时强制将槽 1 UHS-II 降级为 UHS-I SDR50

- **位置**：`0x0660A320` / `0x0660A480` → `0x065D8F34` → `0x065D47D4` → `0x063E5E84` → `0x063E5E1A` → `0x06433560` → `0x06427E60` → `ioctl 0x1040`
- **机制**：为降低 UHS-II 高速差分总线对 2.4 GHz 无线模块的射频干扰，只要 Wi-Fi/BT 共存逻辑触发，固件通过引用计数把槽 1 的 UHS-II V90 卡**强制重初始化为 UHS-I（SDR50 100 MHz）**，带宽由 UHS-II Range A/B（`0x064BED9A..0x064BEDEA` 正常协商，~156–312 MB/s）直接腰斩以上至 ~45 MB/s。如果平时常开蓝牙自动传图/远程控制，昂贵的 UHS-II V90 卡在回放高像素 RAW/视频时就会明显变慢。

> **补充说明（大容量卡与文件系统）**：S5 对 `<= 32 GB` SDHC 走 FAT32（`0x067DBF38`，仅 8.3 短名），对 `>= 64 GB` SDXC 走 exFAT（`0x067DB28A`）。高级卡通常容量更大、文件/目录数更多，exFAT 元数据扫描与更大文件数也会叠加影响进回放与切图体感。

---

## 五、Luminol 热插拔修复与诊断方案（0 字节刷写 NAND）

### 5.1 红线合规核查（对照 [`registry/s5_v29.json`](../../registry/s5_v29.json) 66 条 `protected_regions`）

| 候选地址 | 所在函数 | 是否命中 `protected_regions` | 可行性 |
| :---: | :--- | :---: | :--- |
| `0x063C1982` | `Sdd_IocCardInit`（`movs r1, #0x40`） | **是**（`rtos_boot_vectors_early` `0x06280000..0x063C88AE`） | **禁止触碰** |
| **`0x064BBE6A`** | `Sdds_SDInit`（`BL Sdds_SetCardFunction` 电流限制） | **否（安全）** | **推荐 Hook 点（方案 1）** |
| **`0x063C341E`** | `Sdd_IocSetCardFunc` Group 4（`ioctl 0x33`） | **仅调用，不修改代码**（`0x063C341E` 在保护区内但只做只读调用） | **开机热升级已挂载卡（方案 1）** |
| **`0x063CA3AE`** | 槽 1 初始化（`BL SDD_Ioctl`） | **否（运行期显式豁免孔洞；周边函数已纳入保护区）** | **可选 Hook 点（方案 3）** |
| **`0x063E5EF4`** | `sd_uhs_refcount`（`BL sd_set_uhs_mode`） | **否（运行期显式豁免孔洞；周边函数已纳入保护区）** | **可选实验 Hook 点（方案 4）** |

> 所有修改均可通过 Luminol `.s5p` 插件（`A:\MODS\sd_fix.s5p`）在运行时通过 Chained Hook Engine 注入，**零 NAND 刷机风险，拔卡即 100% 复原**。

### 5.2 分阶段落地方案

#### 方案 1（强烈推荐）：修复 UHS-I 200 mA 电流限制 Bug
- **运行期 Hook（热插拔/重挂载生效）**：
  - 使用 `api->hook_bl(0x064BBE6A, ...)` 拦截 `Sdds_SDInit` 的 Group 4 `Sdds_SetCardFunction(handle, r5)` 调用。
  - 当 `r5 == 0x40` 时，先调用原函数尝试 `0x40`（保持 UHS-II 2.88 W 卡兼容）；若返回 `0x16`，依次调用 `Sdds_SetCardFunction(handle, 0x30)`（800 mA）→ `0x20`（600 mA）→ `0x10`（400 mA）。
  - 注意：`0x064BBE7E..0x064BBE88` 在收到返回 `0` 时会把调用方的 `r5`（仍为 `0x40`）写入 `[r4, #0xE8]` 高 4 位；因此更干净的做法是在 Hook 中将实际成功的电流档位同步记录，或在 `0x064BBE6A` 成功降级后通过 `ioctl 0x33` 写回正确的 `[r4, #0xE8]` 位域（或在进入 `Sdds_SDInit` 时对非 UHS-II 卡直接将 `[r4, #0x40C]` 由 `0x40` 修正为 `0x30`，复用原厂 `0x30 → 0x20 → 0x10 → 0x00` 完整代码路径）。
- **开机立即热升级（解决槽 1 先于 `S5_DK.BIN` 挂载的时序问题）**：
  - 因为 `S5_DK.BIN` 是从槽 1 加载的，插件启动时槽 1 已经完成了冷启动初始化并中了 200 mA Bug。
  - 插件 `init` 时直接读取槽 1 / 槽 2 `SddHandle`：若卡已挂载、处于 UHS-I（`[+0x34C] == 0` 且 `[+0xE8] & 0xF >= 2`）且当前电流限制为 `0`（200 mA），直接经 `SDD_Ioctl(handle, 0x33, arg)` 依次尝试 `3` (800 mA) → `2` (600 mA) → `1` (400 mA)，**全程无断电、不卸载文件系统，安全热切至卡支持的最高合法电流档**。

#### 方案 2（强烈推荐）：只读 SD 链路诊断面板（Luminol 菜单 + DevLink）
- 在插件菜单中实时只读展示槽 1 / 槽 2 状态，便于真机排查任意一张卡是否降频或触发 Bug：
  - 协议与速度档（`[+0x34C]` + `[+0xE8] & 0x0F`）：`UHS-II Range B` / `UHS-II Range A` / `SDR50 (100MHz)` / `SDR25 (50MHz)` / `SDR12 (25MHz)` / `HS (50MHz)` / `DS (25MHz)`；
  - 电流限制档（`([+0xE8] >> 4) & 0x0F`）：`200 mA` / `400 mA` / `600 mA` / `800 mA` / `2.88W`；
  - 时钟分频 `[+0xE4]` 与 CSD `TRAN_SPEED` `[+0x4E]`；
  - 槽 1 缓存模式 `[0x08AB0774 + 0x2C]` 与 Wi-Fi UHS-II 降级引用计数 `[0x08A67050 + 0x06]`。

#### 方案 3（可选）：优化槽 1 UHS-I 模式缓存与 SDR50 失败快速降级
- Hook `0x063CA3AE`（槽 1 `BL SDD_Ioctl`）：
  1. 当 `ioctl == 0x06` (`Sdd_IocCardInit`) 以 `r2 == 0x41` 返回 `0`，且检查到 `[r4, #0x34C] == 0`（已自动回退到 UHS-I）时，将 `[0x08AB0774 + 0x2C]` 由 `0x41` 修正为 `0x21`，消除后续重初始化的 ~85+ ms UHS-II 盲探；
  2. 若某张 UHS-I 卡在首次 `0x21` (SDR50) 初始化失败，可在第二次 `0x21` 重试前将 `[r4, #0x408]` 降为 `3` (SDR25)，避免 4 次整卡断电硬撞。

#### 方案 4（可选实验，默认关闭）：Wi-Fi/BT 共存不降级 UHS-II 开关
- 在菜单提供默认关闭的实验开关；开启时 Hook `0x063E5EF4`（`BL sd_set_uhs_mode`），当 `r1 == 1`（降级 UHS-I）时直接返回 `0`，保持槽 1 UHS-II 卡全速运行（需提示用户可能略微影响 2.4 GHz Wi-Fi 吞吐）。

### 5.3 为什么不建议在 S5 上强行解锁 SDR104（200 MHz）？
- S5 的 `03_program.bin` 中不仅没有 SDR104 CMD6 分支与 CMD19 动态采样相位扫描代码，其时钟表（`0x064A9236`）与固定相位表（`0x064A9370`）最高仅标定到 `0x34`（100 MHz）。
- 在缺少 Venus Engine `pvc03v` 官方 200 MHz SDHI PLL 寄存器与硬件动态 Tuning 手册的情况下强行超频存在严重的 CRC 错误与静默数据损坏风险，**违背安全优先原则，不建议在 S5 上强开 SDR104**。

---

## 六、实机验证记录与 `sd_fix.s5p` 落地验收 `[实机][QEMU]`

### 6.1 实机直读与 `sd_fix.s5p` 热加载实测（DC-S5 V2.90，双槽 64 GB UHS-I SDXC，USB-C DevLink）

1. **Bug #1 与 Bug #3 实机 100% 实锤**：
   - 原始未启用插件状态直读槽 1 `SddHandle @ 0x08AB07A4 -> 0x08AF57C8`：`uhs2[+0x34C] = 0`、`req[+0x408/+0x40C] = (0x4, 0x40)`、**`mode[+0xE8] = 0x04`（SDR50 100 MHz + 200 mA 限流锁定）**、`slot1_cache @ 0x08AB07A0 = 0x41`（UHS-II 盲探错误缓存）。
2. **`sd_fix.s5p`（ABI v3，`4,572 B` / `.bss = 64 B` / `max_stack = 48 B` / `Zero-FPU`）实机验证通过**：
   - 热加载后经 50 ms 延迟任务调用 `SDD_Ioctl(handle, 0x33, 3→2→1, 0)`，**槽 1 与槽 2 双卡均在线无断电升档至 `0x34`（`SDR50 800 mA`）**，槽 1 缓存同步修正为 **`0x21`**；
   - 800 mA 模式下回读 `A:\S5_DK.BIN`（`80,608 B`）耗时 `16.1 ms`，SHA-256 逐字节一致，960×640 菜单 `SD卡加速` 渲染清晰无泄漏；
   - 热卸载后双槽恢复 `0x04`（200 mA）、缓存恢复 `0x41`，4 处 Hook（`0x064BBE6A` / `0x063CA3AE` / `0x063E5EF4` / `0x064335AA`）逐字节恢复原厂指令。
3. **自动化验证**：新增 L2 QEMU 套件 [`tools/test_sdfix_qemu.py`](../../tools/test_sdfix_qemu.py)（直接实跑 `03_program.bin` `0x064BBE66..0x064BBEA2` 原厂机器码及 `0x064335AA` 回放防误重挂守卫，6/6 PASS）并纳入 `allplg`（15/15 插件共载 PASS）。
4. **后续仍待多卡/Wi-Fi 实机对比**：不同品牌 UHS-I/UHS-II V60/V90 卡在 200 mA vs 800 mA 下的连拍清缓存耗时对比，以及开启 Wi-Fi/BT 时槽 1 UHS-II 卡实机切换与实验开关效果。

### 6.2 衍生实锤 Bug #5：Live View 按回放键 ~600 ms 卡顿（`SCR.SD_SPEC4` 误判 UHS-II 断电重挂） `[实机][反汇编]`

1. **现象与毫秒级定位（DC-S5 V2.90 实机追踪）**：
   - 从 Live View 按 `PLAY` 进相册平均耗时 **`~814 ms`**（0 插件纯 Core 实测 `789–803 ms`，7 插件全开 `796–813 ms`，与 Luminol 插件无关），而反向 `PB → LV` 仅 **`~370 ms`**。
   - 追踪模式切换协程 `0x066C0718`（行号状态 `0x08CB0EE0`）与 `Task 0x117` 指令 `0xF0020001`（`0x065DE0EE` → `05_postboot1:0x0726D220`）发现：
     - `+0..+9 ms` 按键入队、`+9..+126 ms` 停 Live View 管线、`+126..+131 ms` 派发 `0xF0020001`；
     - **`+131..+728 ms`（~597 ms，占总耗时 74%）** 全部消耗在 `05_postboot1:0x0726D22E` 调用的 **`0x065D47D4(1)` → `0x063E5E84(1)` → `0x063E5E1A(slot, 2)` → `0x06433560` → `0x06427E60(slot, 2)`**；
     - `+728..+730 ms` 余下回放初始化（`2 ms`）、`+730..+805 ms` 首图解码与 `0x3001` OSD 上屏（`~75 ms`）。
2. **反汇编精确根因**：
   - `0x06427E60(slot, mode=2)` 在检测到当前卡为 UHS-I（`Sdd_IocGetCardMode` 返回 `1 != 2`）后，调用 `Sdd_IocGetCardType`（`SDD_Ioctl[7] @ 0x063C1FF2`）并在 **`0x06427EC4`（`lsls r0, r0, #17`）检查 bit 14（`0x4000` = `card_info[+0x348] & 0x40`）**；
   - 然而 `Sdds_SDInit`（`0x064BBB98` / `0x064BBF7A`）是将 **`SCR[2] bit 2`（`SD_SPEC4 == 1`，SD 4.x/5.x/6.x 规范）** 写入了 `card_info[+0x348] |= 0x40`，并且 `Sdd_IocGetCardType @ 0x063C206C` 在非 UHS-II（`card_info[+0x34C] == 0`）时仅清除了 bit 12（`0x1000`）却**未清 bit 14（`0x4000`）**；
   - 现代几乎所有 **UHS-I V30 / A1 / A2 卡**（如实机槽 1 SanDisk `SN64G`，`SCR = 02 45 84 87`、`OCR[31:24] (+0x31) = 0xC1` 即 **`OCR[29] UHS-II Status = 0`**）均置位 `SD_SPEC4 = 1`，导致每次按回放键都触发误判：**`SDD_PowerOff` 整卡断电（~85 ms）+ `Sdd_IocCardInit(0x41)` UHS-II 握手失败回落 UHS-I（~512 ms）= 白卡 ~600 ms**，且顺带把未 Hook 时槽 1 的 `0x34` 800 mA 状态冲回 `0x04` 200 mA；若槽 2（物理无 UHS-II 引脚）也插入 `SD_SPEC4 = 1` 的 UHS-I 卡，更会被双槽连环重挂拖慢至 ~1.4 s。
3. **修复与实机验收（已合入 `sd_fix.s5p` 默认开启开关 `回放误重挂修复`）**：
   - 在 `0x064335AA`（`BL 0x06427E60`，全固件唯一调用点）挂链式 Hook：当 `mode == 2` 时，对 **Slot 2（`slot == 1`，物理无 UHS-II 引脚）** 及 **Slot 1 上 `OCR[29] == 0`（`[ctx+0x31] & 0x20 == 0`）且 `uhs2_active[+0x34C] == 0` 的非 UHS-II 卡**直接返回 `0` 跳过断电重挂；对真实 UHS-II 卡（`OCR[29] == 1`）与 `mode == 1` 100% 原样放行。
   - **DC-S5 真机 A/B 实测（3 轮连测对比卸载回退）**：
     - 启用 `sd_fix.s5p`：**`224.1 / 218.9 / 204.8 ms`（均值 `215.9 ms`）**，`poweroff = False`，槽 1/2 持续保持 `0x34`（800 mA）与 `C1 = 0x21`；
     - 热卸载回退原厂：**`818.2 / 810.5 ms`（均值 `814.4 ms`）**，`poweroff = True`，槽 1/2 恢复 `0x04`（200 mA）与 `C1 = 0x41`；
     - **净提速 `-598.4 ms`（`3.77×` 提速，比反向 `PB → LV` 的 ~370 ms 更快）**。

---

## 七、关联研究：Boot 期早拉起与通道 4 隔离审计 `[反汇编]`

为评估将 Stage-1 Loader 触发时机从现有 `~2.9–4.7 s`（等待 `ev[1]==1` 或首次按键）前移至 SD 卡挂载完成瞬间的安全性，对 `03_program.bin` 中通道 4（`0x063CA7A6..0x063CA91C`）、`vfs_mount (0x065D3FBA)` 及 `uiTSK`（TID 285）进行了全量反汇编与控制流审计：

1. **通道 4 实际挂载路径与 `vfs_mount` 钩子否决结论（关键红线纠偏）**：
   - 反汇编 `0x063CA7A6..0x063CA828` 证明：通道 4 首先调用 `sus_tsk (0x06535968)` 挂起 `tid=2..289` 全部任务（仅保活 TID 1 `uiTSK001` 与串口任务 TID 8/9），随后经 `0x063CA812`/`0x063CA820` 直接调 `0x065D4084 -> 0x065D3FBA (vfs_mount)`，因 `.data` 中 `*(uint8_t *)0x08AA08C8 == 1` 而直接进入活动挂载实现 **`0x063E5264`**（卸载对应 `0x063E53D0`），并经 `0x063EA55C` 将卷句柄原子写入 `.bss` 表 **`0x08C97CB0`（槽 1）/`0x08C97CB4`（槽 2）**。
   - **严禁在 `0x0646F8DC`/`0x0646FE98` 等任何 `vfs_mount` 调用点植入 Stage-1 永久 NAND 钩子**：
     - 一方面存储层间接调用表 `0x0647026C`/`0x0647066C` 在通道 4 前的可达性未穷举证真，且扩大了存储驱动的永久 NAND 风险面；
     - 另一方面 `vfs_mount` 对写保护（只读）SD 卡会挂载成功但返回非零警告码（如 `0xA008`/`0xA009`），仅判 `ret == 0` 会漏触发；且跨任务写入 `S5BootstrapEnv` 会与 `ldr_get_env()` 懒初始化清零产生竞态。
2. **唯一推荐的零触碰通道 4 方案（仅 `0x06475E62` + 原厂挂载表 `0x08C97CB0`）**：
   - **100% 物理隔离证明**：`0x06475E62`（心跳）、`0x064759C6`（软键）、`0x06642F5C`（物理键）全部运行于 **TID 285（`0x06475DD5`，栈 50 KiB）**；TID 285 创建时为 DORMANT（`tskatr=0`），全 16.67 MB `03_program.bin` 仅有唯一 1 处 `act_tsk` 激活点 `0x063C7DCC`（唯一调用者 `uiTSK001 @ 0x063C8B94`），严格晚于通道 4 门控 `0x063C8A58 -> 0x063CA7A6 -> 0x0686749E -> hw_reboot (0x06878F74)`。通道 4 有效刷写期 **100% 不可达 TID 285**。
   - **零 `vfs_mount` 钩子、单线程边沿检测**：Stage-1 仅在 `0x06475E62` 心跳快路径读取原厂 `.bss` 卷句柄 `*(const volatile uint32_t *)0x08C97CB0`（槽 1）与 `0x08C97CB4`（槽 2），配合 `S5BootstrapEnv` 中的 `last_drv_a`/`last_drv_b` 边沿检测触发 `ldr_try_bootstrap()`——**0 字节改动 SD/VFS 驱动、兼容写保护只读卡、无 `S5_DK.BIN` 时 0 次重复刷盘、开机与热插卡均在 `<= 10 ms` 内自动拉起**；Core 加载后接管 `0x06475E62` 稳态零开销。
   - **Safe-Updater v2.2 联动防护**：已将通道 4 活动底层链 `0x063CA2D6..0x063CA778`、`0x063E374A..0x063EA750`、`0x06554D72..0x06554DA0`、`0x067076D4..0x067076E4` 纳入 Safe-Updater v2.2（52 处受保护区 / `1,995,604 B`）与运行期红线（避让 `sd_fix.s5p` 两处已审计运行期钩子 `0x063CA3AE`、`0x063E5EF4`）。
   - **发布策略**：已随双核 Stage-1 底包（Safe-Updater v2.2 + `s5ldr` + `hostapd_sae`）落地并经 Safe-Updater v2.2 `--strict` 与 QEMU 全量验证。
