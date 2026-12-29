/* Lumix DC-S5 (V2.9) DevKit Unified Core Physical Key Hook & Global Action Service
 *
 * Centralizes:
 *   1. Full hardware-verified catalog of 97 DC-S5 physical buttons, dials, joysticks,
 *      grip/lens switches, and touch/remote softkeys (`s5_key_get_desc`).
 *   2. Exact Panasonic GUI screen classification (`s5_key_get_screen_state`).
 *   3. Priority-ordered plugin key dispatch (`s5_key_dispatch_pkt`) with bit-level
 *      surgical consumption, modifier chords (`hold_key_id`), long-press detection,
 *      switch-change events, and 3-dial detent + body switch telemetry.
 *   4. Global rebindable action registry + conflict detection + single-file KV persistence +
 *      interactive Key Learn & live spy capture (`s5_key_register_action`, `s5_key_learn_start`).
 */
#include "s5_key_abi.h"
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"
#include "s5_kv_abi.h"
#include "s5_sdk.h"
#include "common/s5_bits.h"

#define S5_VA_GUI_SCREEN_ID    0x08A9288Cu
#define S5_GUI_SCREEN_LIVEVIEW 0x1001u
#define S5_VA_GUI_LV_ACTIVE    0x08A928B4u
#define S5_VA_GUI_DISP_EN      0x08AA0F96u
#define S5_VA_GUI_DISP_SUPP    0x08AA0FF8u
#define S5_VA_UI_MODE_REC      0x08AA1110u
#define S5_VA_UI_MODE_BUSY     0x08AA1120u
#define S5_VA_LV_DISP_MODE     0x08AA0CA7u
#define S5_VA_RTOS_SYSTIM_MS   0x08AB6394u

typedef struct {
    uint8_t       used;
    uint8_t       active;
    int8_t        owner_slot;
    uint8_t       lp_tracking;
    uint8_t       lp_fired;
    uint8_t       pad[3];
    uint32_t      lp_start_ms;
    uint32_t      order;
    S5KeyHookSpec spec;
} S5KeySlot;

typedef struct {
    uint8_t          used;
    int8_t           owner_slot;
    S5KeyHandle      hook_h;
    S5KeyActionSpec  spec;
    S5KeyBindingInfo binding;
} S5KeyActionSlot;

static S5KeySlot       s_slots[S5_KEY_MAX_HOOKS];
static S5KeyActionSlot s_actions[S5_KEY_MAX_ACTIONS];
static int32_t         s_loading_owner = -1;
typedef struct {
    uint8_t  bank;
    uint8_t  pad[3];
    uint32_t mask;
    uint32_t hold_ms;
} S5KeyRemote;
static S5KeyRemote       s_rk_q[S5_KEY_REMOTE_QUEUE];
static volatile uint32_t s_rk_head;       /* SPSC producer (USB PTP / DevLink) */
static volatile uint32_t s_rk_tail;       /* SPSC consumer (uiTSK heartbeat) */
static volatile uint8_t  s_rk_abort;      /* async safe-abort request flag */
static volatile uint32_t s_rk_abort_head; /* head snapshot at abort request time */
static uint8_t           s_rk_time_init;  /* 0 until first remote step sent */
static uint32_t          s_rk_fb_ms;      /* fallback clock when SYSTIM == 0 */
static S5KeyRemote       s_rk_cur;
static uint32_t          s_rk_phase;      /* 0 idle, 1 holding, 2 gap */
static uint32_t          s_rk_phase_ms;   /* SYSTIM timestamp when current phase started */
static uint32_t          s_rk_last_ms;
static uint32_t        s_next_order    = 1u;
static uint32_t        s_fb_ms         = 0u;

/* Previous body dial/lever states for S5_KEY_EV_SWITCH edge detection */
static uint8_t         s_prev_switch_init = 0u;
static uint8_t         s_prev_mode_dial   = 0u;
static uint8_t         s_prev_drive_dial  = 0u;
static uint8_t         s_prev_focus_lever = 0u;
static uint8_t         s_prev_fn_lever    = 0u;

/* Interactive Key Learn & Live Capture Spy state */
static uint8_t            s_learn_active         = 0u;
static uint8_t            s_has_last_cap         = 0u;
static int8_t             s_learn_owner          = -1;
static s5_key_learn_cb_fn s_learn_cb             = 0;
static void              *s_learn_ctx            = 0;
static uint32_t           s_learn_guard_until_ms = 0u;
static S5KeyCaptureInfo   s_last_cap;

#ifdef S5_HOST_TEST
static uint16_t s_test_screen_id = S5_GUI_SCREEN_LIVEVIEW;
static uint32_t s_test_rec       = 1u;
static uint32_t s_test_busy      = 0u;
static uint32_t s_test_lv_act    = 1u;
static uint8_t  s_test_disp_en   = 1u;
static uint32_t s_test_disp_supp = 0u;
static uint8_t  s_test_disp_mode = 1u;
static uint32_t s_test_now_ms    = 1000u;

void s5_key_test_set_screen(uint16_t screen_id, uint32_t rec, uint32_t busy,
                            uint32_t lv_act, uint8_t disp_en, uint32_t disp_supp,
                            uint8_t disp_mode) {
    s_test_screen_id = screen_id;
    s_test_rec       = rec;
    s_test_busy      = busy;
    s_test_lv_act    = lv_act;
    s_test_disp_en   = disp_en;
    s_test_disp_supp = disp_supp;
    s_test_disp_mode = disp_mode;
}

void s5_key_test_advance_ms(uint32_t dt_ms) {
    s_test_now_ms += dt_ms;
}
#endif

static uint32_t key_now_ms(int advance_fallback) {
#ifdef S5_HOST_TEST
    (void)advance_fallback;
    return s_test_now_ms;
#else
    uint32_t hw = *(const volatile uint32_t *)(uintptr_t)S5_VA_RTOS_SYSTIM_MS;
    if (hw != 0u)
        return hw;
    if (advance_fallback)
        s_fb_ms += 20u;
    return s_fb_ms;
#endif
}

#define S5_KEY_DESC_TABLE(X) \
    X(S5_KEY_ID_SHUTTER_FULL,    S5_KEY_BANK_B0,    S5_UI_KEY_SHUTTER_FULL, 0u, 0x00000200u, S5_VA_KEY_SHUTTER_FULL, "KEY_SHUTTER_FULL",    "全按快门",     "Full Shutter") \
    X(S5_KEY_ID_SHUTTER_HALF,    S5_KEY_BANK_B0,    S5_UI_KEY_SHUTTER_HALF, 0u, 0x00000100u, S5_VA_KEY_SHUTTER_HALF, "KEY_SHUTTER_HALF",    "半按快门",     "Half Shutter") \
    X(S5_KEY_ID_UP,              S5_KEY_BANK_B0,    S5_UI_KEY_UP,           0u, 0x00000004u, S5_VA_KEY_UP,           "KEY_UP",              "方向上",       "Up") \
    X(S5_KEY_ID_DOWN,            S5_KEY_BANK_B0,    S5_UI_KEY_DOWN,         0u, 0x00000008u, S5_VA_KEY_DOWN,         "KEY_DOWN",            "方向下",       "Down") \
    X(S5_KEY_ID_LEFT,            S5_KEY_BANK_B0,    S5_UI_KEY_LEFT,         0u, 0x00000001u, S5_VA_KEY_LEFT,         "KEY_LEFT",            "方向左",       "Left") \
    X(S5_KEY_ID_RIGHT,           S5_KEY_BANK_B0,    S5_UI_KEY_RIGHT,        0u, 0x00000002u, S5_VA_KEY_RIGHT,        "KEY_RIGHT",           "方向右",       "Right") \
    X(S5_KEY_ID_CENTER,          S5_KEY_BANK_B0,    S5_UI_KEY_CENTER,       0u, 0x00000010u, S5_VA_KEY_CENTER,       "KEY_CENTER",          "MENU/SET",     "MENU/SET") \
    X(S5_KEY_ID_PLAY,            S5_KEY_BANK_B0,    S5_UI_KEY_PLAY,         0u, 0x00000020u, S5_VA_KEY_PLAY,         "KEY_PLAY",            "回放键",       "Play") \
    X(S5_KEY_ID_DISP,            S5_KEY_BANK_B0,    S5_UI_KEY_DISP,         0u, 0x00000040u, S5_VA_KEY_DISP,         "KEY_DISPLAY",         "DISP键",       "DISP") \
    X(S5_KEY_ID_DELETE,          S5_KEY_BANK_B0,    S5_UI_KEY_DELETE,       0u, 0x00000080u, S5_VA_KEY_DELETE,       "KEY_DELETE",          "Fn1/删除返回", "Fn1/Back") \
    X(S5_KEY_ID_DELETE_LONG,     S5_KEY_BANK_B1,    S5_UI_KEY_DELETE_LONG,  0u, 0x00001000u, 0u,                     "KEY_DELETE_LONG",     "长按删除返回", "Hold Back") \
    X(S5_KEY_ID_BACK_ALT,        S5_KEY_BANK_B1,    S5_UI_KEY_DELETE,       0u, 0x00004000u, S5_VA_KEY_BACK_ALT,     "KEY_BACK_ALT",        "备用返回",     "Back Alt") \
    X(S5_KEY_ID_TOUCH_BACK,      S5_KEY_BANK_TOUCH, S5_UI_KEY_DELETE,       0u, 0x00000840u, 0u,                     "TOUCH_BACK",          "触屏返回",     "Touch Back") \
    X(S5_KEY_ID_AF_ON,           S5_KEY_BANK_B0,    S5_UI_KEY_AF_ON,        0u, 0x00000400u, S5_VA_KEY_AF_ON,        "KEY_AF_AE_LOCK",      "AF ON",        "AF ON") \
    X(S5_KEY_ID_MOVIE,           S5_KEY_BANK_B0,    S5_UI_KEY_MOVIE,        0u, 0x00000800u, S5_VA_KEY_MOVIE,        "KEY_MOVIE",           "录像键",       "REC") \
    X(S5_KEY_ID_Q_MENU,          S5_KEY_BANK_B0,    S5_UI_KEY_Q_MENU,       0u, 0x00002000u, S5_VA_KEY_Q_MENU,       "KEY_Q_MENU",          "Q菜单",        "Q.Menu") \
    X(S5_KEY_ID_LVF,             S5_KEY_BANK_B0,    S5_UI_KEY_LVF,          0u, 0x00004000u, S5_VA_KEY_LVF,          "KEY_LCD_EVF",         "LVF切换",      "LVF") \
    X(S5_KEY_ID_AF_MODE,         S5_KEY_BANK_B0,    S5_UI_KEY_AF_MODE,      0u, 0x00200000u, S5_VA_KEY_AF_MODE,      "KEY_FUNCTION_3",      "对焦点键",     "AF Mode") \
    X(S5_KEY_ID_FN1,             S5_KEY_BANK_B0,    S5_UI_KEY_FN1,          0u, 0x00080000u, S5_VA_KEY_FN1,          "KEY_FUNCTION_1",      "虚拟Fn1",      "Virtual Fn1") \
    X(S5_KEY_ID_FN2,             S5_KEY_BANK_B0,    S5_UI_KEY_FN2,          0u, 0x00100000u, S5_VA_KEY_FN2,          "KEY_FUNCTION_2",      "前Fn2键",      "Front Fn2") \
    X(S5_KEY_ID_FN3,             S5_KEY_BANK_B0,    S5_UI_KEY_AF_MODE,      0u, 0x00200000u, S5_VA_KEY_FN3,          "KEY_FUNCTION_3",      "对焦点/Fn3",   "AF/Fn3") \
    X(S5_KEY_ID_AF_MF,           S5_KEY_BANK_B0,    S5_UI_KEY_AF_MODE,      0u, 0x00020000u, S5_VA_KEY_AF_MF,        "KEY_AF_MF",           "AF/MF(旧位)",  "AF/MF(Old)") \
    X(S5_KEY_ID_ISO,             S5_KEY_BANK_B0,    S5_UI_KEY_ISO,          0u, 0x00800000u, S5_VA_KEY_ISO,          "KEY_ISO",             "ISO键",        "ISO") \
    X(S5_KEY_ID_WB,              S5_KEY_BANK_B0,    S5_UI_KEY_WB,           0u, 0x01000000u, S5_VA_KEY_WB,           "KEY_WB",              "WB键",         "WB") \
    X(S5_KEY_ID_EXPOSE,          S5_KEY_BANK_B0,    S5_UI_KEY_EXPOSE,       0u, 0x02000000u, S5_VA_KEY_EXPOSE,       "KEY_EXPOSE",          "曝光补偿",     "Exp Comp") \
    X(S5_KEY_ID_CTRL_DIAL_L,     S5_KEY_BANK_B0,    S5_UI_KEY_UP,           0u, 0x04000000u, S5_VA_KEY_CTRL_DIAL,    "CONTROL_DIAL_LEFT",   "后控制轮左",   "Ctrl Dial L") \
    X(S5_KEY_ID_CTRL_DIAL_R,     S5_KEY_BANK_B0,    S5_UI_KEY_DOWN,         0u, 0x08000000u, S5_VA_KEY_CTRL_DIAL,    "CONTROL_DIAL_RIGHT",  "后控制轮右",   "Ctrl Dial R") \
    X(S5_KEY_ID_ZOOM_WIDE,       S5_KEY_BANK_B0,    0u,                     0u, 0x10000000u, S5_VA_KEY_ZOOM_LEVER,   "ZOOM_LEVER_WIDE",     "变焦W",        "Zoom W") \
    X(S5_KEY_ID_ZOOM_TELE,       S5_KEY_BANK_B0,    0u,                     0u, 0x20000000u, S5_VA_KEY_ZOOM_LEVER,   "ZOOM_LEVER_TELE",     "变焦T",        "Zoom T") \
    X(S5_KEY_ID_FRONT_DIAL_L,    S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_L,       0u, 0x00000001u, S5_VA_KEY_FRONT_DIAL,   "FRONT_DIAL_LEFT",     "前波轮左",     "Front Dial L") \
    X(S5_KEY_ID_FRONT_DIAL_R,    S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_R,       0u, 0x00000002u, S5_VA_KEY_FRONT_DIAL,   "FRONT_DIAL_RIGHT",    "前波轮右",     "Front Dial R") \
    X(S5_KEY_ID_REAR_DIAL_L,     S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_L,       0u, 0x00000004u, S5_VA_KEY_REAR_DIAL,    "REAR_DIAL_LEFT",      "后波轮左",     "Rear Dial L") \
    X(S5_KEY_ID_REAR_DIAL_R,     S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_R,       0u, 0x00000008u, S5_VA_KEY_REAR_DIAL,    "REAR_DIAL_RIGHT",     "后波轮右",     "Rear Dial R") \
    X(S5_KEY_ID_GRIP_FDIAL_L,    S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_L,       0u, 0x00000010u, 0u,                     "GRIP_FDIAL_LEFT",     "手柄前轮左",   "Grip FDial L") \
    X(S5_KEY_ID_GRIP_FDIAL_R,    S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_R,       0u, 0x00000020u, 0u,                     "GRIP_FDIAL_RIGHT",    "手柄前轮右",   "Grip FDial R") \
    X(S5_KEY_ID_GRIP_RDIAL_L,    S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_L,       0u, 0x00000040u, 0u,                     "GRIP_RDIAL_LEFT",     "手柄后轮左",   "Grip RDial L") \
    X(S5_KEY_ID_GRIP_RDIAL_R,    S5_KEY_BANK_B1,    S5_UI_KEY_DIAL_R,       0u, 0x00000080u, 0u,                     "GRIP_RDIAL_RIGHT",    "手柄后轮右",   "Grip RDial R") \
    X(S5_KEY_ID_FN_LEVER_L,      S5_KEY_BANK_B1,    0u,                     0u, 0x00000100u, S5_VA_KEY_FN_LEVER,     "FN_LEVER_LEFT",       "Fn拨杆1",      "Fn Lever 1") \
    X(S5_KEY_ID_FN_LEVER_R,      S5_KEY_BANK_B1,    0u,                     0u, 0x00000200u, S5_VA_KEY_FN_LEVER,     "FN_LEVER_RIGHT",      "Fn拨杆2",      "Fn Lever 2") \
    X(S5_KEY_ID_GRIP_FN,         S5_KEY_BANK_B1,    0u,                     0u, 0x00000400u, S5_VA_KEY_GRIP_FN,      "GRIP_FUNCTION",       "手柄Fn",       "Grip Fn") \
    X(S5_KEY_ID_WIFI,            S5_KEY_BANK_B1,    0u,                     0u, 0x00000800u, S5_VA_KEY_WIFI,         "KEY_WIFI",            "Wi-Fi键",      "Wi-Fi") \
    X(S5_KEY_ID_LENS_FN,         S5_KEY_BANK_B1,    0u,                     0u, 0x00008000u, S5_VA_KEY_LENS_FN,      "KEY_LENS_FN",         "镜头Fn",       "Lens Fn") \
    X(S5_KEY_ID_SET_ALT,         S5_KEY_BANK_B1,    S5_UI_KEY_CENTER,       0u, 0x00200000u, S5_VA_KEY_SET_ALT,      "KEY_SET_ALT",         "SET键",        "SET Alt") \
    X(S5_KEY_ID_JOY_LEFT,        S5_KEY_BANK_B2,    S5_UI_KEY_LEFT,         0u, 0x00000001u, S5_VA_KEY_JOY_LEFT,     "JOYSTICK_LEFT",       "摇杆左",       "Joy Left") \
    X(S5_KEY_ID_JOY_RIGHT,       S5_KEY_BANK_B2,    S5_UI_KEY_RIGHT,        0u, 0x00000002u, S5_VA_KEY_JOY_RIGHT,    "JOYSTICK_RIGHT",      "摇杆右",       "Joy Right") \
    X(S5_KEY_ID_JOY_UP,          S5_KEY_BANK_B2,    S5_UI_KEY_UP,           0u, 0x00000004u, S5_VA_KEY_JOY_UP,       "JOYSTICK_UP",         "摇杆上",       "Joy Up") \
    X(S5_KEY_ID_JOY_DOWN,        S5_KEY_BANK_B2,    S5_UI_KEY_DOWN,         0u, 0x00000008u, S5_VA_KEY_JOY_DOWN,     "JOYSTICK_DOWN",       "摇杆下",       "Joy Down") \
    X(S5_KEY_ID_JOY_CENTER,      S5_KEY_BANK_B2,    S5_UI_KEY_CENTER,       0u, 0x00000010u, S5_VA_KEY_JOY_CENTER,   "JOYSTICK_CENTER",     "摇杆按",       "Joy Push") \
    X(S5_KEY_ID_JOY_UL,          S5_KEY_BANK_B2,    0u,                     0u, 0x00000400u, 0x0664779Eu,            "JOYSTICK_UL",         "摇杆左上",     "Joy UL") \
    X(S5_KEY_ID_JOY_UR,          S5_KEY_BANK_B2,    0u,                     0u, 0x00000800u, 0x06647A1Au,            "JOYSTICK_UR",         "摇杆右上",     "Joy UR") \
    X(S5_KEY_ID_JOY_DL,          S5_KEY_BANK_B2,    0u,                     0u, 0x00001000u, 0x066478E6u,            "JOYSTICK_DL",         "摇杆左下",     "Joy DL") \
    X(S5_KEY_ID_JOY_DR,          S5_KEY_BANK_B2,    0u,                     0u, 0x00002000u, 0x06647B54u,            "JOYSTICK_DR",         "摇杆右下",     "Joy DR") \
    X(S5_KEY_ID_GRIP_JOY_LEFT,   S5_KEY_BANK_B2,    S5_UI_KEY_LEFT,         0u, 0x00000020u, S5_VA_KEY_GRIP_JOY_L,   "GRIP_JOY_LEFT",       "手柄杆左",     "Grip Joy L") \
    X(S5_KEY_ID_GRIP_JOY_RIGHT,  S5_KEY_BANK_B2,    S5_UI_KEY_RIGHT,        0u, 0x00000040u, S5_VA_KEY_GRIP_JOY_R,   "GRIP_JOY_RIGHT",      "手柄杆右",     "Grip Joy R") \
    X(S5_KEY_ID_GRIP_JOY_UP,     S5_KEY_BANK_B2,    S5_UI_KEY_UP,           0u, 0x00000080u, S5_VA_KEY_GRIP_JOY_U,   "GRIP_JOY_UP",         "手柄杆上",     "Grip Joy U") \
    X(S5_KEY_ID_GRIP_JOY_DOWN,   S5_KEY_BANK_B2,    S5_UI_KEY_DOWN,         0u, 0x00000100u, S5_VA_KEY_GRIP_JOY_D,   "GRIP_JOY_DOWN",       "手柄杆下",     "Grip Joy D") \
    X(S5_KEY_ID_GRIP_JOY_CENTER, S5_KEY_BANK_B2,    S5_UI_KEY_CENTER,       0u, 0x00000200u, 0u,                     "GRIP_JOY_CENTER",     "手柄杆按",     "Grip Joy Push") \
    X(S5_KEY_ID_KURU_PON,        S5_KEY_BANK_B0,    0u,                     0u, 0x00001000u, S5_VA_KEY_KURU_PON,     "KEY_KURU_PON",        "翻转屏切换",   "Flip LCD") \
    X(S5_KEY_ID_FILM,            S5_KEY_BANK_B0,    0u,                     0u, 0x00008000u, S5_VA_KEY_FILM,         "KEY_FILM",            "照片格调",     "Photo Style") \
    X(S5_KEY_ID_LPSW,            S5_KEY_BANK_B0,    0u,                     0u, 0x00010000u, 0u,                     "KEY_LPSW",            "省电开关",     "Power Save") \
    X(S5_KEY_ID_IA,              S5_KEY_BANK_B0,    0u,                     0u, 0x00040000u, 0u,                     "KEY_IA",              "iA模式键",     "iA Mode") \
    X(S5_KEY_ID_FN4,             S5_KEY_BANK_B0,    0u,                     0u, 0x00400000u, 0u,                     "KEY_FUNCTION_4",      "Fn4键",        "Fn4") \
    X(S5_KEY_ID_STROBO_POPUP,    S5_KEY_BANK_B0,    0u,                     0u, 0x40000000u, 0u,                     "KEY_STROBO_POP_UP",   "闪灯弹出",     "Flash Pop") \
    X(S5_KEY_ID_FN5,             S5_KEY_BANK_B0,    0u,                     0u, 0x80000000u, 0u,                     "KEY_FUNCTION_5",      "Fn5键",        "Fn5") \
    X(S5_KEY_ID_OIS,             S5_KEY_BANK_B1,    0u,                     0u, 0x00002000u, 0u,                     "KEY_OIS",             "防抖开关",     "OIS Switch") \
    X(S5_KEY_ID_REMOCON_WIDE,    S5_KEY_BANK_B1,    0u,                     0u, 0x00010000u, S5_VA_KEY_REMOCON_ZOOM, "REMOCON_ZOOM_WIDE",   "遥控变焦W",    "Rem Zoom W") \
    X(S5_KEY_ID_REMOCON_TELE,    S5_KEY_BANK_B1,    0u,                     0u, 0x00020000u, S5_VA_KEY_REMOCON_ZOOM, "REMOCON_ZOOM_TELE",   "遥控变焦T",    "Rem Zoom T") \
    X(S5_KEY_ID_MODE_BTN,        S5_KEY_BANK_B1,    0u,                     0u, 0x00040000u, 0u,                     "KEY_MODE",            "模式按钮",     "Mode Btn") \
    X(S5_KEY_ID_CREATIVE,        S5_KEY_BANK_B1,    0u,                     0u, 0x00080000u, S5_VA_KEY_CREATIVE,     "KEY_CREATIVE_CTRL",   "创意控制",     "Creative") \
    X(S5_KEY_ID_RESET,           S5_KEY_BANK_B1,    0u,                     0u, 0x00100000u, S5_VA_KEY_RESET,        "KEY_RESET",           "重置键",       "Reset") \
    X(S5_KEY_ID_TRIELMAR,        S5_KEY_BANK_B1,    0u,                     0u, 0x00400000u, S5_VA_KEY_TRIELMAR,     "KEY_TRIELMAR",        "镜头拨杆",     "Lens Lever") \
    X(S5_KEY_ID_4K_PHOTO,        S5_KEY_BANK_B1,    0u,                     0u, 0x00800000u, 0u,                     "KEY_4K_PHOTO",        "4K连拍",       "4K Photo") \
    X(S5_KEY_ID_B1_BIT24,        S5_KEY_BANK_B1,    0u,                     0u, 0x01000000u, S5_VA_KEY_B1_BIT24,     "KEY_B1_BIT24",        "B1扩24",       "B1 Bit24") \
    X(S5_KEY_ID_B1_BIT31,        S5_KEY_BANK_B1,    0u,                     0u, 0x80000000u, S5_VA_KEY_B1_BIT31,     "KEY_B1_BIT31",        "B1扩31",       "B1 Bit31") \
    X(S5_KEY_ID_GRIP_JOY_UL,     S5_KEY_BANK_B2,    0u,                     0u, 0x00004000u, S5_VA_KEY_GRIP_JOY_UL,  "GRIP_JOY_UL",         "手柄杆左上",   "Grip Joy UL") \
    X(S5_KEY_ID_GRIP_JOY_UR,     S5_KEY_BANK_B2,    0u,                     0u, 0x00008000u, S5_VA_KEY_GRIP_JOY_UR,  "GRIP_JOY_UR",         "手柄杆右上",   "Grip Joy UR") \
    X(S5_KEY_ID_GRIP_JOY_DL,     S5_KEY_BANK_B2,    0u,                     0u, 0x00010000u, S5_VA_KEY_GRIP_JOY_DL,  "GRIP_JOY_DL",         "手柄杆左下",   "Grip Joy DL") \
    X(S5_KEY_ID_GRIP_JOY_DR,     S5_KEY_BANK_B2,    0u,                     0u, 0x00020000u, S5_VA_KEY_GRIP_JOY_DR,  "GRIP_JOY_DR",         "手柄杆右下",   "Grip Joy DR") \
    X(S5_KEY_ID_B2_BIT21,        S5_KEY_BANK_B2,    0u,                     0u, 0x00200000u, S5_VA_KEY_B2_BIT21,     "KEY_B2_BIT21",        "B2扩21",       "B2 Bit21") \
    X(S5_KEY_ID_TOUCH_LEFT,      S5_KEY_BANK_TOUCH, S5_UI_KEY_LEFT,         0u, 0x00000001u, 0u,                     "TOUCH_LEFT",          "触屏左",       "Touch L") \
    X(S5_KEY_ID_TOUCH_RIGHT,     S5_KEY_BANK_TOUCH, S5_UI_KEY_RIGHT,        0u, 0x00000002u, 0u,                     "TOUCH_RIGHT",         "触屏右",       "Touch R") \
    X(S5_KEY_ID_TOUCH_UP,        S5_KEY_BANK_TOUCH, S5_UI_KEY_UP,           0u, 0x00000004u, 0u,                     "TOUCH_UP",            "触屏上",       "Touch U") \
    X(S5_KEY_ID_TOUCH_DOWN,      S5_KEY_BANK_TOUCH, S5_UI_KEY_DOWN,         0u, 0x00000008u, 0u,                     "TOUCH_DOWN",          "触屏下",       "Touch D") \
    X(S5_KEY_ID_TOUCH_SET,       S5_KEY_BANK_TOUCH, S5_UI_KEY_CENTER,       0u, 0x00000010u, 0u,                     "TOUCH_SET",           "触屏确认",     "Touch SET") \
    X(S5_KEY_ID_TOUCH_DISP,      S5_KEY_BANK_TOUCH, S5_UI_KEY_DISP,         0u, 0x00000020u, 0u,                     "TOUCH_DISP",          "触屏DISP",     "Touch DISP") \
    X(S5_KEY_ID_TOUCH_BACK1,     S5_KEY_BANK_TOUCH, S5_UI_KEY_DELETE,       0u, 0x00000040u, 0u,                     "TOUCH_BACK1",         "触屏返回1",    "Touch Back1") \
    X(S5_KEY_ID_TOUCH_DIAL_L,    S5_KEY_BANK_TOUCH, S5_UI_KEY_DIAL_L,       0u, 0x00000100u, 0u,                     "TOUCH_DIAL_L",        "触屏左拨",     "Touch Dial L") \
    X(S5_KEY_ID_TOUCH_ALT,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00000200u, 0u,                     "TOUCH_ALT",           "触屏切换",     "Touch Alt") \
    X(S5_KEY_ID_TOUCH_DIAL_R,    S5_KEY_BANK_TOUCH, S5_UI_KEY_DIAL_R,       0u, 0x00000400u, 0u,                     "TOUCH_DIAL_R",        "触屏右拨",     "Touch Dial R") \
    X(S5_KEY_ID_TOUCH_BACK2,     S5_KEY_BANK_TOUCH, S5_UI_KEY_DELETE,       0u, 0x00000800u, 0u,                     "TOUCH_BACK2",         "触屏返回2",    "Touch Back2") \
    X(S5_KEY_ID_TOUCH_FN1,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00001000u, 0u,                     "TOUCH_FN1",           "触屏软Fn1",    "Touch Fn1") \
    X(S5_KEY_ID_TOUCH_FN2,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00002000u, 0u,                     "TOUCH_FN2",           "触屏软Fn2",    "Touch Fn2") \
    X(S5_KEY_ID_TOUCH_FN3,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00004000u, 0u,                     "TOUCH_FN3",           "触屏软Fn3",    "Touch Fn3") \
    X(S5_KEY_ID_TOUCH_FN4,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00008000u, 0u,                     "TOUCH_FN4",           "触屏软Fn4",    "Touch Fn4") \
    X(S5_KEY_ID_TOUCH_FN5,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00010000u, 0u,                     "TOUCH_FN5",           "触屏软Fn5",    "Touch Fn5") \
    X(S5_KEY_ID_TOUCH_FN6,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00020000u, 0u,                     "TOUCH_FN6",           "触屏软Fn6",    "Touch Fn6") \
    X(S5_KEY_ID_TOUCH_FN7,       S5_KEY_BANK_TOUCH, 0u,                     0u, 0x00040000u, 0u,                     "TOUCH_FN7",           "触屏软Fn7",    "Touch Fn7")

#define S5_KEY_ROW_ZH(id, bank, uik, pad, mask, va, nm, zh, en) { id, bank, uik, pad, mask, va, nm, zh },
#define S5_KEY_ROW_EN(id, bank, uik, pad, mask, va, nm, zh, en) { id, bank, uik, pad, mask, va, nm, en },

static const S5KeyDesc k_descs[] = {
    S5_KEY_DESC_TABLE(S5_KEY_ROW_ZH)
};

static const S5KeyDesc k_descs_en[] = {
    S5_KEY_DESC_TABLE(S5_KEY_ROW_EN)
};

#define K_DESC_COUNT ((uint32_t)(sizeof(k_descs) / sizeof(k_descs[0])))

static void key_zero_bytes(void *ptr, uint32_t bytes) {
    uint8_t *p = (uint8_t *)ptr;
    for (uint32_t i = 0u; i < bytes; ++i) p[i] = 0u;
}

static void key_action_kv_key(uint32_t fourcc, uint16_t action_id, char *dst, uint32_t cap) {
    static const char HEX[] = "0123456789ABCDEF";
    if (!dst || cap < 16u) return;
    uint32_t pos = 0u;
    dst[pos++] = 'K';
    dst[pos++] = '_';
    for (int sh = 28; sh >= 0 && pos + 1u < cap; sh -= 4)
        dst[pos++] = HEX[(fourcc >> sh) & 0xFu];
    if (pos + 1u < cap) dst[pos++] = '_';
    for (int sh = 12; sh >= 0 && pos + 1u < cap; sh -= 4)
        dst[pos++] = HEX[((uint32_t)action_id >> sh) & 0xFu];
    dst[pos] = '\0';
}

static int key_ids_overlap(uint32_t id_a, uint32_t id_b) {
    if (id_a == id_b) return 1;
    if (id_a == 0u || id_b == 0u) return 0;
    const S5KeyDesc *da = s5_key_get_desc(id_a);
    const S5KeyDesc *db = s5_key_get_desc(id_b);
    if (!da || !db) return 0;
    return (da->bank == db->bank && (da->mask & db->mask) != 0u) ? 1 : 0;
}

static int8_t key_resolve_cb_owner(const void *cb_ptr) {
#ifdef S5_HOST_TEST
    (void)cb_ptr;
    return (int8_t)s_loading_owner;
#else
    if (cb_ptr) {
        int32_t by_pc = s5_plugin_find_owner_by_pc((uintptr_t)cb_ptr & ~(uintptr_t)1u);
        if (by_pc >= 0) return (int8_t)by_pc;
        return (int8_t)-1;
    }
    return (int8_t)s_loading_owner;
#endif
}

static void key_recompute_conflicts(void) {
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (!s_actions[i].used) continue;
        s_actions[i].binding.has_conflict = 0u;
        uint32_t ki = s_actions[i].binding.key_id;
        if (ki == 0u) continue;
        for (uint32_t j = 0u; j < S5_KEY_MAX_ACTIONS; ++j) {
            if (i == j || !s_actions[j].used) continue;
            if (key_ids_overlap(s_actions[j].binding.key_id, ki) &&
                key_ids_overlap(s_actions[j].binding.hold_key_id, s_actions[i].binding.hold_key_id) &&
                (s_actions[i].binding.scope_mask & s_actions[j].binding.scope_mask) != 0u) {
                s_actions[i].binding.has_conflict = 1u;
                break;
            }
        }
    }
}

void s5_key_init(void) {
    key_zero_bytes(s_slots, sizeof(s_slots));
    key_zero_bytes(s_actions, sizeof(s_actions));
    key_zero_bytes(&s_last_cap, sizeof(s_last_cap));
    s_loading_owner        = -1;
    s_rk_head = s_rk_tail  = 0u;
    s_rk_abort             = 0u;
    s_rk_abort_head        = 0u;
    s_rk_time_init         = 0u;
    s_rk_fb_ms             = 0u;
    s_rk_phase             = 0u;
    s_rk_phase_ms          = 0u;
    s_rk_last_ms           = 0u;
    s_next_order           = 1u;
    s_fb_ms                = 0u;
    s_prev_switch_init     = 0u;
    s_prev_mode_dial       = 0u;
    s_prev_drive_dial      = 0u;
    s_prev_focus_lever     = 0u;
    s_prev_fn_lever        = 0u;
    s_learn_active         = 0u;
    s_has_last_cap         = 0u;
    s_learn_owner          = -1;
    s_learn_cb             = 0;
    s_learn_ctx            = 0;
    s_learn_guard_until_ms = 0u;
#ifdef S5_HOST_TEST
    s_test_now_ms          = 1000u;
#endif
}

void s5_key_shutdown(void) {
    s5_key_init();
}

void s5_key_set_loading_owner(int32_t owner_slot) {
    s_loading_owner = owner_slot;
}

void s5_key_release_owner(int32_t owner_slot) {
    if (s_learn_active && (int32_t)s_learn_owner == owner_slot)
        s5_key_learn_cancel();
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (s_actions[i].used && (int32_t)s_actions[i].owner_slot == owner_slot) {
            if (s_actions[i].hook_h >= 0)
                (void)s5_key_unregister(s_actions[i].hook_h);
            s_actions[i].used   = 0u;
            s_actions[i].hook_h = S5_KEY_INVALID_HANDLE;
        }
    }
    for (uint32_t i = 0u; i < S5_KEY_MAX_HOOKS; ++i) {
        if (s_slots[i].used && (int32_t)s_slots[i].owner_slot == owner_slot) {
            s_slots[i].used        = 0u;
            s_slots[i].active      = 0u;
            s_slots[i].lp_tracking = 0u;
            s_slots[i].lp_fired    = 0u;
        }
    }
    key_recompute_conflicts();
}

const S5KeyDesc *s5_key_get_desc(uint32_t key_id) {
    const S5KeyDesc *tbl = (s5_ui_get_lang() == S5_LANG_ZH) ? k_descs : k_descs_en;
    for (uint32_t i = 0u; i < K_DESC_COUNT; ++i) {
        if (tbl[i].id == key_id)
            return &tbl[i];
    }
    return 0;
}

uint32_t s5_key_desc_count(void) {
    return K_DESC_COUNT;
}

static S5KeyHandle key_alloc_slot(const S5KeyHookSpec *spec, int active, int8_t owner_slot) {
    for (uint32_t i = 0u; i < S5_KEY_MAX_HOOKS; ++i) {
        if (!s_slots[i].used) {
            s_slots[i].used        = 1u;
            s_slots[i].active      = active ? 1u : 0u;
            s_slots[i].owner_slot  = owner_slot;
            s_slots[i].lp_tracking = 0u;
            s_slots[i].lp_fired    = 0u;
            s_slots[i].lp_start_ms = 0u;
            s_slots[i].order       = s_next_order++;
            s_slots[i].spec        = *spec;
            if (s_slots[i].spec.scope_mask == 0u)
                s_slots[i].spec.scope_mask = S5_KEY_SCOPE_LIVEVIEW;
            if (s_slots[i].spec.ev_mask == 0u)
                s_slots[i].spec.ev_mask = S5_KEY_EV_PRESS;
            return (S5KeyHandle)i;
        }
    }
    return S5_KEY_INVALID_HANDLE;
}

S5KeyHandle s5_key_register(const S5KeyHookSpec *spec) {
    if (!spec || !spec->on_key)
        return S5_KEY_INVALID_HANDLE;
    if (spec->key_id != S5_KEY_ID_ANY && s5_key_get_desc(spec->key_id) == 0)
        return S5_KEY_INVALID_HANDLE;
    if (spec->hold_key_id != 0u && s5_key_get_desc(spec->hold_key_id) == 0)
        return S5_KEY_INVALID_HANDLE;
    return key_alloc_slot(spec, 1, key_resolve_cb_owner((const void *)spec->on_key));
}

int s5_key_unregister(S5KeyHandle h) {
    if (h < 0 || (uint32_t)h >= S5_KEY_MAX_HOOKS || !s_slots[h].used)
        return S5_ERR_INVAL;
    s_slots[h].used        = 0u;
    s_slots[h].active      = 0u;
    s_slots[h].lp_tracking = 0u;
    s_slots[h].lp_fired    = 0u;
    return S5_OK;
}

int s5_key_set_active(S5KeyHandle h, int active) {
    if (h < 0 || (uint32_t)h >= S5_KEY_MAX_HOOKS || !s_slots[h].used)
        return S5_ERR_INVAL;
    s_slots[h].active = active ? 1u : 0u;
    if (!active) {
        s_slots[h].lp_tracking = 0u;
        s_slots[h].lp_fired    = 0u;
    }
    return S5_OK;
}

int s5_key_has_active_hooks(void) {
    for (uint32_t i = 0u; i < S5_KEY_MAX_HOOKS; ++i) {
        if (s_slots[i].used && s_slots[i].active && s_slots[i].spec.on_key)
            return 1;
    }
    return 0;
}

uint32_t s5_key_get_screen_state(S5ScreenState *out_state) {
#ifdef S5_HOST_TEST
    uint16_t screen_id = s_test_screen_id;
    uint32_t rec       = s_test_rec;
    uint32_t busy      = s_test_busy;
    uint32_t lv_act    = s_test_lv_act;
    uint8_t  disp_en   = s_test_disp_en;
    uint32_t disp_supp = s_test_disp_supp;
    uint8_t  disp_mode = s_test_disp_mode;
#else
    uint16_t screen_id = *(const volatile uint16_t *)(uintptr_t)S5_VA_GUI_SCREEN_ID;
    uint32_t rec       = *(const volatile uint32_t *)(uintptr_t)S5_VA_UI_MODE_REC;
    uint32_t busy      = *(const volatile uint32_t *)(uintptr_t)S5_VA_UI_MODE_BUSY;
    uint32_t lv_act    = *(const volatile uint32_t *)(uintptr_t)S5_VA_GUI_LV_ACTIVE;
    uint8_t  disp_en   = *(const volatile uint8_t  *)(uintptr_t)S5_VA_GUI_DISP_EN;
    uint32_t disp_supp = *(const volatile uint32_t *)(uintptr_t)S5_VA_GUI_DISP_SUPP;
    uint8_t  disp_mode = *(const volatile uint8_t  *)(uintptr_t)S5_VA_LV_DISP_MODE;
#endif

    uint8_t is_live = (disp_mode != 2u &&
                       screen_id == S5_GUI_SCREEN_LIVEVIEW &&
                       busy == 0u &&
                       rec == 1u &&
                       lv_act == 1u &&
                       disp_en != 0u &&
                       disp_supp == 0u) ? 1u : 0u;

    uint32_t scope;
    if (is_live) {
        scope = S5_KEY_SCOPE_LIVEVIEW;
    } else if (disp_mode == 2u || rec == 2u || (screen_id & 0xF000u) == 0x3000u || screen_id == 0x5004u) {
        scope = S5_KEY_SCOPE_PLAYBACK;
    } else if ((screen_id & 0xF000u) == 0x7000u || busy != 0u) {
        /* 0x7000..0x7FFF = Setup/Main Menu; 0x5000..0x5FFF = USB/HDMI/Tether (OTHER unless busy!=0) */
        scope = S5_KEY_SCOPE_MENU;
    } else {
        scope = S5_KEY_SCOPE_OTHER;
    }

    if (out_state) {
        out_state->scope_mask       = scope;
        out_state->screen_id        = screen_id;
        out_state->disp_mode        = disp_mode;
        out_state->is_live_shooting = is_live;
    }
    return scope;
}

int s5_is_live_shooting_view(void) {
    return (s5_key_get_screen_state(0) == S5_KEY_SCOPE_LIVEVIEW) ? 1 : 0;
}

static uint32_t key_edge_mask(uint32_t mask, uint32_t ev_mask,
                              uint32_t trig, uint32_t rep, uint32_t rel) {
    uint32_t ev = 0u;
    if ((ev_mask & S5_KEY_EV_PRESS)   && (trig & mask)) ev |= S5_KEY_EV_PRESS;
    if ((ev_mask & S5_KEY_EV_REPEAT)  && (rep  & mask)) ev |= S5_KEY_EV_REPEAT;
    if ((ev_mask & S5_KEY_EV_RELEASE) && (rel  & mask)) ev |= S5_KEY_EV_RELEASE;
    return ev;
}

static uint32_t key_match_desc(const S5KeyDesc *d, uint32_t ev_mask, const uint32_t *pkt) {
    switch (d->bank) {
    case S5_KEY_BANK_B0:
        return key_edge_mask(d->mask, ev_mask, pkt[1], pkt[2], pkt[3]);
    case S5_KEY_BANK_B1:
        return key_edge_mask(d->mask, ev_mask, pkt[5], pkt[6], pkt[7]);
    case S5_KEY_BANK_B2:
        return key_edge_mask(d->mask, ev_mask, pkt[9], pkt[10], pkt[11]);
    case S5_KEY_BANK_TOUCH:
        return ((ev_mask & S5_KEY_EV_PRESS) && (pkt[19] & d->mask)) ? S5_KEY_EV_PRESS : 0u;
    default:
        return 0u;
    }
}

static int key_is_desc_held(const S5KeyDesc *d, const uint32_t *pkt) {
    if (!d || !pkt) return 0;
    switch (d->bank) {
    case S5_KEY_BANK_B0:    return (pkt[0]  & d->mask) != 0u;
    case S5_KEY_BANK_B1:    return (pkt[4]  & d->mask) != 0u;
    case S5_KEY_BANK_B2:    return (pkt[8]  & d->mask) != 0u;
    case S5_KEY_BANK_TOUCH: return (pkt[19] & d->mask) != 0u;
    default:                return 0;
    }
}

static int key_is_held(uint32_t key_id, const uint32_t *pkt) {
    if (key_id == 0u) return 1;
    const S5KeyDesc *d = s5_key_get_desc(key_id);
    return key_is_desc_held(d, pkt);
}

static void key_clear_pkt_desc(uint32_t *pkt, const S5KeyDesc *d, uint32_t matched_ev) {
    if (!pkt || !d) return;
    uint32_t m = d->mask;
    uint8_t *pb = (uint8_t *)pkt;
    int clr_press = ((matched_ev & S5_KEY_EV_PRESS) != 0u);
    int clr_rep   = ((matched_ev & (S5_KEY_EV_REPEAT | S5_KEY_EV_LONG_PRESS)) != 0u);
    int clr_rel   = ((matched_ev & S5_KEY_EV_RELEASE) != 0u);

    switch (d->bank) {
    case S5_KEY_BANK_B0:
        if (clr_press) pkt[1] &= ~m;
        if (clr_rep)   pkt[2] &= ~m;
        if (clr_rel)   pkt[3] &= ~m;
        if ((m & 0x0C000000u) != 0u) pb[0x3Fu] = 0u;
        break;
    case S5_KEY_BANK_B1:
        if (clr_press) pkt[5] &= ~m;
        if (clr_rep)   pkt[6] &= ~m;
        if (clr_rel)   pkt[7] &= ~m;
        if ((m & 0x00000003u) != 0u) pb[0x41u] = 0u;
        if ((m & 0x0000000Cu) != 0u) pb[0x42u] = 0u;
        break;
    case S5_KEY_BANK_B2:
        if (clr_press) pkt[9]  &= ~m;
        if (clr_rep)   pkt[10] &= ~m;
        if (clr_rel)   pkt[11] &= ~m;
        break;
    case S5_KEY_BANK_TOUCH:
        if (clr_press || clr_rep) pkt[19] &= ~m;
        break;
    default:
        break;
    }
}

static void key_clear_pkt_masks(uint32_t *pkt, uint32_t b0m, uint32_t b1m, uint32_t b2m, uint32_t matched_ev) {
    if (!pkt) return;
    uint8_t *pb = (uint8_t *)pkt;
    if (matched_ev & S5_KEY_EV_PRESS) {
        pkt[1] &= ~b0m;
        pkt[5] &= ~b1m;
        pkt[9] &= ~b2m;
    }
    if (matched_ev & (S5_KEY_EV_REPEAT | S5_KEY_EV_LONG_PRESS)) {
        pkt[2]  &= ~b0m;
        pkt[6]  &= ~b1m;
        pkt[10] &= ~b2m;
    }
    if (matched_ev & S5_KEY_EV_RELEASE) {
        pkt[3]  &= ~b0m;
        pkt[7]  &= ~b1m;
        pkt[11] &= ~b2m;
    }
    if (b0m & 0x0C000000u) pb[0x3Fu] = 0u;
    if (b1m & 0x00000003u) pb[0x41u] = 0u;
    if (b1m & 0x0000000Cu) pb[0x42u] = 0u;
}

static const S5KeyDesc *key_resolve_primary(const uint32_t *pkt, uint32_t ev_mask,
                                            uint32_t b0m, uint32_t b1m, uint32_t b2m,
                                            int allow_touch, int skip_shutter) {
    for (uint32_t k = 0u; k < K_DESC_COUNT; ++k) {
        const S5KeyDesc *d = &k_descs[k];
        if (skip_shutter && (d->id == S5_KEY_ID_SHUTTER_FULL || d->id == S5_KEY_ID_SHUTTER_HALF))
            continue;
        if (d->bank == S5_KEY_BANK_B0 && !(b0m & d->mask)) continue;
        if (d->bank == S5_KEY_BANK_B1 && !(b1m & d->mask)) continue;
        if (d->bank == S5_KEY_BANK_B2 && !(b2m & d->mask)) continue;
        if (d->bank == S5_KEY_BANK_TOUCH && !allow_touch)  continue;
        if (key_match_desc(d, ev_mask, pkt) != 0u)
            return d;
    }
    return 0;
}

static uint32_t key_first_held_modifier(const uint32_t *pkt, uint32_t exclude_id) {
    const S5KeyDesc *ex = s5_key_get_desc(exclude_id);
    for (uint32_t k = 0u; k < K_DESC_COUNT; ++k) {
        const S5KeyDesc *d = &k_descs[k];
        if (d->id == exclude_id || d->bank == S5_KEY_BANK_TOUCH)
            continue;
        /* Skip physical-bit aliases (e.g. AF_MODE & FN3 share B0 0x00200000) */
        if (ex && d->bank == ex->bank && (d->mask & ex->mask) != 0u)
            continue;
        if (key_is_desc_held(d, pkt))
            return d->id;
    }
    return 0u;
}

static void key_record_capture(const S5KeyDesc *d, const uint32_t *pkt,
                               const S5ScreenState *scr, uint32_t hold_id) {
    if (!d || !scr) return;
    s_last_cap.key_id      = d->id;
    s_last_cap.ui_key      = d->ui_key;
    s_last_cap.mask        = d->mask;
    s_last_cap.hold_key_id = (hold_id != 0u) ? hold_id : key_first_held_modifier(pkt, d->id);
    s_last_cap.screen_id   = scr->screen_id;
    s_last_cap.bank        = d->bank;
    s_last_cap.disp_mode   = scr->disp_mode;
    s_has_last_cap         = 1u;
}

static void key_read_switches(const uint32_t *pkt, uint8_t *out_mode, uint8_t *out_drive,
                              uint8_t *out_focus, uint8_t *out_fn) {
    const uint8_t *pb = (const uint8_t *)pkt;
    *out_mode  = pb[0x3Au];
    *out_drive = (uint8_t)((pb[0x30u] >> 4) & 0x0Fu);
    *out_focus = (uint8_t)((pkt[0x30u / 4u] >> 15) & 0x07u);
    *out_fn    = (uint8_t)((pb[0x34u] >> 2) & 0x07u);
}

int s5_key_dispatch_pkt(uint32_t *pkt) {
    if (!pkt)
        return 0;

    uint8_t mode_dial = 0u, drive_dial = 0u, focus_lever = 0u, fn_lever = 0u;
    key_read_switches(pkt, &mode_dial, &drive_dial, &focus_lever, &fn_lever);
    int switch_changed = 0;
    if (!s_prev_switch_init) {
        s_prev_switch_init = 1u;
    } else if (mode_dial != s_prev_mode_dial || drive_dial != s_prev_drive_dial ||
               focus_lever != s_prev_focus_lever || fn_lever != s_prev_fn_lever) {
        switch_changed = 1;
    }
    s_prev_mode_dial   = mode_dial;
    s_prev_drive_dial  = drive_dial;
    s_prev_focus_lever = focus_lever;
    s_prev_fn_lever    = fn_lever;

    uint32_t now_ms = key_now_ms(1);

    uint32_t any_edge = pkt[1] | pkt[2] | pkt[3] |
                        pkt[5] | pkt[6] | pkt[7] |
                        pkt[9] | pkt[10] | pkt[11] |
                        pkt[19];

    uint32_t any_trig = pkt[1] | pkt[5] | pkt[9] | pkt[19];
    S5ScreenState scr;
    (void)s5_key_get_screen_state(&scr);

    if (any_trig != 0u) {
        const S5KeyDesc *cap_d = key_resolve_primary(pkt, S5_KEY_EV_PRESS,
                                                     0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                                     1, 0);
        if (cap_d)
            key_record_capture(cap_d, pkt, &scr, 0u);
    }

    int any_lp_tracking = 0;
    for (uint32_t i = 0u; i < S5_KEY_MAX_HOOKS; ++i) {
        if (s_slots[i].used && s_slots[i].active && s_slots[i].lp_tracking) {
            any_lp_tracking = 1;
            break;
        }
    }

    if (!s5_key_has_active_hooks() || (any_edge == 0u && !any_lp_tracking && !switch_changed))
        return 0;

    /* Collect active hooks matching active screen scope, sorted by priority desc then order asc */
    uint8_t  order_idx[S5_KEY_MAX_HOOKS];
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < S5_KEY_MAX_HOOKS; ++i) {
        if (!s_slots[i].used || !s_slots[i].active || !s_slots[i].spec.on_key)
            continue;
        if ((s_slots[i].spec.scope_mask & scr.scope_mask) == 0u) {
            s_slots[i].lp_tracking = 0u;
            s_slots[i].lp_fired    = 0u;
            continue;
        }
        uint8_t slot_id = (uint8_t)i;
        uint32_t pos = cnt;
        while (pos > 0u) {
            uint8_t prev = order_idx[pos - 1u];
            int8_t  p_new  = s_slots[slot_id].spec.priority;
            int8_t  p_prev = s_slots[prev].spec.priority;
            if (p_new > p_prev || (p_new == p_prev && s_slots[slot_id].order < s_slots[prev].order)) {
                order_idx[pos] = prev;
                pos--;
            } else {
                break;
            }
        }
        order_idx[pos] = slot_id;
        cnt++;
    }
    if (cnt == 0u)
        return 0;

    const uint8_t *pb = (const uint8_t *)pkt;
    int consumed_any = 0;
    int consume_all  = 0;

    for (uint32_t i = 0u; i < cnt; ++i) {
        uint8_t idx = order_idx[i];
        if (!s_slots[idx].used || !s_slots[idx].active || !s_slots[idx].spec.on_key)
            continue;

        S5KeySlot           *slot = &s_slots[idx];
        const S5KeyHookSpec *sp   = &slot->spec;
        int mod_held              = key_is_held(sp->hold_key_id, pkt);
        uint32_t matched_ev       = 0u;
        uint32_t matched_id       = S5_KEY_ID_ANY;
        uint32_t matched_ui_key   = 0u;
        uint16_t matched_hold_ms  = 0u;
        const S5KeyDesc *matched_desc = 0;

        if (sp->key_id != S5_KEY_ID_ANY) {
            const S5KeyDesc *d = s5_key_get_desc(sp->key_id);
            if (!d)
                continue;
            matched_desc   = d;
            matched_id     = d->id;
            matched_ui_key = d->ui_key;

            uint32_t press_edge = key_match_desc(d, S5_KEY_EV_PRESS, pkt);
            uint32_t rel_edge   = key_match_desc(d, S5_KEY_EV_RELEASE, pkt);
            int      held_now   = key_is_desc_held(d, pkt) && mod_held;

            if (press_edge && mod_held) {
                slot->lp_tracking = 1u;
                slot->lp_fired    = 0u;
                slot->lp_start_ms = now_ms;
            } else if (rel_edge || !held_now) {
                slot->lp_tracking = 0u;
                slot->lp_fired    = 0u;
            }

            if (mod_held) {
                matched_ev |= key_match_desc(d, sp->ev_mask & (S5_KEY_EV_PRESS | S5_KEY_EV_REPEAT | S5_KEY_EV_RELEASE), pkt);
            }
            if ((sp->ev_mask & S5_KEY_EV_LONG_PRESS) && slot->lp_tracking && !slot->lp_fired && !rel_edge && held_now) {
                uint32_t elapsed = now_ms - slot->lp_start_ms;
                uint32_t thr = sp->long_press_ms ? (uint32_t)sp->long_press_ms : S5_KEY_DEFAULT_LONG_PRESS_MS;
                if (elapsed >= thr) {
                    slot->lp_fired  = 1u;
                    matched_ev     |= S5_KEY_EV_LONG_PRESS;
                    matched_hold_ms = (elapsed > 0xFFFFu) ? 0xFFFFu : (uint16_t)elapsed;
                }
            }
            if ((sp->ev_mask & S5_KEY_EV_SWITCH) && switch_changed && mod_held)
                matched_ev |= S5_KEY_EV_SWITCH;

            if (matched_ev == 0u)
                continue;
        } else {
            if (!mod_held)
                continue;
            uint32_t b0m = sp->b0_mask;
            uint32_t b1m = sp->b1_mask;
            uint32_t b2m = sp->b2_mask;
            int unrestricted = (b0m == 0u && b1m == 0u && b2m == 0u);
            if (unrestricted) {
                b0m = 0xFFFFFFFFu;
                b1m = 0xFFFFFFFFu;
                b2m = 0xFFFFFFFFu;
                if ((sp->ev_mask & S5_KEY_EV_PRESS) && pkt[19] != 0u)
                    matched_ev |= S5_KEY_EV_PRESS;
            }
            matched_ev |= key_edge_mask(b0m, sp->ev_mask, pkt[1], pkt[2], pkt[3]);
            matched_ev |= key_edge_mask(b1m, sp->ev_mask, pkt[5], pkt[6], pkt[7]);
            matched_ev |= key_edge_mask(b2m, sp->ev_mask, pkt[9], pkt[10], pkt[11]);
            if ((sp->ev_mask & S5_KEY_EV_SWITCH) && switch_changed)
                matched_ev |= S5_KEY_EV_SWITCH;
            if (matched_ev == 0u)
                continue;

            matched_desc = key_resolve_primary(pkt, sp->ev_mask, b0m, b1m, b2m, unrestricted, 0);
            if (matched_desc) {
                matched_id     = matched_desc->id;
                matched_ui_key = matched_desc->ui_key;
            }
        }

        S5KeyEvent ev;
        ev.key_id           = matched_id;
        ev.ui_key           = matched_ui_key;
        ev.ev_flags         = matched_ev;
        ev.screen_mask      = scr.scope_mask;
        ev.screen_id        = scr.screen_id;
        ev.disp_mode        = scr.disp_mode;
        ev.pad              = 0u;
        ev.b0_held          = pkt[0];  ev.b0_trig = pkt[1];  ev.b0_rep = pkt[2];  ev.b0_rel = pkt[3];
        ev.b1_held          = pkt[4];  ev.b1_trig = pkt[5];  ev.b1_rep = pkt[6];  ev.b1_rel = pkt[7];
        ev.b2_held          = pkt[8];  ev.b2_trig = pkt[9];  ev.b2_rep = pkt[10]; ev.b2_rel = pkt[11];
        ev.touch_ev         = pkt[19];
        ev.ctrl_dial_delta  = (int8_t)pb[0x3Fu];
        ev.front_dial_delta = (int8_t)pb[0x41u];
        ev.rear_dial_delta  = (int8_t)pb[0x42u];
        ev.mode_dial        = mode_dial;
        ev.drive_dial       = drive_dial;
        ev.focus_lever      = focus_lever;
        ev.fn_lever         = fn_lever;
        ev.pad2             = 0u;
        ev.hold_ms          = matched_hold_ms;
        ev.pad3             = 0u;

        int rc = sp->on_key(sp->ctx, &ev);
        if (rc == S5_KEY_CONSUME_ALL) {
            consume_all = 1;
            break;
        }
        if (rc == S5_KEY_CONSUME) {
            consumed_any = 1;
            if (sp->key_id == S5_KEY_ID_ANY) {
                if (sp->b0_mask == 0u && sp->b1_mask == 0u && sp->b2_mask == 0u) {
                    consume_all = 1;
                    break;
                }
                key_clear_pkt_masks(pkt, sp->b0_mask, sp->b1_mask, sp->b2_mask, matched_ev);
            } else {
                key_clear_pkt_desc(pkt, matched_desc, matched_ev);
            }
        }
    }

    if (consume_all)
        return 1;

    uint32_t rem_edge = pkt[1] | pkt[2] | pkt[3] |
                        pkt[5] | pkt[6] | pkt[7] |
                        pkt[9] | pkt[10] | pkt[11] |
                        pkt[19];
    return (consumed_any && rem_edge == 0u) ? 1 : 0;
}

/* ==================== GLOBAL REBINDABLE ACTION REGISTRY ==================== */

static int key_action_trampoline(void *ctx, const S5KeyEvent *ev) {
    S5KeyActionSlot *act = (S5KeyActionSlot *)ctx;
    if (!act || !act->used || act->binding.key_id == 0u || !act->spec.on_action)
        return S5_KEY_PASS;
    return act->spec.on_action(act->spec.ctx, ev);
}

S5KeyHandle s5_key_register_action(const S5KeyActionSpec *spec) {
    if (!spec || !spec->label || !spec->on_action || spec->plugin_fourcc == 0u)
        return S5_KEY_INVALID_HANDLE;
    if (spec->default_key_id != 0u && s5_key_get_desc(spec->default_key_id) == 0)
        return S5_KEY_INVALID_HANDLE;
    if (spec->default_hold_id != 0u && s5_key_get_desc(spec->default_hold_id) == 0)
        return S5_KEY_INVALID_HANDLE;

    /* Reject duplicate (plugin_fourcc, action_id) */
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (s_actions[i].used &&
            s_actions[i].spec.plugin_fourcc == spec->plugin_fourcc &&
            s_actions[i].spec.action_id == spec->action_id) {
            return S5_KEY_INVALID_HANDLE;
        }
    }

    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (!s_actions[i].used) {
            S5KeyActionSlot *act = &s_actions[i];
            key_zero_bytes(act, sizeof(*act));
            int8_t act_owner             = key_resolve_cb_owner((const void *)spec->on_action);
            act->used                    = 1u;
            act->owner_slot              = act_owner;
            act->spec                    = *spec;
            if (act->spec.scope_mask == 0u) act->spec.scope_mask = S5_KEY_SCOPE_LIVEVIEW;
            if (act->spec.ev_mask == 0u)    act->spec.ev_mask    = S5_KEY_EV_PRESS;

            act->binding.plugin_fourcc   = spec->plugin_fourcc;
            act->binding.action_id       = spec->action_id;
            act->binding.key_id          = spec->default_key_id;
            act->binding.hold_key_id     = spec->default_hold_id;
            act->binding.default_key_id  = spec->default_key_id;
            act->binding.default_hold_id = spec->default_hold_id;
            act->binding.scope_mask      = act->spec.scope_mask;

            S5KeyHookSpec hs;
            key_zero_bytes(&hs, sizeof(hs));
            hs.plugin_fourcc = spec->plugin_fourcc;
            hs.key_id        = spec->default_key_id;
            hs.scope_mask    = act->spec.scope_mask;
            hs.ev_mask       = act->spec.ev_mask;
            hs.priority      = spec->priority;
            hs.ctx           = (void *)act;
            hs.on_key        = key_action_trampoline;
            hs.hold_key_id   = spec->default_hold_id;
            hs.long_press_ms = spec->long_press_ms;

            S5KeyHandle hh = key_alloc_slot(&hs, (spec->default_key_id != 0u) ? 1 : 0, act_owner);
            if (hh == S5_KEY_INVALID_HANDLE) {
                act->used = 0u;
                return S5_KEY_INVALID_HANDLE;
            }
            act->hook_h = hh;
            key_recompute_conflicts();
            return (S5KeyHandle)i;
        }
    }
    return S5_KEY_INVALID_HANDLE;
}

int s5_key_unregister_action(S5KeyHandle action_h) {
    if (action_h < 0 || (uint32_t)action_h >= S5_KEY_MAX_ACTIONS || !s_actions[action_h].used)
        return S5_ERR_INVAL;
    if (s_actions[action_h].hook_h >= 0)
        (void)s5_key_unregister(s_actions[action_h].hook_h);
    s_actions[action_h].used   = 0u;
    s_actions[action_h].hook_h = S5_KEY_INVALID_HANDLE;
    key_recompute_conflicts();
    return S5_OK;
}

int s5_key_action_set_binding(S5KeyHandle action_h, uint32_t key_id, uint32_t hold_key_id) {
    if (action_h < 0 || (uint32_t)action_h >= S5_KEY_MAX_ACTIONS || !s_actions[action_h].used)
        return S5_ERR_INVAL;
    if (key_id != 0u && s5_key_get_desc(key_id) == 0)
        return S5_ERR_INVAL;
    if (hold_key_id != 0u && s5_key_get_desc(hold_key_id) == 0)
        return S5_ERR_INVAL;

    S5KeyActionSlot *act = &s_actions[action_h];
    act->binding.key_id      = key_id;
    act->binding.hold_key_id = hold_key_id;

    if (act->hook_h >= 0 && (uint32_t)act->hook_h < S5_KEY_MAX_HOOKS && s_slots[act->hook_h].used) {
        s_slots[act->hook_h].spec.key_id      = key_id;
        s_slots[act->hook_h].spec.hold_key_id = hold_key_id;
        s_slots[act->hook_h].active           = (key_id != 0u) ? 1u : 0u;
        s_slots[act->hook_h].lp_tracking      = 0u;
        s_slots[act->hook_h].lp_fired         = 0u;
    }
    key_recompute_conflicts();
    return S5_OK;
}

int s5_key_action_get_binding(S5KeyHandle action_h, S5KeyBindingInfo *out_info) {
    if (!out_info || action_h < 0 || (uint32_t)action_h >= S5_KEY_MAX_ACTIONS || !s_actions[action_h].used)
        return S5_ERR_INVAL;
    *out_info = s_actions[action_h].binding;
    return S5_OK;
}

uint32_t s5_key_action_count(void) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (s_actions[i].used) n++;
    }
    return n;
}

S5KeyHandle s5_key_action_get_handle_at(uint32_t index) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (s_actions[i].used) {
            if (n == index) return (S5KeyHandle)i;
            n++;
        }
    }
    return S5_KEY_INVALID_HANDLE;
}

const char *s5_key_action_get_label(S5KeyHandle action_h) {
    if (action_h < 0 || (uint32_t)action_h >= S5_KEY_MAX_ACTIONS || !s_actions[action_h].used)
        return "";
    return s_actions[action_h].spec.label ? s_actions[action_h].spec.label : "";
}

int s5_key_cfg_save(void) {
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (kv == S5_KV_INVALID_HANDLE)
        return 0;
    uint32_t saved = 0u;
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (!s_actions[i].used) continue;
        char kname[20];
        key_action_kv_key(s_actions[i].binding.plugin_fourcc, s_actions[i].binding.action_id, kname, sizeof(kname));
        uint32_t packed = (s_actions[i].binding.key_id & 0xFFFFu) |
                          ((s_actions[i].binding.hold_key_id & 0xFFFFu) << 16);
        if (s5_kv_set_u32(kv, kname, packed) == S5_KV_OK)
            saved++;
    }
    return (int)saved;
}

int s5_key_cfg_load_owner(int32_t owner_slot) {
    if (g_kv_state.entry_count == 0u)
        return 0;
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (kv == S5_KV_INVALID_HANDLE)
        return 0;

    uint32_t loaded = 0u;
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (!s_actions[i].used) continue;
        if (owner_slot >= 0 && (int32_t)s_actions[i].owner_slot != owner_slot) continue;
        char kname[20];
        key_action_kv_key(s_actions[i].binding.plugin_fourcc, s_actions[i].binding.action_id, kname, sizeof(kname));
        uint32_t packed = 0u;
        if (s5_kv_get_u32(kv, kname, &packed) == S5_KV_OK) {
            uint32_t kid  = packed & 0xFFFFu;
            uint32_t hold = (packed >> 16) & 0xFFFFu;
            if (s5_key_action_set_binding((S5KeyHandle)i, kid, hold) == S5_OK)
                loaded++;
        }
    }
    return (int)loaded;
}

int s5_key_cfg_load(void) {
    return s5_key_cfg_load_owner(-1);
}

void s5_key_reset_defaults(void) {
    for (uint32_t i = 0u; i < S5_KEY_MAX_ACTIONS; ++i) {
        if (!s_actions[i].used) continue;
        (void)s5_key_action_set_binding((S5KeyHandle)i,
                                        s_actions[i].binding.default_key_id,
                                        s_actions[i].binding.default_hold_id);
    }
}

/* ==================== INTERACTIVE KEY LEARN & SPY CAPTURE ==================== */

int s5_key_learn_start(s5_key_learn_cb_fn cb, void *ctx) {
    if (!cb) return S5_ERR_INVAL;
    s_learn_owner          = key_resolve_cb_owner((const void *)cb);
    s_learn_cb             = cb;
    s_learn_ctx            = ctx;
    s_learn_active         = 1u;
    s_learn_guard_until_ms = key_now_ms(0) + 180u;
    return S5_OK;
}

void s5_key_learn_cancel(void) {
    s_learn_active = 0u;
    s_learn_owner  = -1;
    s_learn_cb     = 0;
    s_learn_ctx    = 0;
}

int s5_key_learn_is_active(void) {
    return s_learn_active ? 1 : 0;
}

int s5_key_learn_try_capture(uint32_t *pkt) {
    if (!s_learn_active || !pkt)
        return 0;

    uint32_t any_trig = pkt[1] | pkt[5] | pkt[9] | pkt[19];
    uint32_t now      = key_now_ms(0);
    if (s_learn_guard_until_ms != 0u && (int32_t)(now - s_learn_guard_until_ms) < 0) {
        if (any_trig == 0u) {
            s_learn_guard_until_ms = 0u; /* Released opening key -> arm immediately! */
        } else if (pkt[1] & 0x00000010u) {
            return 1; /* Absorb residual MENU/SET bounce from opening Learn dialog */
        }
    } else {
        s_learn_guard_until_ms = 0u;
    }

    if (any_trig == 0u)
        return 0;

    /* Half/Full shutter or Touch Back cancels Learn mode safely */
    if ((pkt[1] & 0x00000300u) != 0u || (pkt[19] & 0x00000840u) != 0u) {
        s5_key_learn_cb_fn cb = s_learn_cb;
        void *ctx             = s_learn_ctx;
        s5_key_learn_cancel();
        if (cb) cb(ctx, 0);
        return 1;
    }

    const S5KeyDesc *d = key_resolve_primary(pkt, S5_KEY_EV_PRESS,
                                             0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                             1, 1);
    if (!d)
        return 1;

    S5ScreenState scr;
    (void)s5_key_get_screen_state(&scr);
    uint32_t hold_id = key_first_held_modifier(pkt, d->id);
    key_record_capture(d, pkt, &scr, hold_id);

    S5KeyCaptureInfo cap = s_last_cap;
    s5_key_learn_cb_fn cb = s_learn_cb;
    void *ctx             = s_learn_ctx;
    s5_key_learn_cancel();
    if (cb) cb(ctx, &cap);
    return 1;
}

int s5_key_get_last_capture(S5KeyCaptureInfo *out_cap) {
    if (!out_cap || !s_has_last_cap)
        return S5_ERR_INVAL;
    *out_cap = s_last_cap;
    return S5_OK;
}

/* ---- Remote physical key injection (SPSC: producer=DevLink, consumer=uiTSK heartbeat) ---- */

#define VA_KEY_MSG_HANDLER 0x06642D22u
#define VA_KEY_LATCHED_PKT 0x08CA967Cu
#define S5_KEY_PKT_BYTES   0x58u
typedef void (*key_msg_handler_fn)(uint32_t from_latch, void *pkt);

#ifdef S5_HOST_TEST
#define S5_KEY_TEST_REMOTE_CAP 64u
static uint8_t  s_test_latched[S5_KEY_PKT_BYTES];
static uint8_t  s_test_remote_log[S5_KEY_TEST_REMOTE_CAP][S5_KEY_PKT_BYTES];
static uint32_t s_test_remote_cnt = 0u;

void s5_key_test_remote_reset(const uint8_t *latched_88b) {
    key_zero_bytes(s_test_latched, sizeof(s_test_latched));
    if (latched_88b) {
        for (uint32_t i = 0u; i < S5_KEY_PKT_BYTES; ++i)
            s_test_latched[i] = latched_88b[i];
    }
    s_test_remote_cnt = 0u;
}

uint32_t s5_key_test_remote_get(uint8_t (*out_pkts)[S5_KEY_PKT_BYTES], uint32_t max_pkts) {
    uint32_t n = s_test_remote_cnt;
    if (out_pkts && max_pkts > 0u) {
        uint32_t copy_n = (n < max_pkts) ? n : max_pkts;
        for (uint32_t i = 0u; i < copy_n; ++i) {
            for (uint32_t j = 0u; j < S5_KEY_PKT_BYTES; ++j)
                out_pkts[i][j] = s_test_remote_log[i][j];
        }
    }
    return n;
}
#endif

int s5_key_remote_press(uint32_t bank, uint32_t mask, uint32_t hold_ms) {
    if (bank > S5_KEY_BANK_B2 || mask == 0u)
        return S5_ERR_INVAL;
    uint32_t h = s_rk_head;
    uint32_t t = s_rk_tail;
    s5_dmb_sy();
    if ((uint32_t)(h - t) >= S5_KEY_REMOTE_QUEUE)
        return S5_ERR_BUSY;
    S5KeyRemote *e = &s_rk_q[h % S5_KEY_REMOTE_QUEUE];
    e->bank    = (uint8_t)bank;
    e->pad[0]  = e->pad[1] = e->pad[2] = 0u;
    e->mask    = mask;
    e->hold_ms = (hold_ms > S5_KEY_REMOTE_MAX_MS) ? S5_KEY_REMOTE_MAX_MS : hold_ms;
    s5_dmb_sy();
    s_rk_head = h + 1u;
    return S5_OK;
}

void s5_key_remote_abort(void) {
    s_rk_abort_head = s_rk_head;
    s5_dmb_sy();
    s_rk_abort = 1u;
    s5_dmb_sy();
}

uint32_t s5_key_remote_pending(void) {
    uint32_t h = s_rk_head;
    uint32_t t = s_rk_tail;
    s5_dmb_sy();
    return (uint32_t)(h - t) + (s_rk_phase != 0u ? 1u : 0u);
}

static void key_remote_send(uint32_t held, uint32_t trig, uint32_t rel) {
    uint32_t pkt[S5_KEY_PKT_BYTES / 4u];
#ifdef S5_HOST_TEST
    const uint8_t *src_b = s_test_latched;
    uint8_t *dst_b = (uint8_t *)pkt;
    for (uint32_t i = 0u; i < S5_KEY_PKT_BYTES; ++i)
        dst_b[i] = src_b[i];
#else
    const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)VA_KEY_LATCHED_PKT;
    for (uint32_t i = 0u; i < S5_KEY_PKT_BYTES / 4u; ++i)
        pkt[i] = src[i];
#endif
    /* Preserve latched held/switch/dial levels, drop stale edges and dial deltas */
    for (uint32_t b = 0u; b < 3u; ++b) {
        pkt[b * 4u + 1u] = 0u;
        pkt[b * 4u + 2u] = 0u;
        pkt[b * 4u + 3u] = 0u;
    }
    pkt[19] = 0u;
    uint8_t *pb = (uint8_t *)pkt;
    pb[0x3Fu] = 0u;
    pb[0x41u] = 0u;
    pb[0x42u] = 0u;

    uint32_t b = (uint32_t)s_rk_cur.bank * 4u;
    uint32_t m = s_rk_cur.mask;
    if (held) pkt[b] |= m; else pkt[b] &= ~m;
    if (trig) {
        pkt[b + 1u] |= m;
        /* Hardware-exact signed int8_t detent deltas verified in V2.90 0x0664A344/A44E/A6CC:
         * right/CW = +1 (0x01), left/CCW = -1 (0xFF). */
        if (s_rk_cur.bank == S5_KEY_BANK_B0) {
            if (m & 0x08000000u)      pb[0x3Fu] = (uint8_t)1;
            else if (m & 0x04000000u) pb[0x3Fu] = (uint8_t)-1;
        } else if (s_rk_cur.bank == S5_KEY_BANK_B1) {
            if (m & 0x00000002u)      pb[0x41u] = (uint8_t)1;
            else if (m & 0x00000001u) pb[0x41u] = (uint8_t)-1;
            if (m & 0x00000008u)      pb[0x42u] = (uint8_t)1;
            else if (m & 0x00000004u) pb[0x42u] = (uint8_t)-1;
        }
    }
    if (rel) pkt[b + 3u] |= m;

#ifdef S5_HOST_TEST
    /* Mirror stock 0x06642D22 tail writeback to latched packet buffer */
    for (uint32_t i = 0u; i < S5_KEY_PKT_BYTES; ++i)
        s_test_latched[i] = pb[i];
    if (s_test_remote_cnt < S5_KEY_TEST_REMOTE_CAP) {
        for (uint32_t i = 0u; i < S5_KEY_PKT_BYTES; ++i)
            s_test_remote_log[s_test_remote_cnt][i] = pb[i];
        s_test_remote_cnt++;
    }
#else
    ((key_msg_handler_fn)(uintptr_t)(VA_KEY_MSG_HANDLER | 1u))(0u, pkt);
#endif
}

void s5_key_remote_tick(uint32_t now_ms) {
    if (s_rk_abort) {
        uint32_t ab_head = s_rk_abort_head;
        s_rk_abort = 0u;
        s5_dmb_sy();
        /* Drop only keys queued BEFORE the abort request; never eat newer keys! */
        if ((int32_t)(ab_head - s_rk_tail) > 0)
            s_rk_tail = ab_head;
        s5_dmb_sy();
        if (s_rk_phase == 1u) {
            s_rk_cur.hold_ms = 0u;
        } else {
            s_rk_phase = 0u;
            return;
        }
    }
    if (s_rk_phase == 0u && s_rk_tail == s_rk_head)
        return;
    /* Fallback monotonic clock when RTOS SYSTIM == 0 (early boot / QEMU) */
    uint32_t eff_ms = now_ms;
    if (eff_ms == 0u) {
        s_rk_fb_ms += S5_KEY_REMOTE_STEP_MS;
        eff_ms = s_rk_fb_ms;
    }
    if (s_rk_time_init && (uint32_t)(eff_ms - s_rk_last_ms) < S5_KEY_REMOTE_STEP_MS)
        return;
    s_rk_time_init = 1u;
    s_rk_last_ms   = eff_ms;

    if (s_rk_phase == 0u) {
        uint32_t t = s_rk_tail;
        s5_dmb_sy();
        s_rk_cur = s_rk_q[t % S5_KEY_REMOTE_QUEUE];
        s5_dmb_sy();
        s_rk_tail     = t + 1u;
        s_rk_phase_ms = eff_ms;
        s_rk_phase    = 1u;
        key_remote_send(1u, 1u, 0u);
        return;
    }
    if (s_rk_phase == 1u) {
        if ((uint32_t)(eff_ms - s_rk_phase_ms) < s_rk_cur.hold_ms) {
            key_remote_send(1u, 0u, 0u);
        } else {
            key_remote_send(0u, 0u, 1u);
            s_rk_phase_ms = eff_ms;
            s_rk_phase    = 2u;
        }
        return;
    }
    if ((uint32_t)(eff_ms - s_rk_phase_ms) >= S5_KEY_REMOTE_GAP_MS)
        s_rk_phase = 0u;
}
