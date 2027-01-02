#ifndef S5_BURST_LOGIC_H
#define S5_BURST_LOGIC_H

/* Pure-C, Zero-libc Burst Speed Unlocker & Telemetry Logic Header
 * Shared between plugins/burst.c (ARMv7 Thumb-2 S5P3) and tests/host_mock_test.c (ASan/UBSan). */

#include <stddef.h>
#include <stdint.h>
#include "common/s5_common.h"
#include "s5_i18n.h"

#define BURST_MODE_STOCK         0
#define BURST_MODE_0VD           1
#define BURST_MODE_1VD           2
#define BURST_MODE_2VD           3
#define BURST_MODE_COUNT         4

#define BURST_MAX_SESSIONS       16u
#define BURST_MAX_FRAMES         64u
#define BURST_LOG_CAP            10240u /* 10 KiB < 16 KiB R5 limit; fits 16 sessions + 64 frames */
#define BURST_SESSION_GAP_MS     3000u
#define BURST_MAX_FALLBACK_MS    4000000u
#define BURST_SP804_TOL_US       20000u

typedef struct {
    uint32_t session_id;
    uint8_t  valid;
    uint8_t  mode;
    uint8_t  is_eshut;
    uint8_t  is_afc;
    uint8_t  is_burst_h;
    uint8_t  shutter_type;
    uint8_t  orig_vd;
    uint8_t  used_vd;
    uint32_t frame_cnt;
    uint32_t interval_cnt;
    uint32_t sum_dt_us;
    uint32_t min_dt_us;
    uint32_t max_dt_us;
    uint32_t sum_busy_us;
    uint32_t sum_wait_us;
    uint32_t busy_cnt;
    uint32_t wait_cnt;
} BurstSession;

typedef struct {
    uint32_t session_id;
    uint32_t shot_idx;
    uint8_t  valid;
    uint8_t  mode;
    uint8_t  shutter_type;
    uint8_t  is_afc;
    uint8_t  orig_vd;
    uint8_t  used_vd;
    uint8_t  ram_vd;
    uint8_t  loaded_vd;
    uint8_t  hw_timer_used;
    uint8_t  pad[3];
    uint32_t dt_frame_us;
    uint32_t dt_busy_us;
    uint32_t dt_wait_us;
} BurstFrameLog;

typedef struct {
    BurstSession  sessions[BURST_MAX_SESSIONS];
    BurstFrameLog frames[BURST_MAX_FRAMES];
    uint32_t      next_sess_id;
    uint32_t      sess_head;
    uint32_t      frame_head;
    uint32_t      cur_sess_slot;
    uint32_t      cur_frame_slot;
    uint32_t      total_frames;
    uint8_t       has_active_sess;
    uint8_t       pending_frame;
    uint8_t       has_prev_end;
    uint8_t       prev_start_hw;
    uint8_t       prev_end_hw;
    uint8_t       pad[3];
    uint32_t      prev_shot_idx;
    uint32_t      prev_start_ms;
    uint32_t      prev_start_raw;
    uint32_t      prev_end_ms;
    uint32_t      prev_end_raw;
} BurstState;

static inline void burst_state_reset(BurstState *st) {
    if (!st) return;
    s5_memzero(st, (uint32_t)sizeof(*st));
    st->next_sess_id = 1u;
}

static inline uint32_t burst_compute_used_vd(uint32_t orig_vd, int32_t mode,
                                             uint32_t is_eshut, uint32_t is_afc_lv,
                                             uint32_t is_burst_h, uint8_t deinited) {
    if (deinited != 0u || is_eshut != 1u || is_afc_lv != 0u || is_burst_h == 0u)
        return orig_vd;
    if (mode == BURST_MODE_0VD && orig_vd > 0u) return 0u;
    if (mode == BURST_MODE_1VD && orig_vd > 1u) return 1u;
    if (mode == BURST_MODE_2VD && orig_vd > 2u) return 2u;
    return orig_vd;
}

static inline uint32_t burst_delta_us(uint32_t ms0, uint32_t raw0, uint8_t hw0,
                                      uint32_t ms1, uint32_t raw1, uint8_t hw1,
                                      uint8_t *out_hw_used) {
    uint32_t d_ms = ms1 - ms0;
    if (hw0 != 0u && hw1 != 0u && d_ms < 2000u) {
        /* SP804 Timer #1 runs at 27 MHz / 16 = 1.6875 MHz, counting DOWN:
         *   dt_us = dt_ticks * 16 / 27
         * Cross-validated against 1 ms RTOS SYSTIM delta to reject SP804 reload glitches. */
        uint32_t dt_ticks = raw0 - raw1;
        uint32_t hw_us    = (dt_ticks / 27u) * 16u + ((dt_ticks % 27u) * 16u) / 27u;
        uint32_t tick_us  = d_ms * 1000u;
        uint32_t diff     = (hw_us >= tick_us) ? (hw_us - tick_us) : (tick_us - hw_us);
        if (diff <= BURST_SP804_TOL_US) {
            if (out_hw_used) *out_hw_used = 1u;
            return hw_us;
        }
    }
    if (out_hw_used) *out_hw_used = 0u;
    if (d_ms > BURST_MAX_FALLBACK_MS) d_ms = BURST_MAX_FALLBACK_MS;
    return d_ms * 1000u;
}

static inline void burst_append_ms_1dec(char *dst, uint32_t *pos, uint32_t cap, uint32_t us) {
    /* Overflow-safe for full uint32_t range (no `us + 50u` wraparound) */
    uint32_t q      = us / 100u;
    uint32_t r      = us % 100u;
    uint32_t ms_x10 = (r >= 50u && q < 0xFFFFFFFFu) ? (q + 1u) : q;
    s5_str_append_u32(dst, pos, cap, ms_x10 / 10u);
    s5_str_append_ch(dst, pos, cap, '.');
    s5_str_append_u32(dst, pos, cap, ms_x10 % 10u);
}

static inline void burst_append_fps_2dec(char *dst, uint32_t *pos, uint32_t cap, uint32_t avg_us) {
    if (avg_us == 0u) {
        s5_str_append(dst, pos, cap, "0.00");
        return;
    }
    /* Nearest-hundredth rounding without 32-bit overflow:
     * 150000 us -> 6.67, 84000 us -> 11.90 */
    uint32_t half = avg_us / 2u;
    uint32_t fps_x100 = (half > 0xFFFFFFFFu - 100000000u)
        ? (100000000u / avg_us)
        : ((100000000u + half) / avg_us);
    uint32_t frac = fps_x100 % 100u;
    s5_str_append_u32(dst, pos, cap, fps_x100 / 100u);
    s5_str_append_ch(dst, pos, cap, '.');
    if (frac < 10u) s5_str_append_ch(dst, pos, cap, '0');
    s5_str_append_u32(dst, pos, cap, frac);
}

static inline const char *burst_shutter_tag(uint8_t st, uint8_t is_afc) {
    if (is_afc != 0u) return "AFC";
    if (st == 1u) return "E-SH";
    if (st == 2u) return "EFC";
    return "M-SH";
}

static inline uint32_t burst_open_session(BurstState *st, uint8_t mode, uint8_t is_eshut,
                                          uint8_t is_afc, uint8_t is_burst_h,
                                          uint8_t shutter_type, uint8_t orig_vd, uint8_t used_vd) {
    uint32_t slot;
    uint32_t sid;
    if (st->has_active_sess && st->sessions[st->cur_sess_slot].frame_cnt == 0u) {
        /* Reuse unshot slot so dial/mode changes never evict real burst logs */
        slot = st->cur_sess_slot;
        sid  = st->sessions[slot].session_id;
    } else {
        slot = st->sess_head % BURST_MAX_SESSIONS;
        sid  = st->next_sess_id++;
        st->sess_head++;
    }
    BurstSession *s = &st->sessions[slot];
    s5_memzero(s, (uint32_t)sizeof(*s));
    s->session_id   = sid;
    s->valid        = 1u;
    s->mode         = mode;
    s->is_eshut     = is_eshut;
    s->is_afc       = is_afc;
    s->is_burst_h   = is_burst_h;
    s->shutter_type = shutter_type;
    s->orig_vd      = orig_vd;
    s->used_vd      = used_vd;
    st->cur_sess_slot   = slot;
    st->has_active_sess = 1u;
    st->has_prev_end    = 0u;
    st->pending_frame   = 0u;
    return slot;
}

static inline uint32_t burst_on_wait_vd(BurstState *st, uint32_t now_ms, uint32_t shot_idx,
                                        uint8_t mode, uint8_t is_eshut, uint8_t is_afc,
                                        uint8_t is_burst_h, uint8_t shutter_type,
                                        uint8_t orig_vd, uint8_t used_vd) {
    if (st->has_active_sess) {
        BurstSession *cur = &st->sessions[st->cur_sess_slot];
        uint32_t gap_ms = now_ms - st->prev_start_ms;
        if (cur->frame_cnt > 0u &&
            shot_idx > 0u &&
            shot_idx >= st->prev_shot_idx &&
            gap_ms <= BURST_SESSION_GAP_MS &&
            cur->mode == mode &&
            cur->is_eshut == is_eshut &&
            cur->is_afc == is_afc &&
            cur->is_burst_h == is_burst_h &&
            cur->shutter_type == shutter_type &&
            cur->orig_vd == orig_vd &&
            cur->used_vd == used_vd) {
            /* Real DC-S5 firmware invokes 0x064A847C on every burst frame (#0, #1, ...).
             * Continue the active session when frame_cnt > 0 and parameters match. */
            return st->cur_sess_slot;
        }
    }
    return burst_open_session(st, mode, is_eshut, is_afc, is_burst_h,
                              shutter_type, orig_vd, used_vd);
}

static inline const BurstSession *burst_find_latest_measured_session(const BurstState *st) {
    uint32_t count = (st->sess_head < BURST_MAX_SESSIONS) ? st->sess_head : BURST_MAX_SESSIONS;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t idx = (st->sess_head - 1u - i) % BURST_MAX_SESSIONS;
        if (st->sessions[idx].valid && st->sessions[idx].interval_cnt > 0u)
            return &st->sessions[idx];
    }
    return NULL;
}

static inline void burst_record_shot_start(BurstState *st, uint32_t now_ms, uint32_t now_raw,
                                           uint8_t now_hw, uint32_t shot_idx, uint8_t st8,
                                           uint8_t ram_vd, uint8_t cur_mode) {
    if (!st->has_active_sess) {
        (void)burst_open_session(st, cur_mode, (st8 == 1u) ? 1u : 0u, 0u, 1u, st8, ram_vd, ram_vd);
    } else {
        BurstSession *cur = &st->sessions[st->cur_sess_slot];
        uint32_t gap_ms = now_ms - st->prev_start_ms;
        if (cur->frame_cnt > 0u &&
            ((shot_idx == 0u && st->prev_shot_idx > 0u) || gap_ms > BURST_SESSION_GAP_MS)) {
            (void)burst_open_session(st, cur->mode, cur->is_eshut, cur->is_afc,
                                     cur->is_burst_h, st8, cur->orig_vd, cur->used_vd);
        }
    }

    BurstSession *sess = &st->sessions[st->cur_sess_slot];
    sess->shutter_type = st8;

    uint32_t dt_frame_us = 0u;
    uint32_t dt_wait_us  = 0u;
    uint8_t  hw_used     = now_hw;

    if (sess->frame_cnt > 0u) {
        uint8_t hw_f = 0u;
        dt_frame_us = burst_delta_us(st->prev_start_ms, st->prev_start_raw, st->prev_start_hw,
                                     now_ms, now_raw, now_hw, &hw_f);
        hw_used = hw_f;
        /* Guard both sum and cnt together so saturation never skews avg_us */
        if (dt_frame_us <= 0xFFFFFFFFu - sess->sum_dt_us) {
            uint8_t first_iv = (sess->interval_cnt == 0u) ? 1u : 0u;
            sess->sum_dt_us += dt_frame_us;
            sess->interval_cnt++;
            if (first_iv || dt_frame_us < sess->min_dt_us)
                sess->min_dt_us = dt_frame_us;
            if (first_iv || dt_frame_us > sess->max_dt_us)
                sess->max_dt_us = dt_frame_us;
        }

        if (st->has_prev_end) {
            uint8_t hw_w = 0u;
            dt_wait_us = burst_delta_us(st->prev_end_ms, st->prev_end_raw, st->prev_end_hw,
                                        now_ms, now_raw, now_hw, &hw_w);
            if (dt_wait_us <= 0xFFFFFFFFu - sess->sum_wait_us) {
                sess->sum_wait_us += dt_wait_us;
                sess->wait_cnt++;
            }
        }
    }

    uint32_t fslot = st->frame_head % BURST_MAX_FRAMES;
    BurstFrameLog *fr = &st->frames[fslot];
    s5_memzero(fr, (uint32_t)sizeof(*fr));
    fr->session_id    = sess->session_id;
    fr->shot_idx      = shot_idx;
    fr->valid         = 1u;
    fr->mode          = sess->mode;
    fr->shutter_type  = st8;
    fr->is_afc        = sess->is_afc;
    fr->orig_vd       = sess->orig_vd;
    fr->used_vd       = sess->used_vd;
    fr->ram_vd        = ram_vd;
    fr->hw_timer_used = hw_used;
    fr->dt_frame_us   = dt_frame_us;
    fr->dt_wait_us    = dt_wait_us;

    st->frame_head++;
    st->cur_frame_slot = fslot;
    st->pending_frame  = 1u;
    st->prev_shot_idx  = shot_idx;
    st->prev_start_ms  = now_ms;
    st->prev_start_raw = now_raw;
    st->prev_start_hw  = now_hw;
    sess->frame_cnt++;
    st->total_frames++;
}

static inline void burst_record_shot_end(BurstState *st, uint32_t end_ms, uint32_t end_raw,
                                         uint8_t end_hw, uint8_t ram_vd, uint8_t loaded_vd) {
    if (!st->pending_frame || !st->has_active_sess) return;

    uint8_t hw_b = 0u;
    uint32_t dt_busy = burst_delta_us(st->prev_start_ms, st->prev_start_raw, st->prev_start_hw,
                                      end_ms, end_raw, end_hw, &hw_b);
    BurstFrameLog *fr = &st->frames[st->cur_frame_slot];
    fr->dt_busy_us = dt_busy;
    fr->ram_vd     = ram_vd;
    fr->loaded_vd  = loaded_vd;

    BurstSession *sess = &st->sessions[st->cur_sess_slot];
    if (dt_busy <= 0xFFFFFFFFu - sess->sum_busy_us) {
        sess->sum_busy_us += dt_busy;
        sess->busy_cnt++;
    }

    st->prev_end_ms   = end_ms;
    st->prev_end_raw  = end_raw;
    st->prev_end_hw   = end_hw;
    st->has_prev_end  = 1u;
    st->pending_frame = 0u;
}

static inline uint32_t burst_format_log(const BurstState *st, int32_t cur_mode,
                                        char *buf, uint32_t cap) {
    if (!st || !buf || cap == 0u) return 0u;
    buf[0] = '\0';

    uint32_t pos = 0u;
    uint32_t scount = (st->sess_head < BURST_MAX_SESSIONS) ? st->sess_head : BURST_MAX_SESSIONS;
    uint32_t fcount = (st->frame_head < BURST_MAX_FRAMES) ? st->frame_head : BURST_MAX_FRAMES;

    s5_str_append(buf, &pos, cap, "# Lumix DC-S5 (MC801 V2.90) Burst Speed Telemetry Log (burst.s5p)\n");
    s5_str_append(buf, &pos, cap, "# cur_mode=");
    s5_str_append_i32(buf, &pos, cap, cur_mode);
    s5_str_append(buf, &pos, cap, " sessions=");
    s5_str_append_u32(buf, &pos, cap, scount);
    s5_str_append(buf, &pos, cap, " frames=");
    s5_str_append_u32(buf, &pos, cap, fcount);
    s5_str_append(buf, &pos, cap, "\n\n[SESSIONS]\n");

    uint32_t s_start = (st->sess_head > BURST_MAX_SESSIONS) ? (st->sess_head - BURST_MAX_SESSIONS) : 0u;
    for (uint32_t i = s_start; i < st->sess_head; ++i) {
        if (pos >= cap - 1u) break;
        const BurstSession *s = &st->sessions[i % BURST_MAX_SESSIONS];
        if (!s->valid) continue;
        s5_str_append(buf, &pos, cap, "S");
        s5_str_append_u32(buf, &pos, cap, s->session_id);
        s5_str_append(buf, &pos, cap, " mode=");
        s5_str_append_u32(buf, &pos, cap, s->mode);
        s5_str_append_ch(buf, &pos, cap, '(');
        s5_str_append(buf, &pos, cap, (s->mode == BURST_MODE_STOCK) ? "STOCK" : "UNLOCK");
        s5_str_append(buf, &pos, cap, ") type=");
        s5_str_append(buf, &pos, cap, burst_shutter_tag(s->shutter_type, s->is_afc));
        s5_str_append(buf, &pos, cap, " burst_h=");
        s5_str_append_u32(buf, &pos, cap, s->is_burst_h);
        s5_str_append(buf, &pos, cap, " orig_vd=");
        s5_str_append_u32(buf, &pos, cap, s->orig_vd);
        s5_str_append(buf, &pos, cap, " used_vd=");
        s5_str_append_u32(buf, &pos, cap, s->used_vd);
        s5_str_append(buf, &pos, cap, " shots=");
        s5_str_append_u32(buf, &pos, cap, s->frame_cnt);

        if (s->interval_cnt > 0u) {
            uint32_t avg_us = s->sum_dt_us / s->interval_cnt;
            s5_str_append(buf, &pos, cap, " avg=");
            burst_append_ms_1dec(buf, &pos, cap, avg_us);
            s5_str_append(buf, &pos, cap, "ms (");
            burst_append_fps_2dec(buf, &pos, cap, avg_us);
            s5_str_append(buf, &pos, cap, "fps) min=");
            burst_append_ms_1dec(buf, &pos, cap, s->min_dt_us);
            s5_str_append(buf, &pos, cap, "ms max=");
            burst_append_ms_1dec(buf, &pos, cap, s->max_dt_us);
            s5_str_append(buf, &pos, cap, "ms");
        }
        if (s->busy_cnt > 0u) {
            s5_str_append(buf, &pos, cap, " avg_busy=");
            burst_append_ms_1dec(buf, &pos, cap, s->sum_busy_us / s->busy_cnt);
            s5_str_append(buf, &pos, cap, "ms");
        }
        if (s->wait_cnt > 0u) {
            s5_str_append(buf, &pos, cap, " avg_wait=");
            burst_append_ms_1dec(buf, &pos, cap, s->sum_wait_us / s->wait_cnt);
            s5_str_append(buf, &pos, cap, "ms");
        }
        s5_str_append_ch(buf, &pos, cap, '\n');
    }

    s5_str_append(buf, &pos, cap, "\n[FRAMES]\n");
    uint32_t f_start = (st->frame_head > BURST_MAX_FRAMES) ? (st->frame_head - BURST_MAX_FRAMES) : 0u;
    for (uint32_t i = f_start; i < st->frame_head; ++i) {
        if (pos >= cap - 1u) break;
        const BurstFrameLog *fr = &st->frames[i % BURST_MAX_FRAMES];
        if (!fr->valid) continue;
        s5_str_append(buf, &pos, cap, "S");
        s5_str_append_u32(buf, &pos, cap, fr->session_id);
        s5_str_append(buf, &pos, cap, " #");
        s5_str_append_u32(buf, &pos, cap, fr->shot_idx);
        s5_str_append(buf, &pos, cap, " m=");
        s5_str_append_u32(buf, &pos, cap, fr->mode);
        s5_str_append_ch(buf, &pos, cap, ' ');
        s5_str_append(buf, &pos, cap, burst_shutter_tag(fr->shutter_type, fr->is_afc));
        s5_str_append(buf, &pos, cap, " vd=");
        s5_str_append_u32(buf, &pos, cap, fr->orig_vd);
        s5_str_append(buf, &pos, cap, "->");
        s5_str_append_u32(buf, &pos, cap, fr->used_vd);
        s5_str_append(buf, &pos, cap, " ram=");
        s5_str_append_u32(buf, &pos, cap, fr->ram_vd);
        s5_str_append(buf, &pos, cap, " load=");
        s5_str_append_u32(buf, &pos, cap, fr->loaded_vd);
        s5_str_append(buf, &pos, cap, " dt=");
        burst_append_ms_1dec(buf, &pos, cap, fr->dt_frame_us);
        s5_str_append(buf, &pos, cap, "ms busy=");
        burst_append_ms_1dec(buf, &pos, cap, fr->dt_busy_us);
        s5_str_append(buf, &pos, cap, "ms wait=");
        burst_append_ms_1dec(buf, &pos, cap, fr->dt_wait_us);
        s5_str_append(buf, &pos, cap, "ms src=");
        s5_str_append(buf, &pos, cap, fr->hw_timer_used ? "SP804\n" : "TICK\n");
    }

    return pos;
}

static inline void burst_format_session_summary_lang(const BurstSession *s, char *buf,
                                                     uint32_t cap, uint8_t lang) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    if (!s || s->interval_cnt == 0u) {
        (void)s5_strcpy_lim(buf, (lang == S5_LANG_ZH) ? "尚未拍摄连拍" : "No burst yet", cap);
        return;
    }
    uint32_t pos = 0u;
    uint32_t avg_us = s->sum_dt_us / s->interval_cnt;
    burst_append_fps_2dec(buf, &pos, cap, avg_us);
    s5_str_append(buf, &pos, cap, "fps ");
    burst_append_ms_1dec(buf, &pos, cap, avg_us);
    s5_str_append(buf, &pos, cap, "ms (");
    if (s->mode == BURST_MODE_STOCK) {
        s5_str_append(buf, &pos, cap, (lang == S5_LANG_ZH) ? "原厂" : "Stock ");
        s5_str_append_u32(buf, &pos, cap, s->orig_vd);
        s5_str_append(buf, &pos, cap, "VD");
    } else {
        s5_str_append_u32(buf, &pos, cap, s->orig_vd);
        s5_str_append(buf, &pos, cap, "->");
        s5_str_append_u32(buf, &pos, cap, s->used_vd);
        s5_str_append(buf, &pos, cap, "VD");
    }
    s5_str_append_ch(buf, &pos, cap, ')');
}

static inline void burst_format_session_summary(const BurstSession *s, char *buf, uint32_t cap) {
    burst_format_session_summary_lang(s, buf, cap, S5_LANG_ZH);
}

#endif /* S5_BURST_LOGIC_H */
