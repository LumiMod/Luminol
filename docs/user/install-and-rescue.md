# 全新 DC-S5 (MC801 V2.90) 新机部署与应急救砖指南

> **定位（唯一权威来源）**：拿到一台**全新原厂 V2.90** Panasonic Lumix DC-S5（`MC801`），从零完成 **EEPROM 校准备份 → SD 卡配卡与读回核验 → 纯 RAM 首次解锁刷入 DevKit 底座 → 日常免拔电池热更新 → 通道 4 应急救砖** 全流程。  
> **文档路由**：总览见 [`README.md`](../../README.md)，AI Agent 速查见 [`AGENTS.md`](../../AGENTS.md)，工程铁律与排障见 [`core-engineering.md`](../guides/core-engineering.md)。  
> **核心理念**：
> - **NAND 底座只刷一次（3.0 外壳 → 2.0 实装机身）**：
>   - **刷入外壳版本 `0x0300` (Ver 3.0)**，SD 卡刷机名 **`S5___V30.BIN`**：原厂 V2.90 机身看到 `3.0 > 2.9` **原生通过版本递增检查**允许升级；
>   - **刷完实际机身版本 `0x0200` (Ver 2.0)**（`03_program.bin @ 0x063B0000/02 = 0x0200`）：刷完重启后相机版本显示为 **`Ver.2.0`**，救急时直接放官方原厂 **`S5___V29.bin`** 到 SD 卡即可凭 `2.9 > 2.0` **原生过版本验证一键刷回官方 V2.90**！
>   - 统一底座 **`S5___V29_DEVKIT_NET.bin`** 仅改动 `[03] program` 与 `[30] rootfs1`（增补 4 个零开销跨核网络桥接文件，未启用网络时 0% CPU/零功耗），其余 **`46/48`** 分区与官方 V2.90 **0 字节差异**（`20_osdover.bin` 0 改动），完整通过 PC + 机内双端 **Safe-Updater v2.1**（48 保护区 + `0x063B0000/02` 合法性 + `rootfs1` 逐节点无损审计）硬门禁。
> - **零机器码注入**：首次破冰不向运行中相机注入外置 ARM 代码，仅经 USB 服务模式 (`04DA:2370`) 修改易失性 RAM 标志位，再由相机原厂菜单进度条安全刷写。
> - **拔卡即回原厂**：所有业务功能均运行在 SD 卡的 `A:\S5_DK.BIN` 与 `A:\MODS\*.s5p` 中。

---

## 一、Luminol 实机入口与操作速查

刷入底座并插好配完的 SD 卡开机后：

- **进入路径**：相机主菜单 **「设置（扳手图标）→ 其他 → `Luminol`」**
  - 原厂该菜单项为「在线使用手册 / 線上手冊 / Online Manual」（字符串 ID `0x084A`）。
  - `S5_DK.BIN` 挂接调用点 `03_program @ 0x0685942A` 并在运行时动态拦截 `05_postboot1` 字符串查询返回 **`Luminol`**，**零修改 `20_osdover.bin`**；拔掉 SD 卡重启立即恢复原厂「在线使用手册」。
- **菜单触控**。更新 SD 卡根目录的 `S5_DK.BIN` 即可使用，原有按键和拨轮仍然可用。左上角出现返回箭头时，公共菜单和弹窗会接管触摸，退出后新手势交还相机。若没有返回箭头，请用实体键操作，触摸仍可能传给原生菜单。
  - 轻点分类切换页面，上下滑动滚动列表，点左上角返回上一层或退出。开关可直接点按。
  - 先点一行使其高亮，再点右侧的 `‹` / `›` 切换选项或档位，点 `−` / `＋` 调整数值。例如「当前 LUT」用左右箭头，「LUT 强度」用减号和加号。再点高亮行文字区与按 SET 效果相同。
  - 出现「再次点击执行」时，在 1.8 秒内再点同一项确认。弹窗可直接点按钮。插件自行绘制的取景浮层（如 LUT 快选器）沿用原来的操作方式。
- **日常热更新**：底座内置 `0x0644F9BE (dram_sleep)` 关机自清理钩子，更新 SD 卡上的 `S5_DK.BIN` 或 `MODS/*.s5p` 后，**正常拨动电源开关关机再开机即可生效，无需拔电池**。
- **崩溃自动熔断**：若新插件连续异常重启 2 次，Stage-1 自动进入 `safe_mode` 退回原厂；拔卡或注释 `A:\MODS\LIST.TXT` 对应行即可恢复。

---

## 二、准备环境与驱动（跨平台）

| 平台 | USB 服务模式 (`04DA:2370`) 驱动与依赖 |
| :--- | :--- |
| **Linux** | 安装 `libusb-1.0` 与 `pip install pyusb`；使用 `sudo` 运行或添加 udev 规则：`SUBSYSTEM=="usb", ATTR{idVendor}=="04da", ATTR{idProduct}=="2370", MODE="0666"` |
| **macOS** | `brew install libusb && pip install pyusb` |
| **Windows** | 相机进入服务模式后，使用 Zadig 将 `04DA:2370` (Interface 0) 绑定为 **WinUSB**，并安装 `pyusb` 与 `libusb-1.0.dll` |
| **离线仿真** | 使用 `--qemu-svc <sock>` 时**零外部依赖**（不依赖 `pyusb`） |

> 构建底座固件和插件请先完成 [plugin-development.md](../guides/plugin-development.md) 中的构建步骤：
> ```bash
> python3 tools/build_devkit.py --official <path/to/S5___V29.bin>
> # 默认产出：外壳 Ver 3.0 (0x0300 -> S5___V30.BIN) + 实装机身 Ver 2.0 (0x0200)
> # 产物：out/S5___V29_DEVKIT_NET.bin + out/S5_DK.BIN + out/mods/*.s5p
> # （注：内部纯 [03]program 中间产物位于 build/S5___V29_DEVKIT_BASE.bin；无 squashfs-tools 时可加 --no-net 仅做 RTOS 仿真）
> ```

---

## 三、全新原厂 V2.90 首次部署 4 步闭环

> **[!IMPORTANT] 刷机前硬件检查清单**
> 1. 使用**原厂电池且电量 ≥ 80%**（刷写期间严禁断电、拔电池或拔 SD 卡）。
> 2. 准备一张干净的 FAT32（`<= 32 GB`）或 exFAT SD 卡用于**卡槽 1**：
>    - **严禁任何 SD 卡根目录存在 `MC801e.upd`**；
>    - **保持卡槽 1 根目录简洁（建议根目录条目 `<= 16` 个且无 macOS `._*` / `.Spotlight-*` 杂文件）**：松下原厂固件更新器仅扫描根目录靠前的有限目录项，根目录堆满杂文件或 AppleDouble `._S5___V30.BIN` 可能导致相机“找不到固件更新”（macOS 用户弹窗前可运行 `dot_clean /Volumes/<SD>`）。
> 3. USB 服务模式（`04DA:2370`）连接注意事项：
>    - **务必使用 USB 2.0 线缆或 USB 2.0 接口 / Hub**：USB 3.0 SuperSpeed 会导致 DC-S5 服务模式 USB 栈反复复位断开；
>    - 服务模式空闲约 **4–7 分钟** 会自动关机，操作时尽量连续完成。

### 第 1 步：进入 USB 服务模式并强制备份 512 KiB 活体 EEPROM

1. 将相机左肩驱动拨盘拨到 **单拍 (Single)**；
2. 同时按住机身背面 **`AF-ON` + `PLAY`**，拨动电源开关开机，接入 USB 线连接电脑；
3. 检查连接并只读探针核验机身确为 MC801 V2.90：
   ```bash
   python3 tools/s5_usb_deploy.py list
   python3 tools/s5_usb_deploy.py probe
   ```
4. **备份 512 KiB 活体 EEPROM + 4 KiB `eep_act`**（含每台机身唯一工厂传感器/白平衡/IBIS 校准 `eep_adj @ 0x862E0000`）：
   ```bash
   python3 tools/s5_usb_deploy.py backup-eeprom --out-dir ./my_s5_eeprom_backup
   ```
   工具会生成 `eep_live_512k.bin`、`eep_ow_a_128k.bin`、`eep_ow_b_128k.bin`、`eep_adj_128k.bin`、`eep_fix_128k.bin`、`eep_act_4k.bin` 以及带完整 SHA-256 的 `eeprom_backup_manifest.json`（**请妥善离线保管在电脑/网盘，勿放在相机 SD 卡上**）。

### 第 2 步：防呆配 SD 卡并执行 90 MB 读回 SHA-256 核验

> **为什么读回 SHA-256 极其重要？** 首次破冰在易失性 RAM 中设置 `0x8631801A=1` 会同时跳过原厂刷机器的逐组件 SHA-256 校验，因此必须在 PC 端把 90 MB `S5___V30.BIN` 写入 SD 卡后**重新从 SD 卡全量读回核对 SHA-256**，防止读卡器/劣质卡写坏字节。

```bash
# 一键完成统一底座 out/S5___V29_DEVKIT_NET.bin 的 Safe-Updater v2.1 --strict 核验 + 8.3 命名 S5___V30.BIN + 90 MB 读回 SHA-256 + S5_DK.BIN + MODS/
python3 tools/deploy_sd.py stage-first-flash --target /path/to/sd_card

# 如需默认同时启用自定义提示音插件 sfx.s5p（3 插件共占 ~73 KB / 1,012 KiB 3 段式竞技场，大缓冲走 16 MiB 动态 DRAM 堆）：
python3 tools/deploy_sd.py stage-first-flash --target /path/to/sd_card --enable-sfx
```

该命令会自动拦截以下高危错误：
- 目标卡根目录存在 `MC801e.upd`；
- 固件未通过 `safe-updater/tools/verify_s5_v29_flash_safety.mjs --strict`；
- 任何非 FAT32 8.3 文件名（防止 `<= 32 GB` FAT32 卡报 `0xA402`）；
- 启用插件总内存无法装入 1,012 KiB（`392K + 512K + 108K`）3 段式插件竞技场；
- SD 根目录保持 100% 纯净 8.3（不写入任何长文件名 manifest）。

完成后**安全弹出 SD 卡**备用。

### 第 3 步：执行纯 RAM 首次刷机解锁

```bash
python3 tools/s5_usb_deploy.py unlock-flash \
  --backup-dir ./my_s5_eeprom_backup \
  --confirm UNLOCK_S5_V29
```

工具内置三重硬门禁：
1. 必须传入精确确认口令 `--confirm UNLOCK_S5_V29`；
2. 必须存在 `./my_s5_eeprom_backup/eeprom_backup_manifest.json` 且现场重算所有备份文件 SHA-256 完全匹配；
3. 现场核验机身版本确为 MC801 V2.90（`0x0290`）且 `0x866924F4` 指令合法。

解锁仅修改易失性 RAM（先只读采齐 13 处原值并原子落盘 `unlock_snapshot.json`，再执行 2 字节对齐 RMW + 逐半字读回验证；`restore-ram` 同样按掩码 RMW 恢复，不覆写同字内其他 RTOS 标志位）：
- `0x8631801A = 1`：首次跳过 ECDSA 验签；
- `0x8631801C = 1`：松下官方 `0x0681E99E` 菜单版本门覆写开关（Phase C 仅回保 `eep_fix` 扇区 `0xBF/0xFF`，不涉及 `0xC0` 扇区，刷后重启自动归零；搭配 `0x0300` 外壳 `S5___V30.BIN` 双重保险）；
- 清零 `0x066924F2..0x06692554` 全部 7 道菜单灰显门控 + 置 `0x88A749BE = 4` + 置 `0x866924F4 = 0x2104`。

> 如中途改变主意想不重启还原内存，可执行：`python3 tools/s5_usb_deploy.py restore-ram --backup-dir ./my_s5_eeprom_backup`。

### 第 4 步：拔掉 USB 线 → 相机原厂菜单刷入底座

1. **不断电，直接拔掉相机上的 USB 数据线**（防止后台 USB 轮询重新把菜单置灰）；
2. 将第 2 步准备好的 SD 卡插入相机 **卡槽 1**；
3. 打开相机 **MENU → 设置（扳手）→ 其他 → 版本显示 → 固件更新**，确认更新（相机识别到 `S5___V30.BIN` 外壳 Ver 3.0，自动放行升级）；
4. 等待进度条走完并自动重启。

重启后底座已永久生效（机身版本显示为 **`Ver.2.0`**，救急时直接放官方 `S5___V29.bin` 到 SD 卡走常规菜单即可凭 `2.9 > 2.0` 原生过版本验证回刷原厂），进入 **「设置 → 其他 → `Luminol`」** 即可使用控制面板；顺手可以把 SD 卡根目录的 `S5___V30.BIN` 删掉以免误触更新。

---

## 四、日常热更新与 SD 卡体检

日常开发或升级 `S5_DK.BIN` / `MODS/*.s5p` 时，**完全无需重刷 NAND**：

```bash
# 热同步 S5_DK.BIN 与全部 MODS/*.s5p（保留用户 S5_UD_A/B.BIN、LUT/、SFX/ 及自定义 LIST.TXT）
python3 tools/deploy_sd.py sync-mods --target /path/to/sd_card

# 一键体检 SD 卡（MC801e.upd 红线 / FAT32 8.3 / S5_DK.BIN & *.s5p CRC32 / 竞技场配额 / 日志摘要）
python3 tools/deploy_sd.py audit --target /path/to/sd_card
```

---

## 五、制作通道 4 应急救砖卡（纯离线一键回官方原厂 V2.90）

建议常备一张备用 SD 卡作为离线救砖卡：

```bash
python3 tools/deploy_sd.py make-rescue \
  --official <path/to/S5___V29.bin> \
  --target /path/to/rescue_sd_card
```

工具会强校验 `S5___V29.bin` 的精确官方 SHA-256（`b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1`），复制为 `MC801.upd` 并完成 90 MB 读回核验。

**通道 4 应急盲刷操作铁律**（详见 [core-engineering.md](../guides/core-engineering.md) §5.1）：
1. 救砖卡插入 **卡槽 1**（卡槽 1 有普通卡时绝不会回退卡槽 2）；
2. 根目录**严禁存在 `MC801e.upd`**；
3. 装满电原厂电池，左肩拨盘转至 **自拍计时 (Self-Timer)**；
4. 同时按住 **`AF-ON` + `PLAY`** 开机 → 黑屏蓝灯慢闪约 30 秒 → 自动硬重启恢复 100% 纯净官方 V2.90（Safe-Updater v2 机内门禁已原生直通通道 4）。

### 附：原厂 L 卡口镜头强刷 / 救砖模式（无需改装固件）

若 L 卡口镜头因升级断电等原因变砖导致正常开机报通信/AF/OIS 错误，可使用原厂内置镜头强刷模式：
1. 将官方 `.lin` 镜头固件放入 **卡槽 1** 根目录并装上变砖镜头；
2. 左肩驱动拨盘转至 **连拍 II (`Burst II`)**；
3. 同时按住 **`AF-ON` + `PLAY`** 开机（固件置位 `0x08AA96F4 = 1`，使 `0x068C5646` 放行 `.lin` 型号/版本检查并屏蔽坏镜头报错）；
4. 进入 **MENU → 设置 → 其他 → 版本显示 → 固件更新** 执行镜头强刷。

---

## 六、免真机离线端到端演练（QEMU `pvc03v` SVC）

在动真机之前，可在宿主机直接运行全流程自动化验证（包含离线 SD 门禁测试 + 真实 `pvc03v` 4 核启动链 + `PVC03V_SVC=1` `probe → backup-eeprom → 门禁拒载校验 → unlock-flash → restore-ram` + 零 NAND 写入审计）：

```bash
python3 tools/test_deploy_e2e.py
# 或通过统一 QEMU 编排器执行：
python3 tools/run_qemu_suite.py --only deploy
```

> **证据边界说明**：QEMU `pvc03v` SVC 完整验证了 `0x5C/0x9B/0x9C` 协议帧、512 KiB EEPROM 备份清单校验、13 项易失性 RAM 读写与 RMW 邻字节保护及零 NAND 写入；**真机 USB 物理驱动枚举（`04DA:2370`）与原厂菜单实体刷写仍须在真机遵循上述 4 步清单确认**。
