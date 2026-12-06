# Lumix DC-S5 (V2.90) 照片处理管线与公共 SDK 指南

> **定位（照片处理领域唯一权威来源）**：系统沉淀 DC-S5 (`MC801` V2.90) 静态照片直出（Core 照片管线服务 + CDU 硬件编码 + 拓扑重排 Still DAG 串行化）、Live View 9³ 硬件 3D-LUT 与回放 AVIO 状态机、3 核 Cortex-A7 SMP uITRON 工作池，以及极简公共 ABI / SDK（[`s5_photo_abi.h`](../sdk/include/s5_photo_abi.h) · [`s5_photo_cdu.h`](../sdk/include/common/s5_photo_cdu.h) · [`s5_lv_lut.h`](../sdk/include/common/s5_lv_lut.h) · [`s5_smp_pool.h`](../sdk/include/common/s5_smp_pool.h)）的工程规范。  
> **文档路由**：总览见 [`README.md`](../README.md)，AI Agent 速查见 [`AGENTS.md`](../AGENTS.md)，核心铁律见 [`DEVKIT_ENGINEERING_GUIDE.md`](DEVKIT_ENGINEERING_GUIDE.md)。  
> **证据标注**：`[实机]` = DC-S5 V2.90 真机实测/日志；`[反汇编]` = 官方 `03_program.bin` ARMv7 反汇编；`[QEMU]` = Cortex-A7 仿真与宿主单元测试验证。

---

## 一、Core 级照片管线服务 +「Plan-Once / Execute-Tight」零开销抽象

在 Cortex-A7 上处理 24MP（`6000×4000`）照片时，**像素热路径不能做逐像素或逐行回调封装**，而 CDU 钩子、CH 0/1 票据锁、8 槽跨通道 LRU 与 Still DAG 串行化属于所有照片插件共享的底层基础设施。

Luminol 将全部底层钩子与规划下沉至 **`S5_DK.BIN` Core 照片管线服务（[`s5_photo.c`](../sdk/src/s5_photo.c)）**，同时将高性能纯内联硬件算子保留在头文件库，实现 **上层 100% 无感、按帧零额外虚表开销**：

| 模块 / SDK 文件 | 职责定位 | 硬件贴合与性能特征 |
| :--- | :--- | :--- |
| [`s5_photo_abi.h`](../sdk/include/s5_photo_abi.h) / [`s5_photo.c`](../sdk/src/s5_photo.c) | **Core 级统一照片管线服务**：管理 4 个共有底层 Hook、`dag_serialize_refcount`、CH 0/1 票据锁、MMU 映射、8 槽 LRU 与 JPEG EXIF `Software` 注入 | 上层插件只需 `api->photo_register(&spec)` 传入 `ctx + process(ctx, pass)`，在回调中可选调用 `pass->set_exif(pass, note)`（或 `api->photo_set_exif(h, note)`）写入滤镜/处理标注，**100% 感知不到 DAG/CDU/IFD 地址与参数**；多插件不重复扫描，全部关闭时 0 开销退回原厂并行；热卸载自动排空并回收 |
| [`common/s5_photo_cdu.h`](../sdk/include/common/s5_photo_cdu.h) | Still DAG Kahn 拓扑重排 + `S5CduTracker` + MC801 MMU 翻译/行指纹纯内联库 | 被 Core 照片服务与宿主测试直接复用；输出零开销 `S5PhotoSlice` 数组，像素循环 **0 次间接回调开销** |
| [`common/s5_lv_lut.h`](../sdk/include/common/s5_lv_lut.h) | Live View 9³ `0xBEEF` 硬件 3D-LUT 三钩状态机 + 抑制态延迟推送 + 回放 AVIO 抑制 | 仅在状态切换/VSync 触发；集成 `S5LvMockHw` 支持宿主白盒验证 |
| [`common/s5_smp_pool.h`](../sdk/include/common/s5_smp_pool.h) | Core 0/1/2 uITRON 绑核工作池 + `pri + 4` 降权 + Dekker 无死锁屏障 + 热卸载退出 | 传静态 `.bss` 栈跳过内核堆分配；16 行动态 work-stealing 粒度（24MP 仅 250 次分片），空闲 0% CPU |

---

## 二、DC-S5 照片处理管线 8 大实机深坑总录 `[实机][反汇编][QEMU]`

### 1. 静态拍照 DAG 与 MPF/拍后预览 Resizer 并发竞态 ＋ `0x063FD3B8` 正向扫描死锁 `[反汇编][实机]`
- **竞态根因**：`03_program.bin` 两个静态拍照 DAG 构建点 **`0x065406CA` (`BL 0x0653F322`)** 与 **`0x065406A4` (`BL 0x0653FD8C`)** 会把读取**同一块物理 Main YUV**（`desc+0x08 == y_addr`）的 CDU 编码阶段（`kind == 4 / 5`）与 MPF/拍后预览 Resizer 阶段（`kind == 1`）同时派发，且两者之间**没有依赖边**。插件在 CDU Hook 中原地改写 Main YUV 时，并发运行的 Resizer 会读到半染或已染像素，生成的 `1920×1280` MPF / `1620×1080` 预览再进 CDU 时被**二次叠染（1.33×~2× LUT）**。
- **隐藏硬限制（`0x063FD3B8..0x063FD4BE` 死锁根因）**：反汇编证明，松下 DAG 调度器每轮从下标 `0` 到 `count - 1` **单遍正向线性扫描**：每次进入先将 `done_mask (r7)` 清零，检查到 `stage[i]` 时仅比对 `(dep_mask & ~done_mask) == 0`，扫过 `stage[i]` 之后才若 `state == 4` 并入 `done_mask |= (1u << i)`。因此 **`stage[i].dep_mask` 中若出现任何高位 `bit >= i`（如 CDU Est 在下标 4 等待下标 5 的 MPF Resizer），该比特在检查瞬间永远为 0，即使 Resizer 已完成也永不发射，相机永久卡死在「正在写入」**。
- **Core 统一解法**：Core 在 `0x065406CA` / `0x065406A4` 后置维护全局 **`s_dag_refcount`**（仅当至少 1 个需要串行化的照片效果处于激活态时触发一次，全部关闭时 0 开销退回原厂并行）：
  1. 对共享同一 `y_addr` 的 `(CDU e, Resizer r)` 做传递闭包防环校验后添加边 `stage[e] <- stage[r]`（并保持 `0x06406EA6` 成对 Resizer 相邻）；
  2. 运行 **Kahn 稳定拓扑排序（`s5_still_dag_topo_order()`）**，原地无额外栈字级置换 `0xE0` 字节 Stage 结构体，严格保证每个 Stage 的 `dep_mask` 仅含 `bit < i`；
  3. 同步重映射 **`ctx->cfg`（`ctx+0x24`）中的 7 个 Stage 下标槽位（`0x1F0..0x208`）**，彻底兼容完成回调 `0x06542C5A` / `0x0654284C`。

### 2. 纯 JPEG 模式隔行试压与 MCU-8 边界陷阱（底部 30% 灰边） `[实机][反汇编][QEMU]`
- **现象**：纯 JPEG（非 RAW+JPEG）拍照时，固件先以 `stride × k`（$k \in [2..8]$，24MP 典型 $k=3, \text{stride}=18048$）对同一缓冲做隔行码控估算，再全分辨率正式编码。
  - 若 Pass 1 与 Pass 2 重复烘焙同一行，会产生 3 行周期条纹、码流膨胀 2–3 倍撑爆缓冲，导致照片**底部 ~30% 被截断成纯灰色块**；
  - 若粗暴跳过 Pass 1，高反差/高颗粒插件会让码控低估熵并给出过高码率预算，同样可能撑爆缓冲。
- **固件级边界**：
  1. **MCU-8 上/下取整高度**：`0x0654B760` 按 `((full_h / k) + 7) & ~7` 向上对齐，`0x06541D46` 按 `(full_h / k) & ~7` 向下对齐；`s5_cdu_decimation_step()` 接受 `±16` 行容差，并在 Pass 2 自动补齐 Phase 0 尾部漏烤行。
  2. **紧凑 `Y|C` 布局钳位（`0x0654A778`）**：Pass 1 向上取整（如 `6000×1540` $k=3 \Rightarrow \text{est\_h}=520$）会越界踩入紧邻的 `c_va`；`s5_cdu_validate_and_map()` 自动将 `bake_h` 钳位在 `c_va` 之前（`514` 行），余下 Phase 0 尾行交由 Pass 2 补烤。
  3. **24MP 超大跨距**：`6000×4000` $k=3$ 跨距为 `18,048 B`（旧 `16,384 B` 上限会误拒），SDK 上限提高至 `S5_CDU_MAX_STRIDE = 65408`。
  4. **偶数步长（$k=2, 4$）2×2 Bayer 奇偶相位**：使用 `(row * sl->dith_mul + sl->dith_add) & 1`（`dith_mul = k & 1`, `dith_add = ph & 1`），保证 `k=2` 下 Pass 1（全偶数行）与 Pass 2（全奇数行）与单次全帧逐比特一致。
  5. **NV12 保护**：NV12 (`fmt_48 == 0`) 隔行抽稀无干净行映射，一律返回 `S5_CDU_ACT_SKIP_EST`，留待 Pass 2 整帧一次处理。

#### 高分辨率 JPEG

DC-S5 V2.90 在八帧合成后，对下面的高分辨率 JPEG 布局提交两次 NV16 编码。第一次按三倍跨距抽行估算码率，第二次以原跨距编码全图。两次共用 Y/C 平面。

| 画幅 | 正式编码宽高 | 正式跨距 | 估算高度 |
| --- | --- | ---: | ---: |
| 3:2 XL | 12000×8000 | 14592 B | 2672 |
| 4:3 XL | 10656×8000 | 14592 B | 2672 |
| 16:9 XL | 12000×6736 | 14592 B | 2248 |
| 1:1 XL | 8000×8000 | 10496 B | 2672 |
| 4:3 LL | 7552×5662（实拍）或 7552×5664（标称） | 10496 B | 1888 |
| 16:9 LL | 8496×4784 | 10496 B | 1600 |
| 1:1 LL | 5664×5664 | 6400 B | 1888 |

估算高度含 MCU 对齐行。Core 根据正式布局确认完整平面的边界，在估算阶段只让 LUT 处理有效采样行，正式编码时补齐剩余行。4:3 LL 的两个高度共用 1888 条有效估算行。实拍中相机用过两个编码通道和两个图像内存区，Bank 1 通过不可缓存别名访问。普通编码路径的估算也受正式高度上限约束。

LUT17 用 `S5_PHOTO_FLAG_96MP_JPEG` 接收 3:2 XL，用 `S5_PHOTO_FLAG_HIGHRES_JPEG` 接收其余布局。它沿用当前格调、槽位及强度设置，复用原地分条处理。QEMU 验证全帧各行只处理一次，同时检查行尾填充、平面保护字节和重复编码。RAW+FINE 的色彩处理在 JPEG 管线中完成，RAW 文件可单独显影。

### 3. `param+0x58` 硬件码控位误判陷阱 `[反汇编]`
- 验证 `03_program.bin @ 0x0689011E..0x0689018A`：`cdu_jpeg_param+0x58` 是 CDU 硬件 Bit-19 码率上限开关，**在非估算的正式编码（如 `0x06890B54 case 2`）上也会置 1**。
- 仅 **`param+0x74 == 0xFFFFFFFF`**（无上限虚拟码流）唯一标识硬件码控估算 Pass。`s5_cdu_decode_raw()` 严格按 `max_bytes == 0xFFFFFFFFu` 判定 `hw_is_est`。

### 4. 双 CDU 通道与 `160×120` 缩略图插队竞态 `[实机][反汇编]`
- CH 0（`0x06890C2C`）与 CH 1（`0x063BE8D0`）两个 RTOS 任务各可排队多达 4 个 job（`0x06716660`），且 **`160×120` EXIF 缩略图经常在同通道的 Pass 1 与 Pass 2 之间插队**。
- **绝不可在缩略图或 `ERR_GEOM` 分支清空去重历史**。`s5_cdu_plan_pass()` 使用 **8 槽跨通道 LRU + `row0_fp` 4 点 FNV-1a 内容指纹 + `cfg_gen` + `baked_step`**，同时配合 `S5CduLock`（公平票据锁 + `yield_ms(1)`）串行保护，并对同缓冲区出现不同步长（如 `k=3` 后紧跟 `k=2`）返回 `S5_CDU_ACT_SKIP_EST` 保留原 `baked_step`。

### 5. MC801 MMU Bank 0/1 映射与局部改写 Cache 脏读 `[反汇编][实机]`
- 依据 `03_program.bin @ 0x06FF11B0`：
  - `0x06000000..0x3FFFFFFF`（Bank 0）走 Cached VA，需**按行/每 16 行条带**读前 `dcache_clean_inv`、写后 `dcache_clean`（切忌整帧 48 MB 一次刷洗抖动 L2）；
  - `0x40000000..0x7FFFFFFF`（Bank 1，低 VA 未映射）必须 `+0x80000000` 走 Uncached VA（`0xC0000000+`）。
- **局部改写指纹陷阱**：当插件在某次 Pass 中仅改写局部区域（例如纯水印模式 `!do_lut`）而未 invalidate 第 0 行时，采集烘焙后 `post_fp` **必须传 `do_inv = 1`**（合并单次 `dsb sy`），否则会读到旧 L1 Cache 行导致下一次重试误判。

### 6. Live View 9³ 监看三钩与 `0x08AA45B5` 抑制态 `[反汇编][实机]`
- 改变 ISO/快门/光圈/WB/模式拨盘（217 处调用）会通过 `0x0645CED6 -> 0x0645A9B2` 用 NVRAM 默认 0 覆写运行时 RAM `0x08CC576A/B/C`。
- 必须同时挂接 `0x066AE6EC` 内的 3 个 BL 调用点（**严禁 `hook_inline(0x066A07F4)`**）：
  - `0x066AE702` (`BL 0x066A2034`, HLG 门控)
  - `0x066AE7C4` (`BL 0x066A07F4`, V-Log 门控)
  - `0x066AE7DC` (`BL 0x066AE6BC`, 唯一 `lv_lut_apply` 调用点)
- 当 `[0x08AA45B5] != 0`（`0x066B40B6` 抑制 AVIO 更新）时，`s5_lv_lut.h` 通过 `pending_dirty` / `pending_disable` 状态机延迟推送，绝不把 `0x08A9D471` 卡在 1，并在关闭路径绝不预先清零 `ADDR_LCD_VA_TYPE` / `ADDR_HDMI_VA_TYPE`。

### 7. 回放 / 拍后回顾双层 LUT 与缩放 AVIO 卡顿 `[实机][反汇编]`
- 在回放 / Auto Review HOLD（`[0x08AA0CA7] == 2`）下，若 Slot 1 残留自定义 `0xBEEF` 或放任原厂 AVIO V-Log View Assist 开启，会对已经直出烘焙的 JPEG 再叠一层硬件 LUT，且在回放放大/缩小时触发 AVIO 3D-LUT 反复 ON/OFF 抖动。
- `s5_lv_lut_on_apply()` 在 `disp_mode == 2` 时强制恢复原厂 Slot 1 指针；当插件启用了直出烘焙（`suppress_playback_va != 0`）时，将回放调用参数压制为 `(0, 0, 0)`。

### 8. SMP 多核工作线程优先级避让 `[实机]`
- 连拍后 Core 1/2 后台烘焙若与主拍照任务同优先级，会抢占 GUI 刷新与回放缩放任务。
- `s5_smp_pool_init(..., pri_delta=4u)` 自动将工作线程设为 `pri + 4`（uITRON 数值越大优先级越低），保证相机空闲时跑满 3 核，有交互操作时即时让权。

---

## 三、空间滤波、颗粒、锐化与水印的跨 Pass 处理范式

| 图像算子类型 | Pass 1（抽稀估算）策略 | Pass 2（剩余行相）策略 |
| :--- | :--- | :--- |
| **逐像素 3D-LUT + 2×2 Bayer** | 正常烘焙 Phase 0（`dith_mul = k & 1, dith_add = 0`），让码控看到真实调色熵 | 遍历 `plan.slices[0..slice_count-1]` 烘焙其余行相与 Phase 0 尾行，每物理行**严格处理一次** |
| **全局线性光学场（柔焦 / Halation）** | 用 `plan.phys_h = bake_h * k` 保持 35mm 全画幅物理尺度，从 Pass 1 **未调色原始抽稀行**提取并求解光学场缓存 | 直接复用 Pass 1 缓存，按 `phys_row = sl->phys_row0 + row * sl->phys_step` 注入；若缓存被连拍冲掉，从**未调色的 `slices[0]`**重算 |
| **胶片颗粒 / 扫描仪 USM** | 正常叠加并保存本帧 `seed_base` | 复用同一 `seed_base` 与 `phys_row` |
| **几何叠加层（日期水印 / 画框）** | **跳过**（仅当 `!raw.decimated` 时绘制）：估算视图纵向抽稀会压扁几何形状 | 仅在 Pass 2 全帧一次性绘制，且 `need_inv = (!do_lut \|\| plan.skip_step > 1u)`、`post_fp` 取 `do_inv = do_lut ? 0 : 1` |

---

## 四、极简照片插件快速接入模板（100% 无感 Core 托管）

```c
#include "s5_plugin_abi.h"
#include "common/s5_photo_cdu.h" /* 仅需 s5_photo_style_matches_lut / s5_cdu_row_inv 等辅助内联函数 */
#include "common/s5_lv_lut.h"
#include "common/s5_smp_pool.h"

static const S5CoreApi *s_api;
static S5PhotoHandle    s_photo_h = S5_PHOTO_INVALID_HANDLE;
static S5SmpPool        s_smp __attribute__((aligned(64)));
static uint32_t         s_w_stk[2][1024] __attribute__((aligned(64)));

static void my_on_photo_pass(void *ctx, S5PhotoPass *pass) {
    MyEffectCfg *cfg = (MyEffectCfg *)ctx;
    if (!cfg->enabled)
        return; /* 不修改 pass->modified，Core 不提交也不额外锁 Cache */

    for (uint32_t i = 0u; i < pass->slice_count; ++i) {
        const S5PhotoSlice *sl = &pass->slices[i];
        /* 用 s5_smp_pool_run(&s_smp, 1, sl->h, 16u, 64u, ...) 驱动 NEON 紧循环 */
        my_process_slice(sl, pass);
    }
    pass->modified        = 1u;
    pass->touched_partial = 0u; /* 仅局部区域改写（如纯水印）时置 1，Core 自动 do_inv=1 采样指纹 */
}

int s5_plugin_init(const S5CoreApi *api) {
    s_api = api;
    s5_smp_pool_init(&s_smp, s_w_stk, (uint32_t)sizeof(s_w_stk[0]), 4u);

    static const S5PhotoEffectSpec spec = {
        .plugin_fourcc = 0x4D594658u,
        .flags         = S5_PHOTO_FLAG_DECIMATED_NV16 | S5_PHOTO_FLAG_NV12,
        .min_w         = 1024u,
        .min_h         = 512u,
        .ctx           = &g_my_cfg,
        .process       = my_on_photo_pass,
    };
    s_photo_h = api->photo_register(&spec);
    return (s_photo_h == S5_PHOTO_INVALID_HANDLE) ? -1 : 0;
}

/* 参数切换时通知 Core 刷新活跃态与 cfg_gen；卸载时 api->photo_unregister(s_photo_h) */
```

---

## 五、JPEG EXIF `Software (0x0131)` 自动标注接口

Core 照片管线服务在 `07_postboot3.bin` 动态加载到 Low-VA `0x07707000`（魔数 `"LOAD"`）后，会通过自愈轮询机制挂接 IFD0 `Software (0x0131)` 字符串获取调用点 **`0x078B25EA`（`BL 0x078B043E`）**。插件无需了解任何 TIFF/IFD 结构细节，只需调用以下任一接口写入精简可打印 ASCII 标注：

- **回调内按张实时写入**：`if (pass->set_exif) pass->set_exif(pass, "Cinema TealOrange");`（在 `process()` 回调持锁上下文内零重入安全调用；若当前照片未生效则传 `0` 清除）；
- **配置变更时预先同步**：`api->photo_set_exif(s_photo_h, note);`（适合在构建 APP1 时序先于 CDU 的场景下预先就绪）；
- **零 CDU / DAG 开销纯 EXIF 模式**（`process = 0`）：只改 EXIF、完全绕开像素管线时，无需挂载 CDU 与 Still-DAG Hook：
  - **静态/事件同步型**：`spec.process = 0, spec.on_exif = 0`，随时调用 `api->photo_set_exif(h, note)` 更新；
  - **按张实时动态回调型**：`spec.process = 0, spec.on_exif = my_on_exif`（签名 `void my_on_exif(void *ctx, char *out_note, uint32_t cap)`），在 `0x078B25EA` 写入 EXIF 瞬间现场生成字符串（留空即本张跳过）。

```c
static void my_on_exif(void *ctx, char *out_note, uint32_t cap) {
    (void)ctx;
    /* Core 已预清零 out_note[0] = '\0'，最大可写 cap - 1 (47) 个 ASCII 字符 */
    snprintf(out_note, cap, "Lens 50mm f/1.8");
}

static const S5PhotoEffectSpec exif_only_spec = {
    .plugin_fourcc = 0x4C454E53u,
    .ctx           = &g_my_cfg,
    .process       = 0,           /* 完全旁路 CDU 与 Still-DAG */
    .on_exif       = my_on_exif,  /* 可设为 0，改用 api->photo_set_exif() 更新 */
};
```

Core 按槽位顺序拼接所有激活插件的非空标注，输出 `"Ver.#.# | <note1> / <note2>"`（最长 `63` 字符 + NUL 结尾），由原厂 `0x07855624` 自动把 `#.#` 回填为 **`"Ver.2.9 | Cinema TealOrange (50%) | TimeStamp"`**；当所有激活插件都未设置标注或全部关闭时，自动无缝回退原厂 **`"Ver.2.9  "`**。

---

## 六、机内流式解析 `.VLT` / `.CUB` / `.CUBE` 与 `A:\LUT\CACHE\*.S5L` 持久化缓存

`lut17.s5p` 原生兼容 `.S5L`（直读）、Panasonic `.VLT`（12-bit 整数）与 Adobe `.CUB` / exFAT `.CUBE`（9/17/33/65³ 浮点）：

- **文件名规则（遵守 [AGENTS.md](../AGENTS.md) FAT32 8.3 铁律）**：`<= 32 GB` FAT32 卡请使用 **`.S5L` / `.VLT` / `.CUB`**（3 字符扩展名、主名 `1..8` 字符，如 `PORTRA.VLT`、`KODAK23.CUB`）；`>= 64 GB` exFAT 卡也可直接放置长文件名 `.CUBE`。
- **任意文件名自动发现（两阶段保护遍历 `api->dir_list`）**：不再强制 `001.S5L` 编号或手写清单！启动时先按优先顺序读取 `LIST.TXT` / `S5L.TXT`（若存在），再通过 Core 的 **`api->dir_list`**（`0x065D3C72 / 0x065D3D62`）枚举 `A:\LUT\` 与 `B:\LUT\`——Phase 1 在非可重入 `fs_io_lock` 内纯内存过滤目录项（`CACHE/`）、隐藏/系统文件、`.` / `._*`、0 字节或 `> 16 MiB` 文件及合法扩展名，释放锁后再按字母序统一探测文件头（最多 256 个槽位）。
- **流式解析与切换时一次 Rebake**：借助 Core 暴露的流式文件接口 `file_open / file_read / file_write / file_seek / file_close`，切换槽位时按 `4 KiB` 分块流式解析（支持高达 `65³` 大 `.CUBE`），以纯定点 Q15 六面体插值在机内生成 **`9³ 0xBEEF`（Live View）+ `17³ / 33³ Direct-YCbCr`（SOOC JPEG）**，同时在堆内保留 100% 原表 `ycbcr_raw` 与 `beef9`，调整强度时仅做内存线性混合，零 SD 重读。
- **生效格调「匹配当前格调」（按 LUT 标注的照片风格筛选与生效）**：每个 LUT 可标注其适用的机身照片风格，标注名沿用松下 LUMIX Real Time LUT 约定（`STD` `VIVD` `NAT` `LCLASN` `FLAT` `LAND` `PORT` `MONO` `LMONO` `LMONOD` `LMONOS` `CNED2` `CNEV2` `709L` `2100HLG` `VLOG`）——来源依次为 `.S5L` 头 `+0x3F photo_style` 字节（`0` 未知，`1..16` 见 `plugins/lut17.c` `LUT_STYLE_*`；[`tools/bake_s5l.py`](../tools/bake_s5l.py) 自动读取 `.cube` 的 `#LUMIXPHOTOSTYLE <TAG>` 行，或用 `--style` 手动指定）、`.CUB` / `.CUBE` 文件头的 `#LUMIXPHOTOSTYLE <TAG>` 行，以及标题后缀 `(TAG)`（兜底，如 `Warm Skin (STD)`）。`生效格调` 选「匹配当前格调」时：取景快捷选择器只列出与当前照片风格（`0x08CC1864`，映射表见 `lut17_style_of_ps()`）匹配的 LUT 与未标注 LUT，已选 LUT 仅在相机处于其标注风格时生效（不符时直出原图，HUD 角标变灰并提示「格调不符」）；当前风格无匹配 LUT 或未归类时仅列出未标注 LUT。旧 `.S5L` 该字节恒为 `0`（未标注），「仅V-Log/自定」「全部照片格调」两档行为不变。
- **持久化缓存 (`A:\LUT\CACHE\*.S5L`)**：首次 Rebake 后自动按严格 FAT32 8.3 规范写回 `<A|B>:\LUT\CACHE\<id>.S5L`（`.VLT` 用后缀 `V`、`.CUB` 用 `C`、`.CUBE` 用 `E`；长名/含空格文件自动哈希为 `4字母+4HEX`，在 `reserved[0..19]` 写入 `"CACH"` + `src_size` + 首尾 `4 KiB` CRC32）；后续切回同一文件时通过 `S5_SEEK_SET` / `S5_SEEK_END` 做 O(1) 校验直接命中缓存，源文件大小或首尾变化时自动失效重烘（若仅原地修改超大 `.CUBE` 正文中间行且字节数完全不变，删去缓存文件后重新切入即可重建）。

## 七、实时视图合成（LVC）改平均：电子快门 Live ND（`lvcnd.s5p`）`[实机][反汇编][QEMU]`

`lvcnd.s5p` 为原厂实时视图合成（Live View Composite）增加逐帧平均。固定机位拍摄时，静止背景按原曝光亮度保留，运动轨迹随参与平均的帧数变淡。插件修改 RAW 合成结果，因此选择 RAW+JPEG 时，RW2 和机内 JPEG 都会应用平均。

平均 N 帧相当于同亮度下曝光时间延长 N 倍，即 ND N（log₂N 档）。插件没有预设 ND 档位，也不会自动停止：档位由实际参与合成的帧数决定，原厂合成画面上的 `x N` 计数就是当前的 ND 数。

### 安装与启用

1. 在已部署 Luminol 的 DC-S5 / DC-S5D V2.90 上使用。按[部署指南](NEW_CAMERA_DEPLOY_GUIDE.md)准备 SD 卡。自行构建时运行 `python3 tools/build_devkit.py --mod-only`，使用同一次构建生成的 `out/S5_DK.BIN` 和 `out/mods/lvcnd.s5p`。
2. 若一并更新 Core，将 `S5_DK.BIN` 放到卡根目录。将 `lvcnd.s5p` 放进卡上的 `MODS` 目录。在 `MODS/LIST.TXT` 中加入独立的一行 `lvcnd.s5p`，并保留现用插件的条目顺序。默认列表将它设为可选。
3. 开机后打开 **Luminol → 实时合成 → 合成方式**（该页只有这一项）。首次启用时为「取较亮(原厂)」，按 SET 切到「平均(Live ND)」。设置会保存，在下一次采集暗场时生效。如果这一项显示「未启用(固件不匹配)」，说明启动时固件指纹校验未通过，插件没有挂接，请核对机身固件和插件版本。

### 拍摄、保存与退出

1. 把机身转到 **M 档**，固定机位。需要两种文件时将画质设为 **RAW+JPEG**。打开 **照片 → 其他(照片)2 → 实时视图合成 → 开始**，设置光圈、单帧快门和 ISO。原厂限制：单帧快门 60 秒 – 1/1.6 秒，ISO 100–3200（开启扩展 ISO 时 50–3200）。
2. **第一次全按快门**，等待机身采集降噪用的暗场（机械快门动作一次，之后每帧都是电子快门）。之后调整快门或 ISO、切入回放都会使这个暗场失效，需要重新采集。
3. **第二次全按快门**开始合成。机身显示的合成帧数 `x N` 即当前 ND 数；想要 ND N 就合成 N 帧。
4. **再次全按快门**停止，等相机完成保存后按 **Q** 退出原厂实时视图合成。

[松下 DC-S5 使用说明书：实时视图合成](https://eww.pavc.panasonic.co.jp/dscoi/DC-S5/P_PP/DC-S5_DVQP2197ZD_full_eng.pdf#page=162)

### 对照、排查与恢复

- **对照两种合成**：固定机位、曝光和手动白平衡，用接近的帧数各拍一组「取较亮」和「平均」。排查颜色时先关闭 LUT，再比较光轨和背景。平均模式中的部分高光可能因单帧已剪切而偏品红，可先降低单帧曝光，例如收小光圈。相机仍沿用原厂的合成时长和拍摄条件。
- **合成跟不上**：每次平均合成结束时，插件在 Core 内存环形日志写一行 `[lvcnd] mean composite: N frames (NDN), M cut short`（不写入 SD 卡），连接 [DevLink](DEVLINK_USB_PTP.md) 后用 `python3 tools/s5_dev.py log` 读取。`M` 是被中止标志打断、没写完整的帧数，正常为 0。若 `M` 不为 0 或成片某块像旧帧残留，尝试更长的单帧快门。在 DC-S5D 上以最快的 1/1.6 秒连续合成 96 帧，`M = 0`。
- **恢复原厂取亮**：把「合成方式」切回「取较亮(原厂)」，下一次合成生效。如果要停用插件，保存并退出当前合成后关机，将 `LIST.TXT` 中的 `lvcnd.s5p` 注释掉再开机。使用 [DevLink](DEVLINK_USB_PTP.md) 热卸载时，先结束合成并让相机回到待机。

### 实现与验证

- 原厂拍摄模式选择器 `0x0681901A` 返回 `0x0801` 时采集暗场并锁定模式，后续 `0x0800` 为合成。作业 `0x06794970` 经 `bl @0x06794982` 调用 `0x06794B96`，将 `{new, acc, dst, w, h, stride}` 传给三个 RTOS 工作核（邮箱 `0x7C/0x7D/0x7E`）。累积与输出缓冲逐帧交换。工作循环 `0x06794B16` 经 `bl @0x06794B3E` 调用叶函数，每步处理 128 B 打包 Bayer 数据。每 16 B 包含九个 14-bit 样本和两个保留位。
- 原厂叶函数逐像素取较亮值。平均模式使用 `acc + (new − acc)/(k + 2)`，`k` 为暗场后的帧数。权重 `w = round(2^s/(k+2))`，移位 `s = 16 + floor(log2(k+2))`（上限 30），始终保留约 16 位有效数字：10 万帧内各帧最终权重偏差 ≤ 0.01%，100 万帧 ≤ 0.05%（`|new − acc| < 2^14`、`w ≤ 2^16`，乘积不溢出 int32）。xorshift 随机舍入让 14-bit 均值在长合成中保持无偏。舍入误差不随帧数累积，稳定在约 `0.6·√σ` LSB（`σ` 为单帧噪声，基础 ISO 暗部约 1 LSB）；因此 14-bit 累加器决定了噪声下限，暗部约 10 帧、高光约 150 帧后，画面噪声不再随帧数下降（动态模糊不受影响）。若前一帧因 `0x08AA021C` 中止而未写完整，插件在下一次分发时计入 `cut short`。
- 平均模式中单帧已剪切的高光（如手电直射）每帧都在 14-bit 上限，平均后再乘白平衡增益会偏品红；光学 ND 可在曝光前衰减高光。
- 已在 DC-S5D V2.90、128 GB exFAT 卡上完成上卡、重启、菜单确认和实拍验证。早期样张使用约 23 帧、每帧 `1/1.6` 秒，在 RW2 和 JPEG 中都能看到平均后的光轨；改用可变移位权重后再拍 `1/1.6` 秒 × 96 帧，无一帧被打断，JPEG / RW2 干净。
- 构建后可运行 `python3 tools/run_qemu_suite.py --only lvcnd`，用真实的 `0x06794B16` 工作循环逐位比对模型（8 项）：上游菜单、两种模式、平均像素比对、400 帧舍入、短帧与合成结束日志、`k = 40,000 / 1,000,000` 长合成权重和待机热卸载。运行会生成 `out/lvcnd_ui.png`。
