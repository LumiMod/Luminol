/* uiTSK 0x11F410 touch message tests using the production Stage-2 router.
 * Coordinates below are in the native 640 x 480 touch panel space. */
#include "../sdk/src/s5_ui_touch.h"
#include "../sdk/src/s5_ui_hit.h"

static unsigned tp_freed, tp_forwarded;
static uint16_t tp_msg[11];

static void tp_free(const uint16_t *p) {
    assert(p == tp_msg);
    ++tp_freed;
    memset(tp_msg, 0xff, sizeof(tp_msg)); /* catch reads after returning to pool */
}

static void tp_forward(const uint16_t *p) {
    assert(p == tp_msg && p[4] != 0xffffu);
    ++tp_forwarded;
}

static void tp_send(unsigned phase, unsigned x, unsigned y, unsigned other, int block) {
    unsigned f = tp_freed, n = tp_forwarded;
    memset(tp_msg, 0, sizeof(tp_msg));
    tp_msg[0] = x;
    tp_msg[1] = y;
    tp_msg[4] = phase;
    tp_msg[9] = other;
    s5_ui_route_touch(tp_msg, tp_free, tp_forward);
    assert(tp_freed == f + (block ? 1u : 0u));
    assert(tp_forwarded == n + (block ? 0u : 1u));
    assert(!s5_ui_is_cb_active());
}

static void tp_tap(unsigned x, unsigned y) {
    tp_send(1, x, y, 0, 1);
    tp_send(2, x, y, 0, 1);
}

static void test_ui_step_icons(void) {
    S5UiItemSpec sp = {.kind=S5_UI_ENUM, .item_id=2u};
    assert(s5_ui_step_is_choice(&sp));
    sp.kind = S5_UI_INT;
    assert(!s5_ui_step_is_choice(&sp)); /* same ID, unrelated plugin */
    sp.plugin_fourcc = 0x3731544Cu;
    assert(s5_ui_step_is_choice(&sp)); /* current LUT */
    sp.item_id = 3u;
    assert(!s5_ui_step_is_choice(&sp)); /* strength */
    sp.item_id = 10u;
    assert(s5_ui_step_is_choice(&sp));
    sp.plugin_fourcc = 0x524B5053u;
    assert(!s5_ui_step_is_choice(&sp));
    sp.item_id = 31u;
    assert(s5_ui_step_is_choice(&sp));
    sp.item_id = 42u;
    assert(s5_ui_step_is_choice(&sp));
    sp.item_id = 43u;
    assert(s5_ui_step_is_choice(&sp));
    sp.plugin_fourcc = S5_UI_FOURCC_SYS;
    sp.item_id = S5_UI_BINDING_FIRST_ID;
    assert(s5_ui_step_is_choice(&sp));
    sp.item_id += S5_KEY_MAX_ACTIONS - 1u;
    assert(s5_ui_step_is_choice(&sp));
    ++sp.item_id;
    assert(!s5_ui_step_is_choice(&sp));
}

static void test_ui_touch(void) {
    test_ui_step_icons();
    int32_t toggle = 0, num = 20, choice = 0;
    int calls = 0, visible = 1;
    vsd_reset();
    s5_kv_init(0u);
    s5_ui_init();
    s5_ui_set_loading_owner(0);
    S5UiHandle sub = s5_ui_create_page("Sub", 0x544F5543u);
    S5UiItemSpec items[] = {
        {.kind=S5_UI_TOGGLE, .label="Switch", .get_val=t_get_i32, .set_val=t_set_i32, .ctx=&toggle},
        {.kind=S5_UI_ENUM, .label="Mode", .get_val=t_get_i32, .set_val=t_set_i32,
         .enum_count=3, .enum_labels=M_ENUM_LBLS, .ctx=&choice},
        {.kind=S5_UI_SUBPAGE, .label="Sub", .target_page=sub},
        {.kind=S5_UI_ACTION, .label="Run", .on_action=t_action, .ctx=&calls},
        {.kind=S5_UI_ACTION, .flags=S5_UI_FLAG_DISABLED, .label="Disabled", .on_action=t_action, .ctx=&calls},
        {.kind=S5_UI_INFO, .label="Hide", .ctx=&visible, .is_visible=t_is_vis},
        {.kind=S5_UI_TOGGLE, .label="Dynamic", .get_val=t_get_i32, .set_val=t_set_i32, .ctx=&toggle},
        {.kind=S5_UI_TOGGLE, .label="Next", .get_val=t_get_i32, .set_val=t_set_i32, .ctx=&toggle},
        {.kind=S5_UI_INFO, .label="End"}
    };
    for (unsigned i = 0; i < sizeof(items)/sizeof(items[0]); ++i)
        assert(s5_ui_register_item(0, &items[i]) >= 0);
    S5UiItemSpec val = {.kind=S5_UI_INT, .label="Value", .get_val=t_get_i32, .set_val=t_set_i32,
                        .int_step=5, .int_max=100, .ctx=&num};
    assert(s5_ui_register_item(sub, &val) >= 0);
    s5_ui_finalize_boot();
    tp_send(1, 430, 95, 0, 0);
    tp_send(2, 430, 95, 0, 0);
    s5_ui_open(0);
    tp_send(2, 430, 95, 0, 1); /* opening finger, no DOWN */
    tp_tap(639, 479);
    tp_tap(640, 480);
    tp_tap(250, 20);
    tp_send(1, 430, 95, 0, 1);
    tp_send(3, 430, 95, 1, 1);
    tp_send(2, 430, 95, 0, 1);
    tp_send(1, 430, 95, 0, 1);
    tp_send(3, 470, 95, 0, 1);
    tp_send(2, 430, 95, 0, 1); /* movement out and back */
    tp_send(1, 430, 95, 0, 1);
    g_ui_state.now_ms += 800u;
    tp_send(2, 430, 95, 0, 1);
    assert(toggle == 0);
    tp_tap(430, 95);
    tp_send(2, 430, 95, 0, 1);
    assert(toggle == 1);
    tp_tap(430, 148);
    assert(choice == 0);
    tp_tap(600, 148);
    assert(choice == 1);
    tp_tap(558, 148);
    assert(choice == 0);
    tp_tap(430, 200);
    assert(s5_ui_get_current_page() == sub);
    tp_tap(600, 95);
    assert(num == 25);
    tp_tap(558, 95);
    assert(num == 20);
    tp_tap(20, 30);
    assert(s5_ui_get_current_page() == 0 && s5_ui_is_open());
    tp_tap(430, 253);
    assert(calls == 0);
    g_ui_state.now_ms += 2000u;
    tp_tap(430, 253);
    assert(calls == 0);
    tp_tap(430, 253);
    tp_tap(430, 305);
    tp_tap(430, 305);
    assert(calls == 1);
    tp_send(1, 430, 410, 0, 1);
    visible = 0; /* same slot now belongs to another toggle */
    tp_send(2, 430, 410, 0, 1);
    visible = 1;
    assert(toggle == 1);
    tp_send(1, 430, 410, 0, 1);
    tp_send(3, 430, 380, 0, 1);
    tp_send(2, 430, 100, 0, 1);
    uint32_t cursor, scroll;
    s5_ui_get_nav_view(&cursor, &scroll, 0, 0);
    assert(scroll == 2 && cursor == 5 && toggle == 1);
    tp_send(1, 430, 100, 0, 1);
    tp_send(2, 430, 410, 0, 1);
    s5_ui_get_nav_view(&cursor, &scroll, 0, 0);
    assert(scroll == 0 && cursor == 3);
    tp_tap(60, 148); /* system L1 */
    S5UiRailView rail;
    s5_ui_get_rail_view(&rail);
    assert(rail.l1_sel == 1 && rail.has_l2);
    tp_tap(230, 148); /* system L2 */
    s5_ui_get_rail_view(&rail);
    assert(rail.l2_sel == 1);
    tp_tap(60, 95);
    assert(s5_ui_get_current_page() == 0);
    S5UiDialogSpec dlg = {.title="Confirm", .btn_left="No", .btn_right="Yes", .on_result=t_dlg_cb};
    m_dlg_res = -99;
    tp_send(1, 430, 95, 0, 1);
    assert(s5_ui_show_dialog(&dlg) == 0);
    tp_send(2, 430, 95, 0, 1);
    tp_tap(20, 30);
    tp_tap(320, 330); /* between buttons */
    assert(s5_ui_is_dialog_open() && m_dlg_res == -99 && toggle == 1);
    tp_tap(410, 330);
    assert(!s5_ui_is_dialog_open() && m_dlg_res == 1);
    tp_send(1, 430, 95, 0, 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SHUTTER_HALF));
    tp_send(3, 430, 96, 0, 1);
    tp_send(2, 430, 96, 0, 1);
    assert(!s5_ui_is_open() && toggle == 1);
    s5_ui_open(0);
    tp_send(1, 430, 95, 1, 1);
    tp_send(2, 430, 95, 3, 1);
    assert(s5_ui_handle_key(S5_UI_KEY_SHUTTER_HALF));
    tp_send(0, 430, 95, 2, 1);
    tp_send(1, 430, 95, 0, 0);
    tp_send(2, 430, 95, 0, 0);
    dlg.btn_right = 0;
    assert(s5_ui_show_dialog(&dlg) == 0); /* standalone dialog */
    tp_tap(320, 330);
    assert(!s5_ui_is_dialog_open() && m_dlg_res == 0);
    s5_ui_open(0);
    tp_send(1, 430, 95, 0, 1);
    s5_ui_rollback_owner(0);
    tp_send(2, 430, 95, 0, 1);
    assert(toggle == 1);
    tp_tap(20, 30);
    assert(!s5_ui_is_open());
    s5_ui_shutdown();
    printf("[PASS] Touch: %u messages released, %u passed to stock, actions and isolation OK\n",
           tp_freed, tp_forwarded);
}
