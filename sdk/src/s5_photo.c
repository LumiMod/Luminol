/* Luminol Core Photo Processing Pipeline Service (s5_photo.c)
 *
 * Centralizes all still-image CDU & DAG infrastructure inside S5_DK.BIN:
 *   1. Owns the 4 shared firmware hooks (CDU A/B @ 0x0677A6E6 / 0x06890D38,
 *      Still-DAG Normal/Alt @ 0x065406CA / 0x065406A4) under Core ownership (-1)
 *      so upper plugins never touch firmware hook callsites or DAG addresses.
 *   2. Maintains `s_dag_refcount`: Still-DAG serialization + Kahn topological
 *      reorder (fixing the 0x063FD3B8 forward-scan hang) runs ONCE per capture
 *      only when refcount > 0, and bypasses with 0 overhead when 0.
 *   3. Maintains one unified CH 0/1 ticket lock (`S5CduLock`) and one 8-slot
 *      cross-channel LRU exact-once pass planner (`S5CduTracker`), dispatching
 *      registered plugin effects in exact registration (LIST.TXT) order.
 */
#include "s5_photo_abi.h"
#include "s5_plugin_abi.h"
#include "s5_sdk.h"
#include "common/s5_photo_cdu.h"

#define S5_VA_PB3_EXIF_SW_CALL  0x078B25EAu /* BL 0x078B043E in 07_postboot3 IFD0 0x0131 writer */
#define S5_PB3_EXIF_SW_STOCK    0xFF28F7FDu /* Little-endian bytes fd f7 28 ff */
#define S5_VA_ACT_AE_BASE       0x08B44746u /* Verified 03_program: +0 act_av, +4 act_tv, +6 act_sv (Q8 APEX) */
#define S5_VA_APPLIED_ISO_U16   0x08B4436Cu /* Verified 03_program: live applied ISO u16 */
#define S5_VA_LIVE_CLOCK        0x08AA047Au /* Verified 0x06795EBE: u16 year, u8 mon,day,hr,min,sec */

typedef const char *(*s5_exif_sw_fn)(uint32_t id, uint32_t *out_len);

typedef struct {
    uint8_t           used;
    uint8_t           active;
    int8_t            owner_slot;
    uint8_t           pad;
    S5PhotoEffectSpec spec;
    char              exif_note[S5_PHOTO_EXIF_NOTE_MAX];
} S5PhotoSlot;

static S5PhotoSlot       s_slots[S5_PHOTO_MAX_EFFECTS];
static volatile uint32_t s_active_count       = 0u;
static volatile uint32_t s_dag_refcount       = 0u;
static volatile uint32_t s_exif_cb_count      = 0u;
static volatile uint32_t s_dag_ser_hits       = 0u;
static volatile uint32_t s_cfg_gen            = 1u;
static int32_t           s_photo_loading_owner = -1;
static uint8_t           s_hooks_installed     = 0u;
static S5TryLock         s_photo_heal_lock     = S5_TRYLOCK_INIT;

static S5HookId          s_hk_cdu_a            = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_cdu_b            = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_dag_norm         = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_dag_alt          = S5_HOOK_INVALID_ID;
static S5HookId          s_hk_exif_sw          = S5_HOOK_INVALID_ID;
static s5_cdu_enc_fn     s_next_cdu_a          = 0;
static s5_cdu_enc_fn     s_next_cdu_b          = 0;
static s5_dag_build_fn   s_next_dag_norm       = 0;
static s5_dag_build_fn   s_next_dag_alt        = 0;
static s5_exif_sw_fn     s_next_exif_sw        = 0;

/* Lock-free double-buffered EXIF Software (0x0131) string snapshot:
 * (len_incl_nul << 1) | bank_idx; 0 == fall back to stock "Ver.2.9  ". */
static char              s_exif_sw_buf[2][S5_PHOTO_EXIF_SW_MAX];
static volatile uint32_t s_exif_sw_pub         = 0u;
static char              s_exif_dyn_raw[S5_PHOTO_EXIF_NOTE_MAX];
static char              s_exif_dyn_clean[S5_PHOTO_EXIF_NOTE_MAX];
static char              s_color_note_buf[S5_PHOTO_EXIF_SW_MAX];

/* Large planner/pass scratchpad kept in Core .bss under s_cdu_lock to protect
 * firmware CDU task stacks (zero stack bloat across all photo plugins). */
static S5CduLock        s_cdu_lock;
static S5CduTracker     s_cdu_tracker;
static S5CduRawInfo     s_cdu_raw;
static S5CduFrame       s_cdu_fr;
static S5CduPlan        s_cdu_plan;
static S5PhotoPass      s_pass;

static const S5CoreApi  s_photo_mini_api = {
    .dcache_clean     = s5_dcache_clean,
    .dcache_clean_inv = s5_dcache_clean_inv,
    .yield_ms         = s5_yield_ms,
};

#ifdef S5_HOST_TEST
static s5_photo_host_fp_fn s_host_fp_cb    = 0;
static void               *s_host_fp_ctx   = 0;
static S5PhotoExposure     s_host_exp;
static uint8_t             s_host_exp_set  = 0u;

void s5_photo_test_set_fp_cb(s5_photo_host_fp_fn cb, void *ctx) {
    s_host_fp_cb  = cb;
    s_host_fp_ctx = ctx;
}

void s5_photo_test_set_exposure(const S5PhotoExposure *exp) {
    if (exp) {
        s_host_exp     = *exp;
        s_host_exp_set = 1u;
    } else {
        __builtin_memset(&s_host_exp, 0, sizeof(s_host_exp));
        s_host_exp_set = 0u;
    }
}
#endif

/* Zero-FPU Panasonic APEX Q8 -> canonical F-number*10 / Shutter / ISO decoder.
 * Verified directly against 03_program.bin 0x0670FA5A (Av table @ 0x06A22258,
 * Av=0 -> F1.0, 256=1 EV) and 0x0670FB1A (Sv table @ 0x06A218D4, Sv=0 -> ISO 100). */
void s5_photo_decode_apex(int16_t av_q8, int16_t tv_q8, int16_t sv_q8, S5PhotoExposure *out) {
    if (!out)
        return;

    /* 1/3-EV canonical F-number * 10 starting at step -1 (F0.9) .. step 33 (F45) */
    static const uint16_t FNUM_X10_TBL[35] = {
          9u,  10u,  11u,  12u,  14u,  16u,  18u,  20u,  22u,  25u,
         28u,  32u,  35u,  40u,  45u,  50u,  56u,  63u,  71u,  80u,
         90u, 100u, 110u, 130u, 140u, 160u, 180u, 200u, 220u, 250u,
        290u, 320u, 360u, 400u, 450u
    };
    /* Exact Panasonic 03_program.bin @ 0x06A218D4 44-entry ISO table (idx 10 = ISO 100) */
    static const uint32_t ISO_TBL[44] = {
           10u,    12u,    16u,    20u,    25u,    32u,    40u,    50u,    64u,    80u,
          100u,   125u,   160u,   200u,   250u,   320u,   400u,   500u,   640u,   800u,
         1000u,  1250u,  1600u,  2000u,  2500u,  3200u,  4000u,  5000u,  6400u,  8000u,
        10000u, 12800u, 16000u, 20000u, 25600u, 32000u, 40000u, 51200u, 64000u, 80000u,
        102400u, 128000u, 160000u, 204800u
    };
    /* Standard 1/3-EV fast shutter denominators for step 3 (1/2s) .. step 42 (1/16000s) */
    static const uint16_t TV_FAST_DEN[40] = {
           2u,    2u,    3u,    4u,    5u,    6u,    8u,   10u,   13u,   15u,
          20u,   25u,   30u,   40u,   50u,   60u,   80u,  100u,  125u,  160u,
         200u,  250u,  320u,  400u,  500u,  640u,  800u, 1000u, 1250u, 1600u,
        2000u, 2500u, 3200u, 4000u, 5000u, 6400u, 8000u, 10000u, 12800u, 16000u
    };
    /* Standard 1/3-EV slow shutter tenths-of-second for step +2 (0.6s) down to -18 (60.0s) */
    static const uint16_t TV_SLOW_TENTHS[21] = {
          6u,   8u,  10u,  13u,  16u,  20u,  25u,  32u,  40u,  50u,
         60u,  80u, 100u, 130u, 150u, 200u, 250u, 300u, 400u, 500u, 600u
    };

    out->av_q8 = av_q8;
    out->tv_q8 = tv_q8;
    out->sv_q8 = sv_q8;

    /* Aperture (manual lenses report 0x7FFF or negative sentinel <= -128) */
    if (av_q8 > -128 && av_q8 < 0x3800) {
        int32_t s = ((int32_t)av_q8 * 3 + ((av_q8 >= 0) ? 128 : -128)) / 256;
        int32_t idx = s + 1;
        if (idx < 0)  idx = 0;
        if (idx > 34) idx = 34;
        out->fnum_x10 = FNUM_X10_TBL[idx];
        out->valid_mask |= S5_PHOTO_EXP_VALID_AV;
    } else {
        out->fnum_x10 = 0u;
    }

    /* Shutter speed (60s .. 1/16000s) */
    if (tv_q8 >= -1792 && tv_q8 <= 4096) {
        int32_t s = ((int32_t)tv_q8 * 3 + ((tv_q8 >= 0) ? 128 : -128)) / 256;
        if (s >= 3) {
            if (s == 4) {
                /* 1/2.5s = 0.4s */
                out->shutter_num = 4u;
                out->shutter_den = 10u;
            } else {
                int32_t idx = s - 3;
                if (idx > 39) idx = 39;
                out->shutter_num = 1u;
                out->shutter_den = TV_FAST_DEN[idx];
            }
        } else {
            int32_t idx = 2 - s;
            if (idx < 0)  idx = 0;
            if (idx > 20) idx = 20;
            out->shutter_num = TV_SLOW_TENTHS[idx];
            out->shutter_den = 10u;
        }
        out->valid_mask |= S5_PHOTO_EXP_VALID_TV;
    } else {
        out->shutter_num = 0u;
        out->shutter_den = 0u;
    }

    /* ISO sensitivity (Sv=0 -> ISO 100) */
    if (sv_q8 >= -1024 && sv_q8 <= 3072) {
        int32_t s = ((int32_t)sv_q8 * 3 + ((sv_q8 >= 0) ? 128 : -128)) / 256;
        int32_t idx = s + 10;
        if (idx < 0)  idx = 0;
        if (idx > 43) idx = 43;
        out->iso = ISO_TBL[idx];
        out->valid_mask |= S5_PHOTO_EXP_VALID_ISO;
    } else {
        out->iso = 0u;
    }
}

int s5_photo_get_exposure(S5PhotoExposure *out) {
    if (!out)
        return -1;
    __builtin_memset(out, 0, sizeof(*out));
#ifdef S5_HOST_TEST
    if (s_host_exp_set) {
        *out = s_host_exp;
        return 0;
    }
    out->photo_style = s5_photo_style_read();
    return 0;
#else
    /* 1. Read live camera clock (0x08AA047A) with byte-wise lock-free consistency check */
    const volatile uint8_t *cp = (const volatile uint8_t *)(uintptr_t)S5_VA_LIVE_CLOCK;
    uint8_t ca[7], cb[7];
    int same = 0;
    for (uint32_t tries = 0u; tries < 4u; ++tries) {
        for (uint32_t i = 0u; i < 7u; ++i) ca[i] = cp[i];
        s5_dmb_sy();
        for (uint32_t i = 0u; i < 7u; ++i) cb[i] = cp[i];
        same = 1;
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (ca[i] != cb[i]) { same = 0; break; }
        }
        if (same) break;
    }
    uint16_t yr = (uint16_t)((uint16_t)ca[0] | ((uint16_t)ca[1] << 8));
    if (same && yr >= 2000u && yr <= 2099u &&
        ca[2] >= 1u && ca[2] <= 12u &&
        ca[3] >= 1u && ca[3] <= 31u &&
        ca[4] <= 23u && ca[5] <= 59u && ca[6] <= 59u) {
        out->year  = yr;
        out->month = ca[2];
        out->day   = ca[3];
        out->hour  = ca[4];
        out->min   = ca[5];
        out->sec   = ca[6];
        out->valid_mask |= S5_PHOTO_EXP_VALID_CLOCK;
    }

    /* 2. Read live Photo Style (0x08CC1864) */
    out->photo_style = s5_photo_style_read();

    /* 3. Read verified ACT_AE (0x08B44746: +0 av, +4 tv, +6 sv) byte-safely */
    const volatile uint8_t *ap = (const volatile uint8_t *)(uintptr_t)S5_VA_ACT_AE_BASE;
    int16_t av_q8 = (int16_t)((uint16_t)ap[0] | ((uint16_t)ap[1] << 8));
    int16_t tv_q8 = (int16_t)((uint16_t)ap[4] | ((uint16_t)ap[5] << 8));
    int16_t sv_q8 = (int16_t)((uint16_t)ap[6] | ((uint16_t)ap[7] << 8));
    const volatile uint8_t *ip = (const volatile uint8_t *)(uintptr_t)S5_VA_APPLIED_ISO_U16;
    uint16_t app_iso = (uint16_t)((uint16_t)ip[0] | ((uint16_t)ip[1] << 8));

    /* Guard against zeroed/unseeded QEMU DRAM (all zeros simultaneously is impossible when live) */
    if (av_q8 != 0 || tv_q8 != 0 || sv_q8 != 0 || app_iso != 0u)
        s5_photo_decode_apex(av_q8, tv_q8, sv_q8, out);

    return 0;
#endif
}

static uint32_t core_cdu_fp_cb(void *ctx, int do_inv) {
#ifdef S5_HOST_TEST
    if (s_host_fp_cb)
        return s_host_fp_cb(s_host_fp_ctx, do_inv);
    (void)ctx;
    (void)do_inv;
    return 0u;
#else
    const S5CduFrame *fr = (const S5CduFrame *)ctx;
    return s5_cdu_sample_row0_fp(&s_photo_mini_api, fr->y_va, fr->c_va, fr->raw.w,
                                 fr->y_cached, fr->c_cached, do_inv);
#endif
}

static void photo_sanitize_exif_note(const char *src, char *dst, uint32_t cap) {
    if (!dst || cap == 0u)
        return;
    dst[0] = '\0';
    if (!src)
        return;

    uint32_t pos = 0u;
    int started = 0;
    for (uint32_t i = 0u; src[i] != '\0' && pos + 1u < cap; ++i) {
        uint8_t c = (uint8_t)src[i];
        if (c < 0x20u || c > 0x7Eu)
            continue;
        if (!started && c == ' ')
            continue;
        started = 1;
        dst[pos++] = (char)c;
    }
    while (pos > 0u && dst[pos - 1u] == ' ')
        pos--;
    dst[pos] = '\0';
}

/* Composes the double-buffered JPEG EXIF Software (0x0131) string in slot order.
 * Caller MUST hold s_cdu_lock. When run_callbacks != 0, invokes active on_exif()
 * callbacks live into Core .bss scratch buffers. Format matches 0x078B043E +
 * 0x07855624 ("Ver.#.# | ...") so firmware patches dst[4]='2', dst[6]='9'. */
static void photo_compose_exif_locked(int run_callbacks) {
    uint32_t next_bank = (s_exif_sw_pub & 1u) ^ 1u;
    char *buf = s_exif_sw_buf[next_bank];
    static const char PREFIX[] = "Ver.#.# | ";
    const uint32_t prefix_len = 10u;
    const uint32_t max_chars  = S5_PHOTO_EXIF_SW_MAX - 1u;

    uint32_t pos   = 0u;
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
        const S5PhotoSlot *sl = &s_slots[i];
        if (!sl->used || !sl->active)
            continue;

        const char *note = sl->exif_note;
        if (run_callbacks && sl->spec.on_exif) {
            s_exif_dyn_raw[0] = '\0';
            sl->spec.on_exif(sl->spec.ctx, s_exif_dyn_raw, S5_PHOTO_EXIF_NOTE_MAX);
            s_exif_dyn_raw[S5_PHOTO_EXIF_NOTE_MAX - 1u] = '\0';
            photo_sanitize_exif_note(s_exif_dyn_raw, s_exif_dyn_clean, S5_PHOTO_EXIF_NOTE_MAX);
            note = s_exif_dyn_clean;
        }
        if (note[0] == '\0')
            continue;

        if (count == 0u) {
            for (uint32_t k = 0u; k < prefix_len && pos < max_chars; ++k)
                buf[pos++] = PREFIX[k];
        } else {
            if (pos + 4u >= max_chars)
                break;
            buf[pos++] = ' ';
            buf[pos++] = '/';
            buf[pos++] = ' ';
        }
        for (uint32_t j = 0u; note[j] != '\0' && pos < max_chars; ++j)
            buf[pos++] = note[j];
        count++;
    }

    if (count == 0u) {
        s_exif_sw_pub = 0u;
        s5_dmb_sy();
        return;
    }

    buf[pos] = '\0';
    uint32_t len_incl_nul = pos + 1u;
    s5_dmb_sy();
    s_exif_sw_pub = (len_incl_nul << 1) | next_bank;
    s5_dmb_sy();
}

static void photo_rebuild_exif_locked(void) {
    photo_compose_exif_locked(0);
}

static const char *photo_resolve_exif_sw(uint32_t *out_len) {
    uint32_t pub = 0u;
    if (s_exif_cb_count != 0u) {
        s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
        photo_compose_exif_locked(1);
        pub = s_exif_sw_pub;
        s5_cdu_lock_release(&s_cdu_lock);
    } else {
        pub = s_exif_sw_pub;
        s5_dmb_sy();
    }
    uint32_t len = pub >> 1;
    if (len >= 10u && len <= S5_PHOTO_EXIF_SW_MAX) {
        if (out_len)
            *out_len = len;
        return s_exif_sw_buf[pub & 1u];
    }
    if (out_len)
        *out_len = 0u;
    return 0;
}

static void photo_set_exif_locked(int32_t slot, const char *note) {
    if (slot < 0 || (uint32_t)slot >= S5_PHOTO_MAX_EFFECTS)
        return;
    S5PhotoSlot *sl = &s_slots[slot];
    if (!sl->used)
        return;
    photo_sanitize_exif_note(note, sl->exif_note, S5_PHOTO_EXIF_NOTE_MAX);
    photo_rebuild_exif_locked();
}

/* Callback helper exposed on pass->set_exif; s_cdu_lock is ALREADY held by photo_dispatch_cdu(). */
static void core_pass_set_exif(S5PhotoPass *pass, const char *note) {
    if (!pass)
        return;
    photo_set_exif_locked(pass->_slot, note);
}

#ifndef S5_HOST_TEST
static const char *photo_hook_exif_sw(uint32_t id, uint32_t *out_len) {
    if (id == 0u && out_len) {
        uint32_t len = 0u;
        const char *str = photo_resolve_exif_sw(&len);
        if (str) {
            *out_len = len;
            return str;
        }
    }
    return s_next_exif_sw ? s_next_exif_sw(id, out_len) : 0;
}
#endif

static void photo_recalc_counts_locked(void) {
    uint32_t act = 0u;
    uint32_t dag = 0u;
    uint32_t ecb = 0u;
    for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
        const S5PhotoSlot *sl = &s_slots[i];
        if (!sl->used || !sl->active)
            continue;
        if (sl->spec.process != 0) {
            act++;
            if ((sl->spec.flags & S5_PHOTO_FLAG_NO_DAG_SERIAL) == 0u)
                dag++;
        }
        if (sl->spec.on_exif != 0)
            ecb++;
    }
    s_active_count  = act;
    s_dag_refcount  = dag;
    s_exif_cb_count = ecb;
    s5_dmb_sy();
}

static void core_dag_hook_norm(void *ctx, uint32_t *out_count) {
    if (s_next_dag_norm)
        s_next_dag_norm(ctx, out_count);
    if (s_dag_refcount == 0u)
        return;
    s_dag_ser_hits += s5_still_dag_serialize_cdu(ctx, out_count);
}

static void core_dag_hook_alt(void *ctx, uint32_t *out_count) {
    if (s_next_dag_alt)
        s_next_dag_alt(ctx, out_count);
    if (s_dag_refcount == 0u)
        return;
    s_dag_ser_hits += s5_still_dag_serialize_cdu(ctx, out_count);
}

static void photo_dispatch_cdu(uint8_t site, void *param) {
    if (!param)
        return;

    uint32_t eff_min_w   = 0xFFFFu;
    uint32_t eff_min_h   = 0xFFFFu;
    int      any_dec16   = 0;
    int      any_nv12    = 0;
    uint32_t highres_flags = 0u;
    int      any_active  = 0;

    for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
        const S5PhotoSlot *sl = &s_slots[i];
        if (!sl->used || !sl->active || !sl->spec.process)
            continue;
        any_active = 1;
        uint32_t mw = sl->spec.min_w ? (uint32_t)sl->spec.min_w : 1024u;
        uint32_t mh = sl->spec.min_h ? (uint32_t)sl->spec.min_h : 512u;
        if (mw < eff_min_w) eff_min_w = mw;
        if (mh < eff_min_h) eff_min_h = mh;
        if ((sl->spec.flags & (S5_PHOTO_FLAG_DECIMATED_NV16 | S5_PHOTO_FLAG_POST_COMPOSE)) ==
            S5_PHOTO_FLAG_DECIMATED_NV16)
            any_dec16 = 1;
        if ((sl->spec.flags & S5_PHOTO_FLAG_NV12) != 0u)           any_nv12  = 1;
        highres_flags |= sl->spec.flags & (S5_PHOTO_FLAG_96MP_JPEG | S5_PHOTO_FLAG_HIGHRES_JPEG);
    }
    if (!any_active)
        return;

    s5_cdu_decode_raw_for_effects(param, &s_cdu_raw, highres_flags);
    if (s5_cdu_validate_and_map_hires(&s_cdu_raw, eff_min_w, eff_min_h, highres_flags != 0u,
                                     &s_cdu_fr) != S5_CDU_MAP_OK)
        return;
    if (!s_cdu_raw.is_nv16 && !any_nv12)
        return;

    s5_cdu_plan_pass(&s_cdu_tracker, &s_cdu_fr, s_cfg_gen, any_dec16,
                     core_cdu_fp_cb, &s_cdu_fr, &s_cdu_plan);
    if (s_cdu_plan.action == S5_CDU_ACT_SKIP_DUP ||
        s_cdu_plan.action == S5_CDU_ACT_SKIP_EST ||
        s_cdu_plan.slice_count == 0u) {
        return;
    }

    s_pass.y_va        = s_cdu_fr.y_va;
    s_pass.c_va        = s_cdu_fr.c_va;
    s_pass.y_phys      = s_cdu_fr.raw.y_addr;
    s_pass.c_phys      = s_cdu_fr.raw.c_addr;
    s_pass.w           = s_cdu_fr.raw.w;
    s_pass.h           = s_cdu_fr.bake_h;
    s_pass.raw_h       = s_cdu_fr.raw.h;
    s_pass.phys_h      = s_cdu_plan.phys_h;
    s_pass.y_stride    = s_cdu_fr.raw.y_stride;
    s_pass.c_stride    = s_cdu_fr.raw.c_stride;
    s_pass.row_span    = s_cdu_fr.row_span;
    s_pass.ch          = (uint8_t)s_cdu_fr.raw.ch;
    s_pass.site        = site;
    s_pass.is_nv16     = s_cdu_fr.raw.is_nv16;
    s_pass.is_est      = s_cdu_fr.raw.is_est;
    s_pass.decimated   = s_cdu_fr.raw.decimated;
    s_pass.est_k       = (uint8_t)s_cdu_fr.raw.est_k;
    s_pass.y_cached    = (uint8_t)(s_cdu_fr.y_cached ? 1u : 0u);
    s_pass.c_cached    = (uint8_t)(s_cdu_fr.c_cached ? 1u : 0u);
    s_pass.photo_style = s5_photo_style_read();
    s_pass.action      = (uint8_t)s_cdu_plan.action;
    s_pass.skip_step   = (uint8_t)s_cdu_plan.skip_step;
    s_pass.slice_count = (uint8_t)s_cdu_plan.slice_count;
    s_pass.extended_geometry = s5_cdu_needs_highres_mapping(&s_cdu_fr.raw);
    for (uint32_t i = 0u; i < s_cdu_plan.slice_count && i < S5_PHOTO_MAX_SLICES; ++i)
        s_pass.slices[i] = s_cdu_plan.slices[i];

    /* Populate live shooting metadata snapshot directly into S5PhotoPass context */
    (void)s5_photo_get_exposure(&s_pass.exposure);
    s_pass.exposure.photo_style = s_pass.photo_style;
    s_color_note_buf[0]         = '\0';
    s_pass.color_note           = s_color_note_buf;

    int any_modified = 0;
    int any_partial  = 0;

    /* Stage 0: Color / LUT / Film Simulation plugins (supports Pass-1 decimated + Pass-2 remainder) */
    for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
        const S5PhotoSlot *sl = &s_slots[i];
        if (!sl->used || !sl->active || !sl->spec.process)
            continue;
        if ((sl->spec.flags & S5_PHOTO_FLAG_POST_COMPOSE) != 0u)
            continue;
        uint32_t mw = sl->spec.min_w ? (uint32_t)sl->spec.min_w : 1024u;
        uint32_t mh = sl->spec.min_h ? (uint32_t)sl->spec.min_h : 512u;
        if (s_cdu_fr.raw.w < mw || s_cdu_fr.raw.h < mh)
            continue;
        if (!s_cdu_fr.raw.is_nv16 && (sl->spec.flags & S5_PHOTO_FLAG_NV12) == 0u)
            continue;
        if (s_cdu_fr.raw.hires_flags && (sl->spec.flags & s_cdu_fr.raw.hires_flags) == 0u)
            continue;
        if (s_cdu_fr.raw.decimated && (sl->spec.flags & S5_PHOTO_FLAG_DECIMATED_NV16) == 0u)
            continue;

        s_pass.modified        = 0u;
        s_pass.touched_partial = 0u;
        s_pass.set_exif        = core_pass_set_exif;
        s_pass._slot           = (int32_t)i;
        sl->spec.process(sl->spec.ctx, &s_pass);
        if (s_pass.modified) {
            any_modified = 1;
            if (s_pass.touched_partial)
                any_partial = 1;
        }
    }

    /* Stage 1: Post-Compose plugins (borders, frames, watermarks) — ONLY on full (!decimated) frames
     * AFTER all Stage-0 color/LUT plugins have 100% finished baking every row! */
    if (!s_cdu_fr.raw.decimated) {
        /* Aggregate active Stage-0 filter/LUT EXIF notes for post-compose overlays */
        uint32_t cpos = 0u;
        const uint32_t cmax = (uint32_t)(sizeof(s_color_note_buf) - 1u);
        for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
            const S5PhotoSlot *sl = &s_slots[i];
            if (!sl->used || !sl->active)
                continue;
            if ((sl->spec.flags & S5_PHOTO_FLAG_POST_COMPOSE) != 0u)
                continue;
            const char *note = sl->exif_note;
            if (sl->spec.on_exif) {
                s_exif_dyn_raw[0] = '\0';
                sl->spec.on_exif(sl->spec.ctx, s_exif_dyn_raw, S5_PHOTO_EXIF_NOTE_MAX);
                s_exif_dyn_raw[S5_PHOTO_EXIF_NOTE_MAX - 1u] = '\0';
                photo_sanitize_exif_note(s_exif_dyn_raw, s_exif_dyn_clean, S5_PHOTO_EXIF_NOTE_MAX);
                note = s_exif_dyn_clean;
            }
            if (note[0] == '\0')
                continue;
            if (cpos > 0u) {
                if (cpos + 3u >= cmax) break;
                s_color_note_buf[cpos++] = ' ';
                s_color_note_buf[cpos++] = '/';
                s_color_note_buf[cpos++] = ' ';
            }
            for (uint32_t j = 0u; note[j] != '\0' && cpos < cmax; ++j)
                s_color_note_buf[cpos++] = note[j];
        }
        s_color_note_buf[cpos] = '\0';
        s_pass.color_note      = s_color_note_buf;

        for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
            const S5PhotoSlot *sl = &s_slots[i];
            if (!sl->used || !sl->active || !sl->spec.process)
                continue;
            if ((sl->spec.flags & S5_PHOTO_FLAG_POST_COMPOSE) == 0u)
                continue;
            uint32_t mw = sl->spec.min_w ? (uint32_t)sl->spec.min_w : 1024u;
            uint32_t mh = sl->spec.min_h ? (uint32_t)sl->spec.min_h : 512u;
            if (s_cdu_fr.raw.w < mw || s_cdu_fr.raw.h < mh)
                continue;
            if (!s_cdu_fr.raw.is_nv16 && (sl->spec.flags & S5_PHOTO_FLAG_NV12) == 0u)
                continue;
            if (s_cdu_fr.raw.hires_flags && (sl->spec.flags & s_cdu_fr.raw.hires_flags) == 0u)
                continue;

            s_pass.modified        = 0u;
            s_pass.touched_partial = 0u;
            s_pass.set_exif        = core_pass_set_exif;
            s_pass._slot           = (int32_t)i;
            sl->spec.process(sl->spec.ctx, &s_pass);
            if (s_pass.modified) {
                any_modified = 1;
                if (s_pass.touched_partial)
                    any_partial = 1;
            }
        }
    }
    s_pass._slot = -1;

    if (any_modified) {
        s5_dsb_sy();
        uint32_t post_fp = core_cdu_fp_cb(&s_cdu_fr, any_partial ? 1 : 0);
        s5_cdu_commit_pass(&s_cdu_tracker, &s_cdu_fr, &s_cdu_plan, s_cfg_gen, post_fp);
    }
}

static uint32_t core_cdu_hook_a(void *param) {
    if (s_active_count != 0u && param) {
        s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
        photo_dispatch_cdu('A', param);
        s5_cdu_lock_release(&s_cdu_lock);
    }
    return s_next_cdu_a ? s_next_cdu_a(param) : 0x12Cu;
}

static uint32_t core_cdu_hook_b(void *param) {
    if (s_active_count != 0u && param) {
        s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
        photo_dispatch_cdu('B', param);
        s5_cdu_lock_release(&s_cdu_lock);
    }
    return s_next_cdu_b ? s_next_cdu_b(param) : 0x12Cu;
}

static void photo_poll_heal_internal(int from_poll) {
#ifndef S5_HOST_TEST
    /* Defer poll self-heal while plugin loading/unloading owns s_hook_loading_owner */
    if (from_poll && s_photo_loading_owner >= 0)
        return;
    if (!s5_trylock_acquire(&s_photo_heal_lock))
        return;
    s5_dcache_clean_inv(S5_PB3_BASE_ADDR, 4u);
    if (*(const volatile uint32_t *)(uintptr_t)S5_PB3_BASE_ADDR != S5_PB3_LOAD_MAGIC) {
        s5_trylock_release(&s_photo_heal_lock);
        return;
    }
    s5_dcache_clean_inv(S5_VA_PB3_EXIF_SW_CALL, 4u);
    const volatile uint16_t *p = (const volatile uint16_t *)(uintptr_t)S5_VA_PB3_EXIF_SW_CALL;
    uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 16);
    if (w != S5_PB3_EXIF_SW_STOCK && s_hk_exif_sw == S5_HOOK_INVALID_ID) {
        if (s5_hook_heal_stale_bl(S5_VA_PB3_EXIF_SW_CALL, S5_PB3_EXIF_SW_STOCK) > 0)
            w = S5_PB3_EXIF_SW_STOCK;
    }
    if (w != S5_PB3_EXIF_SW_STOCK) {
        s5_trylock_release(&s_photo_heal_lock);
        return;
    }

    if (s_hk_exif_sw != S5_HOOK_INVALID_ID) {
        if (s5_hook_remove(s_hk_exif_sw) != S5_HOOK_OK) {
            s5_trylock_release(&s_photo_heal_lock);
            return;
        }
        s_hk_exif_sw = S5_HOOK_INVALID_ID;
    }
    /* Core-owned hook: hook_resolve_owner() auto-assigns -1 without mutating s_hook_loading_owner */
    (void)s5_hook_bl(S5_VA_PB3_EXIF_SW_CALL, (void *)photo_hook_exif_sw,
                     &s_hk_exif_sw, (void **)&s_next_exif_sw);
    s5_trylock_release(&s_photo_heal_lock);
#else
    (void)from_poll;
#endif
}

void s5_photo_poll_heal(void) {
    photo_poll_heal_internal(1);
}

static int photo_ensure_hooks_unlocked(void) {
    photo_poll_heal_internal(0);
    if (s_hooks_installed)
        return 0;

    /* Core's shared photo hooks are auto-owned by -1 via hook_resolve_owner()
     * (never touching shared s_hook_loading_owner across tasks). */
    int rc_a = s5_hook_bl(S5_VA_CDU_ENC_CALL_A, (void *)core_cdu_hook_a,
                          &s_hk_cdu_a, (void **)&s_next_cdu_a);
    int rc_b = s5_hook_bl(S5_VA_CDU_ENC_CALL_B, (void *)core_cdu_hook_b,
                          &s_hk_cdu_b, (void **)&s_next_cdu_b);
    (void)s5_hook_bl(S5_VA_DAG_BUILD_NORMAL, (void *)core_dag_hook_norm,
                     &s_hk_dag_norm, (void **)&s_next_dag_norm);
    (void)s5_hook_bl(S5_VA_DAG_BUILD_ALT, (void *)core_dag_hook_alt,
                     &s_hk_dag_alt, (void **)&s_next_dag_alt);

    if (rc_a != S5_HOOK_OK && rc_b != S5_HOOK_OK)
        return -1;
    s_hooks_installed = 1u;
    return 0;
}

void s5_photo_init(void) {
    __builtin_memset(s_slots, 0, sizeof(s_slots));
    __builtin_memset(s_exif_sw_buf, 0, sizeof(s_exif_sw_buf));
    s_cdu_lock.next       = 0u;
    s_cdu_lock.now        = 0u;
    s5_cdu_tracker_reset(&s_cdu_tracker);
    s_active_count        = 0u;
    s_dag_refcount        = 0u;
    s_exif_cb_count       = 0u;
    s_dag_ser_hits        = 0u;
    s_cfg_gen             = 1u;
    s_exif_sw_pub         = 0u;
    s_exif_dyn_raw[0]     = '\0';
    s_exif_dyn_clean[0]   = '\0';
    s_color_note_buf[0]   = '\0';
    s_pass._slot          = -1;
    s_photo_loading_owner = -1;
    s_hooks_installed     = 0u;
    s5_trylock_init(&s_photo_heal_lock);
    s_hk_cdu_a            = S5_HOOK_INVALID_ID;
    s_hk_cdu_b            = S5_HOOK_INVALID_ID;
    s_hk_dag_norm         = S5_HOOK_INVALID_ID;
    s_hk_dag_alt          = S5_HOOK_INVALID_ID;
    s_hk_exif_sw          = S5_HOOK_INVALID_ID;
    s_next_cdu_a          = 0;
    s_next_cdu_b          = 0;
    s_next_dag_norm       = 0;
    s_next_dag_alt        = 0;
    s_next_exif_sw        = 0;
#ifdef S5_HOST_TEST
    s_host_fp_cb          = 0;
    s_host_fp_ctx         = 0;
    s_host_exp_set        = 0u;
    __builtin_memset(&s_host_exp, 0, sizeof(s_host_exp));
#endif
    photo_poll_heal_internal(0);
}

void s5_photo_shutdown(void) {
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    __builtin_memset(s_slots, 0, sizeof(s_slots));
    s_active_count      = 0u;
    s_dag_refcount      = 0u;
    s_exif_cb_count     = 0u;
    s_exif_sw_pub       = 0u;
    s_exif_dyn_raw[0]   = '\0';
    s_exif_dyn_clean[0] = '\0';
    s_color_note_buf[0] = '\0';
    s5_dmb_sy();
    s_pass._slot      = -1;
    s_hooks_installed = 0u;
    s_hk_cdu_a        = S5_HOOK_INVALID_ID;
    s_hk_cdu_b        = S5_HOOK_INVALID_ID;
    s_hk_dag_norm     = S5_HOOK_INVALID_ID;
    s_hk_dag_alt      = S5_HOOK_INVALID_ID;
    s_hk_exif_sw      = S5_HOOK_INVALID_ID;
    s_next_cdu_a      = 0;
    s_next_cdu_b      = 0;
    s_next_dag_norm   = 0;
    s_next_dag_alt    = 0;
    s_next_exif_sw    = 0;
    s5_cdu_lock_release(&s_cdu_lock);
}

void s5_photo_shutdown_poweroff(void) {
    /* Non-blocking dram_sleep power-off teardown: bounded wait for idle ticket lock, zero yield_ms */
    for (uint32_t sp = 0u; sp < 1024u && s_cdu_lock.now != s_cdu_lock.next; ++sp) {
        s5_cpu_yield();
    }
    __builtin_memset(s_slots, 0, sizeof(s_slots));
    s_active_count      = 0u;
    s_dag_refcount      = 0u;
    s_exif_cb_count     = 0u;
    s_exif_sw_pub       = 0u;
    s_exif_dyn_raw[0]   = '\0';
    s_exif_dyn_clean[0] = '\0';
    s5_dmb_sy();
    s_pass._slot      = -1;
    s_hooks_installed = 0u;
    s_hk_cdu_a        = S5_HOOK_INVALID_ID;
    s_hk_cdu_b        = S5_HOOK_INVALID_ID;
    s_hk_dag_norm     = S5_HOOK_INVALID_ID;
    s_hk_dag_alt      = S5_HOOK_INVALID_ID;
    s_hk_exif_sw      = S5_HOOK_INVALID_ID;
    s_next_cdu_a      = 0;
    s_next_cdu_b      = 0;
    s_next_dag_norm   = 0;
    s_next_dag_alt    = 0;
    s_next_exif_sw    = 0;
}

void s5_photo_set_loading_owner(int32_t owner_slot) {
    s_photo_loading_owner = owner_slot;
}

S5PhotoHandle s5_photo_register(const S5PhotoEffectSpec *spec) {
    if (!spec)
        return S5_PHOTO_INVALID_HANDLE;

    int32_t owner;
#ifndef S5_HOST_TEST
    owner = s5_plugin_find_owner_by_pc((uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1u);
#else
    owner = s_photo_loading_owner;
#endif

    /* Always keep the PB3 EXIF hook self-healed; only install CDU/DAG hooks if a
     * pixel-processing callback (`spec->process != 0`) is registered. */
    s5_photo_poll_heal();
    if (spec->process != 0 && photo_ensure_hooks_unlocked() != 0)
        return S5_PHOTO_INVALID_HANDLE;

    S5PhotoHandle out = S5_PHOTO_INVALID_HANDLE;
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
        if (!s_slots[i].used) {
            s_slots[i].used         = 1u;
            s_slots[i].active       = 1u;
            s_slots[i].owner_slot   = (int8_t)owner;
            s_slots[i].spec         = *spec;
            s_slots[i].exif_note[0] = '\0';
            photo_recalc_counts_locked();
            s_cfg_gen++;
            out = (S5PhotoHandle)i;
            break;
        }
    }
    s5_cdu_lock_release(&s_cdu_lock);
    return out;
}

int s5_photo_unregister(S5PhotoHandle h) {
    if (h < 0 || (uint32_t)h >= S5_PHOTO_MAX_EFFECTS)
        return -1;
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    if (!s_slots[h].used) {
        s5_cdu_lock_release(&s_cdu_lock);
        return -1;
    }
    s_slots[h].used         = 0u;
    s_slots[h].active       = 0u;
    s_slots[h].owner_slot   = -1;
    s_slots[h].spec.process = 0;
    s_slots[h].spec.on_exif = 0;
    s_slots[h].spec.ctx     = 0;
    s_slots[h].exif_note[0] = '\0';
    photo_recalc_counts_locked();
    photo_rebuild_exif_locked();
    s_cfg_gen++;
    s5_cdu_lock_release(&s_cdu_lock);
    return 0;
}

int s5_photo_set_active(S5PhotoHandle h, int active) {
    if (h < 0 || (uint32_t)h >= S5_PHOTO_MAX_EFFECTS)
        return -1;
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    if (!s_slots[h].used) {
        s5_cdu_lock_release(&s_cdu_lock);
        return -1;
    }
    uint8_t next = active ? 1u : 0u;
    if (s_slots[h].active != next) {
        s_slots[h].active = next;
        photo_recalc_counts_locked();
        photo_rebuild_exif_locked();
        s_cfg_gen++;
    }
    s5_cdu_lock_release(&s_cdu_lock);
    return 0;
}

void s5_photo_notify_cfg_changed(S5PhotoHandle h) {
    (void)h;
    s5_atomic_fetch_add_u32(&s_cfg_gen, 1u);
}

void s5_photo_release_owner(int32_t owner_slot) {
    if (owner_slot < 0)
        return;
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    int changed = 0;
    for (uint32_t i = 0u; i < S5_PHOTO_MAX_EFFECTS; ++i) {
        if (s_slots[i].used && (int32_t)s_slots[i].owner_slot == owner_slot) {
            s_slots[i].used         = 0u;
            s_slots[i].active       = 0u;
            s_slots[i].owner_slot   = -1;
            s_slots[i].spec.process = 0;
            s_slots[i].spec.on_exif = 0;
            s_slots[i].spec.ctx     = 0;
            s_slots[i].exif_note[0] = '\0';
            changed = 1;
        }
    }
    if (changed) {
        photo_recalc_counts_locked();
        photo_rebuild_exif_locked();
        s_cfg_gen++;
    }
    s5_cdu_lock_release(&s_cdu_lock);
}

uint32_t s5_photo_get_dag_stats(uint32_t *out_refcount) {
    if (out_refcount)
        *out_refcount = s_dag_refcount;
    return s_dag_ser_hits;
}

int s5_photo_set_exif(S5PhotoHandle h, const char *note) {
    if (h < 0 || (uint32_t)h >= S5_PHOTO_MAX_EFFECTS)
        return -1;
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    if (!s_slots[h].used) {
        s5_cdu_lock_release(&s_cdu_lock);
        return -1;
    }
    photo_set_exif_locked((int32_t)h, note);
    s5_cdu_lock_release(&s_cdu_lock);
    return 0;
}

#ifdef S5_HOST_TEST
void s5_photo_test_cdu_dispatch(uint8_t site, void *param) {
    if (s_active_count == 0u || !param)
        return;
    s5_cdu_lock_acquire(&s_cdu_lock, &s_photo_mini_api);
    photo_dispatch_cdu(site, param);
    s5_cdu_lock_release(&s_cdu_lock);
}

uint32_t s5_photo_test_dag_dispatch(void *ctx, uint32_t *out_count) {
    if (s_dag_refcount == 0u)
        return 0u;
    uint32_t added = s5_still_dag_serialize_cdu(ctx, out_count);
    s_dag_ser_hits += added;
    return added;
}

const char *s5_photo_test_get_exif_sw(uint32_t *out_len) {
    return photo_resolve_exif_sw(out_len);
}
#endif
