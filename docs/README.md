# Luminol 文档索引

本目录采用 **Diátaxis 四象限** 组织全部单一真相源（SSOT）文档，按受众与阅读目的分为四类：

- **[用户手册（`user/`）](#一面向相机用户docsuser)**：安装、热更新、救砖与全部内置插件操作
- **[开发指南（`guides/`）](#二开发者任务指南docsguides)**：面向任务的端到端开发与调试教程
- **[权威参考（`reference/`）](#三权威规范与参考docsreference)**：ABI 线格式、内存版图、硬件地址与跨核协议字典
- **[设计复盘（`design/`）](#四架构决策与历史复盘docsdesign)**：历史 RFC、实机基准与踩坑复盘（非现行规范）

> 返回项目首页见 [`README.md`](../README.md)；AI Agent 快速路由见 [`AGENTS.md`](../AGENTS.md)；贡献规范见 [`CONTRIBUTING.md`](../CONTRIBUTING.md)。

---

## 一、面向相机用户（`docs/user/`）

| 文档 | 主题 |
| :--- | :--- |
| [`install-and-rescue.md`](user/install-and-rescue.md) | 新机首刷部署、EEPROM 备份、SD 卡体检、日常热更新与通道 4 离线救砖 |
| [`plugins.md`](user/plugins.md) | 全部内置插件操作说明、`LIST.TXT` 预设模板与 FAQ |
| [`flash-guide.md`](user/flash-guide.md) | `flash.s5p` 闪光灯四合一优化与多品牌机内调参 |

## 二、开发者任务指南（`docs/guides/`）

| 文档 | 主题 |
| :--- | :--- |
| [`plugin-development.md`](guides/plugin-development.md) | 从零编写、编译、静态审计与部署 `S5P3` ABI v3 插件 |
| [`core-engineering.md`](guides/core-engineering.md) | Core 运行时、15 条硬件铁律、OpenVG/FDL/休眠生命周期与 16 条踩坑录 |
| [`photo-pipeline.md`](guides/photo-pipeline.md) | Still DAG 串行化、CDU 8 槽 LRU、Live View LUT 与 3 核 SMP 照片插件 SDK |
| [`devlink-debugging.md`](guides/devlink-debugging.md) | USB-C PTP（`04DA:2382`）免拔卡热加载、截屏与 `s5_dev.py` 调试手册 |
| [`testing-and-qemu.md`](guides/testing-and-qemu.md) · [`qemu/README.md`](../qemu/README.md) | L0–L3 验证金字塔、16 套 L2 QEMU 套件与 L3 `pvc03v` 全启动链模型 |
| [`ai-code-review.md`](guides/ai-code-review.md) | 全代码提交与新增模块的强制 AI Code Review 流程、ABI v3 安全清单、零容忍准入标准与 Review Prompt |

## 三、权威规范与参考（`docs/reference/`）

| 文档 | 主题 |
| :--- | :--- |
| [`abi-v3.md`](reference/abi-v3.md) | `S5DK` / `S5P3` 二进制头、11 域 Service Registry、错误码与内置插件规格 |
| [`memory-map.md`](reference/memory-map.md) | 权威内存版图 SSOT（对应 [`sdk/include/s5_memmap.h`](../sdk/include/s5_memmap.h) 与 [`registry/s5_v29.json`](../registry/s5_v29.json)） |
| [`hardware-and-fw.md`](reference/hardware-and-fw.md) | DC-S5 SoC、MMU、MMIO、UPD-v2 48 分区与已核验固件符号字典 |
| [`net-and-bt.md`](reference/net-and-bt.md) | CPU0–2 ↔ CPU3 `s5_net` / `s5_bt` / `s5netd` 跨核网络、蓝牙与 Wi-Fi AP 规范 |
| [`safe-updater/README.md`](../safe-updater/README.md) · [`safe-updater/docs/SPEC.md`](../safe-updater/docs/SPEC.md) | Safe-Updater v2.1 23 硬锁分区与 48 核心保护区规范 |

## 四、架构决策与历史复盘（`docs/design/`）

| 文档 | 主题 |
| :--- | :--- |
| [`v3-architecture-rfc.md`](design/v3-architecture-rfc.md) | Luminol v3 运行时重构 RFC 与 M0–M5 实机启动加速基准（`1,258 ms → 106 ms`） |
| [`vpatch-pitfalls.md`](design/vpatch-pitfalls.md) | 6K Open Gate 与 400M ALL-I 视频解锁实机踩坑复盘 |
| [`sd-driver-speed-analysis.md`](design/sd-driver-speed-analysis.md) | DC-S5 原生 SDD 驱动深度逆向、UHS-I 200 mA 限流 Bug 与加速方案研究 |
| [`dfd-focus-map.md`](design/dfd-focus-map.md) | DC-S5 DFD 深度码图只读定位、23×15 格式、相对深度标定与 `dofhud.s5p` 焦点图实现；含视频模式限制摘要 |
| [`dofhud-technical.md`](design/dofhud-technical.md) | `dofhud.s5p` 完整技术路线、全部参数（地址/码值/景深/渲染/性能）、验证矩阵与视频模式实测限制 |
| [`dfdlog.md`](design/dfdlog.md) | `dfdlog.s5p` 外场采集：**调试工具，普通用户请勿开启**；记录格式、采样与落盘时序、SD 文件布局与 PC 解码 |
| [`dfd-video-mode-research.md`](design/dfd-video-mode-research.md) | 视频模式焦点图研究：0.06–0.17 次/秒更新率、门控/事件时间线实测，缓存修复与 DFD 抽动悖论 |

## 五、AI Agent 局部规则与贡献指南

- [`AGENTS.md`](../AGENTS.md) — 根级简报与按需路由
- [`core/AGENTS.md`](../core/AGENTS.md) · [`plugins/AGENTS.md`](../plugins/AGENTS.md) · [`tools/AGENTS.md`](../tools/AGENTS.md) · [`linux/AGENTS.md`](../linux/AGENTS.md) — 各子目录约束
- [`CONTRIBUTING.md`](../CONTRIBUTING.md) — PR 边界、资产卫生、UI 规范与自测清单
