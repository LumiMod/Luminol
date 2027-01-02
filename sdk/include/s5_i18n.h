#ifndef S5_I18N_H
#define S5_I18N_H

#include <stdint.h>

/* ============================================================================
 * Luminol Extensible Key-Based Translation Table API (ZH / EN + Extensible)
 *
 * Usage in Core or any plugin:
 *   1. Declare translations at the top of the file using TRANSLATION():
 *        static const S5TrEntry k_my_tr[] = {
 *            TRANSLATION("mymod.tab", S5_LANG_ZH, "我的插件"),
 *            TRANSLATION("mymod.tab", S5_LANG_EN, "My Plugin"),
 *            // Extensible to future languages (e.g. S5_LANG_JA, S5_LANG_DE...)
 *        };
 *   2. Register once in on_register(ctx) (auto-unregistered on hot-unload):
 *        S5_UI_REG_TR(s_ui, k_my_tr);   // or S5_API_REG_TR(s_api, k_my_tr);
 *   3. Pass translation keys directly to any UI API (tabs, items, enums,
 *      int_unit, toasts, dialogs, HUD gfx_draw_text/measure_text, key actions),
 *      or resolve dynamically via S5_UI_TR(s_ui, "key") / S5_API_TR(s_api, "key").
 *
 * Key naming convention (enforced by tools/check_i18n.py in build Gate 1):
 *   - Core / SDK : "CORE.<key>"                (e.g. "CORE.settings", "CORE.on")
 *   - Plugins    : "<short_plugin_name>.<key>" (e.g. "wfm.tab", "fl.ttl_mode")
 *     One unique lowercase 2..8 char prefix per plugin; never "CORE." / "core.".
 *
 * Lookup fallback order:
 *   (key, active_lang) -> (key, S5_LANG_EN) -> raw key passthrough.
 * ============================================================================ */

/* Extensible language ID enum (S5_LANG_EN is always the canonical fallback) */
typedef enum {
    S5_LANG_EN    = 0u, /* English (canonical fallback language) */
    S5_LANG_ZH    = 1u, /* Simplified Chinese (简体中文) */
    /* Future languages can be appended here (e.g. S5_LANG_JA = 2u, S5_LANG_DE = 3u...) */
    S5_LANG_COUNT = 2u,
} S5LangId;

/* User language policy (persisted in Core system KV __core__/_ui.61441) */
typedef enum {
    S5_LANG_MODE_AUTO  = 0u, /* Default: follow camera OSD language (SC/TC -> ZH, others -> EN) */
    S5_LANG_MODE_ZH    = 1u, /* Always Simplified Chinese */
    S5_LANG_MODE_EN    = 2u, /* Always English */
    S5_LANG_MODE_COUNT = 3u,
} S5LangMode;

/* Panasonic DC-S5 / DC-S5D V2.90 OSD language IDs mapped to Chinese */
#define S5_OSD_LANG_ID_SC   6u /* Simplified Chinese (FDL bank 2) */
#define S5_OSD_LANG_ID_TC   7u /* Traditional Chinese (FDL bank 3) -> mapped to ZH */

/* Maximum number of registered translation tables across Core + plugins */
#define S5_TR_MAX_TABLES    32u
#define S5_TR_MAX_PER_TABLE 1024u

/* Single translation table entry stored in .rodata (0 heap copy, 0 .bss) */
typedef struct S5TrEntry {
    const char *key;   /* Stable translation key, e.g. "wfm.tab" */
    uint8_t     lang;  /* S5LangId (S5_LANG_EN / S5_LANG_ZH / ...) */
    uint8_t     pad[3];
    const char *text;  /* Translated UTF-8 NUL-terminated string */
} S5TrEntry;

/* Declarative macro for defining translation entries at file top */
#define S5_TRANSLATION(key, lang_id, text) \
    { (key), (uint8_t)(lang_id), { 0u, 0u, 0u }, (text) }

#ifndef TRANSLATION
#define TRANSLATION(key, lang_id, text) S5_TRANSLATION((key), (lang_id), (text))
#endif

#define S5_TR_COUNT(arr) ((uint32_t)(sizeof(arr) / sizeof((arr)[0])))

#endif /* S5_I18N_H */
