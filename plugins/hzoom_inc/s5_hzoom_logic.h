#ifndef S5_HZOOM_LOGIC_H
#define S5_HZOOM_LOGIC_H

/* 混合变焦 / 无级裁切变焦纯逻辑公共头文件（零外部依赖、Host ASan/UBSan + ARMv7 共用）
 *
 * 覆盖：
 *   - 有效 Bank-0 DRAM 指针检查（4 字节对齐 + 避开 MMIO / 越界尾区）
 *   - Q10 倍率换算与 S5M2 线性混合变焦插值（防 32 位整数溢出）
 *   - 0x0653D6E0 拍照调用方返回地址 lr 过滤（消除 r^2 双重裁切）
 *   - 3:2 原生 48x32 像素裁切三对宽高计算
 *   - EXIF 0xA405 (FocalLengthIn35mmFilm) 35mm 等效焦距计算（保留 0x920A 物理焦距）
 *   - 复用 common/s5_str.h 的防 uint32 回绕格式化输出
 */

#include <stdint.h>
#include "common/s5_str.h"

/* ========================= 常量与模式定义 ========================= */
#define HZ_Q10_ONE              1024u   /* 1.00x (Q10) */
#define HZ_Q10_MAX              3072u   /* 3.00x 实机验证安全上限 (1968x1312) */
#define HZ_PCT_MIN              100     /* 1.00x */
#define HZ_PCT_MAX              300     /* 3.00x */
#define HZ_PCT_STEP             5       /* 拨轮单格步进 0.05x */

#define HZ_MODE_OFF             0
#define HZ_MODE_HYBRID          1       /* 混合变焦：广角至长焦全程线性联动 */
#define HZ_MODE_CROP            2       /* 裁切变焦：手动无级裁切 (1.00x..3.00x) */
#define HZ_MODE_COUNT           3u

#define HZ_CROP_TRUE_PIXEL      0       /* 原生裁切像素 (3:2 按 48*u x 32*u 对齐，零插值) */
#define HZ_CROP_RATIO_ONLY      1       /* 仅传 Q10 倍率，保持原目标输出尺寸 */
#define HZ_CROP_STYLE_COUNT     2u

/* 0x0653D6E0 的两处静态拍照调用返回地址（BL 0x0653D6E0 下一条指令地址，去 Thumb 最低位） */
#define HZ_STILL_BOX2_RET_1     0x067991D0u /* 0x067991CC + 4 */
#define HZ_STILL_BOX2_RET_2     0x067992B2u /* 0x067992AE + 4 */

/* 检验指针是否位于 Bank-0 合法对齐 DRAM 区间（含 +0x80000000 非缓存别名，留出 1 MiB 尾余量防偏移回绕） */
static inline int hz_is_valid_dram_ptr(uint32_t p) {
    if ((p & 3u) != 0u) return 0;
    uint32_t low = p & 0x7FFFFFFFu;
    return (low >= 0x06000000u && low < 0x3FF00000u) ? 1 : 0;
}

/* 检验指针是否指向任意可读写 DRAM（允许 Bank-0 低/高别名与 Bank-1 Uncached 0xC0000000+，留出尾余量） */
static inline int hz_is_valid_any_dram_ptr(uint32_t p) {
    if (p >= 0x06000000u && p < 0x3FF00000u) return 1;
    if (p >= 0x86000000u && p < 0xBFF00000u) return 1;
    if (p >= 0xC0000000u && p < 0xFFF00000u) return 1;
    return 0;
}

/* 判定 0x0653D6E0 栈帧保存的返回地址是否属于静态拍照链路 */
static inline int hz_is_still_box2_caller(uint32_t raw_lr) {
    uint32_t lr = raw_lr & ~1u;
    return (lr == HZ_STILL_BOX2_RET_1 || lr == HZ_STILL_BOX2_RET_2) ? 1 : 0;
}

/* 判定视频规格 QID 是否属于 >4K 满宽读出模式（6K OG 0x00ED/EE、5.4K OG 0x00EF/F0、5.9K 0x00F1..F4 等）：
 * 与原厂 Guard 3 (0x064628D2 -> 0x066B709C res_cls=10/11) 对齐，满宽 >4K 视频禁止 Ex-Tele 裁切防死锁。 */
static inline int hz_is_over4k_video_qid(uint16_t raw_qid) {
    uint16_t qid = (uint16_t)(raw_qid & 0x7FFFu);
    return (qid >= 0x00EDu && qid <= 0x00F8u) ? 1 : 0;
}

/* 百分比 [100..300] -> Q10 [1024..3072] */
static inline uint32_t hz_pct_to_q10(int32_t pct) {
    if (pct <= HZ_PCT_MIN) return HZ_Q10_ONE;
    if (pct >= HZ_PCT_MAX) return HZ_Q10_MAX;
    uint32_t q10 = ((uint32_t)pct * HZ_Q10_ONE + 50u) / 100u;
    if (q10 < HZ_Q10_ONE) q10 = HZ_Q10_ONE;
    if (q10 > HZ_Q10_MAX) q10 = HZ_Q10_MAX;
    return q10;
}

/* 计算当前目标 Q10 倍率（OFF=1024, CROP=target, HYBRID=广角到长焦全程平滑线性插值） */
static inline uint32_t hz_compute_q10(int32_t mode, int32_t target_pct,
                                      uint16_t focal_x10, uint16_t fmin, uint16_t fmax) {
    if (mode == HZ_MODE_OFF) return HZ_Q10_ONE;

    uint32_t max_q10 = hz_pct_to_q10(target_pct);
    uint32_t q10 = HZ_Q10_ONE;

    if (mode == HZ_MODE_CROP) {
        q10 = max_q10;
    } else if (mode == HZ_MODE_HYBRID) {
        /* 仅当变焦镜头具备合法焦段范围 (fmax > fmin, <= 2000mm) 且实时焦距有效时线性插值 */
        if (fmin > 0u && fmax > fmin && fmax <= 2000u && focal_x10 > 0u) {
            uint32_t fmin_x10 = (uint32_t)fmin * 10u;
            uint32_t fmax_x10 = (uint32_t)fmax * 10u;
            uint32_t span     = fmax_x10 - fmin_x10;
            uint32_t f_cur    = (uint32_t)focal_x10;
            if (f_cur <= fmin_x10) {
                q10 = HZ_Q10_ONE;
            } else if (f_cur >= fmax_x10) {
                q10 = max_q10;
            } else if (span > 0u) {
                /* max_q10 - 1024 <= 2048, f_cur - fmin_x10 <= 20000 -> 乘积 <= 4.1e7，无溢出 */
                uint32_t num = (max_q10 - HZ_Q10_ONE) * (f_cur - fmin_x10);
                q10 = HZ_Q10_ONE + (num / span);
            }
        }
    }

    if (q10 < HZ_Q10_ONE) q10 = HZ_Q10_ONE;
    if (q10 > HZ_Q10_MAX) q10 = HZ_Q10_MAX;
    return q10;
}

/* 计算 3:2 原生 48x32 裁切输出宽高及虚拟放大宽高；返回 1 表示应用原生像素裁切，0 表示保持原尺寸 */
static inline int hz_compute_crop_dims(int32_t crop_style, uint16_t orig_w, uint16_t orig_h,
                                       uint32_t eff_q10,
                                       uint16_t *out_w, uint16_t *out_h,
                                       uint16_t *out_sc_w, uint16_t *out_sc_h) {
    if (!out_w || !out_h || !out_sc_w || !out_sc_h) return 0;
    *out_w = orig_w;
    *out_h = orig_h;
    *out_sc_w = orig_w;
    *out_sc_h = orig_h;

    if (crop_style != HZ_CROP_TRUE_PIXEL || eff_q10 <= HZ_Q10_ONE) return 0;
    if (orig_w < 4000u || orig_w > 6000u) return 0;
    if ((uint32_t)orig_w * 2u != (uint32_t)orig_h * 3u) return 0;

    uint32_t units = (125u * HZ_Q10_ONE) / eff_q10;
    if (units > 125u) units = 125u;
    if (units < 41u)  units = 41u;

    uint16_t new_w = (uint16_t)(48u * units);
    uint16_t new_h = (uint16_t)(32u * units);
    uint16_t sc_w  = (uint16_t)((((uint32_t)new_w * eff_q10) >> 10) & 0xFFFEu);
    uint16_t sc_h  = (uint16_t)((((uint32_t)new_h * eff_q10) >> 10) & 0xFFFEu);

    *out_w    = new_w;
    *out_h    = new_h;
    *out_sc_w = sc_w;
    *out_sc_h = sc_h;
    return 1;
}

/* 计算 EXIF 0xA405 (FocalLengthIn35mmFilm) 裁切后等效焦距 (mm)；返回 0 表示保持原厂值不变 */
static inline uint16_t hz_compute_exif_35mm(uint16_t orig_mm, uint16_t fx10, uint32_t q10) {
    if (q10 <= HZ_Q10_ONE) return 0u;
    if (q10 > HZ_Q10_MAX) q10 = HZ_Q10_MAX;

    uint32_t eq_mm = 0u;
    if (orig_mm > 0u) {
        uint32_t phys_mm = ((uint32_t)fx10 + 5u) / 10u;
        int32_t diff = (int32_t)orig_mm - (int32_t)phys_mm;
        if (fx10 > 0u && fx10 <= 20000u && diff >= -1 && diff <= 1) {
            /* 全画幅 1:1 场景使用 0.1mm 精度乘法避免二次舍入误差 */
            eq_mm = ((uint32_t)fx10 * q10 + 5120u) / 10240u;
        } else {
            /* 保留原厂 APS-C 1.5x 等效系数再乘以当前裁切倍率 */
            eq_mm = ((uint32_t)orig_mm * q10 + 512u) >> 10;
        }
    } else if (fx10 > 0u && fx10 <= 20000u) {
        eq_mm = ((uint32_t)fx10 * q10 + 5120u) / 10240u;
    }

    if (eq_mm == 0u) return 0u;
    if (eq_mm > 65535u) eq_mm = 65535u;
    return (uint16_t)eq_mm;
}

/* 将 Q10 倍率格式化为 "1.50x" 形式（复用防回绕 s5_str_append*） */
static inline void hz_append_q10_x(char *dst, uint32_t *pos, uint32_t cap, uint32_t q10) {
    if (q10 > 0x00FFFFFFu) q10 = 0x00FFFFFFu;
    uint32_t x100 = (q10 * 100u + 512u) >> 10;
    uint32_t ip = x100 / 100u;
    uint32_t fp = x100 % 100u;
    s5_str_append_u32(dst, pos, cap, ip);
    s5_str_append_ch(dst, pos, cap, '.');
    if (fp < 10u) s5_str_append_ch(dst, pos, cap, '0');
    s5_str_append_u32(dst, pos, cap, fp);
    s5_str_append_ch(dst, pos, cap, 'x');
}

#endif /* S5_HZOOM_LOGIC_H */
