# Luminol DevLink — USB-C PTP 零拔卡热加载与实时调试手册

> **定位**：无需拔插 SD 卡、无需重刷 NAND，直接通过原厂 **USB-C `PC (Tether)` (`04DA:2382`)** PTP 通道实现 `.s5p` 插件毫秒级热加载/热重载/热卸载、SD 卡不限大小文件双向流式传输、实时 OSD 截屏、安全只读 DRAM 审计、线程安全 UI 遥控与持久环形日志追踪。  
> **适用对象**：Luminol 插件开发者、实机逆向/内存审计工程师、UI 自动化验证人员。  
> **核心源码**：[`sdk/include/s5_devlink.h`](../../sdk/include/s5_devlink.h)、[`sdk/src/s5_devlink.c`](../../sdk/src/s5_devlink.c)、[`tools/s5_dev.py`](../../tools/s5_dev.py)、[`tools/test_devlink_qemu.py`](../../tools/test_devlink_qemu.py)。

---

## 1. 硬件架构与内存布局

DevLink 完全运行在 SD 卡 Stage-2 核心运行时 `A:\S5_DK.BIN` 内部，**NAND 0 字节改动**，且与官方原厂联机软件（LUMIX Tether）100% 兼容：

| 组件 / 区域 | 地址 / 位置 | 说明 |
| :--- | :--- | :--- |
| **USB PTP 拦截点** | `0x07F6943E`（`09_postboot5.bin`） | 单条 4 字节 Thumb-2 `BL 0x07F81578`（原码 `0xF89BF018`）动态 Hook；所有非 `0x9D01..0x9D0C` 操作码原封不动透传给原厂 `0x07F81578` |
| **256 KiB 暂存区** | `0x071C0000..0x071FFFFF` | 由原 768 KiB `plugin_arena_1` 尾部独立划出的专用 `devlink_stage`（详见 [`registry/s5_v29.json`](../../registry/s5_v29.json)），剩余 3 段插件竞技场合计 `1,012 KiB` RWX |
| **自愈与线程安全心跳** | `0x06475E62`（`uiTSK`） | 挂载在原生 `uiTSK` 主循环 `BL 0x06832C1C`（约 100 Hz，即使菜单空闲零按键也会持续运行）：① 定期自愈异步 DMA 加载的 `09_postboot5.bin` Hook；② 在原生 `uiTSK` 线程内以 `<= 10 ms` 延迟安全消费 `KEY_INJECT`；③ 驱动实机 1 ms `SYSTIM`（`0x08AB6394`）Toast 自动消失 |
| **持久环形日志** | `0x07202040`（`4 KiB`, `"S5LG"`） | 位于热重启保留区，记录热加载/卸载/自愈事件，可通过 `s5_dev.py log --follow` 实时追踪 |
| **实时 OSD 显存** | `0x0DA0A800` (FB0) / `0x0DD0A800` (FB1) | 物理步幅 **`1024 px`（`4096 B/行`）**，可见背屏区域为左上角 **`960×640`**，像素字节序为小端 **`[A, B, G, R]`**（32-bit 字 `0xRRGGBBAA`） |

---

## 2. 环境准备（相机端 & 宿主机）

### 2.1 相机端设置

1. 机身已安装 DevKit Base 底座且 SD 卡根目录部署最新 `A:\S5_DK.BIN`。
2. 打开相机设置菜单：**设置（扳手图标）→ USB → USB 模式 → 选择 `PC (Tether)`**。
3. 使用 USB-C 数据线连接相机与电脑；开机后等待 `09_postboot5.bin` 加载完成（约 1～2 秒），DevLink 会通过 `uiTSK` 心跳自动挂载 Hook（无需手动按任何按键）。

### 2.2 宿主机 Python 依赖

```bash
pip install -r requirements.txt
# 或单独安装 DevLink 所需的两项依赖：
pip install pyusb Pillow
```

- **Linux**：需确保系统已安装 `libusb-1.0`（Debian/Ubuntu：`sudo apt install libusb-1.0-0`）。
- **macOS**：`brew install libusb`。系统的 `ptpcamerad`（图像捕捉）会抢占相机 PTP 接口并自动重启，`s5_dev.py` 遇到 `Access denied` 时会自动结束它并重试。
- **Windows**：如原生驱动未暴露 libusb 接口，可使用 Zadig 为 `04DA:2382` 安装 `WinUSB` 驱动。

### 2.3 Linux 免 `sudo` 配置（udev 规则 & 避免 gvfs 抢占）

默认情况下 Linux 桌面环境的 `gvfs-gphoto2` 可能会自动占用相机 PTP 接口，且非 root 用户无权直接访问 `04DA:2382`。推荐一次性配置如下规则：

```bash
# 1. 创建 udev 规则，赋予 plugdev / 当前会话读写权限
sudo tee /etc/udev/rules.d/99-lumix-s5.rules <<'EOF'
# Panasonic LUMIX DC-S5 USB-C PTP PC (Tether)
SUBSYSTEM=="usb", ATTR{idVendor}=="04da", ATTR{idProduct}=="2382", MODE="0660", GROUP="plugdev", TAG+="uaccess"
EOF

sudo udevadm control --reload-rules
sudo udevadm trigger

# 2. 若桌面环境（GNOME/XFCE 等）自动挂载了相机，先卸载 gvfs 占用：
gio mount -u gphoto2://* 2>/dev/null || true
```

重新插拔 USB-C 后即可直接免 `sudo` 运行 `python3 tools/s5_dev.py ping`。

---

## 3. `tools/s5_dev.py` 命令速查表

所有命令均支持全局参数：`--pid <hex>`（覆盖默认 `0x2382`）、`--timeout <ms>`（默认 `10000`）、`--no-session`（跳过 `OpenSession`）。

### 3.1 连通性与运行状态检查

```bash
# 探测 DevLink 状态、ABI 版本、插件数、活跃 Hook 数、竞技场余量与显存基址
python3 tools/s5_dev.py ping

# 打印完整插件台账（Slot / 文件名 / 状态 / 加载基址 / Payload / BSS / CRC32 / init_rc）
python3 tools/s5_dev.py ledger
```

### 3.2 插件编译、热加载、热重载与热卸载（零拔卡核心工作流）

```bash
# 直接传入 plugins/<name>.c：自动调用 build_devkit.py --mod-only 编译并热推送到相机 RAM
python3 tools/s5_dev.py push plugins/v_patch.c

# 推送已编译好的 .s5p，并同时持久化写入 A:\MODS\<name>（下次冷开机仍生效）
python3 tools/s5_dev.py push out/mods/v_patch.s5p --persist

# 重复执行 push 同名插件 = 原地热重载：
#   1. 先校验新 .s5p 头部与 CRC32（损坏包直接拒收，绝不破坏当前在运行的旧版本）
#   2. 干净卸载旧版（回收全部旧插件 Hook、UI 条目与槽位内存）
#   3. 复用原 load_base（0 字节竞技场泄漏）加载新版并触发 on_register() / on_config_ready()

# 干净热卸载插件（自动摘除该插件全部 Hook、恢复原厂指令字节、注销 UI 并回收尾段内存）
python3 tools/s5_dev.py unload v_patch.s5p
```

> **提示**：
> - 单个 `.s5p` 热加载包上限为 `256 KiB - 32 B`（`262,112 B`），`s5_dev.py push` 会在发送前做本地预检。
> - 若指定 `--persist` 但 SD 卡写入失败（例如未插卡或非 FAT32 8.3 文件名），`s5_dev.py push` 会明确报错并以**非零退出码**返回，避免误判已持久化。

### 3.3 SD 卡不限大小文件双向流式传输（`put` / `get`）

```bash
# 上传任意大小文件到相机 SD 卡（自动按 240 KiB 分块流式写入，自动创建缺失的父目录！）
python3 tools/s5_dev.py put out/01.S5B "A:\BG\01.S5B"
python3 tools/s5_dev.py put focus_48k.wav "A:\SFX\01.WAV"
python3 tools/s5_dev.py put out/S5_DK.BIN "A:\S5_DK.BIN"

# 从相机 SD 卡下载任意大小文件（内部基于 FS_SEEK 分块流式读取，无 256 KiB 上限）
python3 tools/s5_dev.py get "A:\S5_DK.LOG" ./s5_dk.log
python3 tools/s5_dev.py get "A:\BG\01.S5B" ./verify_01.s5b
```

> **FAT32 8.3 铁律**：松下 V2.9 固件在 `<= 32 GB` FAT32 卡上强制执行严格 ASCII 8.3 文件名校验（主名 `<= 8`、扩展名 `<= 3`），否则底层 `FS_OPEN` 返回 `0xA402`。目录名与文件名均须遵守 8.3 规范。

### 3.4 实时 OSD 截屏、UI 遥控、日志追踪与 DRAM 审计

```bash
# 抓取实时 960x640 OSD 显存并解码为 PNG（自动按 1024 步幅与 ABGR 像素序还原 + 裁剪 960x640）
python3 tools/s5_dev.py screen osd_fb0.png
python3 tools/s5_dev.py screen osd_fb1.png --fb 1

# 线程安全注入 UI 遥控按键（通过 uiTSK 100 Hz 心跳在 <=10 ms 内安全执行）
# 支持：open / close / up / down / left / right / center(ok) / set / back(qmenu) / play / disp / dial_l / dial_r
python3 tools/s5_dev.py key open
python3 tools/s5_dev.py key down
python3 tools/s5_dev.py key close

# 远程按原厂实体键（0x9D0C PHYS_KEY，需新版 S5_DK.BIN）：支持 name[:hold_ms] 或 bank:mask[:hold_ms]
# 涵盖：menu/set/center up down left right back/delete play disp q fn1..fn5 iso wb ev/expose
#       half shutter afon rec/movie lvf cdial_l/r fdial_l/r rdial_l/r joy joy_l/r/u/d wifi lens_fn zoom_w/t
python3 tools/s5_dev.py press menu down down set
python3 tools/s5_dev.py press shutter:300 --wait-idle
python3 tools/s5_dev.py press fdial_r fdial_r fdial_l --no-wait --wait-idle
python3 tools/s5_dev.py press --pending        # 查询队列待处理数
python3 tools/s5_dev.py press --flush          # 安全中止并释放当前按住的实体键

# 读取 4 KiB 持久环形日志或统一 SD 诊断日志（--src ring|dk；需先在机身「全局设置 → 配置管理 → 调试日志」开启，否则返回 0x200F）
python3 tools/s5_dev.py log --src ring
python3 tools/s5_dev.py log --follow        # 持续实时追踪环形日志
python3 tools/s5_dev.py log --src dk        # 读取单一统一 A:\S5_DK.LOG（含 Core + UI + 全部插件日志）

# 只读安全 DRAM 审计（支持 0xFF 尾洞空置率审计或导出原始二进制）
python3 tools/s5_dev.py mem 0x079FC000 0x4EB000 --audit-ff
python3 tools/s5_dev.py mem 0x08AB6394 0x10
python3 tools/s5_dev.py mem 0x07100000 0x10000 --out core_dump.bin
```

---

## 4. USB PTP 厂商协议规范（`0x9D01..0x9D0C`）

所有 DevLink 指令均位于非冲突的厂商操作码段 `0x9D01..0x9D0C`（避开标准 PTP `0x10xx` 与松下原厂 `0x91xx..0x98xx`）：

| Opcode | 名称 | 数据方向 | 命令参数 (`p0..p2`) | 载荷 / 响应参数 |
| :--- | :--- | :--- | :--- | :--- |
| `0x9D01` | `PING` | Data-IN | 无 | 64 B `S5DevLinkInfo`（魔数 `"DLNK"`、ABI、插件/Hook/竞技场统计、FB0 信息） |
| `0x9D02` | `LEDGER` | Data-IN | 无 | 完整 `S5PluginLedger` 台账结构体 |
| `0x9D03` | `LOG_READ` | Data-IN | `p0`: `0`=Ring, `1`=统一 `S5_DK.LOG`（`2` 兼容别名） | 受全局「调试日志」开关门控：关闭时返回 `0x200F` (`AccessDenied`)；开启时返回日志字节与 `p0=len` (`p1=seq` 仅 Ring) |
| `0x9D04` | `MEM_READ` | Data-IN | `p0=addr`, `p1=len` (`<= 256 KiB`) | 原始 DRAM 字节；仅放行 `0x06280000..0x0FFFFFFF` 与 `0x86280000..0x8FFFFFFF` |
| `0x9D05` | `PUSH_PLUGIN` | Data-OUT | `p0=flags` (bit0=persist), `p1=total_len` | `[name[32] \| s5p_bytes]`；响应 `p0=status, p1=load_base, p2=slot, p3=init_rc, p4=persisted` |
| `0x9D06` | `UNLOAD_PLUGIN` | Data-OUT | 无 | `[name[32]]`；响应 `p0=0(OK)/1(ERR)` |
| `0x9D07` | `KEY_INJECT` | 无数据 | `p0=S5_UI_KEY_*` (`0x100`=open, `0x101`=close) | 写入原子队列，由 `uiTSK` 心跳安全消费 |
| `0x9D08` | `SCREEN_GRAB` | Data-IN | `p0=byte_off`, `p1=len`, `p2=fb_idx(0/1)` | OSD 显存分块，总长度 `1024 * 640 * 4 = 2,621,440 B` |
| `0x9D09` | `FILE_WRITE` | Data-OUT | `p0=chunk_len`, `p1=stream_flags` | `p1=0` 兼容单次写入；流式标志：`1=OPEN`, `2=CONT`, `4=CLOSE`, `8=MKDIR`。`OPEN` 块载荷为 `[path[64] \| data]`，`CONT`/`CLOSE` 块为 `[data]`；响应 `p0=err, p1=written` |
| `0x9D0A` | `SET_PATH` | Data-OUT | 无 | `[path[64]]`，为后续 `FILE_READ` 设定目标 SD 路径 |
| `0x9D0B` | `FILE_READ` | Data-IN | `p0=offset`, `p1=len` (`<= 256 KiB`) | 基于 `FS_SEEK(fd, offset, 0)` 分块读取；响应 `p0=got_bytes, p1=eof(0/1)` |
| `0x9D0C` | `PHYS_KEY` | 无数据 | `p0=bank(0..2)`, `p1=mask`, `p2=hold_ms`（或控制帧 `p0=0xFF, p1=0, p2=0/1` 查询/安全中止） | 写入 16 项无锁 SPSC 队列，由 `uiTSK` 心跳按实机 1 ms `SYSTIM` 精确计时（20 ms 最小步进、60 ms 按键间隔），基于锁存包 `0x08CA967C` 调用原厂 `0x06642D22(0, pkt)`（拨轮位附带硬件有符号 `int8_t` 步数 `+1/-1`）；响应 `p0=待处理数`；队列满返回 `0x2019` (`DeviceBusy`)，参数非法返回 `0x201D` |

常用 PTP 响应码：`0x2001` (`OK`)、`0x2002` (`GeneralError`)、`0x2005` (`OperationNotSupported`)、`0x2009` (`InvalidObjectHandle / NotFound`)、`0x200C` (`StoreFull / StagingOverflow`)、`0x200F` (`AccessDenied`，调试日志关闭时拦截 `LOG_READ`)、`0x2019` (`DeviceBusy`)、`0x201D` (`InvalidParameter`)。

> **TODO（CPU3 Linux `s5_sae.ko`）**：`linux/s5_sae.c` 的内核 `printk`（仅入 CPU3 Linux `dmesg`，不落 SD 卡）因改动需重刷 `DEVKIT_NET` 底座暂未接入全局开关，计划在下次底座升级时通过 `0x87A00000` SHM 标志位联控。

---

## 5. 安全红线与验证体系

1. **零 MMIO 越界**：`MEM_READ` 严格白名单校验安全 DRAM 范围，拒绝 `0x70000000..0x7FFFFFFF` MMIO、异常向量与回绕地址（返回 `0x201D`）。
2. **禁止写入固件升级包**：`FILE_WRITE` 与 `PUSH_PLUGIN --persist` 强制校验路径必须以 `A:\` 或 `B:\` 开头，拦截 `..` 路径穿越与 `/` 斜杠，且大小写无关拒绝一切 `*.UPD`（如 `MC801E.UPD`）写入。
3. **热重载原子保护**：`PUSH_PLUGIN` 在卸载旧版插件**之前**先校验新包的 `"S5P3"` 头部与 IEEE CRC32，坏包直接返回 `ERR_CRC(3)`，旧插件零受损。
4. **线程安全**：USB PTP 任务绝不直接操作 UI 状态机或调用 `commit_ui()`；按键注入仅通过原子槽投递，由原生 `uiTSK` 心跳在 10 ms 内安全消费。
5. **自动验证门禁**：
   - **Tier 1 主机单测**：`tests/host_mock_test.c`（随 `build_devkit.py` 强制执行），覆盖 Hook 归属隔离、流式多分块 `FILE_WRITE`/`FILE_READ`、MMIO/UPD 防火墙与 `SCREEN_GRAB` 全步幅校验。
   - **Tier 2 Cortex-A7 QEMU 端到端**：`python3 tools/run_qemu_suite.py --tier l2`（包含 [`tools/test_devlink_qemu.py`](../../tools/test_devlink_qemu.py)），在真实编译的 ARMv7 Thumb-2 `S5_DK.BIN` 上验证 `09_postboot5` 自愈 Hook、3 分块热加载/热重载/热卸载 `v_patch.s5p`、心跳线程安全 `KEY_INJECT`、`> 256 KiB` 流式 SD 读写、`1024×640×4` `SCREEN_GRAB` 及 `core_shutdown()` 100% 原厂还原。

---

## 6. Wi-Fi 零重启热运行与实时模块调试（`tools/s5_ssh_dev.py`）

当相机已接入局域网或开启热点并在 Luminol 控制中心 **「网络 → 无线调试」** 中开启 **「调试服务(明文)」**（默认关闭，端口 `2222`，协议详见 [`docs/reference/net-and-bt.md`](../reference/net-and-bt.md)）时，无需 USB 线、无需单独插件也无需反复冷重启相机，可直接通过 [`tools/s5_ssh_dev.py`](../../tools/s5_ssh_dev.py) 完成四类零重启调试（支持环境变量 `S5_SSH_HOST` / `S5_SSH_PASS`）：

### 6.1 Layer 1 — CPU3 Linux 即时 Shell（`c3` / `c3_sh`）

通过 `s5_net` 跨核 ICC 通道在 CPU3 Linux 侧即时执行 `/bin/bash -c`（复用已认证的 `:2222` 会话，不新增端口，15 秒超时自动 `SIGKILL` 返回退出码 `124`）：

```bash
# 查看 CPU3 内核、中断、Wi-Fi 驱动状态与实时统计（0 重启）
python3 tools/s5_ssh_dev.py --host 192.168.1.45 c3 "cat /proc/version; cat /proc/uptime"
python3 tools/s5_ssh_dev.py --host 192.168.1.45 c3 "iwpriv wlan0 get_sta_statistics; dmesg | tail -n 20"
```

### 6.2 Layer 2A — RTOS 插件零重启热推/热重载/热卸载（`mod`）

复用 Core `S5SysSvc` v3 的 `plugin_hot_load()` / `plugin_unload()` / `plugin_get_ledger()`，直接把 `.s5p` 流式推入 RTOS 内存原地热重载（**0 次 SD 卡写入、0 次重启**；因调试服务已内置于 Core，可热重载任意 `.s5p` 插件）：

```bash
# 查看全部已加载插件槽位、基址与 RWX 竞技场占用
python3 tools/s5_ssh_dev.py --host 192.168.1.45 mod list

# 单文件极速编译 (~0.3s) 并直接热推到相机 RAM 生效（不写 SD、不重启）
python3 tools/s5_ssh_dev.py --host 192.168.1.45 mod push lut17 --build

# 从 SD 卡 A:\MODS\ 热重载或安全热卸载插件
python3 tools/s5_ssh_dev.py --host 192.168.1.45 mod reload lut17
python3 tools/s5_ssh_dev.py --host 192.168.1.45 mod unload lut17
```

### 6.3 Layer 2B — RTOS 一次性 C 代码段内存热跑（`hotrun`）

无需写完整插件脚手架，本地 `arm-none-eabi-gcc` 在 ~0.2 秒内将一段 C 代码编译并执行完整 **Gate 3 静态门禁审计**（`max_stack <= 1024 B`、Zero-ARM-BLX、SoftFP、合法 `R_ARM_ABS32` 重定位、CRC32 + `S5_PLG_HDR_FLAG_HOTRUN` 标志），随后通过 Wi-Fi 在相机 RTOS 插件 RWX 竞技场内一次性执行，回传输出文本与退出码，**执行结束立即清零、同步四核 I-Cache 并释放竞技场（0 SD 写入、0 台账残留、0 重启）**：

```bash
# 方式 1：内联 C 代码段（自动注入 ctx, api, hr_str/hr_u32/hr_hex）
python3 tools/s5_ssh_dev.py --host 192.168.1.45 hotrun -c '
    hr_str(ctx, "tick="); hr_u32(ctx, api->tick_ms());
    hr_str(ctx, " arg="); hr_str(ctx, ctx->arg);
    hr_str(ctx, "\n"); return 0;
' --arg "probe1"

# 方式 2：独立 C 文件（导出 int32_t s5_hotrun_main(S5HotRunCtx *ctx)）
python3 tools/s5_ssh_dev.py --host 192.168.1.45 hotrun my_probe.c --arg "test"

# 仅本地编译与 Gate 3 审计（不连接相机）
python3 tools/s5_ssh_dev.py hotrun --compile-only -c 'hr_str(ctx, "ok\n"); return 0;'
```

> **安全边界**：
> - `S5_PLG_HDR_FLAG_HOTRUN` 与常规 `.s5p` 严格互斥：`s5_plugin_hot_load()` / 开机 `LIST.TXT` 拒绝加载带 `FLAG_HOTRUN` 的二进制，`s5_plugin_hot_run()` 亦拒绝执行常规持久化插件。
> - `hotrun` 与 `c3_sh` 均完全受限于已认证的 `netssh` 会话（默认关闭，跨会话失败熔断）；切勿在 `hotrun` 中触碰 `s5_redlines.h` 保护区或 `20_osdover`。

### 6.4 Layer 2C — 实时调用栈回溯与指针内存快照调试器（`trace`）

在实机 μITRON RTOS 上，传统 ARM CP14 硬件断点/观察点（Prefetch/Data Abort）会抢占异常向量并触发看门狗或 Fault-PC 复位；因此 Core 无线调试服务（[`s5_ssh_debug.h`](../../sdk/src/s5_ssh_inc/s5_ssh_debug.h)）采用类似 Frida / DTrace 的**非暂停式 Hook 追踪器**，单次触发即可拉回完整调用链与内存现场：

- **Core 命令语法**：`trace_add <0xADDR> [bl|inline] [bt=0..8] [dump=<src>:<len>[,<src>:<len>]]`
  - 每次命中记录 `{tick_ms, r0..r3, ret, lr, cpu_id, sp}`；
  - 默认开启 **8 层 Thumb-2 `BL`/`BLX` 校验式调用栈回溯**（从 `sp` 向上扫描 512 B，仅保留指向固件代码段且前序指令为 32-bit `BL`/`BLX` 或 16-bit `BLX Rm` 的返回 PC）；
  - 支持最多 **2 路 × 1..32 B** 内存快照（`r0`/`r1`/`r2`/`r3`/`sp`/`0xADDR` 在目标函数执行**前**采集，`ret` 在返回**后**采集，全部经过 `cmd_mem_is_readable()` 白名单校验）。
- **PC 端符号化调试 CLI（[`tools/s5_ssh_dev.py`](../../tools/s5_ssh_dev.py)）**：
  - 自动加载 `registry/s5_v29.json`（及可选 `build/s5_devkit_core.elf` 经 `arm-none-eabi-nm` 导出的符号表）对 `addr`、`lr` 与 `bt` 返回地址进行符号化还原；
  - 当同一事件的 `d0` 与 `d1` 快照等长时，自动计算并打印 `diff:` 行（逐字节偏移、新旧值、XOR 掩码与变更 bit 位）。

```bash
# 在 BL 调用点挂探针：8 层调用栈回溯 + r0/r1 各抓 24 字节快照（如定位 EVF 眼感位）
python3 tools/s5_ssh_dev.py --host 192.168.1.45 trace add 0x06640468 bl --bt 8 --dump r0:24,r1:24

# 读取并符号化（自动输出 bt 符号与 d0/d1 diff），或持续流式监听（单 TCP 长连接）
python3 tools/s5_ssh_dev.py --host 192.168.1.45 trace read --clear
python3 tools/s5_ssh_dev.py --host 192.168.1.45 trace watch --interval 0.25

# 查看当前探针 / 原子卸载全部探针并还原原厂指令
python3 tools/s5_ssh_dev.py --host 192.168.1.45 trace list
python3 tools/s5_ssh_dev.py --host 192.168.1.45 trace del all
```

### 6.5 硬件数据写断点（`hwwp`，CP14 实机已验证 / 后续拆分规划）

虽然传统**暂停式单步 GDB** 会在 μITRON 上打断帧同步 IRQ / 看门狗，但**零售版 DC-S5 的 ARMv7.1 CP14 Monitor-Mode 硬件数据观察点已实机验证完全放行**（在 Data Abort 中用 ~2–5 µs 抓完写入 PC 和调用栈后立刻 `SUBS PC, LR, #8` 恢复，零停机、零重启）。

#### 四类内存/执行调试工具选型

| 调试场景 | 工具 | 原理与优缺点 |
| :--- | :--- | :--- |
| 不知道哪块 RAM 变了 | `s5_ssh_dev.py diff <addr> <len>` | 最多 **16 KiB** 快照对比（`mem_snap`/`mem_diff`），秒找变动偏移 |
| 已知地址，盯它何时变 | `watch_add <addr> [8\|16\|32]` | ~20 ms 轮询，捕捉 `{tick_ms, old -> new}`，无写入者 PC |
| 已知函数/调用点，抓调用链与位差异 | `s5_ssh_dev.py trace add ...` | Hook 命中零延迟抓 **8 层 `bt` + 2×32 B 快照 + XOR bit diff** |
| **已知地址，抓是谁改写了它** | **`hwwp`（规划中，见下方拆分）** | **CP14 硬件观察点精确命中写入 `STR` 指令 PC + `DFAR` + 调用栈** |

#### 零售 DC-S5 实机验证记录（`hotrun` 59 ms，零改红线）

- `DBGDIDR = 0x3515F002`：**ARMv7.1 Debug（`ver=5`），`wrp=4` 个观察点 + `brp=6` 个断点**（原厂未启用）。
- `SCTLR = 0x00C5187D`（`TE=0`, `V=0`）、`VBAR = 0x00000000`、`TTBCR = 0x00000000`；`DBGOSLAR = 0` 成功解除 OS Lock（`DBGOSLSR: 0x0A -> 0x08`）；`DBGDSCR.MDBGen`（bit 15）可写生效（`0x02000002 -> 0x02008002`）。
- 切换 `VBAR` 至 32 B 对齐 RWX ARM32 影子向量表（仅拦截 `DFSR FS[4:0] == 0b00010` Debug Event，其余原样转发 `0x00000010`）+ One-Shot `DBGWCR0 = 0x000001F7`（4 B Store、PL0+PL1、S+NS）：
  - `hits = 1`、`fault_pc == store_pc`、`DFAR == target_va`、`DFSR = 0x00000002`、`DBGDSCRint = 0x0200802A`（`MOE = 0b1010` 同步观察点）、`SPSR = 0x600001F3`（SVC Thumb-2）；
  - Abort 态清 `DBGWCR0 = 0; ISB` 并 `SUBS PC, LR, #8` 放行后原 `STR` 正常写入 `0xCAFEBABE`，恢复 `VBAR = 0` 后整机健康无重启。

#### 工程化实现 5 条约束与后续拆分规划

1. **零红线松动**：全程走 CP15 `VBAR` 影子向量表，**严禁放开或写入 `0x00000000..0x00021000` 红线区**。
2. **One-Shot 优先**：命中后立即清 `DBGWCR.E=0` 放行防死循环；若需持续监控，需额外挂 ARM32 Address-Mismatch 断点（`BT=0b0100`）在下一条指令重武装观察点。
3. **3 核 SMP 同步与关机还原**：`VBAR`/`DBGWVR`/`DBGWCR`/`DBGDSCR` 为每核私有，须借助 [`s5_smp_pool.h`](../../sdk/include/common/s5_smp_pool.h) 覆盖 CPU0/1/2，并在 `S5_DEINIT_UNLOAD` 及 `S5_DEINIT_POWER_OFF` / `dram_sleep` 前 100% 还原 `VBAR = 0`。
4. **Low-VA / High-VA 双别名**：同一 DRAM 变量应同时挂 `DBGWVR0`（`0x0xxxxxxx`）与 `DBGWVR1`（`0x8xxxxxxx`）。
5. **CPU-Only 与 Abort 安全**：CP14 仅拦截 CPU Load/Store（不拦截外设 DMA）；Abort 处理路径必须零锁、零 RTOS API、每核独立静态保存区，并禁止监视处理函数自身 RAM（防递归 Abort）。
6. **下一步拆分规划**：当前 `s5_ssh_core.c` 编译后约 `46.3 KiB`，使 Core 仅剩 `2,368 B` 空余（`259,776 / 262,144 B`）。后续分支计划将 `s5_ssh_core.c` 拆回独立插件 `netssh.s5p`（为 Core 释放 ~46 KiB 空间，并通过轻量 Core 服务复用硬件配对密钥），同时把 3 核 `hwwp` 与后续重型调试能力统一内置进 `netssh.s5p`，对外仍通过 `s5_ssh_dev.py trace wp` 提供一体化体验。
