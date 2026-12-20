#ifndef S5_KEY_ABI_H
#define S5_KEY_ABI_H

#include <stdint.h>

/* ============================================================================
 * Panasonic Lumix DC-S5 (MC801 V2.90) Core Physical Key Hook Service ABI
 *
 * Exposes ALL hardware-verified DC-S5 physical button, dial, joystick, grip,
 * lens-Fn, and touch-back hook points + a unified Core hook/dispatch API:
 *   1. Plugins register callbacks via `api->key_register(&spec)` without needing
 *      to reverse-engineer 03_program.bin hook addresses, packet offsets, or
 *      4-way anti-penetration dispatchers.
 *   2. Native GUI screen-state classification (`api->key_get_screen_state()`)
 *      separates LIVEVIEW / MENU / PLAYBACK / OTHER in pure O(1) RAM reads.
 *   3. Advanced plugins that want to hook an individual button's Live View
 *      handler directly via `api->hook_inline()` can use the S5_VA_KEY_*
 *      addresses below (verified 1:1 in 03_program.bin @ 0x06F10444/684/7D4).
 * ============================================================================ */

typedef int32_t S5KeyHandle;

#define S5_KEY_INVALID_HANDLE      (-1)
#define S5_KEY_MAX_HOOKS           32u
#define S5_KEY_MAX_ACTIONS         16u
#define S5_KEY_DEFAULT_LONG_PRESS_MS 500u

/* Callback return values */
#define S5_KEY_PASS                0
#define S5_KEY_CONSUME             1 /* Clear matched key edge bits cleanly; passthrough remaining packet */
#define S5_KEY_CONSUME_ALL         2 /* Consume entire physical packet across all 4 native dispatchers */

/* Screen scope filter flags */
#define S5_KEY_SCOPE_LIVEVIEW      (1u << 0) /* 0x08A9288C == 0x1001 & active Live View */
#define S5_KEY_SCOPE_MENU          (1u << 1) /* Main / Settings / Q.Menu / Setup / Busy */
#define S5_KEY_SCOPE_PLAYBACK      (1u << 2) /* Playback / Auto Review */
#define S5_KEY_SCOPE_OTHER         (1u << 3) /* Transition / sleep / unclassified screens */
#define S5_KEY_SCOPE_ALL           0x0Fu

/* Key & switch event flags */
#define S5_KEY_EV_PRESS            (1u << 0) /* Rising edge: pkt trig word */
#define S5_KEY_EV_REPEAT           (1u << 1) /* Auto-repeat: pkt rep word */
#define S5_KEY_EV_RELEASE          (1u << 2) /* Falling edge: pkt rel word */
#define S5_KEY_EV_LONG_PRESS       (1u << 3) /* Held past long_press_ms (default 500 ms) */
#define S5_KEY_EV_SWITCH           (1u << 4) /* Mode/Drive/Focus-lever/Fn-lever state change */

/* Raw firmware physical-key packet word banks */
typedef enum {
    S5_KEY_BANK_B0    = 0u, /* pkt[0..3]:   held/trig/rep/rel (+0x00..+0x0C) */
    S5_KEY_BANK_B1    = 1u, /* pkt[4..7]:   held/trig/rep/rel (+0x10..+0x1C) */
    S5_KEY_BANK_B2    = 2u, /* pkt[8..11]:  held/trig/rep/rel (+0x20..+0x2C) */
    S5_KEY_BANK_TOUCH = 3u, /* pkt[19]:     touch/remote softkey (+0x4C) */
} S5KeyBank;

/* Master key poll gate & 4 firmware physical key dispatchers (03_program.bin) */
#define S5_VA_KEY_POLL_GATE       0x06642F5Cu
#define S5_VA_KEY_DISPATCH_MAIN   0x0663EB5Au
#define S5_VA_KEY_DISPATCH_REP    0x0663E87Eu
#define S5_VA_KEY_DISPATCH_ALT    0x0663FE34u
#define S5_VA_KEY_DISPATCH_DIAL   0x0663E3A6u

/* Per-button LiveView handler VAs (Thumb-aligned, from 0x06F10444 / 0x06F10684 / 0x06F107D4) */
#define S5_VA_KEY_SHUTTER_HALF    0x0663FA0Au /* b0 0x00000100 */
#define S5_VA_KEY_SHUTTER_FULL    0x0663F790u /* b0 0x00000200 */
#define S5_VA_KEY_MOVIE           0x06646528u /* b0 0x00000800 */
#define S5_VA_KEY_AF_ON           0x06646544u /* b0 0x00000400 */
#define S5_VA_KEY_DELETE          0x0664999Eu /* b0 0x00000080 (LiveView Fn1 / Menu Back) */
#define S5_VA_KEY_LEFT            0x06646562u /* b0 0x00000001 */
#define S5_VA_KEY_RIGHT           0x06646704u /* b0 0x00000002 */
#define S5_VA_KEY_UP              0x066468A4u /* b0 0x00000004 */
#define S5_VA_KEY_DOWN            0x06646A02u /* b0 0x00000008 */
#define S5_VA_KEY_CENTER          0x06646E84u /* b0 0x00000010 (MENU/SET) */
#define S5_VA_KEY_PLAY            0x0664975Cu /* b0 0x00000020 */
#define S5_VA_KEY_DISP            0x0663BFC0u /* b0 0x00000040 */
#define S5_VA_KEY_Q_MENU          0x06649982u /* b0 0x00002000 */
#define S5_VA_KEY_LVF             0x06649E1Au /* b0 0x00004000 */
#define S5_VA_KEY_AF_MODE         0x0664979Cu /* b0 0x00200000 (rear [•] AF Mode / Fn3, fn_idx=22) */
#define S5_VA_KEY_AF_MF           0x06649D1Au /* b0 0x00020000 (legacy non-Fn KEY_AF_MF) */
#define S5_VA_KEY_FN1             0x06649760u /* b0 0x00080000 */
#define S5_VA_KEY_FN2             0x0664977Eu /* b0 0x00100000 (front Fn2) */
#define S5_VA_KEY_FN3             0x0664979Cu /* b0 0x00200000 */
#define S5_VA_KEY_ISO             0x0664AFF8u /* b0 0x00800000 */
#define S5_VA_KEY_WB              0x0664A786u /* b0 0x01000000 */
#define S5_VA_KEY_EXPOSE          0x0664B016u /* b0 0x02000000 (+/-) */
#define S5_VA_KEY_CTRL_DIAL       0x0664A23Cu /* b0 0x04000000 / 0x08000000 */
#define S5_VA_KEY_ZOOM_LEVER      0x06646040u /* b0 0x10000000 / 0x20000000 */
#define S5_VA_KEY_FRONT_DIAL      0x0664A3E6u /* b1 0x00000001 / 0x00000002 */
#define S5_VA_KEY_REAR_DIAL       0x0664A5B0u /* b1 0x00000004 / 0x00000008 */
#define S5_VA_KEY_FN_LEVER        0x0664AEBEu /* b1 0x00000100 / 0x00000200 */
#define S5_VA_KEY_GRIP_FN         0x0664B1A2u /* b1 0x00000400 */
#define S5_VA_KEY_WIFI            0x0664B19Au /* b1 0x00000800 */
#define S5_VA_KEY_BACK_ALT        0x06649A70u /* b1 0x00004000 */
#define S5_VA_KEY_LENS_FN         0x0664C888u /* b1 0x00008000 */
#define S5_VA_KEY_SET_ALT         0x0664B134u /* b1 0x00200000 */
#define S5_VA_KEY_JOY_LEFT        0x06647164u /* b2 0x00000001 */
#define S5_VA_KEY_JOY_RIGHT       0x066472ECu /* b2 0x00000002 */
#define S5_VA_KEY_JOY_UP          0x06647486u /* b2 0x00000004 */
#define S5_VA_KEY_JOY_DOWN        0x06647612u /* b2 0x00000008 */
#define S5_VA_KEY_JOY_CENTER      0x06647CA0u /* b2 0x00000010 */
#define S5_VA_KEY_GRIP_JOY_L      0x06648294u /* b2 0x00000020 */
#define S5_VA_KEY_GRIP_JOY_R      0x06648412u /* b2 0x00000040 */
#define S5_VA_KEY_GRIP_JOY_U      0x0664859Eu /* b2 0x00000080 */
#define S5_VA_KEY_GRIP_JOY_D      0x06648720u /* b2 0x00000100 */
#define S5_VA_KEY_KURU_PON        0x0663DAD2u /* b0 0x00001000 */
#define S5_VA_KEY_FILM            0x06649B0Au /* b0 0x00008000 */
#define S5_VA_KEY_REMOCON_ZOOM    0x0664AC70u /* b1 0x00010000 / 0x00020000 */
#define S5_VA_KEY_CREATIVE        0x0664B034u /* b1 0x00080000 */
#define S5_VA_KEY_RESET           0x0664B0CCu /* b1 0x00100000 */
#define S5_VA_KEY_TRIELMAR        0x0664B186u /* b1 0x00400000 */
#define S5_VA_KEY_B1_BIT24        0x06649E38u /* b1 0x01000000 */
#define S5_VA_KEY_B1_BIT31        0x0663D70Cu /* b1 0x80000000 */
#define S5_VA_KEY_GRIP_JOY_UL     0x06648FB4u /* b2 0x00004000 */
#define S5_VA_KEY_GRIP_JOY_UR     0x06649210u /* b2 0x00008000 */
#define S5_VA_KEY_GRIP_JOY_DL     0x066490DCu /* b2 0x00010000 */
#define S5_VA_KEY_GRIP_JOY_DR     0x06649338u /* b2 0x00020000 */
#define S5_VA_KEY_B2_BIT21        0x0664B18Au /* b2 0x00200000 */

/* Unified Physical Key IDs exposed by Core */
typedef enum {
    S5_KEY_ID_ANY             = 0u,
    S5_KEY_ID_SHUTTER_FULL    = 1u,
    S5_KEY_ID_SHUTTER_HALF    = 2u,
    S5_KEY_ID_UP              = 3u,
    S5_KEY_ID_DOWN            = 4u,
    S5_KEY_ID_LEFT            = 5u,
    S5_KEY_ID_RIGHT           = 6u,
    S5_KEY_ID_CENTER          = 7u,
    S5_KEY_ID_PLAY            = 8u,
    S5_KEY_ID_DISP            = 9u,
    S5_KEY_ID_DELETE          = 10u,
    S5_KEY_ID_DELETE_LONG     = 11u,
    S5_KEY_ID_BACK_ALT        = 12u,
    S5_KEY_ID_TOUCH_BACK      = 13u,
    S5_KEY_ID_AF_ON           = 14u,
    S5_KEY_ID_MOVIE           = 15u,
    S5_KEY_ID_Q_MENU          = 16u,
    S5_KEY_ID_LVF             = 17u,
    S5_KEY_ID_AF_MODE         = 18u,
    S5_KEY_ID_FN1             = 19u,
    S5_KEY_ID_FN2             = 20u,
    S5_KEY_ID_FN3             = 21u,
    S5_KEY_ID_ISO             = 22u,
    S5_KEY_ID_WB              = 23u,
    S5_KEY_ID_EXPOSE          = 24u,
    S5_KEY_ID_CTRL_DIAL_L     = 25u,
    S5_KEY_ID_CTRL_DIAL_R     = 26u,
    S5_KEY_ID_ZOOM_WIDE       = 27u,
    S5_KEY_ID_ZOOM_TELE       = 28u,
    S5_KEY_ID_FRONT_DIAL_L    = 29u,
    S5_KEY_ID_FRONT_DIAL_R    = 30u,
    S5_KEY_ID_REAR_DIAL_L     = 31u,
    S5_KEY_ID_REAR_DIAL_R     = 32u,
    S5_KEY_ID_GRIP_FDIAL_L    = 33u,
    S5_KEY_ID_GRIP_FDIAL_R    = 34u,
    S5_KEY_ID_GRIP_RDIAL_L    = 35u,
    S5_KEY_ID_GRIP_RDIAL_R    = 36u,
    S5_KEY_ID_FN_LEVER_L      = 37u,
    S5_KEY_ID_FN_LEVER_R      = 38u,
    S5_KEY_ID_GRIP_FN         = 39u,
    S5_KEY_ID_WIFI            = 40u,
    S5_KEY_ID_LENS_FN         = 41u,
    S5_KEY_ID_SET_ALT         = 42u,
    S5_KEY_ID_JOY_LEFT        = 43u,
    S5_KEY_ID_JOY_RIGHT       = 44u,
    S5_KEY_ID_JOY_UP          = 45u,
    S5_KEY_ID_JOY_DOWN        = 46u,
    S5_KEY_ID_JOY_CENTER      = 47u,
    S5_KEY_ID_JOY_UL          = 48u,
    S5_KEY_ID_JOY_UR          = 49u,
    S5_KEY_ID_JOY_DL          = 50u,
    S5_KEY_ID_JOY_DR          = 51u,
    S5_KEY_ID_GRIP_JOY_LEFT   = 52u,
    S5_KEY_ID_GRIP_JOY_RIGHT  = 53u,
    S5_KEY_ID_GRIP_JOY_UP     = 54u,
    S5_KEY_ID_GRIP_JOY_DOWN   = 55u,
    S5_KEY_ID_GRIP_JOY_CENTER = 56u,
    S5_KEY_ID_AF_MF           = 57u,
    /* Extended B0 / B1 / B2 & Touch softkey descriptors */
    S5_KEY_ID_KURU_PON        = 58u,
    S5_KEY_ID_FILM            = 59u,
    S5_KEY_ID_LPSW            = 60u,
    S5_KEY_ID_IA              = 61u,
    S5_KEY_ID_FN4             = 62u,
    S5_KEY_ID_STROBO_POPUP    = 63u,
    S5_KEY_ID_FN5             = 64u,
    S5_KEY_ID_OIS             = 65u,
    S5_KEY_ID_REMOCON_WIDE    = 66u,
    S5_KEY_ID_REMOCON_TELE    = 67u,
    S5_KEY_ID_MODE_BTN        = 68u,
    S5_KEY_ID_CREATIVE        = 69u,
    S5_KEY_ID_RESET           = 70u,
    S5_KEY_ID_TRIELMAR        = 71u,
    S5_KEY_ID_4K_PHOTO        = 72u,
    S5_KEY_ID_B1_BIT24        = 73u,
    S5_KEY_ID_B1_BIT31        = 74u,
    S5_KEY_ID_GRIP_JOY_UL     = 75u,
    S5_KEY_ID_GRIP_JOY_UR     = 76u,
    S5_KEY_ID_GRIP_JOY_DL     = 77u,
    S5_KEY_ID_GRIP_JOY_DR     = 78u,
    S5_KEY_ID_B2_BIT21        = 79u,
    S5_KEY_ID_TOUCH_LEFT      = 80u,
    S5_KEY_ID_TOUCH_RIGHT     = 81u,
    S5_KEY_ID_TOUCH_UP        = 82u,
    S5_KEY_ID_TOUCH_DOWN      = 83u,
    S5_KEY_ID_TOUCH_SET       = 84u,
    S5_KEY_ID_TOUCH_DISP      = 85u,
    S5_KEY_ID_TOUCH_BACK1     = 86u,
    S5_KEY_ID_TOUCH_DIAL_L    = 87u,
    S5_KEY_ID_TOUCH_ALT       = 88u,
    S5_KEY_ID_TOUCH_DIAL_R    = 89u,
    S5_KEY_ID_TOUCH_BACK2     = 90u,
    S5_KEY_ID_TOUCH_FN1       = 91u,
    S5_KEY_ID_TOUCH_FN2       = 92u,
    S5_KEY_ID_TOUCH_FN3       = 93u,
    S5_KEY_ID_TOUCH_FN4       = 94u,
    S5_KEY_ID_TOUCH_FN5       = 95u,
    S5_KEY_ID_TOUCH_FN6       = 96u,
    S5_KEY_ID_TOUCH_FN7       = 97u,
    S5_KEY_ID_COUNT
} S5KeyId;

/* Native MC801 V2.90 129-entry key/event table (0x06F1003C, {uint32_t code; const char *name;}).
 * Physical keys start at 0x06F10054; remaining entries cover mode/drive dials and hidden
 * engineering actions (COLOR_BAR, TEST_TONE, CAPTURE_SCREEN, SET_OSDMSG, LED_*, SYSTEM_FREQUENCY). */
#define S5_KEYEVENT_TBL_VA       0x06F1003Cu
#define S5_KEYEVENT_PHYS_VA      0x06F10054u

/* Left-shoulder Drive Mode Dial decoded values (pkt+0x30[7:4] / ADC 0x08E21132) */
#define S5_DRIVE_DIAL_BURST1     0u /* ADC ~490 */
#define S5_DRIVE_DIAL_SINGLE     1u /* ADC ~670 */
#define S5_DRIVE_DIAL_TIMELAPSE  3u /* ADC ~160 */
#define S5_DRIVE_DIAL_SELFTIMER  4u /* ADC 0..0x38 */
#define S5_DRIVE_DIAL_BURST2     7u /* ADC ~319 */

/* Right Mode Dial decoded values (pkt+0x3A, verified from 0x06F1003C table) */
#define S5_MODE_DIAL_IA          0x16u
#define S5_MODE_DIAL_P           0x17u
#define S5_MODE_DIAL_A           0x18u
#define S5_MODE_DIAL_S           0x19u
#define S5_MODE_DIAL_M           0x1Au
#define S5_MODE_DIAL_MOVIE       0x1Bu
#define S5_MODE_DIAL_SQ          0x1Cu
#define S5_MODE_DIAL_C1          0x1Du
#define S5_MODE_DIAL_C2          0x1Eu
#define S5_MODE_DIAL_C3          0x1Fu

/* Hidden LED event IDs (0x06F1003C table) */
#define S5_LED_ID_POWER          0u
#define S5_LED_ID_SELF           1u
#define S5_LED_ID_WIFI           2u
#define S5_LED_ID_SD_CARD1       3u
#define S5_LED_ID_SD_CARD2       4u

/* Static metadata descriptor returned by api->key_get_desc() */
typedef struct {
    uint32_t    id;       /* S5KeyId */
    uint8_t     bank;     /* S5KeyBank */
    uint8_t     ui_key;   /* Canonical S5_UI_KEY_* equivalent (0 if none) */
    uint16_t    pad;
    uint32_t    mask;     /* Bitmask within bank */
    uint32_t    fw_lv_va; /* LiveView firmware handler VA (0 if menu/shared only) */
    const char *name;     /* Firmware key symbol name */
    const char *label;    /* Human-readable body location / label */
} S5KeyDesc;

/* Live GUI screen classification snapshot */
typedef struct {
    uint32_t scope_mask;       /* Single S5_KEY_SCOPE_* bit for active screen */
    uint16_t screen_id;        /* 0x08A9288C (0x1001=LiveView, 0x3001+=Playback, 0x5020+=Menu) */
    uint8_t  disp_mode;        /* 0x08AA0CA7 (2=Playback / Auto Review) */
    uint8_t  is_live_shooting; /* 1 only on clean Live View shooting screen */
} S5ScreenState;

/* Delivered to registered plugin physical-key callbacks */
typedef struct {
    uint32_t key_id;      /* Matched S5KeyId (or primary S5KeyId when S5_KEY_ID_ANY) */
    uint32_t ui_key;      /* Canonical S5_UI_KEY_* equivalent (0 if unmapped) */
    uint32_t ev_flags;    /* Matched S5_KEY_EV_* edges */
    uint32_t screen_mask; /* Active S5_KEY_SCOPE_* */
    uint16_t screen_id;   /* 0x08A9288C */
    uint8_t  disp_mode;   /* 0x08AA0CA7 */
    uint8_t  pad;
    uint32_t b0_held, b0_trig, b0_rep, b0_rel;
    uint32_t b1_held, b1_trig, b1_rep, b1_rel;
    uint32_t b2_held, b2_trig, b2_rep, b2_rel;
    uint32_t touch_ev;
    /* Appended v2 hardware packet telemetry (dial detents, body switches, hold duration) */
    int8_t   ctrl_dial_delta;  /* pkt+0x3F signed dial detent count */
    int8_t   front_dial_delta; /* pkt+0x41 signed dial detent count */
    int8_t   rear_dial_delta;  /* pkt+0x42 signed dial detent count */
    uint8_t  mode_dial;        /* pkt+0x3A Mode Dial position */
    uint8_t  drive_dial;       /* pkt+0x30 bits[7:4] Drive Dial position */
    uint8_t  focus_lever;      /* pkt+0x30 bits[17:15] AF-S/AF-C/MF lever */
    uint8_t  fn_lever;         /* pkt+0x34 bits[4:2] Fn lever state */
    uint8_t  pad2;
    uint16_t hold_ms;          /* Active hold duration for LONG_PRESS/held events */
    uint16_t pad3;
} S5KeyEvent;

typedef int (*s5_key_cb_fn)(void *ctx, const S5KeyEvent *ev);

typedef struct {
    uint32_t     plugin_fourcc;
    uint32_t     key_id;        /* S5_KEY_ID_ANY or specific S5KeyId */
    uint32_t     scope_mask;    /* S5_KEY_SCOPE_* bitmask (0 -> S5_KEY_SCOPE_LIVEVIEW) */
    uint32_t     ev_mask;       /* S5_KEY_EV_* bitmask (0 -> S5_KEY_EV_PRESS) */
    int8_t       priority;      /* Higher runs first; ties break by registration order */
    uint8_t      pad[3];
    uint32_t     b0_mask;       /* Optional raw bank0 mask when key_id == S5_KEY_ID_ANY */
    uint32_t     b1_mask;       /* Optional raw bank1 mask when key_id == S5_KEY_ID_ANY */
    uint32_t     b2_mask;       /* Optional raw bank2 mask when key_id == S5_KEY_ID_ANY */
    void        *ctx;
    s5_key_cb_fn on_key;
    /* Appended v2 modifier chord & long-press parameters (zero-init compatible) */
    uint32_t     hold_key_id;   /* Optional modifier S5KeyId that must currently be held (0=none) */
    uint16_t     long_press_ms; /* Threshold for S5_KEY_EV_LONG_PRESS (0 -> 500 ms) */
    uint16_t     pad2;
} S5KeyHookSpec;

/* Declarative Global Rebindable Action Descriptor */
typedef struct {
    uint32_t     plugin_fourcc;
    uint16_t     action_id;       /* Plugin-unique ID (persisted as K_<FOURCC>_<ACTID>) */
    uint16_t     long_press_ms;   /* Optional hold threshold if S5_KEY_EV_LONG_PRESS used */
    const char  *label;           /* UTF-8 display name in Luminol Global Settings -> 按键映射 */
    uint32_t     default_key_id;  /* Default bound S5KeyId (0=unbound) */
    uint32_t     default_hold_id; /* Default modifier hold S5KeyId (0=none) */
    uint32_t     scope_mask;      /* S5_KEY_SCOPE_* (0 -> S5_KEY_SCOPE_LIVEVIEW) */
    uint32_t     ev_mask;         /* S5_KEY_EV_* (0 -> S5_KEY_EV_PRESS) */
    int8_t       priority;
    uint8_t      pad[3];
    void        *ctx;
    s5_key_cb_fn on_action;
} S5KeyActionSpec;

typedef struct {
    uint32_t plugin_fourcc;
    uint16_t action_id;
    uint8_t  has_conflict;
    uint8_t  pad;
    uint32_t key_id;
    uint32_t hold_key_id;
    uint32_t default_key_id;
    uint32_t default_hold_id;
    uint32_t scope_mask;
} S5KeyBindingInfo;

typedef struct {
    uint32_t key_id;
    uint32_t ui_key;
    uint32_t mask;
    uint32_t hold_key_id;
    uint16_t screen_id;
    uint8_t  bank;
    uint8_t  disp_mode;
} S5KeyCaptureInfo;

typedef void (*s5_key_learn_cb_fn)(void *ctx, const S5KeyCaptureInfo *cap);

/* Core runtime lifecycle & plugin manager hooks */
void             s5_key_init(void);
void             s5_key_shutdown(void);
void             s5_key_set_loading_owner(int32_t owner_slot);
void             s5_key_release_owner(int32_t owner_slot);

S5KeyHandle      s5_key_register(const S5KeyHookSpec *spec);
int              s5_key_unregister(S5KeyHandle h);
int              s5_key_set_active(S5KeyHandle h, int active);
int              s5_key_has_active_hooks(void);

uint32_t         s5_key_get_screen_state(S5ScreenState *out_state);
int              s5_is_live_shooting_view(void);
const S5KeyDesc *s5_key_get_desc(uint32_t key_id);
uint32_t         s5_key_desc_count(void);
int              s5_key_dispatch_pkt(uint32_t *pkt);

/* Global Bindable Action Registry & KV Persistence */
S5KeyHandle      s5_key_register_action(const S5KeyActionSpec *spec);
int              s5_key_unregister_action(S5KeyHandle action_h);
int              s5_key_action_set_binding(S5KeyHandle action_h, uint32_t key_id, uint32_t hold_key_id);
int              s5_key_action_get_binding(S5KeyHandle action_h, S5KeyBindingInfo *out_info);
uint32_t         s5_key_action_count(void);
S5KeyHandle      s5_key_action_get_handle_at(uint32_t index);
const char      *s5_key_action_get_label(S5KeyHandle action_h);
int              s5_key_cfg_load(void);
int              s5_key_cfg_load_owner(int32_t owner_slot);
int              s5_key_cfg_save(void);
void             s5_key_reset_defaults(void);

/* Interactive Key Learn & Live Capture Spy */
int              s5_key_learn_start(s5_key_learn_cb_fn cb, void *ctx);
void             s5_key_learn_cancel(void);
int              s5_key_learn_is_active(void);
int              s5_key_learn_try_capture(uint32_t *pkt);
int              s5_key_get_last_capture(S5KeyCaptureInfo *out_cap);

/* Remote physical key injection (DevLink 0x9D0C PHYS_KEY):
 * Lock-free SPSC queue (producer: USB PTP task, consumer: uiTSK heartbeat).
 * Delivered via stock key-message handler 0x06642D22(0, pkt) using last latched
 * packet (0x08CA967C) + synthesized bits paced against real 1 ms SYSTIM:
 *   trig+held edge -> held until elapsed >= hold_ms -> rel edge -> 60 ms gap.
 * Dial bits (B0 0x0C000000, B1 0x0000000F) also emit hardware-exact signed
 * int8_t detent deltas (-1 left, +1 right) at pkt+0x3F / +0x41 / +0x42. */
#define S5_KEY_REMOTE_QUEUE      16u
#define S5_KEY_REMOTE_STEP_MS    20u
#define S5_KEY_REMOTE_GAP_MS     60u
#define S5_KEY_REMOTE_MAX_MS     300000u /* 5 min upper clamp */
#define S5_KEY_REMOTE_CTRL_BANK  0xFFu   /* p1=0, p2=0: query pending; p2=1: safe abort/flush */
int              s5_key_remote_press(uint32_t bank, uint32_t mask, uint32_t hold_ms);
void             s5_key_remote_abort(void);
uint32_t         s5_key_remote_pending(void);
void             s5_key_remote_tick(uint32_t now_ms);   /* uiTSK heartbeat only */

#ifdef S5_HOST_TEST
void s5_key_test_set_screen(uint16_t screen_id, uint32_t rec, uint32_t busy,
                            uint32_t lv_act, uint8_t disp_en, uint32_t disp_supp,
                            uint8_t disp_mode);
void s5_key_test_advance_ms(uint32_t dt_ms);
void s5_key_test_remote_reset(const uint8_t *latched_88b);
uint32_t s5_key_test_remote_get(uint8_t (*out_pkts)[0x58], uint32_t max_pkts);
#endif

#endif /* S5_KEY_ABI_H */
