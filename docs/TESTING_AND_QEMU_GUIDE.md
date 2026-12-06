# 测试工作流与双层 QEMU 仿真指南（L0 ～ L3）

> **定位（唯一权威来源）**：`Luminol` 全链路自动化验证（L0 `doctor` / `check_docs`、L1 Host 单测、L2 快速 HLE 17 套件、L3 `pvc03v` 全启动链与 `deploy`）及失败自动取证手册。
> **文档路由**：总览见 [`README.md`](../README.md)，AI Agent 速查见 [`AGENTS.md`](../AGENTS.md)，`pvc03v` 硬件模型构建与 VNC 交互见 [`qemu/README.md`](../qemu/README.md)。

---

## 一、四层测试金字塔

本仓库采用 **4 层互补验证体系**，把秒级静态预检、Host 逻辑回归、快速 Cortex-A7 HLE 仿真与完整硬件级冷启动仿真串联为同一套原生工作流：

```mermaid
flowchart TB
    L0["L0 极速预检 (< 1s)<br/>tools/doctor.py + tools/check_docs.py<br/>工具链 / QEMU 能力 / 256 KiB MOD_CODE 余量 / 原生 FDL 零字体依赖 / 8.3 / 文档防漂移"]
    L1["L1 Host 原生单测 (< 1s)<br/>tests/host_mock_test.c (Gate 2)<br/>19/19 链式 Hook / UI / KV A-B 逻辑回归"]
    L2["L2 快速 Cortex-A7 HLE (~2 min)<br/>-M none -cpu cortex-a7<br/>17 套件：core(14) + fdl_cjk(12) + neon(15) + vpatch(12) + lut17(15) + sfx(6) + flash(4) + shutoff(6) + lvcnd(8) + menubg(5) + wfm(8) + custom(6) + lidareye(5) + devlink(10) + allplg(1) + netssh(6) + lumixlab(7)"]
    L3["L3 全启动链硬件级仿真 (~15s cached)<br/>-M pvc03v -smp 4<br/>loader1->loader2->loader3->program->287 RTOS 任务<br/>+ DMP 960x640 原厂 GUI + 6 活体 DRAM 锚点 + NAND PROGRAM=0"]
    L0 --> L1 --> L2 --> L3
```

---

## 二、按场景选择最丝滑的命令（一页速查）

| 你正在做什么 | 推荐命令 | 预计耗时 |
| :--- | :--- | :---: |
| **首次配置环境 / 排查环境异常** | `python3 tools/doctor.py` | `< 1s` |
| **查看全部套件与当前 QEMU 层级支持** | `python3 tools/run_qemu_suite.py --list` | `< 1s` |
| **日常迭代单个 `.s5p` 插件** | `python3 tools/build_devkit.py --mod-only` | `~25s` |
| **只复跑某 1～2 个 QEMU 套件** | `python3 tools/run_qemu_suite.py --only lut17,vpatch` | `~20s` |
| **只跑 L2 快速 HLE 全套（17 套件 / 140 项）** | `python3 tools/run_qemu_suite.py --tier l2` | `~2 min` |
| **只跑 L3 `pvc03v` 全启动链 + 部署 SVC 冒烟** | `python3 tools/run_qemu_suite.py --tier l3 --require-pvc03v` | `~30s`（命中缓存） |
| **单独演练新机部署（离线 SD + 活体 `pvc03v` SVC）** | `python3 tools/run_qemu_suite.py --only deploy --require-pvc03v` | `~16s` |
| **构建 + 顺带跑全部 L2 插件套件** | `python3 tools/build_devkit.py --mod-only --with-plugin-tests` | `~50s` |
| **发版 / 提 PR 前四层全量闭环** | `python3 tools/build_devkit.py --all-tests` 或 `python3 tools/run_qemu_suite.py --require-pvc03v` | `~55s` |
| **仅检查文档链接与事实防漂移** | `python3 tools/check_docs.py` | `< 1s` |
| **无官方固件包的 CI / 纯编译与静态门禁（L0–Gate 3）** | `python3 tools/build_devkit.py --no-firmware` | `~10s` |
| **VNC 实时查看 960×640 原厂界面并按键交互** | `PVC03V_VNC=:1 ./qemu/run_full.sh /tmp/s5.uart`（配合 `./qemu/keys.py` / `./qemu/screen.py`） | 交互式 |

---

## 三、L2 HLE 与 L3 `pvc03v` 的分工与互补边界

两套 QEMU 仿真解决**完全不同层次**的风险，**互不可替代**：

| 对比维度 | L2 快速 HLE (`verify_qemu.py` / `test_*_qemu.py`) | L3 全启动链硬件级 (`qemu/pvc03v.c` + `test_pvc03v_fullchain.py`) |
| :--- | :--- | :--- |
| **QEMU 机型** | `-M none -cpu cortex-a7`（上游原版 QEMU 即可运行） | `-M pvc03v -smp 4`（由 `./qemu/build_qemu.sh` 编译，同时兼容 `-M none`） |
| **固件加载方式** | 直接加载解密出的 `03_program`/`05_postboot1`/`07_postboot3` + Python HLE 桩 | 零私有 dump 合成 132 MiB 物理 NAND 镜像，真实运行 `loader1 → loader2 → loader3 → 03_program` |
| **任务与外设模型** | 单核片段执行；Python 精确模拟 FAT32 8.3 (`0xA402`)、OpenVG 2D 画布 + FDL 矢量字库、CDU YCbCr、Safe-Gate v2.1、3 段 `1,012 KiB` 可合并插件压测与官方 `16 MiB` DRAM 分配器桩 | 4 核 SMP + GICv2 + SP804 + 真实 287 μITRON 任务 + 软件 DMP SMAPH-H GPU 光栅化 + ADC/GPIO 物理按键矩阵 + NAND 控制器 |
| **最擅长抓出的 Bug** | Hook 链顺序/摘除/还原、KV A/B 断电回滚、休眠 EGL 句柄崩溃、17³ LUT RMSE、6K/sanitizer 回归、NEON 15/15 | 底座 `S5___V29_DEVKIT_BASE.bin` 冷启动崩溃、`scatter-load`/`postboot` 覆写 Stage-1/门禁 DRAM、原厂 GUI 与物理按键管线异常、意外 NAND `PROGRAM` 写盘 |
| **未装 `pvc03v` 时的行为** | 强制运行 | 自动输出 `[SKIP]` 并返回 `0`（不阻塞上游标准 QEMU 用户；传 `--require-pvc03v` 可设为强检） |

> [!TIP]
> 只要编译一次 `./qemu/build_qemu.sh`，生成的 `qemu/build/qemu-system-arm` 会被 `tools/qemu_common.py` **自动发现**，一套二进制即可同时驱动 L2 与 L3 全部 18 个套件。

---

## 四、统一基础设施架构与加速机制

所有工具共享 [tools/qemu_common.py](../tools/qemu_common.py) 单一真相源，消除路径与 QMP 协议重复实现：

1. **统一 QEMU 自动发现优先级**：
   `--qemu <path>` → 环境变量 `S5_QEMU` / `QEMU_ARM` → 仓库本地 `qemu/build/qemu-system-arm` → 系统 `PATH` → 常见默认目录。
2. **零私有 dump + SHA-256 缓存复用（L3 提速核心）**：
   - `qemu/mk_flash_from_upd.py` 直接调用 `tools/pack_from_safe_updater.mjs` 解包 48 分区，合成完整的 132 MiB `pvc03v` NAND 镜像，无需任何实机私有 NAND dump；
   - `ensure_pvc03v_flash()` 在 `build/pvc03v/.upd_sha256` 记录源 UPD 的 SHA-256，镜像未变时 L3 测试直接**只读挂载**缓存（`PVC03V_FLASH_ALLOW_WRITE` 强制关闭），单次全启动链验证压缩至 **~15 秒**。
3. **活体 DRAM 完整性校验（L3，6 处锚点）**：
   - 完整 287 任务与 960×640 原厂界面启动稳定后，`test_pvc03v_fullchain.py` 通过 `QmpUnixClient.read_phys_u32()` 校验物理 DRAM 中的 **Safe-Updater v2.1 门禁 (`0x070F8000`)、Stage-1 引导器 (`0x070FA000`)、两处触发 BL (`0x064759C6` / `0x06642F5C`)、机身显示版本 (`0x063B0000`) 及 `plugin_arena_2` (`0x070DD000` 全 `0xFF`)** 与预期逐字一致，确认冷启动全过程零覆写。
4. **256 KiB `MOD_CODE` 水位预警与原生 FDL 零字体依赖**：
   - `S5_DK.BIN` 已全面切换至官方 `05_postboot1` FDL 矢量字库（0 TTF 构建依赖，载荷 ~39 KB，含 `.bss` 共 ~134 KB）；
   - `tools/build_devkit.py` 与 `tools/doctor.py` 均显式汇报 `S5_DK.BIN` 距 `256 KiB` 槽位上限的精确剩余字节（当前余量 ~128 KB），并在 `< 16 KB` 时给出告警，同时审计 `.s5p` 静态 `.bss > 64 KiB` 膨胀风险。

---

## 五、失败自动取证与排障工作流

1. **`QemuBox`（L2）早退自救**：
   - `pick_port_pair()` 同时绑定双端口杜绝 QMP/GDB 撞端口；
   - 启动或握手异常时自动清理 QEMU 子进程，并把 `qemu-stderr.log` 尾部直接附入异常堆栈。
2. **编排器自动取证包（`tools/run_qemu_suite.py`）**：
   - 任意套件失败时，自动生成自包含目录 `build/qemu_failures/<YYYYMMDD_HHMMSS>_<suite>/`，内含：
     - `stdout.log` / `stderr.log`（完整输出）
     - `summary.json`（退出码、耗时、`git HEAD/status`、5 项核心产物 SHA-256 及**一键最小复现命令 `repro_cmd`**）
     - `mod_manifest.json` 与 `screenshots/*.png` 快照
   - 终端直接打印 `Forensics bundle` 与 `Repro command`，可直接复制单跑定位。
3. **实机边界声明**：
   - QEMU（包括 L2 与 L3）用于回归代码逻辑、内存布局、OpenVG 渲染、启动链稳定性与防变砖红线，**不能替代真机实测**（例如真实 Sensor/ISP、实际 SD 卡时序、电池供电与休眠唤醒硬件细节仍以真机验证为准）。

---

## 六、GitHub Actions CI 自动化门禁

仓库在 [`.github/workflows/ci.yml`](../.github/workflows/ci.yml)、[`.github/workflows/qemu-pvc03v.yml`](../.github/workflows/qemu-pvc03v.yml) 与 [`.github/workflows/release.yml`](../.github/workflows/release.yml) 中配置了面向 PR、`main` 分支与版本发布的持续集成流水线（不依赖专有官方固件即可完整运行核心静态与单测门禁）：

1. **`L0 Docs, Hygiene & Syntax`（`lint-and-hygiene`）**：
   - 执行 `python3 tools/check_docs.py`（断链、孤立文档与事实防漂移）；
   - 执行 `python3 tools/sdkgen.py`（校验 `registry/s5_v29.json` 内存地图互不重叠且不越界 47 处保护区）；
   - 拦截误提交的固件/媒体/构建产物、`MC801e.upd` 与非 FAT32 8.3 插件源码，并校验全部 Python 与 Node.js ESM 脚本语法。
2. **`L1-L2 Build, Host Tests & ARMv7 Safety Audits`（`build-and-audit`）**：
   - 执行 `python3 tools/build_devkit.py --no-firmware --sanitize-host`（SSOT 代码生成 + Host 单测与 ASan/UBSan 复测 + `arm-none-eabi-gcc` 全量交叉编译 `S5_DK.BIN`、全部 `plugins/*.c` 与 Stage-1 Loader，并强制通过 Zero-FPU/opt-in NEON、Zero-ARM-BLX、栈 `<= 1,024 B`、重定位与 8.3 审计）；
   - 执行 `python3 tools/doctor.py` 与 `deploy_sd.py` / `bake_s5l.py` / `make_bg.py` 离线冒烟测试；
   - 自动输出 Core 内存余量与插件审计摘要表，并上传带 1:1 `SHA256SUMS.txt` 的纯开源产物（`S5_DK.BIN`、`MODS/*.s5p`、`LIST.TXT`、`s5_devkit_loader.bin`、`mod_manifest.json`）。
3. **可选全量固件与 L2 QEMU 验证门禁（`qemu-full`）**：
   - 若维护者在仓库 Secrets 中配置了 `S5_OFFICIAL_FW_URL`（严格比对官方 V2.90 SHA-256），非 Fork 流水线将自动补跑底座打包、Safe-Updater `--strict` 与全部 L2 QEMU 套件（仅作验证门禁，不公开上传含原厂分区的底座固件；失败时自动上传 `build/qemu_failures/` 取证包）；未配置时自动跳过，不阻塞外部 PR。
4. **`QEMU pvc03v Build Check`（`qemu-pvc03v.yml`）**：
   - 仅在 `qemu/**` 变更或手动触发时编译 QEMU 8.2.2 + `pvc03v` 机型，验证补丁集与机器模型可干净构建。
5. **版本打包与可选发布流水线（`release.yml`）**：
   - 支持手动触发（`workflow_dispatch`）或推送 `v*` 标签，统一打包纯开源产物 `luminol-sd-<tag>.zip`、`s5_devkit_loader.bin`、`mod_manifest.json` 与 1:1 `SHA256SUMS.txt`；若配置了 `S5_OFFICIAL_FW_URL` 则先跑完 5-Gate + Safe-Updater `--strict` + 全量 L2 QEMU 门禁，未配置时自动优雅降级为 `--no-firmware` 审计而不阻断发版。手动触发默认仅上传 Actions Artifact，勾选 `publish_release`（或推送 `v*` 标签）才会同步创建/更新 GitHub Release。
