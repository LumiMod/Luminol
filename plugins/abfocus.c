/* s5p3_pkgs/abfocus.c — Optional [EXPERIMENTAL] AB Focus Transition (Rack Focus) S5P3 Plugin
 *
 * Strictly uses disassembly-verified MC801 V2.90 addresses (all > 0x064759BE redline):
 *   - 0x06661248(void)              : pure-integer Thumb-2 live focus motor pos getter
 *   - 0x0664F5BA(cmd, cb1, cb2)     : LENS_CMD dispatcher (0x1D abs move w/ speed, 0x22 stop/hold)
 *   - 0x06653490(void)              : lens driver branch (trap: 0x1D clears speed > 0xFF!)
 *   - 0x090C60C0(u32 tgt), 0x090C60CC(u32 spd), 0x090C60C9(u8 flag) : 0x1D pack_fn sources
 *   - 0x090C66D4(u8)                : electronic lens mounted (0 = manual -> hard bypass!)
 *   - 0x090C680C(u8)                : lens ready flag (0 -> do not enqueue!)
 *   - 0x08CC1818(u8)                : focus mode (0=AFS, 1=AFC, 2=MF; gated to MF for safety)
 *   - 0x090C6094(u32)               : half-shutter / AF-ON pressed -> abort & yield to photographer
 *   - 0x08B26380(u32)               : 1 kHz hardware timer
 *
 * Zero VFP/NEON, zero .text hooks, zero hard-coded motor limits, clean stop on unload!
 */
#include <stdint.h>
#include "s5_p3_abi.h"

#define ABF_FN_GET_POS      0x06661248u
#define ABF_FN_LENS_ENQ     0x0664F5BAu
#define ABF_FN_DRV_BRANCH   0x06653490u
#define ABF_FN_LENS_READY   0x06650506u
#define ABF_FN_NOOP_CB      0x06611389u /* Verified safe Thumb callback used by stock 0x1D */

#define ABF_VA_TGT_POS      0x090C60C0u
#define ABF_VA_SPEED        0x090C60CCu
#define ABF_VA_FLAG         0x090C60C9u
#define ABF_VA_ELEC_LENS    0x090C66D4u
#define ABF_VA_LENS_RDY     0x090C680Cu
#define ABF_VA_FOCUS_MODE   0x08CC1818u /* 2 = MF */
#define ABF_VA_HALF_SHUTTER 0x090C6094u
#define ABF_VA_TIMER_1KHZ   0x08B26380u

#define ABF_FOURCC          0x46424153u /* "SABF" */

enum {
    ABF_IDLE    = 0u,
    ABF_ARMED   = 1u,
    ABF_MOVING  = 2u,
    ABF_ARRIVED = 3u,
    ABF_ABORTED = 4u,
};

typedef uint32_t (*abf_get_pos_fn)(void);
typedef uint32_t (*abf_enq_fn)(uint32_t cmd_id, uint32_t cb1, uint32_t cb2);
typedef uint32_t (*abf_pred_fn)(void);

static const S5P3SysSvc   *s_sys   = 0;
static const S5P3SchedSvc *s_sched = 0;
static const S5P3KvSvc    *s_kv    = 0;
static const S5P3UiSvc    *s_ui    = 0;
static S5P3Handle          s_tmr   = S5P3_INVALID_HANDLE;
static S5P3Handle          s_page  = S5P3_INVALID_HANDLE;
static S5P3Handle          s_kv_h  = S5P3_INVALID_HANDLE;

static uint8_t  s_state        = ABF_IDLE;
static uint8_t  s_has_a        = 0u;
static uint8_t  s_has_b        = 0u;
static uint8_t  s_dir_ab       = 1u; /* 1: A->B, 0: B->A */
static uint8_t  s_prev_lens    = 0u;
static uint8_t  s_override_cnt = 0u;
static uint16_t s_dur_ds       = 25u; /* duration in deciseconds (10..100 => 1.0s..10.0s) */
static uint16_t s_pos_a        = 0u;
static uint16_t s_pos_b        = 0u;
static uint16_t s_start_pos    = 0u;
static uint16_t s_target_pos   = 0u;
static uint16_t s_last_sent    = 0u;
static uint32_t s_move_t0_ms   = 0u;
static uint32_t s_move_hits    = 0u;

static inline int32_t abf_abs(int32_t v) { return (v < 0) ? -v : v; }

static inline uint16_t abf_read_pos(void) {
    return (uint16_t)(((abf_get_pos_fn)(uintptr_t)(ABF_FN_GET_POS | 1u))() & 0xFFFFu);
}

static inline int abf_lens_safe(void) {
    if (*(const volatile uint8_t *)(uintptr_t)ABF_VA_ELEC_LENS == 0u) return 0;
    if (*(const volatile uint8_t *)(uintptr_t)ABF_VA_LENS_RDY == 0u) return 0;
    if (((abf_pred_fn)(uintptr_t)(ABF_FN_LENS_READY | 1u))() == 0u) return 0;
    return 1;
}

static void abf_send_stop(void) {
    if (!abf_lens_safe()) return;
    (void)((abf_enq_fn)(uintptr_t)(ABF_FN_LENS_ENQ | 1u))(0x22u, ABF_FN_NOOP_CB, ABF_FN_NOOP_CB);
}

static void abf_send_move(uint16_t target, uint16_t step_delta) {
    /* Respect verified 0x06594AA4 trap: on drv_branch != 0, speed > 0xFF gets zeroed! */
    uint32_t drv_hi = ((abf_pred_fn)(uintptr_t)(ABF_FN_DRV_BRANCH | 1u))();
    uint32_t spd = (uint32_t)step_delta * 8u;
    if (spd < 16u) spd = 16u;
    if (drv_hi != 0u) {
        if (spd > 0xF0u) spd = 0xF0u;
    } else {
        if (spd > 0x800u) spd = 0x800u;
    }
    *(volatile uint32_t *)(uintptr_t)ABF_VA_TGT_POS = (uint32_t)target;
    *(volatile uint32_t *)(uintptr_t)ABF_VA_SPEED   = spd;
    *(volatile uint8_t  *)(uintptr_t)ABF_VA_FLAG    = 0u;
    (void)((abf_enq_fn)(uintptr_t)(ABF_FN_LENS_ENQ | 1u))(0x1Du, ABF_FN_NOOP_CB, ABF_FN_NOOP_CB);
    s_last_sent = target;
    s_move_hits++;
}

static void abf_clear_points(void) {
    if (s_state == ABF_MOVING) abf_send_stop();
    s_has_a = 0u;
    s_has_b = 0u;
    s_state = ABF_IDLE;
    s_override_cnt = 0u;
}

static void abf_tick(void *ctx, uint32_t now_ms) {
    (void)ctx;
    uint8_t lens = *(const volatile uint8_t *)(uintptr_t)ABF_VA_ELEC_LENS;
    if (s_prev_lens != 0u && lens != s_prev_lens) {
        /* Lens removed/swapped -> invalidate stored motor coordinates immediately! */
        abf_clear_points();
    }
    s_prev_lens = lens;

    if (s_state != ABF_MOVING) return;

    if (!abf_lens_safe() ||
        *(const volatile uint32_t *)(uintptr_t)ABF_VA_HALF_SHUTTER != 0u ||
        *(const volatile uint8_t  *)(uintptr_t)ABF_VA_FOCUS_MODE != 2u) {
        abf_send_stop();
        s_state = ABF_ABORTED;
        return;
    }

    uint16_t cur = abf_read_pos();
    if (abf_abs((int32_t)cur - (int32_t)s_last_sent) > 256) {
        if (++s_override_cnt >= 2u) {
            abf_send_stop();
            s_state = ABF_ABORTED;
            return;
        }
    } else {
        s_override_cnt = 0u;
    }

    uint32_t dur_ms = (uint32_t)s_dur_ds * 100u;
    if (dur_ms < 500u) dur_ms = 500u;
    uint32_t elapsed = (uint32_t)(now_ms - s_move_t0_ms);
    if (elapsed >= dur_ms) {
        if (abf_abs((int32_t)cur - (int32_t)s_target_pos) > 2) {
            abf_send_move(s_target_pos, 32u);
        }
        s_state = ABF_ARRIVED;
        return;
    }

    /* Pure-integer Q15 Smoothstep: s(t) = 3*t^2 - 2*t^3 (t in 0..32768) */
    uint32_t t = (elapsed * 32768u) / dur_ms;
    if (t > 32768u) t = 32768u;
    uint32_t t2 = (t * t) >> 15;
    uint32_t t3 = (t2 * t) >> 15;
    uint32_t s_q15 = (3u * t2) - (2u * t3);
    int32_t  delta = (int32_t)s_target_pos - (int32_t)s_start_pos;
    int32_t  next  = (int32_t)s_start_pos + ((delta * (int32_t)s_q15) >> 15);
    if (next < 0) next = 0;
    if (next > 65535) next = 65535;
    int32_t step_abs = abf_abs(next - (int32_t)s_last_sent);
    if (step_abs >= 2) {
        abf_send_move((uint16_t)next, (uint16_t)step_abs);
    }
}

static void abf_toast(const char *zh, const char *en) {
    if (!s_ui || !s_ui->toast) return;
    int is_en = (s_ui->get_lang && s_ui->get_lang() != 0u);
    s_ui->toast(is_en ? en : zh, 1500u);
}

static void abf_act_set_a(void *ctx) {
    (void)ctx;
    if (!abf_lens_safe()) { abf_toast("无电子镜头", "No elec lens"); return; }
    s_pos_a = abf_read_pos();
    s_has_a = 1u;
    s_state = (s_has_b) ? ABF_ARMED : ABF_IDLE;
    abf_toast("已记录 A 点", "Point A saved");
}

static void abf_act_set_b(void *ctx) {
    (void)ctx;
    if (!abf_lens_safe()) { abf_toast("无电子镜头", "No elec lens"); return; }
    s_pos_b = abf_read_pos();
    s_has_b = 1u;
    s_state = (s_has_a) ? ABF_ARMED : ABF_IDLE;
    abf_toast("已记录 B 点", "Point B saved");
}

static void abf_act_run(void *ctx) {
    (void)ctx;
    if (!s_has_a || !s_has_b) { abf_toast("请先设定A和B", "Set A & B first"); return; }
    if (!abf_lens_safe())     { abf_toast("镜头未就绪", "Lens not ready"); return; }
    if (*(const volatile uint8_t *)(uintptr_t)ABF_VA_FOCUS_MODE != 2u) {
        abf_toast("请切换至MF模式", "Switch to MF mode");
        return;
    }
    s_start_pos  = abf_read_pos();
    s_target_pos = s_dir_ab ? s_pos_b : s_pos_a;
    s_last_sent  = s_start_pos;
    s_dir_ab    ^= 1u;
    s_override_cnt = 0u;
    s_move_t0_ms = (s_sys && s_sys->tick_ms) ? s_sys->tick_ms()
                                             : *(const volatile uint32_t *)(uintptr_t)ABF_VA_TIMER_1KHZ;
    s_state      = ABF_MOVING;
}

static void abf_act_clear(void *ctx) {
    (void)ctx;
    abf_clear_points();
    abf_toast("已清除 A/B 点", "A/B cleared");
}

static int32_t abf_get_dur(void *ctx) { (void)ctx; return (int32_t)s_dur_ds; }
static void abf_set_dur(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 10) v = 10;
    if (v > 100) v = 100;
    s_dur_ds = (uint16_t)v;
    if (s_kv && s_kv->set_i32 && s_kv_h >= 0) {
        (void)s_kv->set_i32(s_kv_h, "dur_ds", v);
    }
}

static void abf_fmt_status(void *ctx, char *buf, uint32_t cap) {
    (void)ctx;
    if (!buf || cap < 8u) return;
    const char *m = "IDLE";
    if (s_state == ABF_ARMED)   m = "ARMED";
    if (s_state == ABF_MOVING)  m = "MOVE";
    if (s_state == ABF_ARRIVED) m = "DONE";
    if (s_state == ABF_ABORTED) m = "ABORT";
    uint32_t i = 0u;
    while (m[i] && i + 1u < cap) { buf[i] = m[i]; i++; }
    buf[i] = '\0';
}

static int abf_reg(const S5P3Ctx *ctx) {
    if (!ctx || !ctx->query_service) return -1;
    s_sys   = (const S5P3SysSvc   *)ctx->query_service(S5P3_SVC_SYS,   1u);
    s_sched = (const S5P3SchedSvc *)ctx->query_service(S5P3_SVC_SCHED, 1u);
    s_kv    = (const S5P3KvSvc    *)ctx->query_service(S5P3_SVC_KV,    1u);
    s_ui    = (const S5P3UiSvc    *)ctx->query_service(S5P3_SVC_UI,    1u);
    return (s_sys && s_sched) ? 0 : -1;
}

static void abf_ready(const S5P3Ctx *ctx) {
    (void)ctx;
    if (s_kv && s_kv->open_self) {
        s_kv_h = s_kv->open_self();
        int32_t v = 25;
        if (s_kv_h >= 0 && s_kv->get_i32 && s_kv->get_i32(s_kv_h, "dur_ds", &v) == 0 && v >= 10 && v <= 100)
            s_dur_ds = (uint16_t)v;
    }
    s_prev_lens = *(const volatile uint8_t *)(uintptr_t)ABF_VA_ELEC_LENS;
    if (s_sched && s_sched->add_timer) {
        s_tmr = s_sched->add_timer(20u, abf_tick, 0);
    }
    if (s_ui && s_ui->create_page && s_ui->register_item) {
        s_page = s_ui->create_page("AB Focus [EXP]", ABF_FOURCC);
        if (s_page >= 0) {
            S5P3UiItemSpec it;
            uint8_t *z = (uint8_t *)&it;
            for (uint32_t i = 0u; i < sizeof(it); ++i) z[i] = 0u;
            it.plugin_fourcc = ABF_FOURCC;
            it.item_id = 1u; it.kind = 5u; it.label = "Status"; it.format_val = abf_fmt_status;
            (void)s_ui->register_item(s_page, &it);
            it.format_val = 0; it.kind = 3u;
            it.item_id = 2u; it.label = "Set Point A"; it.on_action = abf_act_set_a;
            (void)s_ui->register_item(s_page, &it);
            it.item_id = 3u; it.label = "Set Point B"; it.on_action = abf_act_set_b;
            (void)s_ui->register_item(s_page, &it);
            it.item_id = 4u; it.label = "Run A<->B (MF)"; it.on_action = abf_act_run;
            (void)s_ui->register_item(s_page, &it);
            it.item_id = 5u; it.label = "Clear A/B"; it.on_action = abf_act_clear;
            (void)s_ui->register_item(s_page, &it);
            it.on_action = 0; it.kind = 2u;
            it.item_id = 6u; it.label = "Duration (0.1s)";
            it.int_min = 10; it.int_max = 100; it.int_step = 5; it.int_fast_step = 10;
            it.get_val = abf_get_dur; it.set_val = abf_set_dur;
            (void)s_ui->register_item(s_page, &it);
        }
    }
}

static void abf_deinit(const S5P3Ctx *ctx, s5p3_deinit_reason_t r) {
    (void)ctx; (void)r;
    abf_clear_points();
    if (s_tmr != S5P3_INVALID_HANDLE && s_sched && s_sched->del_timer) {
        (void)s_sched->del_timer(s_tmr);
    }
    s_tmr = S5P3_INVALID_HANDLE;
    s_kv_h = S5P3_INVALID_HANDLE;
}

static const S5P3Desc k_desc = {
    S5P3_DESC_MAGIC, S5P3_ABI_MAJOR, "AB Focus [EXP]", 0u, abf_reg, abf_ready, abf_deinit
};
__attribute__((section(".text.s5_plugin_entry")))
const S5P3Desc *s5_plugin_entry(void) { return &k_desc; }
