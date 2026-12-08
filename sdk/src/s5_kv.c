/* Lumix DC-S5 (V2.9) DevKit Key-Value User Data Service
 *
 * Implements:
 *   - Static zero-malloc KV store grouped by canonical normalized mod_name
 *   - Strict FAT32 8.3 A/B ping-pong files: A:\S5_UD_A.BIN & A:\S5_UD_B.BIN (fallback B:\)
 *   - Byte-wise little-endian wire encoding/decoding (zero unaligned memory access)
 *   - Synchronous flush & double-slot atomic scrub when pruning disabled mods (Strategy A)
 */
#include "s5_kv_abi.h"
#include "s5_sdk.h"

#define S5_KV_HDR_BYTES      32u
#define S5_KV_MOD_HDR_BYTES  8u
#define S5_KV_REC_HDR_BYTES  4u
#define S5_KV_CRC_BYTES      4u

typedef struct {
    uint8_t  used;
    uint8_t  flags;        /* S5_KV_MOD_FLAG_* */
    uint16_t entry_count;
    uint32_t used_bytes;   /* sum of val_len for this mod */
    char     name[S5_KV_NAME_MAX];
} S5KvModSlot;

typedef struct {
    uint8_t  used;
    uint8_t  mod_idx;
    uint8_t  val_type;
    uint8_t  key_len;
    uint16_t val_off;
    uint16_t val_len;
    char     key[S5_KV_KEY_MAX];
} S5KvEntry;

S5KvRuntimeState g_kv_state;

static S5KvModSlot       s_mods[S5_KV_MAX_MODS];
static S5KvEntry         s_entries[S5_KV_MAX_ENTRIES];
static uint8_t           s_pool[S5_KV_POOL_BYTES] __attribute__((aligned(4)));
static uint8_t           s_wire[S5_KV_WIRE_BUF_BYTES] __attribute__((aligned(4)));
static char              s_loading_mod[S5_KV_NAME_MAX];
static uint8_t           s_has_loading_mod = 0u;
static volatile uint32_t s_kv_lock = 0u;

static const char *const KV_PATHS[2][2] = {
    { "A:\\S5_UD_A.BIN", "A:\\S5_UD_B.BIN" },
    { "B:\\S5_UD_A.BIN", "B:\\S5_UD_B.BIN" },
};

/* ========================= LOCK & BYTE HELPERS ========================= */

static void kv_lock_acquire(void) {
#ifndef S5_HOST_TEST
    uint32_t spins = 0u;
    while (__sync_lock_test_and_set(&s_kv_lock, 1u) != 0u) {
        if (++spins >= 512u) {
            spins = 0u;
            (void)s5_fw_rtos_dly_tsk(1u);
        } else {
            __asm__ volatile("yield" ::: "memory");
        }
    }
    __asm__ volatile("dmb sy" ::: "memory");
#else
    (void)s_kv_lock;
#endif
}

static void kv_lock_release(void) {
#ifndef S5_HOST_TEST
    __asm__ volatile("dmb sy" ::: "memory");
    __sync_lock_release(&s_kv_lock);
#else
    (void)s_kv_lock;
#endif
}

static uint16_t kv_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t kv_rd32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void kv_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void kv_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t kv_crc32(const uint8_t *buf, uint32_t len) {
    return s5_crc32_fast(buf, len);
}

static uint32_t kv_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n]) n++;
    return n;
}

static int kv_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static void kv_strcpy_lim(char *dst, const char *src, uint32_t cap) {
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    uint32_t i = 0u;
    while (i + 1u < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

void s5_kv_normalize_mod_name(const char *raw, char *out, uint32_t cap) {
    if (!out || cap == 0u) return;
    out[0] = '\0';
    if (!raw) return;

    /* Copy while lowercasing ASCII A-Z */
    uint32_t n = 0u;
    while (raw[n] && n + 1u < cap) {
        char c = raw[n];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        out[n++] = c;
    }
    out[n] = '\0';

    /* Strip trailing ".s5p" if present */
    if (n > 4u &&
        out[n - 4u] == '.' &&
        out[n - 3u] == 's' &&
        out[n - 2u] == '5' &&
        out[n - 1u] == 'p') {
        out[n - 4u] = '\0';
    }
}

static int kv_valid_key(const char *key, uint32_t *out_len) {
    if (!key) return 0;
    uint32_t len = 0u;
    while (key[len] && len < S5_KV_KEY_MAX) len++;
    if (len == 0u || len >= S5_KV_KEY_MAX) return 0;
    if (out_len) *out_len = len;
    return 1;
}

/* ========================= INTERNAL RAM STORE OPS ========================= */

static void kv_reset_ram_store(void) {
    uint8_t *p;
    p = (uint8_t *)s_mods;    for (uint32_t i = 0u; i < sizeof(s_mods); ++i) p[i] = 0u;
    p = (uint8_t *)s_entries; for (uint32_t i = 0u; i < sizeof(s_entries); ++i) p[i] = 0u;
    g_kv_state.mod_count = 0u;
    g_kv_state.entry_count = 0u;
    g_kv_state.pool_used_bytes = 0u;
}

static int32_t kv_find_mod_unlocked(const char *norm_name) {
    for (uint32_t i = 0u; i < S5_KV_MAX_MODS; ++i) {
        if (s_mods[i].used && kv_streq(s_mods[i].name, norm_name))
            return (int32_t)i;
    }
    return -1;
}

static int32_t kv_find_or_create_mod_unlocked(const char *norm_name, uint8_t is_system) {
    if (!norm_name || !norm_name[0]) return -1;
    int32_t idx = kv_find_mod_unlocked(norm_name);
    if (idx >= 0) {
        if (is_system) s_mods[idx].flags |= S5_KV_MOD_FLAG_SYSTEM;
        return idx;
    }
    for (uint32_t i = 0u; i < S5_KV_MAX_MODS; ++i) {
        if (!s_mods[i].used) {
            s_mods[i].used = 1u;
            s_mods[i].flags = is_system ? S5_KV_MOD_FLAG_SYSTEM : 0u;
            s_mods[i].entry_count = 0u;
            s_mods[i].used_bytes = 0u;
            kv_strcpy_lim(s_mods[i].name, norm_name, S5_KV_NAME_MAX);
            g_kv_state.mod_count++;
            return (int32_t)i;
        }
    }
    return -1;
}

static int32_t kv_find_entry_unlocked(uint8_t mod_idx, const char *key, uint32_t key_len) {
    for (uint32_t i = 0u; i < S5_KV_MAX_ENTRIES; ++i) {
        if (s_entries[i].used &&
            s_entries[i].mod_idx == mod_idx &&
            s_entries[i].key_len == (uint8_t)key_len &&
            kv_streq(s_entries[i].key, key)) {
            return (int32_t)i;
        }
    }
    return -1;
}

static void kv_pool_remove_range_unlocked(uint32_t off, uint32_t len) {
    if (len == 0u || off + len > g_kv_state.pool_used_bytes) return;
    uint32_t tail = g_kv_state.pool_used_bytes - (off + len);
    for (uint32_t i = 0u; i < tail; ++i)
        s_pool[off + i] = s_pool[off + len + i];
    g_kv_state.pool_used_bytes -= len;

    for (uint32_t i = 0u; i < S5_KV_MAX_ENTRIES; ++i) {
        if (s_entries[i].used && (uint32_t)s_entries[i].val_off > off)
            s_entries[i].val_off = (uint16_t)((uint32_t)s_entries[i].val_off - len);
    }
}

static int kv_put_unlocked(int32_t mod_idx, const char *key, uint32_t key_len,
                           uint8_t val_type, const uint8_t *val, uint32_t val_len, int mark_dirty) {
    if (mod_idx < 0 || (uint32_t)mod_idx >= S5_KV_MAX_MODS || !s_mods[mod_idx].used)
        return S5_KV_ERR_PERM;
    if (val_len > S5_KV_MAX_VAL_BYTES)
        return S5_KV_ERR_INVAL;
    if (val_len > 0u && !val)
        return S5_KV_ERR_INVAL;

    S5KvModSlot *mod = &s_mods[mod_idx];
    int32_t eidx = kv_find_entry_unlocked((uint8_t)mod_idx, key, key_len);
    uint32_t old_len = (eidx >= 0) ? (uint32_t)s_entries[eidx].val_len : 0u;

    uint32_t new_mod_bytes = mod->used_bytes - old_len + val_len;
    uint32_t new_pool_bytes = g_kv_state.pool_used_bytes - old_len + val_len;

    if (!(mod->flags & S5_KV_MOD_FLAG_SYSTEM) && new_mod_bytes > S5_KV_MOD_QUOTA)
        return S5_KV_ERR_FULL;
    if (new_pool_bytes > S5_KV_POOL_BYTES)
        return S5_KV_ERR_FULL;

    if (eidx >= 0) {
        S5KvEntry *ent = &s_entries[eidx];
        if (old_len == val_len) {
            ent->val_type = val_type;
            for (uint32_t i = 0u; i < val_len; ++i)
                s_pool[ent->val_off + i] = val[i];
        } else {
            kv_pool_remove_range_unlocked(ent->val_off, old_len);
            uint32_t new_off = g_kv_state.pool_used_bytes;
            for (uint32_t i = 0u; i < val_len; ++i)
                s_pool[new_off + i] = val[i];
            g_kv_state.pool_used_bytes += val_len;
            ent->val_type = val_type;
            ent->val_off = (uint16_t)new_off;
            ent->val_len = (uint16_t)val_len;
        }
        mod->used_bytes = new_mod_bytes;
        if (mark_dirty) g_kv_state.dirty = 1u;
        return S5_KV_OK;
    }

    int32_t free_idx = -1;
    for (uint32_t i = 0u; i < S5_KV_MAX_ENTRIES; ++i) {
        if (!s_entries[i].used) { free_idx = (int32_t)i; break; }
    }
    if (free_idx < 0)
        return S5_KV_ERR_FULL;

    uint32_t new_off = g_kv_state.pool_used_bytes;
    for (uint32_t i = 0u; i < val_len; ++i)
        s_pool[new_off + i] = val[i];
    g_kv_state.pool_used_bytes += val_len;

    S5KvEntry *ent = &s_entries[free_idx];
    ent->used = 1u;
    ent->mod_idx = (uint8_t)mod_idx;
    ent->val_type = val_type;
    ent->key_len = (uint8_t)key_len;
    ent->val_off = (uint16_t)new_off;
    ent->val_len = (uint16_t)val_len;
    for (uint32_t i = 0u; i < key_len; ++i) ent->key[i] = key[i];
    ent->key[key_len] = '\0';

    mod->entry_count++;
    mod->used_bytes = new_mod_bytes;
    g_kv_state.entry_count++;
    if (mark_dirty) g_kv_state.dirty = 1u;
    return S5_KV_OK;
}

static int kv_del_entry_unlocked(int32_t eidx, int mark_dirty) {
    if (eidx < 0 || (uint32_t)eidx >= S5_KV_MAX_ENTRIES || !s_entries[eidx].used)
        return S5_KV_ERR_NOT_FOUND;

    S5KvEntry *ent = &s_entries[eidx];
    S5KvModSlot *mod = &s_mods[ent->mod_idx];
    uint32_t old_off = ent->val_off;
    uint32_t old_len = ent->val_len;

    ent->used = 0u;
    ent->val_len = 0u;
    ent->val_off = 0u;
    kv_pool_remove_range_unlocked(old_off, old_len);

    if (mod->entry_count > 0u) mod->entry_count--;
    if (mod->used_bytes >= old_len) mod->used_bytes -= old_len;
    if (g_kv_state.entry_count > 0u) g_kv_state.entry_count--;
    if (mark_dirty) g_kv_state.dirty = 1u;
    return S5_KV_OK;
}

static uint32_t kv_clear_mod_unlocked(int32_t mod_idx, int free_mod_slot, int mark_dirty) {
    if (mod_idx < 0 || (uint32_t)mod_idx >= S5_KV_MAX_MODS || !s_mods[mod_idx].used)
        return 0u;

    uint32_t removed = 0u;
    for (uint32_t i = 0u; i < S5_KV_MAX_ENTRIES; ++i) {
        if (s_entries[i].used && s_entries[i].mod_idx == (uint8_t)mod_idx) {
            (void)kv_del_entry_unlocked((int32_t)i, mark_dirty);
            removed++;
        }
    }
    if (free_mod_slot) {
        s_mods[mod_idx].used = 0u;
        s_mods[mod_idx].flags = 0u;
        s_mods[mod_idx].entry_count = 0u;
        s_mods[mod_idx].used_bytes = 0u;
        s_mods[mod_idx].name[0] = '\0';
        if (g_kv_state.mod_count > 0u) g_kv_state.mod_count--;
        if (mark_dirty) g_kv_state.dirty = 1u;
    }
    return removed;
}

/* ========================= WIRE CODEC & A/B SLOT IO ========================= */

static int kv_validate_wire(const uint8_t *buf, uint32_t len, uint32_t *out_gen) {
    if (len < S5_KV_HDR_BYTES + S5_KV_CRC_BYTES) return 0;
    if (kv_rd32(buf + 0u) != S5_KV_FILE_MAGIC) return 0;
    if (kv_rd16(buf + 4u) != S5_KV_FORMAT_VERSION) return 0;

    uint32_t gen = kv_rd32(buf + 8u);
    uint16_t mod_cnt = kv_rd16(buf + 12u);
    uint16_t ent_cnt = kv_rd16(buf + 14u);
    uint32_t body_bytes = kv_rd32(buf + 16u);

    if (mod_cnt > S5_KV_MAX_MODS || ent_cnt > S5_KV_MAX_ENTRIES) return 0;
    if (body_bytes > len - S5_KV_HDR_BYTES - S5_KV_CRC_BYTES) return 0;
    if (S5_KV_HDR_BYTES + body_bytes + S5_KV_CRC_BYTES != len) return 0;

    uint32_t body_end = S5_KV_HDR_BYTES + body_bytes;
    if (kv_crc32(buf, body_end) != kv_rd32(buf + body_end)) return 0;

    /* Structural walk to guarantee safe decoding */
    uint32_t off = S5_KV_HDR_BYTES;
    uint32_t seen_entries = 0u;
    uint32_t total_pool_bytes = 0u;
    for (uint32_t m = 0u; m < mod_cnt; ++m) {
        if (off + S5_KV_MOD_HDR_BYTES > body_end) return 0;
        uint8_t nlen = buf[off + 0u];
        uint16_t kv_cnt = kv_rd16(buf + off + 2u);
        uint32_t sec_bytes = kv_rd32(buf + off + 4u);
        off += S5_KV_MOD_HDR_BYTES;
        if (nlen == 0u || nlen >= S5_KV_NAME_MAX) return 0;
        if (off + nlen > body_end) return 0;
        off += nlen;
        if (sec_bytes > body_end - off) return 0;
        uint32_t sec_end = off + sec_bytes;
        for (uint32_t r = 0u; r < kv_cnt; ++r) {
            if (off + S5_KV_REC_HDR_BYTES > sec_end) return 0;
            uint8_t klen = buf[off + 0u];
            uint8_t vtype = buf[off + 1u];
            uint16_t vlen = kv_rd16(buf + off + 2u);
            off += S5_KV_REC_HDR_BYTES;
            if (klen == 0u || klen >= S5_KV_KEY_MAX) return 0;
            if (vtype < S5_KV_I32 || vtype > S5_KV_BLOB) return 0;
            if (vlen > S5_KV_MAX_VAL_BYTES) return 0;
            if ((vtype == S5_KV_I32 || vtype == S5_KV_U32) && vlen != 4u) return 0;
            if (vtype == S5_KV_I64 && vlen != 8u) return 0;
            if ((uint32_t)klen + (uint32_t)vlen > sec_end - off) return 0;
            if (vlen > S5_KV_POOL_BYTES - total_pool_bytes) return 0;
            total_pool_bytes += vlen;
            off += (uint32_t)klen + (uint32_t)vlen;
            seen_entries++;
        }
        if (off != sec_end) return 0;
    }
    if (off != body_end || seen_entries != ent_cnt) return 0;

    if (out_gen) *out_gen = gen;
    return 1;
}

static int kv_decode_wire_unlocked(const uint8_t *buf, uint32_t len) {
    uint32_t gen = 0u;
    if (!kv_validate_wire(buf, len, &gen)) return -1;

    kv_reset_ram_store();

    uint16_t mod_cnt = kv_rd16(buf + 12u);
    uint32_t off = S5_KV_HDR_BYTES;
    for (uint32_t m = 0u; m < mod_cnt; ++m) {
        uint8_t nlen = buf[off + 0u];
        uint8_t mflags = buf[off + 1u];
        uint16_t kv_cnt = kv_rd16(buf + off + 2u);
        off += S5_KV_MOD_HDR_BYTES;

        char mname[S5_KV_NAME_MAX];
        for (uint32_t i = 0u; i < nlen; ++i) mname[i] = (char)buf[off + i];
        mname[nlen] = '\0';
        off += nlen;

        uint8_t is_sys = ((mflags & S5_KV_MOD_FLAG_SYSTEM) != 0u || kv_streq(mname, S5_KV_SYS_MOD_NAME)) ? 1u : 0u;
        int32_t midx = kv_find_or_create_mod_unlocked(mname, is_sys);

        for (uint32_t r = 0u; r < kv_cnt; ++r) {
            uint8_t klen = buf[off + 0u];
            uint8_t vtype = buf[off + 1u];
            uint16_t vlen = kv_rd16(buf + off + 2u);
            off += S5_KV_REC_HDR_BYTES;

            char key[S5_KV_KEY_MAX];
            for (uint32_t i = 0u; i < klen; ++i) key[i] = (char)buf[off + i];
            key[klen] = '\0';
            off += klen;

            if (midx >= 0)
                (void)kv_put_unlocked(midx, key, klen, vtype, buf + off, vlen, 0);
            off += vlen;
        }
    }

    g_kv_state.generation = gen;
    g_kv_state.dirty = 0u;
    return 0;
}

static int kv_encode_wire_unlocked(uint32_t next_gen, uint32_t *out_len) {
    uint32_t off = S5_KV_HDR_BYTES;
    uint16_t mod_cnt = 0u;
    uint16_t ent_cnt = 0u;

    for (uint32_t m = 0u; m < S5_KV_MAX_MODS; ++m) {
        if (!s_mods[m].used || s_mods[m].entry_count == 0u) continue;
        uint32_t nlen = kv_strlen(s_mods[m].name);
        if (nlen == 0u || nlen >= S5_KV_NAME_MAX) continue;

        if (off + S5_KV_MOD_HDR_BYTES + nlen + S5_KV_CRC_BYTES > sizeof(s_wire))
            return S5_KV_ERR_FULL;

        uint32_t mod_hdr_off = off;
        off += S5_KV_MOD_HDR_BYTES;
        for (uint32_t i = 0u; i < nlen; ++i) s_wire[off++] = (uint8_t)s_mods[m].name[i];

        uint32_t sec_start = off;
        uint16_t m_kv_cnt = 0u;
        for (uint32_t e = 0u; e < S5_KV_MAX_ENTRIES; ++e) {
            if (!s_entries[e].used || s_entries[e].mod_idx != (uint8_t)m) continue;
            uint32_t klen = s_entries[e].key_len;
            uint32_t vlen = s_entries[e].val_len;
            if (off + S5_KV_REC_HDR_BYTES + klen + vlen + S5_KV_CRC_BYTES > sizeof(s_wire))
                return S5_KV_ERR_FULL;

            s_wire[off + 0u] = (uint8_t)klen;
            s_wire[off + 1u] = s_entries[e].val_type;
            kv_wr16(s_wire + off + 2u, (uint16_t)vlen);
            off += S5_KV_REC_HDR_BYTES;

            for (uint32_t i = 0u; i < klen; ++i) s_wire[off++] = (uint8_t)s_entries[e].key[i];
            for (uint32_t i = 0u; i < vlen; ++i) s_wire[off++] = s_pool[s_entries[e].val_off + i];

            m_kv_cnt++;
            ent_cnt++;
        }

        uint32_t sec_bytes = off - sec_start;
        s_wire[mod_hdr_off + 0u] = (uint8_t)nlen;
        s_wire[mod_hdr_off + 1u] = s_mods[m].flags;
        kv_wr16(s_wire + mod_hdr_off + 2u, m_kv_cnt);
        kv_wr32(s_wire + mod_hdr_off + 4u, sec_bytes);
        mod_cnt++;
    }

    uint32_t body_bytes = off - S5_KV_HDR_BYTES;
    for (uint32_t i = 0u; i < S5_KV_HDR_BYTES; ++i) s_wire[i] = 0u;
    kv_wr32(s_wire + 0u, S5_KV_FILE_MAGIC);
    kv_wr16(s_wire + 4u, S5_KV_FORMAT_VERSION);
    kv_wr16(s_wire + 6u, 0u);
    kv_wr32(s_wire + 8u, next_gen);
    kv_wr16(s_wire + 12u, mod_cnt);
    kv_wr16(s_wire + 14u, ent_cnt);
    kv_wr32(s_wire + 16u, body_bytes);

    uint32_t crc = kv_crc32(s_wire, off);
    kv_wr32(s_wire + off, crc);
    if (out_len) *out_len = off + S5_KV_CRC_BYTES;
    return S5_KV_OK;
}

static int kv_try_load_drive_unlocked(uint8_t drv) {
    uint32_t ok_mask = 0u;
    uint32_t gen_a = 0u, gen_b = 0u;
    uint32_t len_a = 0u, len_b = 0u;

    /* Probe Slot A */
    if (s5_file_read_all(KV_PATHS[drv][0], s_wire, (uint32_t)sizeof(s_wire), &len_a) == S5_OK &&
        kv_validate_wire(s_wire, len_a, &gen_a)) {
        ok_mask |= 1u;
    }

    /* Probe Slot B */
    if (s5_file_read_all(KV_PATHS[drv][1], s_wire, (uint32_t)sizeof(s_wire), &len_b) == S5_OK &&
        kv_validate_wire(s_wire, len_b, &gen_b)) {
        ok_mask |= 2u;
    }

    if (ok_mask == 0u) return 0;

    uint8_t win_slot = 0u;
    if (ok_mask == 1u) {
        win_slot = 1u;
    } else if (ok_mask == 2u) {
        win_slot = 2u;
    } else {
        win_slot = (gen_b >= gen_a) ? 2u : 1u;
    }

    /* If winner is Slot A and we overwrote s_wire probing Slot B, re-read Slot A */
    uint32_t win_len = len_b;
    if (win_slot == 1u) {
        if (s5_file_read_all(KV_PATHS[drv][0], s_wire, (uint32_t)sizeof(s_wire), &win_len) != S5_OK)
            return 0;
    }

    if (kv_decode_wire_unlocked(s_wire, win_len) != 0)
        return 0;

    g_kv_state.drive_idx = drv;
    g_kv_state.active_slot = win_slot;
    g_kv_state.load_ok_slots = ok_mask;
    return 1;
}

static int kv_flush_single_slot_unlocked(uint8_t target_slot) {
    uint32_t next_gen = g_kv_state.generation + 1u;
    uint32_t wire_len = 0u;
    int rc = kv_encode_wire_unlocked(next_gen, &wire_len);
    if (rc != S5_KV_OK) return rc;

    uint8_t slot_idx = (target_slot == 2u) ? 1u : 0u;
    uint8_t first_drv = (g_kv_state.drive_idx <= 1u) ? g_kv_state.drive_idx : 0u;
    uint8_t order[2] = { first_drv, (uint8_t)(first_drv ^ 1u) };

    for (uint32_t i = 0u; i < 2u; ++i) {
        if (s5_file_write_all(KV_PATHS[order[i]][slot_idx], s_wire, wire_len) == S5_OK) {
            g_kv_state.drive_idx = order[i];
            g_kv_state.generation = next_gen;
            g_kv_state.active_slot = target_slot;
            g_kv_state.dirty = 0u;
            g_kv_state.flush_count++;
            return S5_KV_OK;
        }
    }
    return S5_KV_ERR_IO;
}

/* ========================= PUBLIC LIFECYCLE API ========================= */

void s5_kv_init(uint8_t preferred_drive) {
    kv_lock_acquire();

    uint8_t *p = (uint8_t *)&g_kv_state;
    for (uint32_t i = 0u; i < sizeof(g_kv_state); ++i) p[i] = 0u;
    kv_reset_ram_store();

    s_loading_mod[0] = '\0';
    s_has_loading_mod = 0u;

    g_kv_state.magic = S5_KV_STATE_MAGIC;
    g_kv_state.initialized = 1u;
    g_kv_state.drive_idx = (preferred_drive <= 1u) ? preferred_drive : 0u;

    uint8_t order[2] = { g_kv_state.drive_idx, (uint8_t)(g_kv_state.drive_idx ^ 1u) };
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (kv_try_load_drive_unlocked(order[i]))
            break;
    }

    kv_lock_release();
}

void s5_kv_set_loading_owner(const char *raw_plugin_name) {
    kv_lock_acquire();
    if (!raw_plugin_name || !raw_plugin_name[0]) {
        s_loading_mod[0] = '\0';
        s_has_loading_mod = 0u;
    } else {
        s5_kv_normalize_mod_name(raw_plugin_name, s_loading_mod, sizeof(s_loading_mod));
        /* Disallow plugins claiming reserved __* namespaces */
        if (s_loading_mod[0] == '_' && s_loading_mod[1] == '_') {
            s_loading_mod[0] = '\0';
            s_has_loading_mod = 0u;
        } else {
            s_has_loading_mod = (s_loading_mod[0] != '\0') ? 1u : 0u;
        }
    }
    kv_lock_release();
}

S5KvHandle s5_kv_open_internal(const char *raw_or_norm_name, uint8_t is_system) {
    if (!raw_or_norm_name || !raw_or_norm_name[0]) return S5_KV_INVALID_HANDLE;
    char norm[S5_KV_NAME_MAX];
    if (is_system) {
        kv_strcpy_lim(norm, raw_or_norm_name, sizeof(norm));
    } else {
        s5_kv_normalize_mod_name(raw_or_norm_name, norm, sizeof(norm));
    }
    if (!norm[0]) return S5_KV_INVALID_HANDLE;

    kv_lock_acquire();
    int32_t idx = kv_find_or_create_mod_unlocked(norm, is_system);
    kv_lock_release();
    return (idx >= 0) ? (S5KvHandle)idx : S5_KV_INVALID_HANDLE;
}

int s5_kv_prune_disabled(const char *const *enabled_raw_names, uint32_t enabled_count) {
    kv_lock_acquire();

    uint32_t pruned_mods = 0u;
    uint32_t pruned_entries = 0u;

    for (uint32_t m = 0u; m < S5_KV_MAX_MODS; ++m) {
        if (!s_mods[m].used) continue;
        if (s_mods[m].flags & S5_KV_MOD_FLAG_SYSTEM) continue;

        int keep = 0;
        for (uint32_t e = 0u; e < enabled_count; ++e) {
            if (!enabled_raw_names || !enabled_raw_names[e]) continue;
            char norm[S5_KV_NAME_MAX];
            s5_kv_normalize_mod_name(enabled_raw_names[e], norm, sizeof(norm));
            if (kv_streq(s_mods[m].name, norm)) {
                keep = 1;
                break;
            }
        }

        if (!keep) {
            pruned_entries += kv_clear_mod_unlocked((int32_t)m, 1, 1);
            pruned_mods++;
        }
    }

    g_kv_state.pruned_mods += pruned_mods;
    g_kv_state.pruned_entries += pruned_entries;

    /* Strategy A double-slot atomic scrub:
     * Write gen+1 to inactive slot first; once committed, write gen+2 to the other slot
     * so BOTH S5_UD_A.BIN and S5_UD_B.BIN on SD card contain 0 bytes of disabled mod data! */
    if (pruned_mods > 0u) {
        uint8_t first_slot = (g_kv_state.active_slot == 1u) ? 2u : 1u;
        uint8_t second_slot = (first_slot == 1u) ? 2u : 1u;
        if (kv_flush_single_slot_unlocked(first_slot) == S5_KV_OK) {
            (void)kv_flush_single_slot_unlocked(second_slot);
        }
    }

    kv_lock_release();
    return (int)pruned_mods;
}

/* ========================= PUBLIC PLUGIN KV API ========================= */

S5KvHandle s5_kv_open_self(void) {
    kv_lock_acquire();
    if (!s_has_loading_mod || !s_loading_mod[0]) {
        kv_lock_release();
        return S5_KV_INVALID_HANDLE;
    }
    int32_t idx = kv_find_or_create_mod_unlocked(s_loading_mod, 0u);
    kv_lock_release();
    return (idx >= 0) ? (S5KvHandle)idx : S5_KV_INVALID_HANDLE;
}

const char *s5_kv_mod_name(S5KvHandle h) {
    if (h < 0 || (uint32_t)h >= S5_KV_MAX_MODS || !s_mods[h].used)
        return "";
    return s_mods[h].name;
}

static int kv_get_raw(S5KvHandle h, const char *key, uint8_t expect_type,
                      uint8_t *dst, uint32_t cap, uint32_t *out_len) {
    uint32_t klen = 0u;
    if (!kv_valid_key(key, &klen)) return S5_KV_ERR_INVAL;

    kv_lock_acquire();
    if (h < 0 || (uint32_t)h >= S5_KV_MAX_MODS || !s_mods[h].used) {
        kv_lock_release();
        return S5_KV_ERR_PERM;
    }
    int32_t eidx = kv_find_entry_unlocked((uint8_t)h, key, klen);
    if (eidx < 0) {
        kv_lock_release();
        return S5_KV_ERR_NOT_FOUND;
    }
    const S5KvEntry *ent = &s_entries[eidx];
    if (ent->val_type != expect_type) {
        kv_lock_release();
        return S5_KV_ERR_TYPE;
    }
    uint32_t vlen = ent->val_len;
    if (out_len) *out_len = vlen;

    uint32_t need = (expect_type == S5_KV_STR) ? (vlen + 1u) : vlen;
    if (!dst || cap < need) {
        if (expect_type == S5_KV_STR && dst && cap > 0u) dst[0] = '\0';
        kv_lock_release();
        return S5_KV_ERR_BUF_SMALL;
    }
    for (uint32_t i = 0u; i < vlen; ++i)
        dst[i] = s_pool[ent->val_off + i];
    if (expect_type == S5_KV_STR)
        dst[vlen] = '\0';

    kv_lock_release();
    return S5_KV_OK;
}

static int kv_set_raw(S5KvHandle h, const char *key, uint8_t val_type,
                      const uint8_t *val, uint32_t val_len) {
    uint32_t klen = 0u;
    if (!kv_valid_key(key, &klen)) return S5_KV_ERR_INVAL;

    kv_lock_acquire();
    int rc = kv_put_unlocked((int32_t)h, key, klen, val_type, val, val_len, 1);
    kv_lock_release();
    return rc;
}

int s5_kv_get_i32(S5KvHandle h, const char *key, int32_t *out_val) {
    if (!out_val) return S5_KV_ERR_INVAL;
    uint8_t buf[4];
    uint32_t got = 0u;
    int rc = kv_get_raw(h, key, S5_KV_I32, buf, sizeof(buf), &got);
    if (rc != S5_KV_OK) return rc;
    if (got != sizeof(buf)) return S5_KV_ERR_TYPE;
    *out_val = (int32_t)kv_rd32(buf);
    return S5_KV_OK;
}

int s5_kv_set_i32(S5KvHandle h, const char *key, int32_t val) {
    uint8_t buf[4];
    kv_wr32(buf, (uint32_t)val);
    return kv_set_raw(h, key, S5_KV_I32, buf, sizeof(buf));
}

int s5_kv_get_u32(S5KvHandle h, const char *key, uint32_t *out_val) {
    if (!out_val) return S5_KV_ERR_INVAL;
    uint8_t buf[4];
    uint32_t got = 0u;
    int rc = kv_get_raw(h, key, S5_KV_U32, buf, sizeof(buf), &got);
    if (rc != S5_KV_OK) return rc;
    if (got != sizeof(buf)) return S5_KV_ERR_TYPE;
    *out_val = kv_rd32(buf);
    return S5_KV_OK;
}

int s5_kv_set_u32(S5KvHandle h, const char *key, uint32_t val) {
    uint8_t buf[4];
    kv_wr32(buf, val);
    return kv_set_raw(h, key, S5_KV_U32, buf, sizeof(buf));
}

int s5_kv_get_i64(S5KvHandle h, const char *key, int64_t *out_val) {
    if (!out_val) return S5_KV_ERR_INVAL;
    uint8_t buf[8];
    uint32_t got = 0u;
    int rc = kv_get_raw(h, key, S5_KV_I64, buf, sizeof(buf), &got);
    if (rc != S5_KV_OK) return rc;
    if (got != sizeof(buf)) return S5_KV_ERR_TYPE;
    uint64_t lo = (uint64_t)kv_rd32(buf);
    uint64_t hi = (uint64_t)kv_rd32(buf + 4u);
    *out_val = (int64_t)(lo | (hi << 32));
    return S5_KV_OK;
}

int s5_kv_set_i64(S5KvHandle h, const char *key, int64_t val) {
    uint64_t u = (uint64_t)val;
    uint8_t buf[8];
    kv_wr32(buf, (uint32_t)(u & 0xFFFFFFFFu));
    kv_wr32(buf + 4u, (uint32_t)(u >> 32));
    return kv_set_raw(h, key, S5_KV_I64, buf, sizeof(buf));
}

int s5_kv_get_str(S5KvHandle h, const char *key, char *dst, uint32_t cap, uint32_t *out_len) {
    return kv_get_raw(h, key, S5_KV_STR, (uint8_t *)dst, cap, out_len);
}

int s5_kv_set_str(S5KvHandle h, const char *key, const char *str) {
    if (!str) return S5_KV_ERR_INVAL;
    uint32_t len = kv_strlen(str);
    if (len >= S5_KV_MAX_VAL_BYTES) return S5_KV_ERR_INVAL;
    return kv_set_raw(h, key, S5_KV_STR, (const uint8_t *)str, len);
}

int s5_kv_get_blob(S5KvHandle h, const char *key, void *dst, uint32_t cap, uint32_t *out_len) {
    return kv_get_raw(h, key, S5_KV_BLOB, (uint8_t *)dst, cap, out_len);
}

int s5_kv_set_blob(S5KvHandle h, const char *key, const void *src, uint32_t len) {
    if (len > S5_KV_MAX_VAL_BYTES) return S5_KV_ERR_INVAL;
    if (len > 0u && !src) return S5_KV_ERR_INVAL;
    return kv_set_raw(h, key, S5_KV_BLOB, (const uint8_t *)src, len);
}

int s5_kv_exists(S5KvHandle h, const char *key, uint8_t *out_type, uint32_t *out_len) {
    uint32_t klen = 0u;
    if (!kv_valid_key(key, &klen)) return S5_KV_ERR_INVAL;

    kv_lock_acquire();
    if (h < 0 || (uint32_t)h >= S5_KV_MAX_MODS || !s_mods[h].used) {
        kv_lock_release();
        return S5_KV_ERR_PERM;
    }
    int32_t eidx = kv_find_entry_unlocked((uint8_t)h, key, klen);
    if (eidx < 0) {
        kv_lock_release();
        return S5_KV_ERR_NOT_FOUND;
    }
    if (out_type) *out_type = s_entries[eidx].val_type;
    if (out_len) *out_len = s_entries[eidx].val_len;
    kv_lock_release();
    return S5_KV_OK;
}

int s5_kv_del(S5KvHandle h, const char *key) {
    uint32_t klen = 0u;
    if (!kv_valid_key(key, &klen)) return S5_KV_ERR_INVAL;

    kv_lock_acquire();
    if (h < 0 || (uint32_t)h >= S5_KV_MAX_MODS || !s_mods[h].used) {
        kv_lock_release();
        return S5_KV_ERR_PERM;
    }
    int32_t eidx = kv_find_entry_unlocked((uint8_t)h, key, klen);
    int rc = kv_del_entry_unlocked(eidx, 1);
    kv_lock_release();
    return rc;
}

int s5_kv_clear_self(S5KvHandle h) {
    kv_lock_acquire();
    if (h < 0 || (uint32_t)h >= S5_KV_MAX_MODS || !s_mods[h].used) {
        kv_lock_release();
        return S5_KV_ERR_PERM;
    }
    (void)kv_clear_mod_unlocked((int32_t)h, 0, 1);
    kv_lock_release();
    return S5_KV_OK;
}

int s5_kv_flush(void) {
    kv_lock_acquire();
    uint8_t target_slot = (g_kv_state.active_slot == 1u) ? 2u : 1u;
    int rc = kv_flush_single_slot_unlocked(target_slot);
    kv_lock_release();
    return rc;
}
