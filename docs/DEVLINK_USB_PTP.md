# Luminol DevLink — USB-C PTP 零拔卡热加载与实时调试手册

> **定位**：无需拔插 SD 卡、无需重刷 NAND，直接通过原厂 **USB-C `PC (Tether)` (`04DA:2382`)** PTP 通道实现 `.s5p` 插件毫秒级热加载/热重载/热卸载、SD 卡不限大小文件双向流式传输、实时 OSD 截屏、安全只读 DRAM 审计、线程安全 UI 遥控与持久环形日志追踪。  
> **适用对象**：Luminol 插件开发者、实机逆向/内存审计工程师、UI 自动化验证人员。  
> **核心源码**：[`sdk/include/s5_devlink.h`](../sdk/include/s5_devlink.h)、[`sdk/src/s5_devlink.c`](../sdk/src/s5_devlink.c)、[`tools/s5_dev.py`](../tools/s5_dev.py)、[`tools/test_devlink_qemu.py`](../tools/test_devlink_qemu.py)。

---

## 1. 硬件架构与内存布局

DevLink 完全运行在 SD 卡 Stage-2 核心运行时 `A:\S5_DK.BIN` 内部，**NAND 0 字节改动**，且与官方原厂联机软件（LUMIX Tether）100% 兼容：

| 组件 / 区域 | 地址 / 位置 | 说明 |
| :--- | :--- | :--- |
| **USB PTP 拦截点** | `0x07F6943E`（`09_postboot5.bin`） | 单条 4 字节 Thumb-2 `BL 0x07F81578`（原码 `0xF89BF018`）动态 Hook；所有非 `0x9D01..0x9D0C` 操作码原封不动透传给原厂 `0x07F81578` |
| **256 KiB 暂存区** | `0x071C0000..0x071FFFFF` | 由原 768 KiB `plugin_arena_1` 尾部独立划出的专用 `devlink_stage`（详见 [`registry/s5_v29.json`](../registry/s5_v29.json)），剩余 3 段插件竞技场合计 `1,012 KiB` RWX |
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
- **macOS**：`brew install libusb`。系统的 `ptpcamerad`（图像捕捉）会抢占相机 PTP 接口并自动重启，
  `s5_dev.py` 遇到 `Access denied` 时会自动结束它并重试。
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
#   3. 复用原 load_base（0 字节竞技场泄漏）加载新版并触发 s5_plugin_init()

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

# 远程按原厂实体键（0x9D0C PHYS_KEY，需要含此命令的新版 S5_DK.BIN）：name[:按住ms]，按顺序执行
# 支持：menu/set up down left right back play disp q fn1..fn5 iso wb ev half shutter afon rec lvf
#       fdial_l/r rdial_l/r cdial_l/r（拨轮一格） joy joy_l/r/u/d；或 bank:mask[:ms]
python3 tools/s5_dev.py press menu down down set
python3 tools/s5_dev.py press shutter:300          # 半按+全按 300 ms

# 读取 4 KiB 持久环形日志或 SD 诊断日志（--src ring|dk|ui|cave）
python3 tools/s5_dev.py log --src ring
python3 tools/s5_dev.py log --follow        # 持续实时追踪环形日志
python3 tools/s5_dev.py log --src ui

# 只读安全 DRAM 审计（支持 0xFF 尾洞空置率审计或导出原始二进制）
python3 tools/s5_dev.py mem 0x079FC000 0x4EB000 --audit-ff
python3 tools/s5_dev.py mem 0x08AB6394 0x10
python3 tools/s5_dev.py mem 0x07100000 0x10000 --out core_dump.bin
```

---

### 3.5 Agent / 脚本驱动的真机自动化调试闭环

`press`（原厂实体键）+ `screen`（OSD 截屏）+ `mem`（只读 DRAM）+ `get`（取 SD 文件）组成一个**不用人碰相机**的闭环，
适合 AI agent 或脚本做真机实验：操作相机 → 看界面 → 抓内存 → 对比 → 决定下一步。

> **实测环境：** 真机 **DC-S5D**（V2.90 固件）；macOS（Apple Silicon，`brew install libusb` + `pyusb`），相机直连 Mac，
> 使用**苹果原装普通 USB 2.0 USB-C 对 USB-C 线**（充电线即可，不需要雷雳 / USB 3 线），相机 USB 模式 `PC (Tether)`。
> 一次 `press` / `screen` / 64 B `mem` 往返都在百毫秒以内；`get` 实测约 3.7 MiB/s。Windows / Linux 尚未用这套流程实测。

```bash
# 1. 操作：走原厂菜单、按快门（与人手按键走同一条原厂按键处理路径）
python3 tools/s5_dev.py press menu
python3 tools/s5_dev.py press down down set
python3 tools/s5_dev.py press shutter:300
# 2. 观察：截取原厂 OSD（菜单、弹窗、参数）确认相机处在预期状态
python3 tools/s5_dev.py screen /tmp/step.png
# 3. 取证：在每个状态下抓同一段内存，前后对比定位变量（RAM 差分）
python3 tools/s5_dev.py mem 0x08F80C30 0x40 --out /tmp/before.bin
```

**RAM 差分做法：** 对同一组地址区间，在「设置 A / 设置 B / 运行中」等状态各抓 2 份（同状态两份用来排除自己会变的计数器），
只保留「同状态两份相同、不同状态不同」的字节，再回到固件反汇编里找读写这些地址的代码。

**注意事项：**
- 每次 `press` 之后给相机留出反应时间（菜单切换约 1 s，拍照要加上曝光和处理时间），再 `screen` 确认，不要盲按一长串；
- `screen` 只有 OSD 层，没有实时取景画面；
- `mem` 只读，不能写；
- `get` 需要完整的 8.3 路径（DevLink 没有列目录命令）；
- 相机自动关机或重启后 USB 会掉线，可能需要重新插线；
- macOS 的 `ptpcamerad` 会反复抢占接口，`s5_dev.py` 遇到 “Access denied” 会自动结束它并重试。

## 4. USB PTP 厂商协议规范（`0x9D01..0x9D0C`）

所有 DevLink 指令均位于非冲突的厂商操作码段 `0x9D01..0x9D0C`（避开标准 PTP `0x10xx` 与松下原厂 `0x91xx..0x98xx`）：

| Opcode | 名称 | 数据方向 | 命令参数 (`p0..p2`) | 载荷 / 响应参数 |
| :--- | :--- | :--- | :--- | :--- |
| `0x9D01` | `PING` | Data-IN | 无 | 64 B `S5DevLinkInfo`（魔数 `"DLNK"`、ABI、插件/Hook/竞技场统计、FB0 信息） |
| `0x9D02` | `LEDGER` | Data-IN | 无 | 完整 `S5PluginLedger` 台账结构体 |
| `0x9D03` | `LOG_READ` | Data-IN | `p0`: `0`=Ring, `1`=`S5_DK.LOG`, `2`=`S5_UI.LOG`, `3`=`CAVE.LOG` | 日志字节；响应 `p0=len`, (`p1=seq` 仅 Ring) |
| `0x9D04` | `MEM_READ` | Data-IN | `p0=addr`, `p1=len` (`<= 256 KiB`) | 原始 DRAM 字节；仅放行 `0x06280000..0x0FFFFFFF` 与 `0x86280000..0x8FFFFFFF` |
| `0x9D05` | `PUSH_PLUGIN` | Data-OUT | `p0=flags` (bit0=persist), `p1=total_len` | `[name[32] \| s5p_bytes]`；响应 `p0=status, p1=load_base, p2=slot, p3=init_rc, p4=persisted` |
| `0x9D06` | `UNLOAD_PLUGIN` | Data-OUT | 无 | `[name[32]]`；响应 `p0=0(OK)/1(ERR)` |
| `0x9D07` | `KEY_INJECT` | 无数据 | `p0=S5_UI_KEY_*` (`0x100`=open, `0x101`=close) | 写入原子队列，由 `uiTSK` 心跳安全消费 |
| `0x9D08` | `SCREEN_GRAB` | Data-IN | `p0=byte_off`, `p1=len`, `p2=fb_idx(0/1)` | OSD 显存分块，总长度 `1024 * 640 * 4 = 2,621,440 B` |
| `0x9D09` | `FILE_WRITE` | Data-OUT | `p0=chunk_len`, `p1=stream_flags` | `p1=0` 兼容单次写入；流式标志：`1=OPEN`, `2=CONT`, `4=CLOSE`, `8=MKDIR`。`OPEN` 块载荷为 `[path[64] \| data]`，`CONT`/`CLOSE` 块为 `[data]`；响应 `p0=err, p1=written` |
| `0x9D0A` | `SET_PATH` | Data-OUT | 无 | `[path[64]]`，为后续 `FILE_READ` 设定目标 SD 路径 |
| `0x9D0B` | `FILE_READ` | Data-IN | `p0=offset`, `p1=len` (`<= 256 KiB`) | 基于 `FS_SEEK(fd, offset, 0)` 分块读取；响应 `p0=got_bytes, p1=eof(0/1)` |
| `0x9D0C` | `PHYS_KEY` | 无数据 | `p0=bank(0..2)`, `p1=mask`, `p2=hold_ms` | 原厂实体按键远程按下：写入 16 项队列，由 `uiTSK` 心跳每 20 ms 一步，用最后锁存的按键包（`0x08CA967C`）加合成位调用原厂按键消息处理 `0x06642D22(0, pkt)`，产生「按下沿 → 按住 → 松开沿」（拨轮位同时写 1 格步数）；相机空闲时也能生效；响应 `p0=队列中待处理数`，队列满或参数非法返回 `0x201D` |

常用 PTP 响应码：`0x2001` (`OK`)、`0x2002` (`GeneralError`)、`0x2005` (`OperationNotSupported`)、`0x2009` (`InvalidObjectHandle / NotFound`)、`0x200C` (`StoreFull / StagingOverflow`)、`0x201D` (`InvalidParameter`)。

---

## 5. 安全红线与验证体系

1. **零 MMIO 越界**：`MEM_READ` 严格白名单校验安全 DRAM 范围，拒绝 `0x70000000..0x7FFFFFFF` MMIO、异常向量与回绕地址（返回 `0x201D`）。
2. **禁止写入固件升级包**：`FILE_WRITE` 与 `PUSH_PLUGIN --persist` 强制校验路径必须以 `A:\` 或 `B:\` 开头，拦截 `..` 路径穿越与 `/` 斜杠，且大小写无关拒绝一切 `*.UPD`（如 `MC801E.UPD`）写入。
3. **热重载原子保护**：`PUSH_PLUGIN` 在卸载旧版插件**之前**先校验新包的 `"S5P1"` 头部与 IEEE CRC32，坏包直接返回 `ERR_CRC(3)`，旧插件零受损。
4. **线程安全**：USB PTP 任务绝不直接操作 UI 状态机或调用 `commit_ui()`；按键注入仅通过原子槽投递，由原生 `uiTSK` 心跳在 10 ms 内安全消费。
5. **自动验证门禁**：
   - **Tier 1 主机单测**：`tests/host_mock_test.c`（随 `build_devkit.py` 强制执行），覆盖 Hook 归属隔离、流式多分块 `FILE_WRITE`/`FILE_READ`、MMIO/UPD 防火墙与 `SCREEN_GRAB` 全步幅校验。
   - **Tier 2 Cortex-A7 QEMU 端到端**：`python3 tools/run_qemu_suite.py --tier l2`（包含 [`tools/test_devlink_qemu.py`](../tools/test_devlink_qemu.py)），在真实编译的 ARMv7 Thumb-2 `S5_DK.BIN` 上验证 `09_postboot5` 自愈 Hook、3 分块热加载/热重载/热卸载 `v_patch.s5p`、心跳线程安全 `KEY_INJECT`、`> 256 KiB` 流式 SD 读写、`1024×640×4` `SCREEN_GRAB` 及 `core_shutdown()` 100% 原厂还原。
