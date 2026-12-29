/* Lumix DC-S5D / DC-S5 (V2.90) Pure-RAM All-27-Language Unlock Plugin (cn_lang.s5p)
 *
 * Unlocks ALL 27 complete native Panasonic OSD languages embedded in S5D__V29.bin /
 * S5___V29.bin with ZERO EEPROM writes and ZERO NAND writes!
 *
 * Verified directly against S5D__V29.bin / 05_postboot1.bin (0x07363494 TBB 0..28)
 * and 20_osdover.bin:
 *   - 05_postboot1.bin @ 0x0736368A (osd_set_lang(uint8_t lang_id)) mounts BOTH the
 *     13,622 UTF-16LE strings (0x07363494) and the matching FDL font bank (0x072F52D6 ->
 *     0x072820F8) with zero EEPROM region check!
 *   - 27 complete languages verified (IDs 0..18, 20..22, 24..28); empty stub IDs 19 & 23
 *     ("UNKNOWN" / "Not Found") are intentionally excluded for safety.
 *   - Luminol Core reads 0x0B1C3D68 live on every frame, so switching language here
 *     synchronizes BOTH Panasonic native menus AND Luminol's own UI immediately!
 *
 * Safety:
 *   - Default mode is Stock (EU) = 100% passthrough.
 *   - Removing the SD card reverts the camera 100% to stock EU firmware behavior.
 *   - Self-healing postboot1 BL hooks tolerate async postboot1 NAND DMA load.
 */
#include <stddef.h>
#include "s5_plugin_abi.h"
#include "s5_ui_abi.h"

#define FOURCC_CNLG               0x474C4E43u /* "CNLG" */

/* Verified 05_postboot1.bin / RAM addresses (DC-S5 / DC-S5D V2.90) */
#define VA_OSD_LANG_ID            0x0B1C3D68u /* uint8_t: active OSD language ID (0..28) */
#define VA_OSD_READY_FLAG         0x0B1C3D6Cu /* uint32_t: non-zero once 20_osdover.bin is mounted */
#define VA_PB1_OSD_SET_LANG       0x0736368Au /* void osd_set_lang(uint8_t lang_id) */
#define VA_PB1_SET_LANG_CALL      0x0727B8F4u /* BL 0x0736368A (stock 0xFEC9F0E7) */
#define VA_PB1_INIT_GETLANG_CALL  0x073635D8u /* BL 0x0682102A (stock 0xDD27F4BD) */

#define STOCK_OSD_SET_LANG_PROL   0x4604B510u /* push {r4, lr}; mov r4, r0 */
#define STOCK_BL_SET_LANG         0xFEC9F0E7u /* bl 0x0736368A */
#define STOCK_BL_INIT_GETLANG     0xDD27F4BDu /* bl 0x0682102A */

typedef void     (*osd_set_lang_fn)(uint32_t lang_id);
typedef uint32_t (*get_saved_lang_fn)(void);

/* Mode 0 = Stock (EU) passthrough; Modes 1..27 = all 27 verified real languages in 20_osdover.bin
 * (Modes 0..4 preserve backward-compatible KV indices: 0=Stock, 1=SC, 2=TC, 3=JP, 4=EN!) */
#define MODE_STOCK          0
#define MODE_COMPACT_COUNT  5  /* Stock (EU), 简体中文, 繁體中文, 日本語, English */
#define MODE_COUNT          28

static const S5TrEntry k_cn_tr[] = {
    TRANSLATION("cn.apply",          S5_LANG_EN, "Apply Now"),
    TRANSLATION("cn.apply",          S5_LANG_ZH, "立即应用"),
    TRANSLATION("cn.cur_osd",        S5_LANG_EN, "Active OSD Lang"),
    TRANSLATION("cn.cur_osd",        S5_LANG_ZH, "当前OSD语言"),
    TRANSLATION("cn.ext",            S5_LANG_EN, "Extended Languages"),
    TRANSLATION("cn.ext",            S5_LANG_ZH, "扩展全部语言"),
    TRANSLATION("cn.override",       S5_LANG_EN, "Language Override"),
    TRANSLATION("cn.override",       S5_LANG_ZH, "菜单语言覆写"),
    TRANSLATION("cn.stock",          S5_LANG_EN, "Stock"),
    TRANSLATION("cn.stock",          S5_LANG_ZH, "原厂默认"),
    TRANSLATION("cn.tab",            S5_LANG_EN, "Language Unlock"),
    TRANSLATION("cn.tab",            S5_LANG_ZH, "语言解锁"),
    TRANSLATION("cn.toast_pending",  S5_LANG_EN, "OSD pending boot init"),
    TRANSLATION("cn.toast_pending",  S5_LANG_ZH, "菜单语言初始化中"),
    TRANSLATION("cn.toast_stock",    S5_LANG_EN, "Stock mode active"),
    TRANSLATION("cn.toast_stock",    S5_LANG_ZH, "已启用原厂模式"),
    TRANSLATION("cn.toast_switched", S5_LANG_EN, "OSD language switched"),
    TRANSLATION("cn.toast_switched", S5_LANG_ZH, "已切换菜单语言"),
};

static const char *const LANG_MODE_LABELS[MODE_COUNT] = {
    "cn.stock",
    "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87",                         /* 简体中文 */
    "\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87",                         /* 繁體中文 */
    "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",                                     /* 日本語 */
    "English",
    "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4 (KR)",                                /* 한국어 (KR) */
    "Deutsch",
    "Fran\xC3\xA7" "ais",
    "Espa\xC3\xB1" "ol",
    "Italiano",
    "Portugu\xC3\xAA" "s",
    "Nederlands",
    "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9",                 /* Русский */
    "\xD0\xA3\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB0", /* Українська */
    "Polski",
    "\xC4\x8C" "e\xC5\xA1" "tina",                                             /* Čeština */
    "Magyar",
    "Rom\xC3\xA2" "n\xC4\x83",                                                 /* Română */
    "T\xC3\xBC" "rk\xC3\xA7" "e",                                              /* Türkçe */
    "\xCE\x95\xCE\xBB\xCE\xBB\xCE\xB7\xCE\xBD\xCE\xB9\xCE\xBA\xCE\xAC",         /* Ελληνικά */
    "Suomi",
    "Dansk",
    "Svenska",
    "Ti\xE1\xBA\xBF" "ng Vi\xE1\xBB\x87" "t",                                   /* Tiếng Việt */
    "\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2 (TH)",                                /* ไทย (TH) */
    "\xE0\xA4\xB9\xE0\xA4\xBF\xE0\xA4\xA8\xE0\xA5\x8D\xE0\xA4\xA6\xE0\xA5\x80 (HI)", /* हिन्दी (HI) */
    "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9 (AR)",            /* العربية (AR) */
    "\xD9\x81\xD8\xA7\xD8\xB1\xD8\xB3\xDB\x8C (FA)",                            /* فارسی (FA) */
};

static const uint8_t MODE_TO_LANG_ID[MODE_COUNT] = {
    0xFFu, /*  0: Stock passthrough */
    6u,    /*  1: Simplified Chinese  (FDL bank 2) */
    7u,    /*  2: Traditional Chinese (FDL bank 3) */
    0u,    /*  3: Japanese            (FDL bank 1) */
    1u,    /*  4: English             (FDL bank 0) */
    13u,   /*  5: Korean              (FDL bank 4) */
    2u,    /*  6: German              (FDL bank 0) */
    3u,    /*  7: French              (FDL bank 0) */
    4u,    /*  8: Spanish             (FDL bank 0) */
    5u,    /*  9: Italian             (FDL bank 0) */
    16u,   /* 10: Portuguese          (FDL bank 0) */
    12u,   /* 11: Dutch               (FDL bank 0) */
    8u,    /* 12: Russian             (FDL bank 0) */
    28u,   /* 13: Ukrainian           (FDL bank 0) */
    9u,    /* 14: Polish              (FDL bank 0) */
    10u,   /* 15: Czech               (FDL bank 0) */
    11u,   /* 16: Hungarian           (FDL bank 0) */
    27u,   /* 17: Romanian            (FDL bank 0) */
    15u,   /* 18: Turkish             (FDL bank 0) */
    24u,   /* 19: Greek               (FDL bank 0) */
    20u,   /* 20: Finnish             (FDL bank 0) */
    21u,   /* 21: Danish              (FDL bank 0) */
    22u,   /* 22: Swedish             (FDL bank 0) */
    25u,   /* 23: Vietnamese          (FDL bank 0) */
    14u,   /* 24: Thai                (FDL bank 6) */
    26u,   /* 25: Hindi               (FDL bank 7) */
    17u,   /* 26: Arabic (RTL)        (FDL bank 5) */
    18u,   /* 27: Persian (RTL)       (FDL bank 5) */
};

static const char *const LANG_ID_CODES[29] = {
    "JP", "EN", "DE", "FR", "ES", "IT", "SC", "TC", "RU", "PL",
    "CS", "HU", "NL", "KR", "TH", "TR", "PT", "AR", "FA", "--",
    "FI", "DA", "SV", "--", "EL", "VI", "HI", "RO", "UK",
};

static const S5SysSvc     *s_sys            = 0;
static const S5HookSvc    *s_hook           = 0;
static const S5KvSvc      *s_kv             = 0;
static const S5UiSvc      *s_ui             = 0;
static const S5SchedSvc   *s_sched          = 0;
static S5KvHandle          s_kv_h           = S5_KV_INVALID_HANDLE;
static int32_t             s_lang_mode      = MODE_STOCK;
static int32_t             s_ext_langs      = 0; /* 0 = compact 5-item list; 1 = all 27 languages */
static const char         *s_active_labels[MODE_COUNT];
static uint8_t             s_last_stock_lang = 0xFFu;
static S5HookId            s_hk_set_lang    = S5_HOOK_INVALID_ID;
static S5HookId            s_hk_init_lang   = S5_HOOK_INVALID_ID;
static S5SchedHandle       s_pb1_timer      = S5_SCHED_INVALID_HANDLE;
static uint32_t            s_pb1_wait_ticks = 0u;
static volatile uint32_t   s_deinit         = 0u;
static volatile uint8_t    s_kv_stock_dirty = 0u;
static osd_set_lang_fn     s_next_set_lang  = 0;
static get_saved_lang_fn   s_next_init_lang = 0;

static inline uint32_t cn_rd32_hw2(uint32_t va) {
    uint32_t lo = (uint32_t)*(const volatile uint16_t *)(uintptr_t)va;
    uint32_t hi = (uint32_t)*(const volatile uint16_t *)(uintptr_t)(va + 2u);
    return lo | (hi << 16);
}

static void cn_lang_deferred_kv_flush(void *ctx) {
    (void)ctx;
    if (s_deinit || !s_kv_stock_dirty) return;
    s_kv_stock_dirty = 0u;
    if (s_kv && s_kv_h != S5_KV_INVALID_HANDLE && s_kv->set_i32) {
        (void)s_kv->set_i32(s_kv_h, "_ui.1", MODE_STOCK);
        if (s_kv->flush)
            (void)s_kv->flush();
    } else if (s_ui && s_ui->mark_cfg_dirty) {
        s_ui->mark_cfg_dirty();
    }
}

static void ui_invalidate_if_open(void) {
    if (s_ui && s_ui->invalidate && (!s_ui->is_open || s_ui->is_open()))
        s_ui->invalidate();
}

static void sync_active_labels(void) {
    uint32_t lim = s_ext_langs ? MODE_COUNT : MODE_COMPACT_COUNT;
    for (uint32_t i = 0u; i < MODE_COUNT; ++i)
        s_active_labels[i] = (i < lim) ? LANG_MODE_LABELS[i] : 0;
}

static void str_copy(char *dst, const char *src, uint32_t max_len) {
    if (!dst || max_len == 0u) return;
    uint32_t i = 0u;
    if (src) {
        while (i + 1u < max_len && src[i]) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static uint32_t target_lang_id(uint32_t stock_lang) {
    if (s_lang_mode > MODE_STOCK && s_lang_mode < MODE_COUNT)
        return (uint32_t)MODE_TO_LANG_ID[s_lang_mode];
    return stock_lang;
}

static void hook_pb1_set_lang(uint32_t lang_id) {
    if (s_deinit) {
        if (s_next_set_lang)
            s_next_set_lang(lang_id);
        return;
    }

    uint8_t lid = (uint8_t)(lang_id & 0xFFu);
    if (s_last_stock_lang == 0xFFu) {
        s_last_stock_lang = lid;
    } else if (lid != s_last_stock_lang) {
        /* User explicitly switched language in Panasonic's native Setup -> Language menu:
         * respect the native choice immediately and release our RAM override back to Stock! */
        s_last_stock_lang = lid;
        if (s_lang_mode != MODE_STOCK) {
            s_lang_mode = MODE_STOCK;
            /* Defer SD KV flush off stock OSD language hook onto uiTSK scheduler job
             * so native Setup -> Language never blocks on SD card I/O inside OSD task! */
            s_kv_stock_dirty = 1u;
            if (s_sched && s_sched->post_deferred) {
                (void)s_sched->post_deferred(0u, 0u, cn_lang_deferred_kv_flush, 0);
            } else if (s_ui && s_ui->mark_cfg_dirty) {
                s_ui->mark_cfg_dirty();
            }
        }
        if (s_next_set_lang)
            s_next_set_lang(lang_id);
        ui_invalidate_if_open();
        return;
    }

    uint32_t eff = target_lang_id(lang_id);
    if (s_next_set_lang)
        s_next_set_lang(eff);
    ui_invalidate_if_open();
}

static uint32_t hook_pb1_init_getlang(void) {
    uint32_t stock = s_next_init_lang ? s_next_init_lang() : 1u;
    if (s_deinit)
        return stock;
    if (s_last_stock_lang == 0xFFu)
        s_last_stock_lang = (uint8_t)(stock & 0xFFu);
    return target_lang_id(stock);
}

static void cn_lang_try_attach(void) {
    if (!s_hook || s_deinit) return;
    if (*(const volatile uint32_t *)(uintptr_t)VA_PB1_SET_LANG_CALL == STOCK_BL_SET_LANG) {
        if (s_hk_set_lang != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hk_set_lang);
            s_hk_set_lang = S5_HOOK_INVALID_ID;
        }
        (void)s_hook->hook_bl(VA_PB1_SET_LANG_CALL, (void *)hook_pb1_set_lang,
                              &s_hk_set_lang, (void **)&s_next_set_lang);
    }
    if (*(const volatile uint32_t *)(uintptr_t)VA_PB1_INIT_GETLANG_CALL == STOCK_BL_INIT_GETLANG) {
        if (s_hk_init_lang != S5_HOOK_INVALID_ID) {
            (void)s_hook->hook_remove(s_hk_init_lang);
            s_hk_init_lang = S5_HOOK_INVALID_ID;
        }
        (void)s_hook->hook_bl(VA_PB1_INIT_GETLANG_CALL, (void *)hook_pb1_init_getlang,
                              &s_hk_init_lang, (void **)&s_next_init_lang);
    }
    if (s_last_stock_lang == 0xFFu && s_next_init_lang)
        s_last_stock_lang = (uint8_t)(s_next_init_lang() & 0xFFu);
}

static int apply_live_lang_if_ready(void) {
    if (s_deinit)
        return -3;
    cn_lang_try_attach();
    if (*(const volatile uint32_t *)(uintptr_t)VA_OSD_READY_FLAG == 0u)
        return -1;
    if (cn_rd32_hw2(VA_PB1_OSD_SET_LANG) != STOCK_OSD_SET_LANG_PROL)
        return -2;

    uint32_t want;
    if (s_lang_mode == MODE_STOCK) {
        want = s_next_init_lang ? s_next_init_lang() : 1u;
    } else if (s_lang_mode > MODE_STOCK && s_lang_mode < MODE_COUNT) {
        want = (uint32_t)MODE_TO_LANG_ID[s_lang_mode];
    } else {
        return 0;
    }

    if (*(const volatile uint8_t *)(uintptr_t)VA_OSD_LANG_ID != (uint8_t)want) {
        osd_set_lang_fn fn = (osd_set_lang_fn)(uintptr_t)(VA_PB1_OSD_SET_LANG | 1u);
        fn(want);
    }
    ui_invalidate_if_open();
    return 1;
}

static int32_t get_lang_mode(void *ctx) {
    (void)ctx;
    return s_lang_mode;
}

static void set_lang_mode(void *ctx, int32_t v) {
    (void)ctx;
    if (v < MODE_STOCK) v = MODE_STOCK;
    if (v >= MODE_COUNT) v = MODE_COUNT - 1;
    if (!s_ext_langs && v >= MODE_COMPACT_COUNT) {
        if (s_lang_mode == MODE_COMPACT_COUNT - 1 && v == MODE_COMPACT_COUNT) {
            v = MODE_STOCK;
        } else if (s_lang_mode == MODE_STOCK && v == MODE_COUNT - 1) {
            v = MODE_COMPACT_COUNT - 1;
        } else {
            s_ext_langs = 1;
            sync_active_labels();
            if (s_ui && s_ui->is_open && s_ui->is_open() && s_ui->mark_cfg_dirty)
                s_ui->mark_cfg_dirty();
        }
    }
    s_lang_mode = v;
    (void)apply_live_lang_if_ready();
}

static int32_t get_ext_langs(void *ctx) {
    (void)ctx;
    return s_ext_langs;
}

static void set_ext_langs(void *ctx, int32_t v) {
    (void)ctx;
    s_ext_langs = v ? 1 : 0;
    sync_active_labels();
    if (!s_ext_langs && s_lang_mode >= MODE_COMPACT_COUNT) {
        s_lang_mode = MODE_STOCK;
        if (s_ui && s_ui->is_open && s_ui->is_open() && s_ui->mark_cfg_dirty)
            s_ui->mark_cfg_dirty();
        (void)apply_live_lang_if_ready();
    } else {
        ui_invalidate_if_open();
    }
}

static void format_active_osd_lang(void *ctx, char *buf, uint32_t max_len) {
    (void)ctx;
    /* Pure read-only UI render callback: PB1 attach is driven by cn_lang_pb1_timer_cb / on_config_ready. */
    uint8_t cur = *(const volatile uint8_t *)(uintptr_t)VA_OSD_LANG_ID;
    const char *code = (cur < 29u) ? LANG_ID_CODES[cur] : "??";
    char tmp[16];
    tmp[0] = code[0];
    tmp[1] = code[1];
    tmp[2] = ' ';
    tmp[3] = '(';
    tmp[4] = 'I';
    tmp[5] = 'D';
    tmp[6] = ' ';
    uint32_t p = 7u;
    if (cur >= 10u) tmp[p++] = (char)('0' + (cur / 10u));
    tmp[p++] = (char)('0' + (cur % 10u));
    tmp[p++] = ')';
    tmp[p]   = '\0';
    str_copy(buf, tmp, max_len);
}

static void on_apply_now(void *ctx) {
    (void)ctx;
    if (!s_ui || !s_ui->toast) return;
    int rc = apply_live_lang_if_ready();
    if (s_lang_mode == MODE_STOCK) {
        s_ui->toast("cn.toast_stock", 1400u);
    } else if (rc > 0) {
        s_ui->toast("cn.toast_switched", 1400u);
    } else {
        s_ui->toast("cn.toast_pending", 1400u);
    }
}

static void cn_lang_pb1_timer_cb(void *ctx, uint32_t now_ms) {
    (void)ctx;
    (void)now_ms;
    if (s_deinit) return;
    cn_lang_try_attach();
    if (s_lang_mode != MODE_STOCK)
        (void)apply_live_lang_if_ready();
    s_pb1_wait_ticks++;
    if ((s_hk_set_lang != S5_HOOK_INVALID_ID && s_hk_init_lang != S5_HOOK_INVALID_ID &&
         *(const volatile uint32_t *)(uintptr_t)VA_OSD_READY_FLAG != 0u) ||
        s_pb1_wait_ticks >= 40u) {
        if (s_pb1_timer != S5_SCHED_INVALID_HANDLE && s_sched && s_sched->del_timer) {
            (void)s_sched->del_timer(s_pb1_timer);
            s_pb1_timer = S5_SCHED_INVALID_HANDLE;
        }
    }
}

static int cn_lang_on_register(const S5PluginCtx *ctx) {
    if (!ctx || ctx->abi_major != S5_PLUGIN_ABI_MAJOR || !ctx->query_service)
        return -1;

    s_sys   = (const S5SysSvc *)ctx->query_service(S5_SVC_SYS, 1u);
    s_hook  = (const S5HookSvc *)ctx->query_service(S5_SVC_HOOK, 1u);
    s_ui    = (const S5UiSvc *)ctx->query_service(S5_SVC_UI, 1u);
    s_kv    = (const S5KvSvc *)ctx->query_service(S5_SVC_KV, 1u);
    s_sched = (const S5SchedSvc *)ctx->query_service(S5_SVC_SCHED, 1u);

    if (!s_sys  || s_sys->struct_size  < (uint32_t)(offsetof(S5SysSvc, hw_cold_reboot) + sizeof(s_sys->hw_cold_reboot)) ||
        !s_hook || s_hook->struct_size < (uint32_t)sizeof(S5HookSvc) ||
        !s_ui   || s_ui->struct_size   < (uint32_t)(offsetof(S5UiSvc, close) + sizeof(s_ui->close)))
        return -2;

    s_deinit         = 0u;
    s_kv_stock_dirty = 0u;
    s_pb1_wait_ticks = 0u;
    s_pb1_timer      = S5_SCHED_INVALID_HANDLE;
    s_kv_h           = (s_kv &&
                        s_kv->struct_size >= (uint32_t)(offsetof(S5KvSvc, flush) + sizeof(s_kv->flush)) &&
                        s_kv->open_self)
                         ? s_kv->open_self() : S5_KV_INVALID_HANDLE;

    (void)S5_UI_REG_TR(s_ui, k_cn_tr);

    S5UiHandle l1 = s_ui->add_l1_tab("cn.tab", FOURCC_CNLG);
    if (l1 < 0)
        return -3;

    sync_active_labels();

    static const S5UiItemSpec it_mode = {
        .plugin_fourcc = FOURCC_CNLG, .item_id = 1u, .kind = S5_UI_ENUM,
        .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label         = "cn.override",
        .enum_labels   = s_active_labels,
        .enum_count    = MODE_COUNT,
        .get_val       = get_lang_mode,
        .set_val       = set_lang_mode,
    };
    static const S5UiItemSpec it_ext = {
        .plugin_fourcc = FOURCC_CNLG, .item_id = 4u, .kind = S5_UI_TOGGLE,
        .flags         = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label         = "cn.ext",
        .get_val       = get_ext_langs,
        .set_val       = set_ext_langs,
    };
    static const S5UiItemSpec it_cur = {
        .plugin_fourcc = FOURCC_CNLG, .item_id = 2u, .kind = S5_UI_INFO,
        .flags         = S5_UI_FLAG_LIVE, .refresh_ms = 500u,
        .label         = "cn.cur_osd",
        .format_val    = format_active_osd_lang,
    };
    static const S5UiItemSpec it_apply = {
        .plugin_fourcc = FOURCC_CNLG, .item_id = 3u, .kind = S5_UI_ACTION,
        .label         = "cn.apply",
        .on_action     = on_apply_now,
    };

    if (s_ui->register_item(l1, &it_mode)  < 0) return -10;
    if (s_ui->register_item(l1, &it_ext)   < 0) return -11;
    if (s_ui->register_item(l1, &it_cur)   < 0) return -12;
    if (s_ui->register_item(l1, &it_apply) < 0) return -13;

    cn_lang_try_attach();

    S5_SYS_LOG(s_sys, "[cn_lang] registered (zero-EEPROM pure-RAM 27-language unlock)\n");
    return 0;
}

static void cn_lang_on_config_ready(const S5PluginCtx *ctx) {
    (void)ctx;
    if (s_deinit) return;
    cn_lang_try_attach();
    if (s_lang_mode != MODE_STOCK)
        (void)apply_live_lang_if_ready();
    if ((s_hk_set_lang == S5_HOOK_INVALID_ID || s_hk_init_lang == S5_HOOK_INVALID_ID ||
         *(const volatile uint32_t *)(uintptr_t)VA_OSD_READY_FLAG == 0u) &&
        s_sched && s_sched->add_timer && s_pb1_timer == S5_SCHED_INVALID_HANDLE) {
        s_pb1_timer = s_sched->add_timer(200u, cn_lang_pb1_timer_cb, 0);
    }
}

static void cn_lang_on_deinit(const S5PluginCtx *ctx, s5_deinit_reason_t reason) {
    (void)ctx;
    s_deinit = 1u;
    __asm__ volatile("dsb sy" ::: "memory");

    /* On S5_DEINIT_UNLOAD, Core already detached timers & hooks owned by cn_lang;
     * on S5_DEINIT_POWER_OFF, Core runs s5_sched_shutdown_poweroff() & s5_hook_remove_all_poweroff().
     * Clear local handles only (never remove stale IDs!). */
    s_pb1_timer      = S5_SCHED_INVALID_HANDLE;
    s_hk_set_lang    = S5_HOOK_INVALID_ID;
    s_hk_init_lang   = S5_HOOK_INVALID_ID;
    if (reason == S5_DEINIT_UNLOAD && s_sys && s_sys->yield_ms)
        s_sys->yield_ms(10u);
    s_next_set_lang  = 0;
    s_next_init_lang = 0;
}

static const S5PluginDesc g_cn_lang_desc = {
    .magic           = S5_PLUGIN_DESC_MAGIC,
    .abi_major       = S5_PLUGIN_ABI_MAJOR,
    .name            = "cn_lang",
    .flags           = S5_PLG_FLAG_NONE,
    .on_register     = cn_lang_on_register,
    .on_config_ready = cn_lang_on_config_ready,
    .on_deinit       = cn_lang_on_deinit,
};

__attribute__((section(".text.s5_plugin_entry")))
const S5PluginDesc *s5_plugin_entry(void) {
    return &g_cn_lang_desc;
}
