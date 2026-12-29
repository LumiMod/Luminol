#ifndef S5_KV_ABI_H
#define S5_KV_ABI_H

#include <stdint.h>

/* ============================================================================
 * Lumix DC-S5 (V2.9) DevKit Key-Value User Data Service ABI
 *
 * Storage layout on SD card (strictly FAT32 8.3 compliant):
 *   A:\S5_UD_A.BIN (fallback: B:\S5_UD_A.BIN) — single steady-state KV file.
 *   A:\S5_UD_T.BIN (fallback: B:\S5_UD_T.BIN) — transient staging file written
 *     before updating S5_UD_A.BIN and deleted immediately on commit (prevents
 *     half-written loss on power-cut without requiring a VFS rename syscall).
 *   A:\S5_UD_B.BIN (fallback: B:\S5_UD_B.BIN) — legacy dual-slot file read once
 *     for upgrade migration / recovery, then deleted after consolidation to A.
 *
 * Guarantees:
 *   - Namespaced by canonical normalized mod_name (LIST.TXT stem, lowercase, no .s5p)
 *   - Isolated per-mod handles (S5KvHandle) obtained via api->kv_open_self()
 *   - Safe staged single-file persistence with monotonic generation + IEEE CRC32
 *   - Coalesced debounced async flush via s5_sched (S5_SCHED_PRIO_LOW) + pre-poweroff drain
 *   - Disabled plugin namespaces are preserved persistently across reboots (never
 *     auto-wiped at boot) so toggling a plugin off/on restores its full configuration;
 *     s5_kv_prune_disabled() remains available for explicit manual cleanup.
 *   - Zero malloc, zero unaligned access, lean static .bss with lazy heap backing
 * ============================================================================ */

#define S5_KV_FILE_MAGIC       0x564B3553u  /* "S5KV" */
#define S5_KV_STATE_MAGIC      0x5453564Bu  /* "KVST" */
#define S5_KV_FORMAT_VERSION   1u

#define S5_KV_SYS_MOD_NAME     "__core__"
#define S5_KV_MOD_FLAG_SYSTEM  0x01u

#define S5_KV_NAME_MAX         32u          /* max 31 chars + NUL */
#define S5_KV_KEY_MAX          32u          /* max 31 chars + NUL */
#define S5_KV_MAX_MODS         33u          /* 32 plugins + 1 __core__ */
#define S5_KV_MAX_ENTRIES      384u         /* total KV entries across all mods (lazily heap-backed) */
#define S5_KV_POOL_BYTES       32768u       /* 32 KiB lazy heap value arena */
#define S5_KV_MOD_QUOTA        4096u        /* 4 KB per-mod value quota */
#define S5_KV_MAX_VAL_BYTES    1024u        /* max single value length */
#define S5_KV_WIRE_BUF_BYTES    49152u       /* 48 KiB transient wire buffer */
#define S5_KV_ASYNC_DEBOUNCE_MS 600u         /* Coalescing debounce window for UI edits */

typedef int32_t S5KvHandle;
#define S5_KV_INVALID_HANDLE   ((S5KvHandle)-1)

typedef enum {
    S5_KV_NONE = 0u,
    S5_KV_I32  = 1u,
    S5_KV_U32  = 2u,
    S5_KV_I64  = 3u,
    S5_KV_STR  = 4u, /* UTF-8 NUL-terminated string */
    S5_KV_BLOB = 5u, /* Arbitrary binary bytes */
} S5KvType;

#define S5_KV_OK               (0)
#define S5_KV_ERR_INVAL        (-1)
#define S5_KV_ERR_NOT_FOUND    (-2)
#define S5_KV_ERR_TYPE         (-3)
#define S5_KV_ERR_FULL         (-4)
#define S5_KV_ERR_BUF_SMALL    (-5)
#define S5_KV_ERR_IO           (-6)
#define S5_KV_ERR_PERM         (-7)

/* Observable runtime telemetry (exported for QEMU & host verification) */
typedef struct {
    uint32_t magic;            /* S5_KV_STATE_MAGIC */
    uint8_t  initialized;
    uint8_t  drive_idx;        /* 0='A', 1='B' */
    uint8_t  active_slot;      /* 0=none, 1=A (2=legacy B, 3=staging T before consolidation) */
    uint8_t  dirty;
    uint32_t generation;       /* Active monotonic generation counter */
    uint32_t mod_count;        /* Active mod namespaces in RAM */
    uint32_t entry_count;      /* Active KV entries in RAM */
    uint32_t pool_used_bytes;  /* Used bytes in lazy heap value pool */
    uint32_t load_ok_slots;    /* bit0=A valid, bit1=legacy B valid, bit2=staging T valid */
    uint32_t flush_count;      /* Successful disk flushes */
    uint32_t pruned_mods;      /* Disabled mods explicitly pruned via s5_kv_prune_disabled() */
    uint32_t pruned_entries;   /* Disabled entries explicitly pruned via s5_kv_prune_disabled() */
} S5KvRuntimeState;

extern S5KvRuntimeState g_kv_state;

/* Internal Core lifecycle API (linked into S5_DK.BIN) */
void       s5_kv_init(uint8_t preferred_drive);
void       s5_kv_shutdown(void);
void       s5_kv_shutdown_poweroff(void);
void       s5_kv_set_ready(uint8_t ready);
void       s5_kv_set_flush_cb(void (*on_flush)(int rc));
void       s5_kv_set_defer_cb(int (*should_defer)(void));
void       s5_kv_block_async(void);
void       s5_kv_auto_flush_pause(void);
void       s5_kv_auto_flush_resume(void);
int        s5_kv_flush_async(void);
int        s5_kv_flush_async_delay(uint32_t delay_ms);
int        s5_kv_flush_pre_poweroff(void);
int        s5_kv_is_async_pending(void);
void       s5_kv_set_loading_owner(const char *raw_plugin_name);
void       s5_kv_normalize_mod_name(const char *raw, char *out, uint32_t cap);
S5KvHandle s5_kv_open_internal(const char *raw_or_norm_name, uint8_t is_system);
int        s5_kv_prune_disabled(const char *const *enabled_raw_names, uint32_t enabled_count);

/* Public plugin-facing KV API (exposed via S5CoreApi) */
S5KvHandle  s5_kv_open_self(void);
const char *s5_kv_mod_name(S5KvHandle h);

int s5_kv_get_i32(S5KvHandle h, const char *key, int32_t *out_val);
int s5_kv_set_i32(S5KvHandle h, const char *key, int32_t val);
int s5_kv_get_u32(S5KvHandle h, const char *key, uint32_t *out_val);
int s5_kv_set_u32(S5KvHandle h, const char *key, uint32_t val);
int s5_kv_get_i64(S5KvHandle h, const char *key, int64_t *out_val);
int s5_kv_set_i64(S5KvHandle h, const char *key, int64_t val);

int s5_kv_get_str(S5KvHandle h, const char *key, char *dst, uint32_t cap, uint32_t *out_len);
int s5_kv_set_str(S5KvHandle h, const char *key, const char *str);
int s5_kv_get_blob(S5KvHandle h, const char *key, void *dst, uint32_t cap, uint32_t *out_len);
int s5_kv_set_blob(S5KvHandle h, const char *key, const void *src, uint32_t len);

int s5_kv_exists(S5KvHandle h, const char *key, uint8_t *out_type, uint32_t *out_len);
int s5_kv_del(S5KvHandle h, const char *key);
int s5_kv_clear_self(S5KvHandle h);
int s5_kv_flush(void);

#endif /* S5_KV_ABI_H */
