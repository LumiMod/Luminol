/* Included by s5_ui_mgr.c. Only uiTSK owns gesture state. Never retain pointers
 * to a firmware message, plugin item or plugin context across events. */
enum { UI_TP_DOWN = 1, UI_TP_UP = 2, UI_TP_MOVE = 3 };
enum { UI_TP_W = 640, UI_TP_H = 480, UI_TP_SLOP = 12 };

typedef struct {
    uint8_t kind;
    uint8_t index;
    S5UiHandle id;
} UiTouchTarget;

static struct {
    uint8_t owned, tracking, moved;
    uint16_t x, y;
    uint32_t epoch, started;
    S5UiHandle armed_action;
    uint32_t armed_at;
    uint8_t confirm_action;
    UiTouchTarget target;
} s_touch;

#ifndef S5_HOST_TEST
static uint8_t s_touch_installed;
#endif

int s5_ui_touch_ready(void) {
#ifdef S5_HOST_TEST
    return 1;
#else
    return s_touch_installed;
#endif
}

static void ui_touch_reset(void) {
    s_touch.owned = s_touch.tracking = 0u;
    s_touch.armed_action = S5_UI_INVALID_HANDLE;
    ui_cancel_touch();
#ifndef S5_HOST_TEST
    s_touch_installed = 0u;
#endif
}

static int ui_touch_is_row(uint8_t kind) {
    return kind == S5_UI_HIT_ROW || kind == S5_UI_HIT_DEC || kind == S5_UI_HIT_INC;
}

/* Resolve a visible slot twice, at DOWN and UP. Dynamic visibility can change
 * without a keypress, so the item ID must match too. */
static UiTouchTarget ui_touch_pick(uint16_t x, uint16_t y) {
    UiTouchTarget t = {S5_UI_HIT_NONE, 0u, S5_UI_INVALID_HANDLE};
    uint8_t row = 0u, arrows = 0xffu;
    uint32_t n = 0u, scroll = 0u;
    S5UiRailView rail;
    s5_ui_get_rail_view(&rail);
    if (!s_dialog.active) {
        if (!g_ui_state.visible || !g_ui_state.nav_depth) return t;
        uint32_t cursor = 0u;
        s5_ui_get_nav_view(&cursor, &scroll, 0, 0);
        n = s5_ui_collect_visible_items(s_nav[g_ui_state.nav_depth - 1u].page,
                                        s_mgr_vis_ids, S5_UI_PAGE_MAX_VIS);
        if (s_focus_zone == S5_UI_FOCUS_LIST && cursor < n && cursor >= scroll &&
            s5_ui_hit_has_steps(s5_ui_get_item_spec(s_mgr_vis_ids[cursor])))
            arrows = (uint8_t)(cursor - scroll);
    }
    t.kind = s5_ui_hit_test((uint16_t)((((uint32_t)x << 16) + 32768u) / UI_TP_W),
                            (uint16_t)((((uint32_t)y << 16) + 32768u) / UI_TP_H),
                            rail.has_l2, rail.focus_zone, s_dialog.active ? s_dialog.btn_count : 0u,
                            arrows, &row);
    t.index = row;
    if (t.kind == S5_UI_HIT_L1) {
        t.index += rail.l1_scroll;
        if (t.index < rail.l1_count) t.id = rail.l1_ids[t.index];
    } else if (t.kind == S5_UI_HIT_L2) {
        t.index += rail.l2_scroll;
        if (t.index < rail.l2_count) t.id = rail.l2_ids[t.index];
    } else if (ui_touch_is_row(t.kind)) {
        t.index += (uint8_t)scroll;
        if (t.index < n) t.id = s_mgr_vis_ids[t.index];
    }
    return t;
}

static void ui_touch_select_tab(uint8_t kind, uint8_t index) {
    if (kind == S5_UI_HIT_L1) {
        if (s_l1_sel != index) s_l2_sel = s_l2_scroll = 0u;
        s_l1_sel = index;
        s_focus_zone = S5_UI_FOCUS_L1;
    } else {
        s_l2_sel = index;
        s_focus_zone = S5_UI_FOCUS_L2;
    }
    ui_sync_active_content_page(1);
    ui_commit_now(1);
}

static void ui_touch_tap(UiTouchTarget t) {
    if (s_dialog.active) {
        if (t.kind == S5_UI_HIT_DIALOG && t.index < s_dialog.btn_count) {
            s_dialog.focus_btn = t.index;
            (void)s5_ui_handle_key(S5_UI_KEY_SET);
        }
        return;
    }
    if (t.kind == S5_UI_HIT_BACK) {
        (void)s5_ui_handle_key(S5_UI_KEY_DELETE);
    } else if (t.id >= 0 && (t.kind == S5_UI_HIT_L1 || t.kind == S5_UI_HIT_L2)) {
        ui_touch_select_tab(t.kind, t.index);
    } else if (t.id >= 0 && ui_touch_is_row(t.kind)) {
        const S5UiItemSpec *sp = s5_ui_get_item_spec(t.id);
        if (!sp || (sp->flags & S5_UI_FLAG_DISABLED)) return;
        S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
        int selected = s_focus_zone == S5_UI_FOCUS_LIST && top->cursor == t.index;
        s_focus_zone = S5_UI_FOCUS_LIST;
        top->cursor = t.index;
        ui_clamp_nav_top();
        /* A row can be highlighted by default, scrolling or a previous key.
         * Require two deliberate taps for actions such as reset or reboot. */
        if (t.kind == S5_UI_HIT_DEC || t.kind == S5_UI_HIT_INC)
            ui_adjust_item(t.id, t.kind == S5_UI_HIT_DEC ? -1 : 1, 0);
        else if (sp->kind == S5_UI_ACTION && !s_touch.confirm_action) {
            s_touch.armed_action = t.id;
            s_touch.armed_at = g_ui_state.now_ms;
            s5_ui_toast("再次点击执行", 1800u);
        } else if (sp->kind == S5_UI_ACTION) {
            s5_ui_toast(0, 0u);
            ui_adjust_item(t.id, 1, 1);
        }
        else if (selected || sp->kind == S5_UI_TOGGLE || sp->kind == S5_UI_SUBPAGE)
            ui_adjust_item(t.id, 1, 1);
        ui_commit_now(1);
    }
}

static uint32_t ui_touch_shift(uint32_t start, int step, uint32_t limit) {
    int next = (int)start + step;
    if (next < 0) return 0u;
    return (uint32_t)next > limit ? limit : (uint32_t)next;
}

/* Commit at lift, once per swipe. Never wrap at the ends or activate a row. */
static void ui_touch_swipe(uint8_t zone, int dy) {
    if (s_dialog.active || !g_ui_state.visible) return;
    int height = g_ui_diag.used_h;
    if (height < 240 || height > 1200) height = 640;
    const int unit = UI_TP_H * S5_UI_ROW_STEP;
    int steps = ((dy < 0 ? -dy : dy) * height + unit / 2) / unit;
    if (!steps) steps = 1;
    if (dy > 0) steps = -steps;
    if (ui_touch_is_row(zone)) {
        S5UiNavFrame *top = &s_nav[g_ui_state.nav_depth - 1u];
        uint32_t n = s5_ui_collect_visible_items(top->page, 0, S5_UI_PAGE_MAX_VIS);
        if (n <= S5_UI_ROWS_PER_PAGE) return;
        ui_clamp_nav_top();
        uint32_t old = top->scroll_top;
        top->scroll_top = ui_touch_shift(old, steps, n - S5_UI_ROWS_PER_PAGE);
        top->cursor = top->scroll_top + (top->cursor - old);
        s_focus_zone = S5_UI_FOCUS_LIST;
        ui_clamp_nav_top();
        ui_commit_now(1);
    } else if (zone == S5_UI_HIT_L1 || zone == S5_UI_HIT_L2) {
        uint32_t n = ui_collect_l1_tabs(s_mgr_l1_ids, S5_UI_MAX_PAGES);
        uint8_t sel = s_l1_sel;
        if (zone == S5_UI_HIT_L2) {
            if (s_l1_sel >= n) return;
            n = ui_collect_l2_tabs(s_mgr_l1_ids[s_l1_sel], 0, S5_UI_MAX_PAGES);
            sel = s_l2_sel;
        }
        if (n) ui_touch_select_tab(zone, (uint8_t)ui_touch_shift(sel, steps, n - 1u));
    }
}

static void ui_touch_event(uint16_t phase, uint16_t x, uint16_t y, uint16_t second) {
    if (x >= UI_TP_W || y >= UI_TP_H || second != 0u ||
        (phase != UI_TP_DOWN && phase != UI_TP_UP && phase != UI_TP_MOVE)) {
        s_touch.tracking = 0u;
        s_touch.armed_action = S5_UI_INVALID_HANDLE;
        return;
    }
    if (phase == UI_TP_DOWN) {
        s_touch.x = x;
        s_touch.y = y;
        s_touch.started = g_ui_state.now_ms;
        s_touch.moved = 0u;
        uint32_t previous = s_touch.epoch;
        s_touch.epoch = s_touch_epoch;
        s_touch.target = ui_touch_pick(x, y);
        s_touch.confirm_action = previous == s_touch.epoch &&
            s_touch.armed_action >= 0 && s_touch.armed_action == s_touch.target.id &&
            s_touch.started - s_touch.armed_at <= 1800u;
        s_touch.armed_action = S5_UI_INVALID_HANDLE;
        s_touch.tracking = 1u;
        return;
    }
    if (!s_touch.tracking || s_touch.epoch != s_touch_epoch) return;
    int dx = (int)x - s_touch.x, dy = (int)y - s_touch.y;
    int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    if (ax > UI_TP_SLOP || ay > UI_TP_SLOP) s_touch.moved = 1u;
    if (phase != UI_TP_UP) return;
    s_touch.tracking = 0u;
    UiTouchTarget start = s_touch.target;
    s5_ui_diag_event("TUP ", (uint32_t)x << 16 | y, start.kind, start.index);
    if (s_touch.moved) {
        if (ay >= 24 && ay > ax) ui_touch_swipe(start.kind, dy);
    } else if (g_ui_state.now_ms - s_touch.started <= 750u) {
        UiTouchTarget end = ui_touch_pick(x, y);
        if (s_touch.epoch == s_touch_epoch && end.kind == start.kind &&
            end.index == start.index && end.id == start.id)
            ui_touch_tap(end);
    }
}

/* V2.90 uiTSK dispatch. The original copies 22 bytes then returns the buffer
 * to the message pool. Own OR forward each packet, never both. Release before
 * calling any plugin, even if the input is malformed or deliberately ignored. */
void s5_ui_route_touch(const uint16_t *p, S5UiTouchFn release, S5UiTouchFn forward) {
    if (!p) return;
    uint16_t phase = p[4];
    int active = g_ui_state.visible || g_ui_state.dialog_open;
    if (!active && (!s_touch.owned || (phase == UI_TP_DOWN && p[9] == 0u))) {
        s_touch.owned = s_touch.tracking = 0u;
        forward(p);
        return;
    }
    uint16_t x = p[0], y = p[1], other = p[9];
    uint16_t second = other || p[10] == 5u || p[10] == 6u;
    release(p);
    s_touch.owned = phase == UI_TP_DOWN || phase == UI_TP_MOVE ||
                    other == UI_TP_DOWN || other == UI_TP_MOVE;
    if (!active) {
        s_touch.tracking = 0u;
        return;
    }
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 1u);
    s5_dmb_sy();
    ui_touch_event(phase, x, y, second);
    s5_dmb_sy();
    s5_atomic_fetch_add_u32(&s_ui_cb_depth, 0xFFFFFFFFu);
}

#ifndef S5_HOST_TEST
#define UI_TP_DISPATCH  0x06475BCCu
#define UI_TP_REPLAY    0x0686710Eu
#define UI_TP_RELEASE   0x067F0DD0u

typedef void (*UiReplayFn)(const uint16_t *, uint32_t, uint32_t, uint32_t);
static S5UiTouchFn s_next_touch;
static UiReplayFn s_next_replay;

static void ui_hook_touch(const uint16_t *p) {
    s5_ui_route_touch(p, (S5UiTouchFn)(uintptr_t)(UI_TP_RELEASE | 1u), s_next_touch);
}

/* The display-busy queue contains already copied packets, not pool allocations.
 * A tap queued before the overlay opened belongs to neither menu now. Let the
 * original loop advance/free its slots without replaying or releasing them. */
static void ui_hook_replay(const uint16_t *p, uint32_t r1, uint32_t lo, uint32_t hi) {
    if (!s_touch_installed || (!g_ui_state.visible && !g_ui_state.dialog_open))
        s_next_replay(p, r1, lo, hi);
}

static int ui_touch_match(uintptr_t address, uint32_t insn) {
    const volatile uint16_t *h = (const volatile uint16_t *)address;
    return h[0] == (uint16_t)insn && h[1] == (uint16_t)(insn >> 16);
}

static void ui_touch_install(void) {
    S5HookId replay_id, touch_id;
    if (s_touch_installed) return;
    /* MC801 V2.90 message 0x11F410. Check the BLs, packet size, release
     * function and replay target before taking ownership of firmware data. */
    if (!ui_touch_match(UI_TP_DISPATCH, 0xFED6F3F0u) ||
        !ui_touch_match(0x0686697Cu, 0x2216B510u) ||
        !ui_touch_match(0x0686698Cu, 0xFA20F78Au) ||
        !ui_touch_match(UI_TP_RELEASE, 0x485A4601u) ||
        !ui_touch_match(UI_TP_RELEASE + 4u, 0xF5B16800u) ||
        !ui_touch_match(UI_TP_RELEASE + 6u, 0xBF07F5B1u) ||
        !ui_touch_match(UI_TP_REPLAY, 0xFA1FF7FFu)) {
        s5_log_str("[UI] touch signature mismatch, keys only\n");
        return;
    }
    if (s5_hook_bl(UI_TP_REPLAY, (void *)ui_hook_replay, &replay_id,
                   (void **)&s_next_replay) != S5_HOOK_OK) return;
    if (s5_hook_bl(UI_TP_DISPATCH, (void *)ui_hook_touch, &touch_id,
                   (void **)&s_next_touch) != S5_HOOK_OK) {
        (void)s5_hook_remove(replay_id);
        return;
    }
    s_touch_installed = 1u;
}
#endif
