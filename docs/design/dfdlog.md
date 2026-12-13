# DFD 外场数据采集插件（dfdlog.s5p）

状态：已实现并通过 QEMU 验证；适用于 Panasonic LUMIX DC-S5 / DC-S5D（MC801，V2.90，Luminol v15）。  
性质：只读采集 + 写 SD；不写 EEPROM/NAND、不刷固件、无固件 Hook。

---

## 1. 为什么需要它

DFD 深度图的标定此前依赖 USB 连接电脑、由 PC 通过 WPD 只读读取 `0x08B317F8`。线缆决定了只能在室内、相机固定时采样，样本场景和距离受限。

`dfdlog.s5p` 把采样搬到相机内部：固定间隔把深度图与镜头参数写入 SD 卡，操作者可以带着相机到户外，按场景和实测距离标注，回到电脑后统一解码分析。

---

## 2. 记录格式

文件：`A:\DFD\D0001.BIN`、`D0002.BIN`……（严格 8.3，目录自动创建）。  
每条记录固定 384 字节，小端：

| 偏移 | 类型 | 内容 |
|---|---|---|
| 0 | u32 | 魔数 `"DFDR"`（0x52444644） |
| 4 | u16 | 记录版本（1） |
| 6 | u16 | 记录长度（384） |
| 8 | u32 | 序号（从 0 递增） |
| 12 | u32 | 相机 tick（ms） |
| 16 | u32 | 对焦距离（mm，`0x08B46B54`） |
| 20 | i16 | 光圈 APEX Q8（`0x08B44746`，N = 2^(Av/512)） |
| 22 | u16 | 焦距（0.1 mm，`0x08B46BD4`） |
| 24 | u8 | 实时取景显示模式（`0x08AA0CA7`） |
| 25 | u8 | 视频模式标志（`0x0B397588` bit2） |
| 26 | u8 | 录制中标志（`0x0B3939D8`） |
| 27 | u8 | 标注距离（10 cm 单位，0 = 未标注） |
| 28 | u16 | 场景编号（菜单 0–999） |
| 30 | u16 | 有效格数（0–345） |
| 32 | u8[345] | 23×15 深度码，`0x1F` = 无输出 |
| 377 | u32 | 前 377 字节的 IEEE CRC32 |
| 381 | u8[3] | 补齐 |

深度码读取前对 1,440 B 做 `dcache_clean_inv`，与 `dofhud` 相同，避免读到缓存旧值。

---

## 3. 采样与落盘

```text
sched timer (100/200/500/1000 ms)
  └─ 干净取景检查（回放/菜单/面板 → 跳过）
  └─ 读深度图 + 镜头参数 → 384 B 记录 → RAM 环形缓冲（16 条）
  └─ post_deferred(LOW) → 批量写 SD（≥4 条，单次 ≤8 条）
```

- 采样回调只做内存操作，不碰 SD；
- 写卡发生在调度器的低优先级延迟任务；菜单「立即写入」由用户动作触发；
- 缓冲满则丢帧并计数，不阻塞采样；
- `S5_DEINIT_POWER_OFF` 时按核心约定不做任何 SD I/O，最多丢最后几条记录；
- 热卸载时先落盘再关闭文件。

---

## 4. 菜单

| 菜单项 | 默认 | 说明 |
|---|---|---|
| 开始采集 | 关 | 不持久化，开机不会自动开始 |
| 采样间隔 | 200 ms | 100 / 200 / 500 / 1000 |
| 标注距离 | 0 | 0–2000 cm；写入记录的 10 cm 单位 |
| 场景编号 | 0 | 0–999，便于分组 |
| 立即写入 | — | 把缓冲全部落盘 |
| 采集状态 | — | 帧 / 丢 / 跳 / 错 / 当前文件 |

录制时右上角显示一个红点；回放、菜单、Luminol 面板打开时隐藏。

---

## 5. PC 端解码

```bash
python tools/dfdlog_decode.py D0001.BIN                 # 摘要 + CSV
python tools/dfdlog_decode.py D0001.BIN --grid          # 另出 23x15 网格 CSV
python tools/dfdlog_decode.py D0001.BIN --strict        # CRC 不符即失败
```

CSV 列：`seq, t_s, focus_mm, f_number, focal_mm, mode, video, movie_rec, label_cm, scene, valid, mean_code, min_code, max_code`。

---

## 6. 资源与验证

```text
payload 3,900 B   .bss 6,228 B   relocs 140   max_stack 72 B   总 4,492 B
```

QEMU 专项（`tools/test_dfdlog_qemu.py`，5 项）：

1. ABI v3 加载 + HUD/菜单注册；
2. 开始采集后写入记录，魔数、长度、序号、镜头字段、有效格数、CRC 全部校验；
3. 停止后不再追加字节；
4. 热卸载干净；
5. 真机 `0x0644F9BE` POWER_OFF 路径不写 SD、`env->loaded` 清零。

全插件共载 20 个，arena 531,456 / 1,036,288 B。

---

## 7. 安全边界

```text
固件 Hook        0
EEPROM/NAND      0
固件刷写         0
MC801e.upd       未生成、未使用
通道 4           未使用
20_osdover       未触碰
SD 写入          仅 A:\DFD\Dnnnn.BIN（B: 启动时写 B:\DFD\Dnnnn.BIN）
POWER_OFF        不写 SD、不 close（最多丢失 RAM 中未落盘的记录）
```
