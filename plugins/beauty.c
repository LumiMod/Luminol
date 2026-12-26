/* beauty.c — 机内瘦身版去瑕疵插件 (beauty.s5p)
 *
 * 算法与 PC 端 bty_slim.c 相同：
 *   1/8~1/4 分辨率掩膜（局部最大值检测 + 大尺度盒滤填充 + 羽化）
 *   全分辨率只扫两遍：下采样、融合（按格常数偏移，保纹理、无涂抹感）
 *
 * 可调项（调整栏）：
 *   强度       0..100  —— 决定工作分辨率与阈值
 *   整体提亮   0..40
 *   泛红淡化   0..100
 *   保留痣     开/关
 */
#include "s5_plugin_abi.h"
#include <stddef.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
/* 逐格横向归约在 Cortex-A7 上比标量更慢，默认关闭；置 1 可重新启用 */
#define BTY_NEON_DOWN 0
#if !BTY_NEON_DOWN
#undef BTY_NEON
#else
#define BTY_NEON 1
#endif

#define FOURCC_BTY 0x31595442u /* "BTY1" */

static const S5SysSvc   *s_sys;
static const S5PhotoSvc *s_ph;
static const S5UiSvc    *s_ui;
static const S5KvSvc    *s_kv;
static const S5HeapSvc  *s_hp;
static const S5KeySvc   *s_key;
/* 照片回调内严禁阻塞式 SD I/O（会卡死编码线程 -> 黑屏），故不在此写日志 */
#define BTY_DCACHE 0
static S5KeyHandle s_dial_l = S5_KEY_INVALID_HANDLE, s_dial_r = S5_KEY_INVALID_HANDLE;


static S5KvHandle    s_kvh = 0;
static S5PhotoHandle s_handle = S5_PHOTO_INVALID_HANDLE;
static S5UiHandle    s_page;

static int32_t s_enable = 1;
static int32_t s_lift   = 0;
static int32_t s_red    = 60;
static int32_t s_keep   = 1;
static int32_t s_auto   = 0;   /* 1 = 有界自动微调 */
static int32_t s_mode   = 1;   /* 0自然 1标准 2人像 3强效 4自定义 */

/* 去瑕疵没有对外"强度"项：级别由预设决定，自定义时用固定最优级别 */
#define BTY_LEVEL_FIXED  90
/* 工作区在 on_register 一次性分配（>=16KiB 走 Core 托管堆）。
 * 绝不能在照片回调里 alloc/free：回调持 CDU 锁，再抢堆锁会与编码线程锁序反转而死锁。 */
#define BTY_WS_BYTES     (4608u * 1024u)   /* 4.5 MiB：24MP(6000x3368)需约4MB，给共享堆留余量 */

/* 预设：{级别, 整体提亮, 泛红淡化, 检测阈值, 增益, 修复上限, 保留痣} */
static const uint8_t k_preset[4][7] = {
    { 65,  0,  40,  8, 125, 53, 1 },    /* 自然 */
    { 80, 17,  60,  7, 140, 62, 1 },    /* 标准（你调参台定的值：提亮17/泛红60/保痣） */
    { 90,  3,  80,  7, 150, 58, 1 },    /* 人像 */
    {100,  4, 100,  5, 160, 60, 1 },    /* 强效 */
};

static void apply_preset(int m)
{
    if (m < 0 || m > 3) return;
    s_lift = k_preset[m][1];
    s_red  = k_preset[m][2];
    s_keep = k_preset[m][6];
}

static void *s_ws = 0;
static uint16_t *s_fxL = 0, *s_wxL = 0;
static const uint8_t *s_nz = 0;
static uint32_t s_cell_inv = 0;
static uint32_t s_ws_bytes = 0;

/* ---------------- 基础工具 ---------------- */
static int bi_cl(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void box_h(const uint8_t *s, int ss, uint8_t *d, int ds, int w, int h, int r)
{
    int x, y;
    uint32_t inv = (((uint32_t)1 << 16) / (uint32_t)(2 * r + 1)) + 1u;
    for (y = 0; y < h; ++y) {
        const uint8_t *sr = s + (size_t)y * (size_t)ss;
        uint8_t *dr = d + (size_t)y * (size_t)ds;
        int sum = 0;
        for (x = -r; x <= r; ++x) sum += sr[bi_cl(x, 0, w - 1)];
        for (x = 0; x < w; ++x) {
            dr[x] = (uint8_t)(((uint32_t)sum * inv + 0x8000u) >> 16);
            sum += sr[bi_cl(x + r + 1, 0, w - 1)] - sr[bi_cl(x - r, 0, w - 1)];
        }
    }
}
static void box_v(const uint8_t *s, int ss, uint8_t *d, int ds, int w, int h, int r, int32_t *cs)
{
    int x, y;
    uint32_t inv = (((uint32_t)1 << 16) / (uint32_t)(2 * r + 1)) + 1u;
    for (x = 0; x < w; ++x) {
        int sum = 0;
        for (y = -r; y <= r; ++y) sum += s[(size_t)bi_cl(y, 0, h - 1) * (size_t)ss + (size_t)x];
        cs[x] = sum;
    }
    for (y = 0; y < h; ++y) {
        const uint8_t *add = s + (size_t)bi_cl(y + r, 0, h - 1) * (size_t)ss;
        const uint8_t *sub = s + (size_t)bi_cl(y - r - 1, 0, h - 1) * (size_t)ss;
        uint8_t *dr = d + (size_t)y * (size_t)ds;
        for (x = 0; x < w; ++x) {
            cs[x] += (int)add[x] - (int)sub[x];
            dr[x] = (uint8_t)(((uint32_t)cs[x] * inv + 0x8000u) >> 16);
        }
    }
}
static void max_h(const uint8_t *s, int ss, uint8_t *d, int ds, int w, int h, int r)
{
    int x, y, k;
    for (y = 0; y < h; ++y) {
        const uint8_t *sr = s + (size_t)y * (size_t)ss;
        uint8_t *dr = d + (size_t)y * (size_t)ds;
        for (x = 0; x < w; ++x) {
            int m = 0;
            for (k = -r; k <= r; ++k) { int v = sr[bi_cl(x + k, 0, w - 1)]; if (v > m) m = v; }
            dr[x] = (uint8_t)m;
        }
    }
}
static void max_v(const uint8_t *s, int ss, uint8_t *d, int ds, int w, int h, int r)
{
    int x, y, k;
    for (y = 0; y < h; ++y) {
        uint8_t *dr = d + (size_t)y * (size_t)ds;
        for (x = 0; x < w; ++x) {
            int m = 0;
            for (k = -r; k <= r; ++k) { int v = s[(size_t)bi_cl(y + k, 0, h - 1) * (size_t)ss + (size_t)x]; if (v > m) m = v; }
            dr[x] = (uint8_t)m;
        }
    }
}

/* ---------------- 单个 pass 的处理 ---------------- */
static int beauty_apply(uint8_t *Y, int ys, uint8_t *C, int cs, int w, int h)
{
    int hit_cells = 0;
    int S, w2, h2, x, y;
    size_t n;
    uint8_t *Yl, *Lm, *M, *Tmp, *Dmx, *Mn, *Clb;
    int32_t *csum;
    int t_dark, gain, y_max, red, keep, i;
    int level = (s_mode < 4) ? (int)k_preset[s_mode][0] : BTY_LEVEL_FIXED;
    int lift_u = bi_cl((int)s_lift, 0, 40);

    if (level == 0 || w < 64 || h < 64) return 0;
    if (level >= 91)      S = 4;
    else if (level >= 61) S = 6;
    else                  S = 8;
    if (s_mode < 4) {
        /* 预设档：阈值/增益/上限直接用预设表里的值（调参台定出来的） */
        t_dark = (int)k_preset[s_mode][3];
        gain   = (int)k_preset[s_mode][4];
        y_max  = (int)k_preset[s_mode][5];
    } else {
        t_dark = (S == 8) ? (10 - level / 20) : (8 - (level - 60) / 20);
        if (t_dark < 5) t_dark = 5;
        gain = 60 + level;
        y_max = 40 + level / 5;
    }
    red = bi_cl((int)s_red, 0, 100);
    keep = s_keep ? 1 : 0;

    w2 = w / S; h2 = h / S;
    if (w2 < 8 || h2 < 8) return 0;
    {
        uint32_t inv = (65536u / (uint32_t)(S * S)) + 1u;   /* 每格平均用乘倒数，避免 SDIV */
        s_cell_inv = inv;
    }
    n = (size_t)w2 * (size_t)h2;

    if (!s_ws) return 0;
    if (n * 7u + 8u * (size_t)w + 8192u > (size_t)s_ws_bytes) return 0;   /* 超出预分配 -> 跳过，不在回调里分配 */
    Yl = (uint8_t *)s_ws; Lm = Yl + n; M = Lm + n; Tmp = M + n; Dmx = Tmp + n; Mn = Dmx + n; Clb = Mn + n;
    csum = (int32_t *)(void *)(Clb + n);
    {   /* 列查找表：消掉融合循环里每像素两次整数除法（ARM 上很贵） */
        uint16_t *fxL = (uint16_t *)(void *)(csum + w);
        uint16_t *wxL = fxL + w;
        for (x = 0; x < w; ++x) {
            int fx = x / S; if (fx > w2 - 2) fx = w2 - 2;
            fxL[x] = (uint16_t)fx;
            wxL[x] = (uint16_t)((x - fx * S) * 256 / S);
        }
        s_fxL = fxL; s_wxL = wxL;
    }

    /* ① 下采样 + 每格原始最小值（痣保护） */
#ifdef BTY_NEON
    {
        const uint8x8_t msk = (S == 8) ? vdup_n_u8(0xFF)
                            : (S == 6) ? vcreate_u8(0x0000FFFFFFFFFFFFull)
                                       : vcreate_u8(0x00000000FFFFFFFFull);
        const uint8x8_t mskm = vmvn_u8(msk);   /* 补位：求和为 0、求最小值为 255 */
        int xe = w2;
        if (S < 8) { xe = w2 - 1; if (xe < 0) xe = 0; }   /* 最后一格可能越界，留标量 */
        for (y = 0; y < h2; ++y) {
            uint8_t *yl = Yl + (size_t)y * (size_t)w2;
            uint8_t *mnl = Mn + (size_t)y * (size_t)w2;
            for (x = 0; x < xe; ++x) {
                int r;
                uint32_t tot = 0;
                uint8x8_t vmin = vdup_n_u8(255);
                const uint8_t *base = Y + (size_t)(y * S) * (size_t)ys + (size_t)(x * S);
                for (r = 0; r < S; ++r) {
                    uint8x8_t v = vld1_u8(base + (size_t)r * (size_t)ys);
                    uint16x8_t w16;
                    uint32x4_t a;
                    uint32x2_t b;
                    vmin = vmin_u8(vmin, vorr_u8(v, mskm));   /* 同时求格内最小值（痣保护） */
                    w16 = vmovl_u8(vand_u8(v, msk));
                    a = vpaddlq_u16(w16);
                    b = vadd_u32(vget_low_u32(a), vget_high_u32(a));
                    b = vpadd_u32(b, b);
                    tot += (uint32_t)vget_lane_u32(b, 0);
                }
                vmin = vpmin_u8(vmin, vmin);
                vmin = vpmin_u8(vmin, vmin);
                yl[x] = (uint8_t)((tot * s_cell_inv) >> 16);
                mnl[x] = (uint8_t)vget_lane_u8(vmin, 0);
                Clb[(size_t)y * (size_t)w2 + x] = C[(size_t)(y * S) * (size_t)cs + (size_t)((x * S) & ~1)];
            }
            for (; x < w2; ++x) {   /* 尾部标量 */
                int sy, sx, acc = 0, mnv = 255;
                for (sy = 0; sy < S; ++sy) {
                    const uint8_t *row = Y + (size_t)(y * S + sy) * (size_t)ys;
                    for (sx = 0; sx < S; ++sx) { int v = row[x * S + sx]; if (v < mnv) mnv = v; acc += v; }
                }
                yl[x] = (uint8_t)(((uint32_t)acc * s_cell_inv) >> 16);
                mnl[x] = (uint8_t)mnv;
                Clb[(size_t)y * (size_t)w2 + x] = C[(size_t)(y * S) * (size_t)cs + (size_t)((x * S) & ~1)];
            }
        }
    }
#else
    for (y = 0; y < h2; ++y) {
        uint8_t *yl = Yl + (size_t)y * (size_t)w2;
        uint8_t *mnl = Mn + (size_t)y * (size_t)w2;
        for (x = 0; x < w2; ++x) {
            int sy, sx, acc = 0, mnv = 255;
            for (sy = 0; sy < S; ++sy) {
                const uint8_t *row = Y + (size_t)(y * S + sy) * (size_t)ys;
                for (sx = 0; sx < S; ++sx) {
                    int v = row[x * S + sx];
                    if (v < mnv) mnv = v;
                    acc += v;
                }
            }
            yl[x] = (uint8_t)(((uint32_t)acc * s_cell_inv) >> 16);
            mnl[x] = (uint8_t)mnv;
            Clb[(size_t)y * (size_t)w2 + x] = C[(size_t)(y * S) * (size_t)cs + (size_t)((x * S) & ~1)];
        }
    }
#endif

    /* ①b 有界自动微调：皮肤中位亮度 -> 微调提亮；高频能量 -> 降强度防噪 */
    if (s_auto) {
        uint32_t hist[32];
        long cnt = 0, acc = 0, hf = 0, nlv = 0;
        int yskin = 128, noise, fac = 100;
        for (i = 0; i < 32; ++i) hist[i] = 0u;
        for (y = 0; y < h2; ++y) {
            const uint8_t *yl = Yl + (size_t)y * (size_t)w2;
            for (x = 0; x < w2; ++x) {
                int v = yl[x];
                if (v > 55 && v < 248) { hist[v >> 3]++; cnt++; }
                if (x > 0) { int d = (int)yl[x] - (int)yl[x - 1]; if (d < 0) d = -d; hf += d; nlv++; }
            }
        }
        if (cnt > 0) {
            for (i = 0; i < 32; ++i) { acc += (long)hist[i]; if (acc * 2 >= cnt) { yskin = (i << 3) + 4; break; } }
        }
        noise = (nlv > 0) ? (int)(hf / nlv) : 0;
        if (noise >= 6)      fac = 60;
        else if (noise >= 4) fac = 80;
        level = bi_cl(level * fac / 100, 0, 100);
        if (yskin < 110)      lift_u = bi_cl(lift_u + 2, 0, 40);
        else if (yskin > 170) lift_u = bi_cl(lift_u - 2, 0, 40);
    }

    /* ② 检测：局部最大值 - 自身 */
    max_h(Yl, w2, Tmp, w2, w2, h2, 2);
    max_v(Tmp, w2, Dmx, w2, w2, h2, 2);
    box_h(Yl, w2, Tmp, w2, w2, h2, 8);
    box_v(Tmp, w2, Lm, w2, w2, h2, 8, csum);   /* 大尺度肤色（填充基准） */

    for (y = 0; y < h2; ++y) {
        const uint8_t *yl = Yl + (size_t)y * (size_t)w2;
        const uint8_t *dx = Dmx + (size_t)y * (size_t)w2;
        const uint8_t *cl = Clb + (size_t)y * (size_t)w2;   /* 盒内已取好的 Cb（顺序读） */
        uint8_t *m = M + (size_t)y * (size_t)w2;
        for (x = 0; x < w2; ++x) {
            int d = (int)dx[x] - (int)yl[x];
            int cbv = cl[x];
            int v = 0;
            if (cbv > 70 && cbv < 140 && yl[x] > 55 && yl[x] < 248 && d > t_dark) {
                v = (d - t_dark) * gain;
                if (v > 255) v = 255;
            }
            m[x] = (uint8_t)v;
        }
    }

    /* ③ 羽化 */
    box_h(M, w2, Tmp, w2, w2, h2, 2);
    box_v(Tmp, w2, M, w2, w2, h2, 2, csum);

    /* ③b 痣保护（在羽化之后，避免渗回） */
    if (keep) {
        for (y = 0; y < h2; ++y) {
            const uint8_t *mnl = Mn + (size_t)y * (size_t)w2;
            uint8_t *m = M + (size_t)y * (size_t)w2;
            for (x = 0; x < w2; ++x) if (mnl[x] < 98) m[x] = 0;
        }
    }

    /* ③c 标记非空掩膜行（复用 Mn 前部，痣保护已用完） */
    {
        uint8_t *nz = Mn;
        for (y = 0; y < h2; ++y) {
            const uint8_t *m = M + (size_t)y * (size_t)w2;
            int any = 0;
            for (x = 0; x < w2; ++x) if (m[x]) { any = 1; hit_cells++; }
            nz[y] = (uint8_t)any;
        }
        s_nz = nz;
    }

    /* ④ 融合（逐行，掩膜双线性上采样） */
    {
    int last_fy = -1;
    uint8_t *Lrow = Tmp;   /* 复用 Tmp 前 w2 字节：每格修复量 */
    for (y = 0; y < h; ++y) {
        uint8_t *yr = Y + (size_t)y * (size_t)ys;
        uint8_t *cr_row = C + (size_t)y * (size_t)cs;
        int fy = y / S; if (fy > h2 - 2) fy = h2 - 2;
        if (!s_nz[fy] && !s_nz[fy + 1]) {
            /* 整行无掩膜：只做整体提亮（紧凑循环，不碰掩膜/色度） */
            if (lift_u) {
                int lv = lift_u;
                for (x = 0; x < w; ++x) {
                    int vv = (int)yr[x] + lv;
                    yr[x] = (uint8_t)(vv > 255 ? 255 : vv);
                }
            }
            continue;
        }
        int wy = (y - fy * S) * 256 / S, iwy = 256 - wy;
        const uint8_t *m0 = M + (size_t)fy * (size_t)w2;
        const uint8_t *m1 = M + (size_t)(fy + 1) * (size_t)w2;
        const uint8_t *l0 = Lm + (size_t)fy * (size_t)w2;
        const uint8_t *l1 = Lm + (size_t)(fy + 1) * (size_t)w2;
        const uint8_t *g0 = Yl + (size_t)fy * (size_t)w2;
        const uint8_t *g1 = Yl + (size_t)(fy + 1) * (size_t)w2;
        if (fy != last_fy) {          /* 每 S 行算一次每格修复量，融合内不再做 4 次载入 + 钳制 */
            last_fy = fy;
            for (i = 0; i < w2; ++i) {
                int lv = ((int)l0[i] + (int)l1[i]) >> 1;
                int bs = ((int)g0[i] + (int)g1[i]) >> 1;
                int v = lv - bs;
                if (v < 0) v = 0;
                if (v > y_max) v = y_max;
                Lrow[i] = (uint8_t)v;
            }
        }
        for (x = 0; x < w; ) {
            int fx = (int)s_fxL[x];
            int wx = (int)s_wxL[x];
            if (!lift_u && !m0[fx] && !m0[fx + 1] && !m1[fx] && !m1[fx + 1]) {
                int xe = (fx + 1) * S;      /* 整格无掩膜：整块跳过，避免读写 20MB */
                if (xe > w) xe = w;
                x = xe;
                continue;
            }
            int mm = (((m0[fx] * (256 - wx) + m0[fx + 1] * wx) >> 8) * iwy
                    + ((m1[fx] * (256 - wx) + m1[fx + 1] * wx) >> 8) * wy) >> 8;
            int add = 0, v;
            if (mm > 0) {
                add = ((int)Lrow[fx] * mm) >> 8;
            }
            if (lift_u) add += lift_u;
            if (add) {
                v = (int)yr[x] + add;
                yr[x] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
            /* 泛红淡化：色度 2 像素共享，只在偶数 x 写 */
            if (red && mm > 0 && ((x & 1) == 0)) {
                int cidx = x + 1;
                int cbv = cr_row[x], crv = cr_row[cidx];
                int avg = (cbv + crv) >> 1;
                (void)avg;
                {
                    int tgt = (l0[fx] + l1[fx]) >> 1;   /* 用亮度基准近似判断该处是否为皮肤 */
                    int dc = crv - 128 - (tgt - 150) / 4;
                    if (dc > 2 && crv > 130 && crv < 180) {
                        int cc = (dc * mm >> 8) * red / 100;
                        v = crv - cc;
                        cr_row[cidx] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                    }
                }
            }
            ++x;
        }
    }
    }   /* end fusion scope */
    return hit_cells;
}

/* ---------------- 照片回调 ---------------- */
static void beauty_process(void *ctx, S5PhotoPass *pass)
{
    uint32_t i;
    (void)ctx;
    if (!pass || !s_enable) return;
    if (pass->is_est) return;          /* 估测视图不处理，等 full pass（省一半时间） */
    if (!pass->y_va || !pass->c_va) return;
    if (pass->w < 256 || pass->h < 64) return;
    for (i = 0; i < pass->slice_count && i < S5_PHOTO_MAX_SLICES; ++i) {
        S5PhotoSlice *sl = &pass->slices[i];
        if (!sl->y_va || sl->h == 0) continue;
        if (beauty_apply((uint8_t *)(uintptr_t)sl->y_va, (int)sl->ys,
                         (uint8_t *)(uintptr_t)sl->c_va, (int)sl->cs,
                         (int)pass->w, (int)sl->h) > 0)
            pass->modified = 1;
#if BTY_DCACHE
        /* 规范第 7 条：写共享 YUV 缓冲后必须回写缓存 */
        if (s_sys && s_sys->dcache_clean) {
            if (pass->y_cached)
                s_sys->dcache_clean(sl->y_va, (uint32_t)((size_t)sl->h * (size_t)sl->ys));
            if (pass->c_cached && s_red)
                s_sys->dcache_clean(sl->c_va, (uint32_t)((size_t)sl->h * (size_t)sl->cs));
        }
#endif
    }
#if BTY_LOG
    {   /* 诊断日志（默认关闭） */
        char *p = s_logline;
        s_shot_no++;
        p = bty_put(p, "shot ");
        p = bty_num(p, s_shot_no);
        p = bty_put(p, " w=");   p = bty_num(p, pass->w);
        p = bty_put(p, " h=");   p = bty_num(p, pass->h);
        p = bty_put(p, " sl=");  p = bty_num(p, pass->slice_count);
        p = bty_put(p, " act="); p = bty_num(p, pass->action);
        p = bty_put(p, " est="); p = bty_num(p, pass->is_est);
        p = bty_put(p, " dec="); p = bty_num(p, pass->decimated);
        p = bty_put(p, " hit="); p = bty_num(p, s_last_hit);
        p = bty_put(p, " nz=");  p = bty_num(p, s_last_nz);
        p = bty_put(p, "\n");
        *p = '\0';
        bty_log(s_logline);
    }
#endif
    if (pass->set_exif) {
        char note[24];
        note[0] = 'B'; note[1] = 'T'; note[2] = 'Y'; note[3] = '\0';
        pass->set_exif(pass, note);
    }
}

/* ---------------- UI 存取 ---------------- */
static void save_cfg(void);
static int32_t get_enable(void *c) { (void)c; return s_enable; }
static void set_enable(void *c, int32_t v)
{
    (void)c;
    s_enable = v ? 1 : 0;
    if (s_ph && s_handle >= 0) {
        s_ph->set_active(s_handle, s_enable);      /* 真正停用照片回调 */
        if (!s_enable) s_ph->set_exif(s_handle, ""); /* 清掉粘住的 BTY 标记 */
    }
    save_cfg();
}
static int32_t get_lift(void *c) { (void)c; return s_lift; }
static void set_lift(void *c, int32_t v) { (void)c; s_lift = bi_cl(v, 0, 40); s_mode = 4; save_cfg(); }
static int32_t get_red(void *c) { (void)c; return s_red; }
static void set_red(void *c, int32_t v) { (void)c; s_red = bi_cl(v, 0, 100); s_mode = 4; save_cfg(); }
static int32_t get_mode(void *c) { (void)c; return s_mode; }
static void set_mode(void *c, int32_t v) { (void)c; v = bi_cl(v, 0, 4); s_mode = v; if (v < 4) apply_preset(v); save_cfg(); }
static int32_t get_auto(void *c) { (void)c; return s_auto; }
static void set_auto(void *c, int32_t v) { (void)c; s_auto = v ? 1 : 0; save_cfg(); }
static int32_t get_keep(void *c) { (void)c; return s_keep; }
static void set_keep(void *c, int32_t v) { (void)c; s_keep = v ? 1 : 0; save_cfg(); }

static void save_cfg(void)
{
    if (!s_kv || !s_kvh) return;
    s_kv->set_i32(s_kvh, "en", s_enable);
    s_kv->set_i32(s_kvh, "lf", s_lift);
    s_kv->set_i32(s_kvh, "rd", s_red);
    s_kv->set_i32(s_kvh, "km", s_keep);
    s_kv->set_i32(s_kvh, "au", s_auto);
    s_kv->set_i32(s_kvh, "md", s_mode);
    s_kv->flush();
}
static void load_cfg(void)
{
    int32_t v;
    if (!s_kv || !s_kvh) return;
    if (s_kv->get_i32(s_kvh, "en", &v) == 0) s_enable = v ? 1 : 0;
    if (s_kv->get_i32(s_kvh, "lf", &v) == 0) s_lift = bi_cl(v, 0, 40);
    if (s_kv->get_i32(s_kvh, "rd", &v) == 0) s_red = bi_cl(v, 0, 100);
    if (s_kv->get_i32(s_kvh, "km", &v) == 0) s_keep = v ? 1 : 0;
    if (s_kv->get_i32(s_kvh, "au", &v) == 0) s_auto = v ? 1 : 0;
    if (s_kv->get_i32(s_kvh, "md", &v) == 0) s_mode = bi_cl(v, 0, 4);
}

/* ---------------- 后拨盘切换模式 ---------------- */
static int dial_cb(void *ctx, const S5KeyEvent *ev)
{
    int step = (int)(intptr_t)ctx;
    int nm;
    if (!ev) return S5_KEY_PASS;
    if (ev->rear_dial_delta) step = (ev->rear_dial_delta > 0) ? 1 : -1;
    if (!s_ui || !s_ui->is_open || !s_ui->is_open()) return S5_KEY_PASS;
    nm = bi_cl((int)s_mode + step, 0, 3);     /* 只在四个预设间循环 */
    if (nm != (int)s_mode) {
        s_mode = nm;
        apply_preset(nm);
        if (s_ui->mark_cfg_dirty) s_ui->mark_cfg_dirty();
        if (s_ui->invalidate)     s_ui->invalidate();
        if (s_ui->toast)          s_ui->toast(nm == 0 ? "自然" : nm == 1 ? "标准" : nm == 2 ? "人像" : "强效", 600);
    }
    return S5_KEY_CONSUME;
}

/* ---------------- 注册 ---------------- */
static int beauty_on_register(const S5PluginCtx *ctx)
{
    static const S5PhotoEffectSpec spec = {
        .plugin_fourcc = FOURCC_BTY,
        .flags = S5_PHOTO_FLAG_DECIMATED_NV16,
        .min_w = 1024, .min_h = 512,
        .ctx = 0,
        .process = beauty_process,
        .on_exif = 0,
    };
    static const S5UiItemSpec it_en = {
        .plugin_fourcc = FOURCC_BTY, .item_id = 1, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "去瑕疵",
        .ctx = 0, .get_val = get_enable, .set_val = set_enable,
    };
    static const char *const k_mode_labels[5] = { "自然", "标准", "人像", "强效", "自定义" };
    static const S5UiItemSpec it_md = {
        .plugin_fourcc = FOURCC_BTY, .item_id = 6, .kind = S5_UI_ENUM,
        .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "模式",
        .enum_labels = k_mode_labels, .enum_count = 5,
        .ctx = 0, .get_val = get_mode, .set_val = set_mode,
    };
    static const S5UiItemSpec it_au = {
        .plugin_fourcc = FOURCC_BTY, .item_id = 7, .kind = S5_UI_TOGGLE,
        .flags = 0, .label = "自动微调",
        .ctx = 0, .get_val = get_auto, .set_val = set_auto,
    };
    static const S5UiItemSpec it_lf = {
        .plugin_fourcc = FOURCC_BTY, .item_id = 3, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "整体提亮",
        .int_min = 0, .int_max = 40, .int_step = 1, .int_fast_step = 4,
        .ctx = 0, .get_val = get_lift, .set_val = set_lift,
    };
    static const S5UiItemSpec it_rd = {
        .plugin_fourcc = FOURCC_BTY, .item_id = 4, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "泛红淡化",
        .int_min = 0, .int_max = 100, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
        .ctx = 0, .get_val = get_red, .set_val = set_red,
    };
    static const S5UiItemSpec it_km = {
        .plugin_fourcc = FOURCC_BTY, .item_id = 5, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_HIGHLIGHT_ON, .label = "保留痣",
        .ctx = 0, .get_val = get_keep, .set_val = set_keep,
    };

    s_sys   = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_ph    = (const S5PhotoSvc *)ctx->query_service(S5_SVC_PHOTO, 1u);
    s_ui    = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 1u);
    s_kv    = (const S5KvSvc *)ctx->query_service(S5_SVC_KV, 1u);
    s_hp    = (const S5HeapSvc *)ctx->query_service(S5_SVC_HEAP, 1u);
    s_key   = (const S5KeySvc *)ctx->query_service(S5_SVC_KEY, 1u);
    if (!s_sys || !s_ph || !s_hp) return -1;

    if (s_kv) { s_kvh = s_kv->open_self(); load_cfg(); }
    if (s_mode < 4) apply_preset((int)s_mode);   /* 开机按模式应用预设（lift/red 必须跟着模式走） */

    if (s_hp && s_hp->alloc && !s_ws) {   /* 一次性 6 MiB 工作区，回调内不再分配 */
        s_ws = s_hp->alloc(BTY_WS_BYTES, 64u);
        s_ws_bytes = s_ws ? BTY_WS_BYTES : 0u;
    }

    s_handle = s_ph->register_effect(&spec);
    if (s_handle < 0) return -2;
    s_ph->set_active(s_handle, s_enable);

    if (s_ui && s_ui->add_l1_tab) {
        s_page = s_ui->add_l1_tab("去瑕疵", FOURCC_BTY);
        if (s_page != S5_UI_INVALID_HANDLE) {
            s_ui->register_item(s_page, &it_en);
            s_ui->register_item(s_page, &it_md);
            s_ui->register_item(s_page, &it_au);
            s_ui->register_item(s_page, &it_lf);
            s_ui->register_item(s_page, &it_rd);
            s_ui->register_item(s_page, &it_km);
        }
    }
    if (s_key) {   /* 后拨盘：面板打开时切换 自然/标准/人像/强效 */
        static const S5KeyHookSpec kl = {
            .plugin_fourcc = FOURCC_BTY, .key_id = S5_KEY_ID_REAR_DIAL_L,
            .scope_mask = S5_KEY_SCOPE_MENU | S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT,
            .priority = 20, .ctx = (void *)(intptr_t)-1, .on_key = dial_cb,
        };
        static const S5KeyHookSpec kr = {
            .plugin_fourcc = FOURCC_BTY, .key_id = S5_KEY_ID_REAR_DIAL_R,
            .scope_mask = S5_KEY_SCOPE_MENU | S5_KEY_SCOPE_LIVEVIEW,
            .ev_mask = S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT,
            .priority = 20, .ctx = (void *)(intptr_t)1, .on_key = dial_cb,
        };
        s_dial_l = s_key->register_hook(&kl);
        s_dial_r = s_key->register_hook(&kr);
    }

    if (s_sys->log_str) s_sys->log_str("[beauty] ready\n");
    return 0;
}

static void beauty_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason)
{
    (void)ctx;
    if (reason == S5_DEINIT_UNLOAD) save_cfg();
    if (s_ph && s_handle >= 0) { s_ph->unregister_effect(s_handle); s_handle = S5_PHOTO_INVALID_HANDLE; }
    if (s_key) {
        if (s_dial_l != S5_KEY_INVALID_HANDLE) { s_key->unregister_hook(s_dial_l); s_dial_l = S5_KEY_INVALID_HANDLE; }
        if (s_dial_r != S5_KEY_INVALID_HANDLE) { s_key->unregister_hook(s_dial_r); s_dial_r = S5_KEY_INVALID_HANDLE; }
    }
    if (reason == S5_DEINIT_UNLOAD) {   /* 关机热启路径禁止释放/阻塞 I/O */
        if (s_hp && s_ws) { s_hp->free(s_ws); s_ws = 0; s_ws_bytes = 0; }
    }
}

static const S5PluginDesc g_desc = {
    .magic = S5_PLUGIN_DESC_MAGIC,
    .abi_major = S5_PLUGIN_ABI_MAJOR,
    .name = "beauty",
    .flags = S5_PLG_FLAG_NONE,
    .on_register = beauty_on_register,
    .on_config_ready = 0,
    .on_deinit = beauty_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) { return &g_desc; }
