# Luminol — 松下 LUMIX DC-S5 扩展固件与热插拔插件套件

**Luminol** 是为 **Panasonic LUMIX DC-S5（含 DC-S5D，官方固件 V2.90）** 打造的模块化扩展固件套件。你只需刷入一次轻量级防变砖底座，之后所有功能都运行在 **SD 卡上的独立插件** 中——日常增删功能或升级无需再次刷机，**拔掉 SD 卡立即 100% 回到原厂系统**。

---

## 核心功能亮点

| 功能模块 | 带来的机身体验 | 默认状态 |
| :--- | :--- | :---: |
| **实时 3D LUT 直出与监看 (`lut17`)** | 直接放置 `.S5L` / `.VLT` / `.CUB`（exFAT 支持 `.CUBE`）于 `LUT\` 目录（免手动烘焙与 `LIST.TXT`），支持 **17³ / 33³ 机内直出 JPEG**（`pri=222` 3 核 SMP + 交错 NEON + 黑白单通道快路径 + 64B 条带缓存，24MP 实测 ~450 ms/张）、实时取景同步预览、按 LUT 标注的照片风格自动筛选与生效（`生效格调` → 匹配当前格调）的取景快捷选择器、EXIF 写入与复古石英日期水印 | 默认开启 |
| **视频规格与时长解锁 (v_patch)** | 解除 30 分钟录制时长限制，并在保留全部原厂模式的基础上，于 MOV 格式新增解锁以下 10-bit 拍摄规格：6K Open Gate（3:2 片门全开） 23.98p（200M）、5.9K 29.97p / 25p / 23.98p、4K / C4K / 4K 变形（4:3）400M ALL-I（29.97p / 23.98p，4:2:2）、1080p 200M ALL-I（59.94p / 29.97p / 23.98p，4:2:2），以及 C4K / 4K 变形 59.94p / 50p 200M 与 4K 变形 29.97p / 23.98p 150M（4:2:2）。码率提升：5.9K 默认原厂 200M，可在菜单中手动将 5.9K 29.97p 提至 250M / 265M、5.9K 25p 提至 210M（5.9K 23.98p 与 6K Open Gate 保持原厂 200M） | 默认开启 |
| **自定义机身提示音与对焦静音 (`sfx`)** | 管理全部 28 个机身提示音槽位：一键安全关闭对焦音，或放自定义 48 kHz `.WAV` 替换开关机/菜单提示音（接入 16 MiB 官方动态 DRAM 堆，设置断电持久保存） | 可选开启 |
| **闪光灯四合一优化 (`flash`)** | 缩短外接闪光灯 TTL 快门时滞、解除挂灯 60fps 锁频（支持 120Hz）、修复 M 档机械高速连拍锁速、支持 Fn2 环境光实时预览与机内曝光参数调校（详见 [`FLASH_PLUGIN_GUIDE.md`](docs/FLASH_PLUGIN_GUIDE.md)） | 可选开启 |
| **官方菜单自定义壁纸 (`menu_bg`)** | 为官方松下深色菜单注入 `960×640` 自定义壁纸（[`tools/make_bg.py`](tools/make_bg.py) 转换 `.S5B` 放入 `BG\`），支持半透明磨砂斑马纹条目、NEON 极速混合与 LiveView 零功耗自动停用 | 可选开启 |
| **硬件波形图与矢量示波器 (`wfm`)** | 直驱 Venus Engine 内置硬件示波器（`AVIO_SetWfm`，零 CPU 像素开销），支持亮度波形图 / 矢量示波器、小/中/大尺寸、硬件透明度调节（100%/75%/50%）、四角停靠、LCD/EVF 圆形自适应、拍照/菜单/回放自动避让与可选 OpenVG 外部 IRE/十字刻度边框 | 可选开启 |
| **录制监控 HUD / 手动双原生 ISO (`cinhud` / `dualiso`)** | 两个轻量级实用插件：`cinhud` 提供录制红框、多画幅辅助线（含 3:2 Open Gate 自适应）与**顶部状态栏**（默认顶部，可选底部；含 NTC 温度 / 高温告警 / 10h+ 计时 / 拍照待机休眠省电）；`dualiso` 允许在机内基于 32-bit 原子 CAS 手动锁定双原生 ISO 档位 | 可选开启 |
| **SpektraFilm 物理胶片模拟 (`spktr`) [Beta]** | 81 波长全光谱物理胶片/放大机/相纸/扫描仪引擎（20 款胶卷 × 8 款相纸、CAM16-UCS 色域压缩、乳剂散射/光晕/3×3 颗粒/USM/柔光镜、10-bit HLG `.HSP` 管线、9³ 实时监看、JSON 配方库与未开启 V-Log 提醒）；接入 CoreApi 照片处理管线，与 `lut17` 互斥，需配合 [`tools/pack_spektra.py`](tools/pack_spektra.py) 生成的 `A:\SPK\` 资产包使用 | 可选开启（Beta） |
| **LUMIX Lab 官方 App 兼容 (`lumixlab`)** | 零修改原版官方 LUMIX Lab App（v3.1.0），在零改写 EEPROM 前提下提供 BLE 蓝牙配对、USB-C 有线与独立 Wi-Fi 热点（内置自签名 TLS 1.2 HTTPS `:443`）直连：支持图库缩略图/原图与视频传输、远程照片格调控制，以及 LUT 双向传输直写 `A:\LUT\` 并联动 `lut17` 实时刷新（需配合 `S5___V29_DEVKIT_NET.bin`） | 可选开启 |
| **无线网络调试 (`netssh`)** | 复用 CPU3 Linux `s5netd` 跨核网络/蓝牙桥接，提供 S5Wire v2.0 局域网/热点高速文件传输、插件远程热部署、内存/日志诊断与安全冷重启（搭配 [`tools/s5_ssh_dev.py`](tools/s5_ssh_dev.py)，需配合 `S5___V29_DEVKIT_NET.bin`） | 可选开启 |
| **关机快门帘关闭 (`shutoff`)** | 提供一次性关机后关闭快门帘选项供更换镜头使用，在低电量下为保护硬件不会关闭快门帘 | 可选开启 |
| **LidarEye (`lidareye`) [不稳定测试版]** | 绕过 `09_postboot5` 中 S5D 专属 USB-C PTP 对焦门禁（`0x03010031/32`），并可选在零修改 `eep_fix` 前提下将 USB/PTP 型号伪装为 `DC-S5D`，让老 S5 支持 DJI LiDAR 激光对焦并实时显示指令遥测（当前仅通过 QEMU 仿真验证，尚未完成实机联调） | 可选开启（不稳定测试版） |
| **原生风格中文菜单 (`Luminol`)** | 直接在机身 **「设置（扳手）→ 其他 → `Luminol`」** 打开全中文控制面板，复用相机原生矢量字库，支持拨轮、摇杆与按键完整操控 | 内置 |
| **安全可逆的热插拔体验** | 底座仅刷一次；更换或更新 SD 卡插件后**正常开关机即热生效（免拔电池）**；内置异常重启自动熔断与离线救砖兜底 | 内置 |

---

## 相机用户快速上手

### 1. 适用机型与准备
- **适用设备**：Panasonic LUMIX DC-S5 / DC-S5D（官方 V2.90 固件）。
- **必备物品**：满电原厂电池（电量 `>= 80%`）、SD 卡（FAT32 或 exFAT）、USB 数据线（仅首次解锁底座需要一次）。

### 2. 新机首次安装（仅需一次）
首次从官方 V2.90 安装底座固件前，工具会强制先备份你的 **机身唯一出厂校准数据（EEPROM）**，并通过安全校验与纯内存解锁引导你从相机官方菜单完成刷入。

👉 **完整图文步骤、备份命令与应急救砖请直接阅读：[`新机部署与应急救砖指南`](docs/NEW_CAMERA_DEPLOY_GUIDE.md)**

### 3. 日常使用、开关插件与热更新
- **打开菜单**：插好配完的 SD 卡开机，进入 **MENU → 设置（扳手图标）→ 其他 → `Luminol`**。
- **导入自定义 LUT / 提示音**：
  - 将电脑上的 `.cube` 滤镜用 [`tools/bake_s5l.py`](tools/bake_s5l.py) 转换为短文件名 `.S5L`（如 `001.S5L`）放入 SD 卡 `LUT\` 目录即可在机内选用；
  - 开启 `sfx` 后可将 16-bit `.WAV` 命名为 `00.WAV`～`27.WAV` 放入 SD 卡 `SFX\` 目录自定义对应提示音。
- **开关或排序插件**：编辑 SD 卡中的 `MODS\LIST.TXT`，每行写一个想启用的插件文件名（加 `#` 注释即可停用，上下调换顺序即可改变菜单排序）。
- **一键热更新 SD 卡**：后续升级新版本无需再刷机身固件，直接同步 SD 卡后正常开关机即可生效（不覆盖你的照片、LUT 与 KV 配置）：
  ```bash
  # 默认同步 S5_DK.BIN 与全部插件并保留现有 LIST.TXT（如需启用提示音可追加 --enable-sfx）
  python3 tools/deploy_sd.py sync-mods --target /path/to/sd_card
  ```
- **一键恢复原厂**：
  - 临时恢复：直接拔掉含插件的 SD 卡（或重命名 `S5_DK.BIN`），重启即 100% 原厂；
  - 彻底刷回官方 V2.90：底座刷完后机身显示 `Ver.2.0`，直接把官方 `S5___V29.bin` 放入 SD 卡按常规菜单更新即可一键刷回。

---

## 安全保护与两条使用须知

Luminol 在 PC 端与相机机内均内置了 **Safe-Updater 防变砖硬门禁**，严格锁定引导链、外部充电芯片与全部出厂校准分区，同时完整保留相机底层的离线救砖通道（详见 [`safe-updater/README.md`](safe-updater/README.md)）。

使用前请牢记两条铁律：
1. **保持 SD 卡短文件名与卡槽 1 根目录简洁**：相机对 `<= 32 GB` 的 FAT32 存储卡仅支持传统 8.3 短文件名（主名 `<= 8` 字符、后缀 `<= 3` 字符、仅英文数字与下划线，如 `S5_DK.BIN`、`MY_LUT.S5L`）；刷写 `S5___V30.BIN` 时请保持卡槽 1 根目录干净（建议 `<= 16` 项且清理 macOS `._*` 隐藏文件），避免原厂更新器扫描不到固件包。
2. **严禁放入 `MC801e.upd`**：切勿在任何 SD 卡根目录放置名为 `MC801e.upd` 的文件；通道 4 离线救砖仅使用 `MC801.upd` 且必须使用满电原厂电池。

---

## 面向开发者与 AI Agent

如果你想编写自定义 `.s5p` 插件、修改核心运行时与 UI 框架、运行本地 QEMU 虚拟相机测试，或查阅 DC-S5 硬件/固件底层逆向资料，请移步开发者文档体系（采用单一权威源架构，**按需只读对应 1 篇**）：

- **🚀 开发者与 AI Agent 统一入口（推荐先读）**：[`AGENTS.md`](AGENTS.md) — 仓库目录、三层架构、内存简表、8 条红线、构建与测试门禁命令
- **🤝 贡献者指南与 PR 规范**：[`CONTRIBUTING.md`](CONTRIBUTING.md) — 硬件安全准则、代码与 PR 规范、UI 美观度与易用性、内存防泄漏与 L0–L3 自测清单
- **🔌 写一个新插件（新手实战）**：[`docs/PLUGIN_LIFECYCLE_GUIDE.md`](docs/PLUGIN_LIFECYCLE_GUIDE.md) — 零字体依赖编译环境、插件完整模板、UI/弹窗/KV API、SD 目录与错误码
- **⚡ USB-C PTP 零拔卡热加载与实时调试（DevLink）**：[`docs/DEVLINK_USB_PTP.md`](docs/DEVLINK_USB_PTP.md) — `PC (Tether)` 联机配置、Linux udev 免 `sudo` 规则、`s5_dev.py` 命令速查与 `0x9D01..0x9D0B` 协议规范
- **🌐 跨核网络、蓝牙与 Wi-Fi AP 桥接（`s5_net` / `s5_bt` / `s5netd`）**：[`docs/NET_SSH_ARCHITECTURE_AND_SECURITY.md`](docs/NET_SSH_ARCHITECTURE_AND_SECURITY.md) — CPU0–2 RTOS ↔ CPU3 Linux ICC/SHM 零拷贝网络层、MT6630 直通蓝牙 HCI、独立 Wi-Fi AP 控制与 Wire v2.0 无线调试架构
- **🛠️ 核心工程、铁律与领域剧本**：[`docs/DEVKIT_ENGINEERING_GUIDE.md`](docs/DEVKIT_ENGINEERING_GUIDE.md) — 权威内存地图、15 条硬件铁律、Hook/OpenVG/FDL/休眠与关机生命周期、视频/LUT/CDU/NEON 实战与 16 条历史踩坑录
- **📸 照片处理管线与公共 SDK 指南**：[`docs/PHOTO_PIPELINE_GUIDE.md`](docs/PHOTO_PIPELINE_GUIDE.md) — Still DAG 串行化、CDU 8 槽 LRU 精确一次切片、Live View/回放 AVIO 状态机与 3 核 SMP 零开销 SDK 规范
- **🎬 6K Open Gate 与 400M ALL-I 视频解锁踩坑总录**：[`docs/VPATCH_OPENGATE_PITFALLS.md`](docs/VPATCH_OPENGATE_PITFALLS.md) — 原地直接写内存架构、6 大实机踩坑根因、4K ALL-I vs 6K HEVC 编码器/VCL 池对比与开发红线
- **📐 ABI 线格式与系统接口参考**：[`FIRMWARE_FEATURES.md`](FIRMWARE_FEATURES.md) — `S5DK`/`S5P1` 二进制头、`S5CoreApi` 全量 vtable、状态/错误码与内置插件规格
- **🧪 自动化测试与双层 QEMU 仿真**：[`docs/TESTING_AND_QEMU_GUIDE.md`](docs/TESTING_AND_QEMU_GUIDE.md) · [`qemu/README.md`](qemu/README.md) — L0–L3 验证金字塔、17 大 QEMU 套件与 `pvc03v` 全启动链模型
- **🔬 硬件架构与原生固件符号字典**：[`docs/S5_HARDWARE_AND_FIRMWARE_ARCH.md`](docs/S5_HARDWARE_AND_FIRMWARE_ARCH.md) — SoC、MMU、MMIO、UPD-v2 48 分区、启动链与已核验固件地址
- **🛡️ 防变砖安全规范（Safe-Updater v2.1）**：[`safe-updater/docs/SPEC.md`](safe-updater/docs/SPEC.md) — 23 硬锁分区、48 核心保护区与机内硬门禁实现细节

---

> **免责声明**：本项目仅供个人学习、硬件研究与合法设备定制。尽管内置多层静态审计、机内硬门禁与离线救砖通道，刷写固件仍存在固有风险，请务必使用满电原厂电池并在操作前完成 EEPROM 备份。
