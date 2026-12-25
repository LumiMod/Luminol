<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/luminol-logo-dark.png">
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/luminol-logo.png">
  <img src="docs/assets/luminol-logo.png" alt="Luminol — Much Better LUMIX S5" width="560">
</picture>

<br>

为 **Panasonic LUMIX DC-S5(D)** 打造的功能增强套件<br>
仅需一次刷入底座固件，免刷机SD卡插件加载

[![License](https://img.shields.io/github/license/LumiMod/Luminol?style=flat-square)](LICENSE)
![Target](https://img.shields.io/badge/target-DC--S5%20%2F%20S5D%20V2.90-2b3137?style=flat-square)

[特性](#特性) · [下载与安装](#下载与安装) · [日常使用](#日常使用) · [从源码构建](#从源码构建) · [文档](#文档) · [许可证](#许可证)

</div>

## 特性

- **插件驱动的功能增强**
  - **实时 3D LUT 直出与监看（`lut17` / `spktr`）**：SD 卡直读 `.S5L` / `.VLT` / `.CUB`，支持 17³ / 33³ 机内直出 JPEG、取景实时预览、EXIF 写入与复古日期水印；另提供 Beta 级全光谱物理胶片引擎 `spktr`。
  - **视频规格、时长与 0% 降噪解锁（`v_patch`）**：解除 30 分钟录制上限，解锁 MOV 6K Open Gate 23.98p（200M）、5.9K（200M / 可选 250M / 265M）、4K / C4K / 4:3 变形 400M ALL-I 与 1080p 200M ALL-I 等 10-bit 规格；另提供可选的 0% 视频 NR/锐化开关（开机应用、重启生效）。
  - **LUMIX Lab 兼容与无线调试（`lumixlab` / Core 内置无线调试）**：内置零开销 CPU3 跨核桥接，直接连接原版官方 LUMIX Lab App（BLE 配对、USB-C 有线与独立 Wi-Fi 热点传图/传 LUT）与无线调试。
  - **蓝牙 GPS 定位与时间同步（`geotag`）**：配合开源 iOS 客户端 **[Luminol-iOS](https://github.com/LumiMod/Luminol-iOS)**，开机后台自动重连，实时为 JPEG 与 RAW 照片写入地理坐标并自动校准机身时间与时区；全程不开启相机 Wi-Fi，支持取景界面状态指示。详见[`使用说明`](docs/user/plugins.md#19-超低功耗蓝牙-gps-同步--geotags5p可选)。
  - **机内实况照片（`liveph`）**：把 3 秒短视频直接合成为 Apple Live Photo（HEIC / JPG）或 Android Motion Photo，首帧由相机硬件解码得到（无需回放选帧）；iOS / 安卓可分别选择 HEIC / JPG，拍完自动合成或稍后批量合成，并保留 HSP → HEIF、RW2 → S5M2 等格式转换。详见[`使用说明`](docs/user/plugins.md#20-机内实况照片--livephs5p可选)。
  - **更多实用插件**：涵括闪光灯四合一优化（`flash`，缩短 TTL 时滞、解除 60fps 锁频、修复 M 档连拍锁速）、28 槽提示音静音/自定义（`sfx`）、硬件波形图/矢量示波器（`wfm`）、录制红框与温度 HUD（`cinhud`）、双原生 ISO 手动锁定（`dualiso`）、菜单壁纸（`menu_bg`）、关机快门帘保护（`shutoff`）与纯内存 27 国语言解锁（`cn_lang`）等
  - **延时摄影自定义曝光** (`timelaps`)：DC-S5 V2.90 在 A 档和自动 ISO 下可选 ISO 优先或快门优先，并可设参数范围和切换条件。参见[使用说明](docs/user/plugins.md#18-延时摄影自定义曝光)。
- **SD 卡与插件热插拔**：可以按 `LIST.TXT` 自由开关与排序插件，连续异常重启自动熔断退回原厂。
- **多层防变砖安全体系**：内置安全更新器，仅改动极少数非关键分区并保留全部官方校准保活与离线救砖链路。
- **开源免费**，以 [MIT 协议](LICENSE) 发布。

*全部内置插件的功能明细、参数说明与 `LIST.TXT` 预设模板见 [`docs/user/plugins.md`](docs/user/plugins.md)。*

## 下载与安装

从 [GitHub Releases](https://github.com/LumiMod/Luminol/releases/latest) 获取最新发行包，按需求选择对应版本：

| 发行产物 | 适用场景 | 说明 |
| :--- | :--- | :--- |
| **统一底座固件**（`S5___V29_DEVKIT_NET.bin`） | 所有用户（唯一底座） | 仅改动 `[03] program` 与 `[30] rootfs1`（46/48 分区与官方 0 字节差异）；涵盖全部摄影/视频及 `lumixlab`/`netssh` 无线能力，未开启网络开关时严格零开销。 |
| **SD 卡运行时包**（`S5_DK.BIN` + `MODS/`） | 已刷过底座后的日常更新 | 直接同步至 SD 卡即可升级核心与全部 `.s5p` 插件，**无需再刷机身固件**。 |

**首次刷入（仅需一次）**

新机从官方 V2.90 首次刷入底座前，部署工具会强制先备份你的 **机身唯一出厂校准（EEPROM）**，再经安全校验与纯内存解锁由官方菜单完成刷写。请使用电量 `>= 80%` 的原厂电池，完整分步指南与应急救砖见 [`docs/user/install-and-rescue.md`](docs/user/install-and-rescue.md)。

**千万注意：**
1. **严禁放置 `MC801e.upd`**：切勿在任何 SD 卡根目录创建或保留名为 `MC801e.upd` 的文件（会跳过出厂校准保护）；通道 4 盲刷救砖仅使用 `MC801.upd`。
2. **FAT32 8.3 短文件名**：`<= 32 GB` 的 FAT32 卡须遵守纯 ASCII 8.3 短文件名（主名 `<= 8`、后缀 `<= 3`）；刷机时保持卡槽 1 根目录简洁并清理 `._*` 隐藏文件。

**退回原厂**

- **临时恢复**：直接拔掉含插件的 SD 卡（或重命名 `S5_DK.BIN`），重启退回原厂。
- **彻底刷回官方 V2.90**：底座刷完后机身显示 `Ver.2.0`，将官方 `S5___V29.bin` 放入 SD 卡按常规菜单更新即可一键刷回。

## 日常使用

**呼出菜单与开关插件。** 插卡开机进入 **MENU → 设置（扳手图标）→ 其他 → `Luminol`**；编辑 `A:\MODS\LIST.TXT`（每行一个 `.s5p`，加 `#` 注释停用，上下调序改优先级）。

**一键热更新 SD 卡。** 保留照片、LUT 与全部机内配置，写后自动校验：

```bash
python3 tools/deploy_sd.py sync-mods --target /path/to/sd_card
```

**导入自定义 LUT 与免拔卡调试。** 使用 [`tools/bake_s5l.py`](tools/bake_s5l.py) 将 `.cube` 转换为短文件名 `.S5L` 放入 `A:\LUT\`；开发或高频调试时可通过 USB-C `PC (Tether)` 模式运行 [`tools/s5_dev.py`](tools/s5_dev.py) 热推送插件与截屏（详见 [`docs/guides/devlink-debugging.md`](docs/guides/devlink-debugging.md)）。

## 从源码构建

需要 `arm-none-eabi-gcc`、`gcc`、Python 3（`capstone` / `pyelftools` / `pillow` / `numpy`）、Node.js、`squashfs-tools`（Linux / Windows WSL2，用于打包统一 NET 底座 `[30] rootfs1`；纯 RTOS 仿真可加 `--no-net` 跳过），以及用于本地仿真的 QEMU（可选，构建脚本见 [`qemu/README.md`](qemu/README.md)）。

```bash
python3 tools/doctor.py                                    # 自检
python3 tools/build_devkit.py --mod-only --all-tests       # 构建 S5_DK.BIN + 全部 .s5p + 测试
python3 tools/build_devkit.py --official <S5___V29.bin>    # 基于官方 V2.90 构建统一安全底座 S5___V29_DEVKIT_NET.bin
```

构建前与提 PR 前，请先阅读 [`AGENTS.md`](AGENTS.md) 和 [`CONTRIBUTING.md`](CONTRIBUTING.md)。**所有代码提交与新增模块在合入或上实机前，均须按 [`docs/guides/ai-code-review.md`](docs/guides/ai-code-review.md) 完成 AI Code Review，并解决审阅报出的全部非「设计如此」问题**（确属设计如此的条目须在 PR 描述或代码注释中给出明确依据）。

## 文档
全部专题文档见 [`docs/README.md`](docs/README.md)：
- **相机用户**：[`新机安装与救砖`](docs/user/install-and-rescue.md) · [`内置插件手册`](docs/user/plugins.md) · [`闪光灯指南`](docs/user/flash-guide.md)
- **插件与核心开发**：[`插件开发指南`](docs/guides/plugin-development.md) · [`ABI v3 规范`](docs/reference/abi-v3.md) · [`权威内存版图`](docs/reference/memory-map.md) · [`核心工程手册`](docs/guides/core-engineering.md)
- **AI Agent 与贡献者**：[`AGENTS.md`](AGENTS.md)（含 [`core/`](core/AGENTS.md) · [`plugins/`](plugins/AGENTS.md) · [`tools/`](tools/AGENTS.md) · [`linux/`](linux/AGENTS.md) 局部规则）· [`AI Code Review 指南`](docs/guides/ai-code-review.md) · [`CONTRIBUTING.md`](CONTRIBUTING.md)

## 反馈与支持

问题反馈、机型兼容报告与功能建议请提交至 [GitHub Issues](https://github.com/LumiMod/Luminol/issues)。

## 许可证

Luminol 以 [MIT 协议](LICENSE) 发布。

> **免责声明**：本项目仅供个人学习、硬件研究与合法设备定制。刷写固件始终存在固有风险，请务必使用满电原厂电池并在首次刷入前完成 EEPROM 备份。
