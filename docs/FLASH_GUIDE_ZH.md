# Luminol 刷机与热更新方法（中文简版）

> 适用机型：Panasonic Lumix DC-S5（MC801，V2.90）
> 目标：把 Luminol 底座与控件插件部署到相机，或在日常开发中热更新，**不写 NAND、拔卡即回原厂**。
> 完整原理与救砖细节见 [NEW_CAMERA_DEPLOY_GUIDE.md](NEW_CAMERA_DEPLOY_GUIDE.md) 与 [DEVKIT_ENGINEERING_GUIDE.md](DEVKIT_ENGINEERING_GUIDE.md)。

---

## 一、SD 卡目录结构

```
<SD 根目录>
├─ S5_DK.BIN          # Luminol 核心运行时（必须）
├─ MODS\
│  ├─ LIST.TXT        # 插件显式加载清单（只有列出的 .s5p 会被加载）
│  ├─ *.s5p           # 各功能插件
├─ LUT\               # LUT 数据（由 LUT 插件使用）
├─ SFX\               # 自定义提示音（由 SFX 插件使用）
├─ S5_UD_A.BIN / S5_UD_B.BIN   # 用户配置（KV，自动生成/持久化）
└─ *.LOG              # 运行日志（S5_DK.LOG / S5_UI.LOG / 插件日志）
```

> 红线：**SD 根目录严禁存在 `MC801e.upd`**；文件名必须 FAT32 8.3（如 `lut17.s5p`）。

---

## 二、首次刷入底座（仅一次）

> 前提：原厂 V2.90 机身、原厂电池电量 ≥ 80%、FAT32(≤32GB) 或 exFAT 卡、刷写期间严禁断电/拔卡。

1. **进入 USB 服务模式**：左肩拨盘拨到「单拍」；同时按住机身背面 `AF-ON + PLAY` 再开机，并连接 USB。
2. **备份 EEPROM（必做）**：
   ```bash
   python3 tools/s5_usb_deploy.py probe
   python3 tools/s5_usb_deploy.py backup-eeprom --out-dir ./my_s5_eeprom_backup
   ```
   将备份目录离线妥善保存，切勿放在相机 SD 卡上。
3. **配卡（含固件与插件）**：
   ```bash
   python3 tools/deploy_sd.py stage-first-flash --target <SD 卡路径>
   ```
4. **纯 RAM 解锁并刷入**：
   ```bash
   python3 tools/s5_usb_deploy.py unlock-flash \
     --backup-dir ./my_s5_eeprom_backup \
     --confirm UNLOCK_S5_V29
   ```
   完成后拔掉 USB 线，把卡插入卡槽 1，进入相机 **MENU → 设置 → 其他 → 版本显示 → 固件更新**，按提示刷入并等待自动重启。

刷完后相机版本显示为 `Ver.2.0`，进入 **「设置 → 其他 → Luminol」** 即可打开控制面板。建议删除根目录 `S5___V30.BIN` 以免误触更新。

---

## 三、日常热更新（无需重刷）

更新 `S5_DK.BIN` 或 `MODS/*.s5p` 后：

```bash
# 热同步核心与全部插件（保留用户配置、LUT/、SFX/ 与 LIST.TXT）
python3 tools/deploy_sd.py sync-mods --target <SD 卡路径>
```

然后把卡插回相机，**正常拨电源开关关机再开机** 即生效（内置关机自清理钩子，无需拔电池）。

> 或直接手动替换：将新的 `S5_DK.BIN`、`MODS\*.s5p` 覆盖到 SD 卡对应位置。

---

## 四、插件启用 / 停用（LIST.TXT）

`MODS\LIST.TXT` 中，**只有非注释行会被加载**，顺序即 Hook 与 UI 的先后顺序：

```
# 注释掉的行不会加载
lut17.s5p        # 实时 LUT 插件
v_patch.s5p      # 视频解锁插件
# neontst.s5p
# sfx.s5p
```

- 停用某插件：在其行首加 `#`，重启相机即可。
- 某个插件导致异常时：注释该行（或拔卡）即可恢复，不影响底座。

---

## 五、验收与日志

| 日志 | 内容 |
| :--- | :--- |
| `S5_DK.LOG` | 底座启动、插件加载结果（`st=0` 表示成功） |
| `S5_UI.LOG` | UI 管理器状态、页面与按键诊断 |
| 插件自定义日志 | 如 LUT 插件的 `LUT17.LOG` |

建议每次更新后：开机 → 进入 Luminol → 确认各插件状态正常 → 再正常关机。

---

## 六、应急救砖（通道 4）

1. 备用 SD 卡做成救砖卡：
   ```bash
   python3 tools/deploy_sd.py make-rescue --official <S5___V29.bin> --target <救砖卡路径>
   ```
2. 救砖卡插入 **卡槽 1**，装满电原厂电池，左肩拨盘转到「自拍计时」；
3. 同时按住 `AF-ON + PLAY` 开机 → 蓝灯慢闪约 30 秒 → 自动硬重启回官方 V2.90。

---

## 七、从源码构建

```bash
python3 tools/build_devkit.py --official <path/to/S5___V29.bin>
# 产物：out/S5_DK.BIN、out/mods/*.s5p（含门禁与 QEMU 场景校验）
```
