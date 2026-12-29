/* ============================================================================
 * Luminol Core Hardware Pairing Key Authentication (sdk/src/s5_auth.c)
 *
 * Ultra-lean Stage-1 verifier:
 *   - Uses stock ROM SHA-256 (`s5_fw_sha256 @ 0x068C3385`) — 0 B SHA-256 code!
 *   - Derives 6-char Crockford Base32 key from `eep_adj @ 0x062E0000` (4 KiB)
 *     + rotatable Core KV `"auth.epoch"`.
 *   - Lazy 10,000-round SHA-256 KDF -> `K_auth[32]` (0 ms boot cost).
 *   - Global cross-channel brute-force lockout (3->2s, 5->15s, 8->300s + toast).
 *   - Lock hierarchy: `s_auth_lock` is a strict leaf mutex (never calls KV,
 *     UI toast, s5_net ctrl, or BLE while held).
 * ============================================================================ */

#include "s5_auth.h"
#include "s5_net_abi.h"
#include "s5_kv_abi.h"
#include "s5_ui_abi.h"
#include "s5_sync.h"
#include "s5_sdk.h"

#define S5_AUTH_EEP_ADDR      0x062E0000u
#define S5_AUTH_EEP_LEN       4096u
#define S5_AUTH_KV_EPOCH_KEY  "auth.epoch"
#define S5_AUTH_KDF_ROUNDS    10000u
#define S5_AUTH_HMAC_MAX_MSG  40u
#define S5_AUTH_MAX_CUSTOM    31u

static const char k_b32[33] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

typedef struct {
    uint32_t epoch;
    uint32_t nonce_ctr;
    uint32_t fail_count;
    uint32_t lock_until_ms;
    uint8_t  lock_active;
    uint8_t  eep_ok;
    uint8_t  key_ok;
    uint8_t  kauth_ok;
    uint8_t  nonce_init;
    uint8_t  kdf_step_ok;
    uint8_t  pad[2];
    uint32_t kdf_iter;
    uint32_t kdf_epoch;
    uint8_t  eep_hash[32];
    uint8_t  nonce_chain[16];
    uint8_t  kauth[32];
    uint8_t  kdf_state[32];
    char     key[S5_AUTH_KEY_LEN + 1u];
} S5AuthState;

static S5TaskMutex s_auth_lock = S5_TASK_MUTEX_INIT;
static S5AuthState s_auth;

#ifdef S5_HOST_TEST
static uint8_t  s_test_now_set;
static uint32_t s_test_now_ms;
static uint32_t auth_now_ms(void) {
    uint32_t v = s_test_now_set ? s_test_now_ms : s5_sys_tick_ms();
    return (v != 0u) ? v : 1u;
}
#else
static uint32_t auth_now_ms(void) {
    uint32_t v = s5_sys_tick_ms();
    return (v != 0u) ? v : 1u;
}
#endif

static void auth_put_le32(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)(v & 0xFFu);
    out[1] = (uint8_t)((v >> 8) & 0xFFu);
    out[2] = (uint8_t)((v >> 16) & 0xFFu);
    out[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void auth_copy(uint8_t *dst, const uint8_t *src, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) dst[i] = src[i];
}

void s5_auth_zero(void *p, uint32_t n) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (uint32_t i = 0u; i < n; ++i) b[i] = 0u;
}

static int auth_ct_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    uint8_t d = 0u;
    for (uint32_t i = 0u; i < n; ++i) d |= (uint8_t)(a[i] ^ b[i]);
    return (d == 0u) ? 1 : 0;
}

static void auth_compute_kauth(const char key[S5_AUTH_KEY_LEN], uint8_t out32[32]) {
    static const uint8_t k_dom[16] = {
        'L','U','M','I','N','O','L','-','K','A','U','T','H','1',0,0
    };
    uint8_t init[22];
    auth_copy(init, k_dom, 16u);
    for (uint32_t i = 0u; i < S5_AUTH_KEY_LEN; ++i)
        init[16u + i] = (uint8_t)key[i];
    uint8_t k[32];
    s5_fw_sha256(init, (uint32_t)sizeof(init), k);
    s5_auth_zero(init, (uint32_t)sizeof(init));

    uint8_t step[36];
    for (uint32_t iter = 1u; iter < S5_AUTH_KDF_ROUNDS; ++iter) {
        auth_copy(step, k, 32u);
        auth_put_le32(step + 32u, iter);
        s5_fw_sha256(step, (uint32_t)sizeof(step), k);
    }
    auth_copy(out32, k, 32u);
    s5_auth_zero(step, (uint32_t)sizeof(step));
    s5_auth_zero(k, (uint32_t)sizeof(k));
}

static void auth_ensure_eep_locked(void) {
    if (s_auth.eep_ok) return;
#ifndef S5_HOST_TEST
    s5_fw_sha256((const void *)(uintptr_t)S5_AUTH_EEP_ADDR, S5_AUTH_EEP_LEN, s_auth.eep_hash);
#else
    uint8_t seed[64];
    for (uint32_t i = 0u; i < (uint32_t)sizeof(seed); ++i)
        seed[i] = (uint8_t)(0xA3u + i * 29u);
    s5_fw_sha256(seed, (uint32_t)sizeof(seed), s_auth.eep_hash);
#endif
    s_auth.eep_ok = 1u;
}

static void auth_ensure_key_locked(void) {
    if (s_auth.key_ok) return;
    auth_ensure_eep_locked();
    static const uint8_t k_dom[16] = {
        'L','U','M','I','N','O','L','-','A','U','T','H','-','V','1',0
    };
    uint8_t buf[52];
    auth_copy(buf, k_dom, 16u);
    auth_put_le32(buf + 16u, s_auth.epoch);
    auth_copy(buf + 20u, s_auth.eep_hash, 32u);
    uint8_t root[32];
    s5_fw_sha256(buf, (uint32_t)sizeof(buf), root);
    s5_auth_zero(buf, (uint32_t)sizeof(buf));

    uint32_t v = ((uint32_t)root[0]) |
                 ((uint32_t)root[1] << 8) |
                 ((uint32_t)root[2] << 16) |
                 ((uint32_t)root[3] << 24);
    v &= 0x3FFFFFFFu;
    for (uint32_t i = 0u; i < S5_AUTH_KEY_LEN; ++i)
        s_auth.key[i] = k_b32[(v >> (25u - 5u * i)) & 0x1Fu];
    s_auth.key[S5_AUTH_KEY_LEN] = '\0';
    s5_auth_zero(root, (uint32_t)sizeof(root));
    s_auth.key_ok = 1u;
}

static void auth_ensure_kauth_outside(uint8_t out32[32]) {
    char key_copy[S5_AUTH_KEY_LEN + 1u];
    uint32_t snap_epoch;
    s5_mutex_lock(&s_auth_lock);
    auth_ensure_key_locked();
    if (s_auth.kauth_ok) {
        if (out32) auth_copy(out32, s_auth.kauth, 32u);
        s5_mutex_unlock(&s_auth_lock);
        return;
    }
    for (uint32_t i = 0u; i <= S5_AUTH_KEY_LEN; ++i) key_copy[i] = s_auth.key[i];
    snap_epoch = s_auth.epoch;
    s5_mutex_unlock(&s_auth_lock);

    uint8_t k_tmp[32];
    auth_compute_kauth(key_copy, k_tmp);
    s5_auth_zero(key_copy, (uint32_t)sizeof(key_copy));

    s5_mutex_lock(&s_auth_lock);
    if (s_auth.epoch == snap_epoch && !s_auth.kauth_ok) {
        auth_copy(s_auth.kauth, k_tmp, 32u);
        s_auth.kauth_ok    = 1u;
        s_auth.kdf_step_ok = 0u;
        s_auth.kdf_iter    = 0u;
        s5_auth_zero(s_auth.kdf_state, (uint32_t)sizeof(s_auth.kdf_state));
    }
    s5_mutex_unlock(&s_auth_lock);
    if (out32) auth_copy(out32, k_tmp, 32u);
    s5_auth_zero(k_tmp, (uint32_t)sizeof(k_tmp));
}

static uint32_t auth_check_lockout_locked(uint32_t now_ms, uint32_t *out_retry_sec) {
    if (s_auth.lock_active) {
        int32_t rem = (int32_t)(s_auth.lock_until_ms - now_ms);
        if (rem > 0) {
            if (out_retry_sec) *out_retry_sec = ((uint32_t)rem + 999u) / 1000u;
            return 1u;
        }
        s_auth.lock_active = 0u;
    }
    if (out_retry_sec) *out_retry_sec = 0u;
    return 0u;
}

static int auth_record_fail_locked(uint32_t now_ms, uint32_t *out_retry_sec, int *out_toast) {
    s_auth.fail_count++;
    uint32_t dur_ms = 0u;
    *out_toast = 0;
    if (s_auth.fail_count >= 8u) {
        dur_ms = 300000u;
        *out_toast = 1;
    } else if (s_auth.fail_count >= 5u) {
        dur_ms = 15000u;
    } else if (s_auth.fail_count >= 3u) {
        dur_ms = 2000u;
    }
    if (dur_ms > 0u) {
        s_auth.lock_until_ms = now_ms + dur_ms;
        s_auth.lock_active   = 1u;
        if (out_retry_sec) *out_retry_sec = dur_ms / 1000u;
        return S5_AUTH_ERR_LOCKED;
    }
    if (out_retry_sec) *out_retry_sec = 0u;
    return S5_AUTH_ERR_DENIED;
}

int s5_auth_hmac_sha256(const uint8_t key32[32],
                        const uint8_t *msg, uint32_t msg_len,
                        uint8_t out32[32]) {
    if (!key32 || (!msg && msg_len > 0u) || !out32 || msg_len > S5_AUTH_HMAC_MAX_MSG)
        return S5_AUTH_ERR_INVAL;
    uint8_t buf[64u + S5_AUTH_HMAC_MAX_MSG];
    for (uint32_t i = 0u; i < 64u; ++i)
        buf[i] = (uint8_t)(((i < 32u) ? key32[i] : 0u) ^ 0x36u);
    if (msg_len > 0u) auth_copy(buf + 64u, msg, msg_len);
    uint8_t inner[32];
    s5_fw_sha256(buf, 64u + msg_len, inner);

    for (uint32_t i = 0u; i < 64u; ++i)
        buf[i] = (uint8_t)(((i < 32u) ? key32[i] : 0u) ^ 0x5Cu);
    auth_copy(buf + 64u, inner, 32u);
    s5_fw_sha256(buf, 96u, out32);

    s5_auth_zero(inner, (uint32_t)sizeof(inner));
    s5_auth_zero(buf, (uint32_t)sizeof(buf));
    return S5_AUTH_OK;
}

void s5_auth_init(void) {
    s5_mutex_init(&s_auth_lock);
    s5_auth_zero(&s_auth, (uint32_t)sizeof(s_auth));
    __atomic_store_n(&s_auth.epoch, 0u, __ATOMIC_RELEASE);
}

void s5_auth_load_kv(void) {
    uint32_t ep = 0u;
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    if (kv != S5_KV_INVALID_HANDLE)
        (void)s5_kv_get_u32(kv, S5_AUTH_KV_EPOCH_KEY, &ep);
    s5_mutex_lock(&s_auth_lock);
    if (ep != s_auth.epoch) {
        __atomic_store_n(&s_auth.epoch, ep, __ATOMIC_RELEASE);
        s_auth.key_ok      = 0u;
        s_auth.kauth_ok    = 0u;
        s_auth.kdf_step_ok = 0u;
        s_auth.kdf_iter    = 0u;
        s5_auth_zero(s_auth.kauth, (uint32_t)sizeof(s_auth.kauth));
        s5_auth_zero(s_auth.kdf_state, (uint32_t)sizeof(s_auth.kdf_state));
    }
    s5_mutex_unlock(&s_auth_lock);
}

void s5_auth_prewarm(void) {
    auth_ensure_kauth_outside(0);
}

/* Incremental KDF prewarm: computes up to `max_rounds` SHA-256 iterations per call.
 * Returns 1 when K_auth is fully derived, 0 when more slices are needed. */
int s5_auth_prewarm_step(uint32_t max_rounds) {
    if (max_rounds == 0u) max_rounds = 1u;
    uint8_t k[32];
    uint32_t iter = 0u, snap_epoch = 0u;
    char key_copy[S5_AUTH_KEY_LEN + 1u];
    int need_init = 0;

    s5_mutex_lock(&s_auth_lock);
    auth_ensure_key_locked();
    if (s_auth.kauth_ok) {
        s5_mutex_unlock(&s_auth_lock);
        return 1;
    }
    snap_epoch = s_auth.epoch;
    if (!s_auth.kdf_step_ok || s_auth.kdf_epoch != snap_epoch) {
        for (uint32_t i = 0u; i <= S5_AUTH_KEY_LEN; ++i) key_copy[i] = s_auth.key[i];
        need_init = 1;
    } else {
        auth_copy(k, s_auth.kdf_state, 32u);
        iter = s_auth.kdf_iter;
    }
    s5_mutex_unlock(&s_auth_lock);

    if (need_init) {
        static const uint8_t k_dom[16] = {
            'L','U','M','I','N','O','L','-','K','A','U','T','H','1',0,0
        };
        uint8_t init[22];
        auth_copy(init, k_dom, 16u);
        for (uint32_t i = 0u; i < S5_AUTH_KEY_LEN; ++i)
            init[16u + i] = (uint8_t)key_copy[i];
        s5_fw_sha256(init, (uint32_t)sizeof(init), k);
        s5_auth_zero(init, (uint32_t)sizeof(init));
        s5_auth_zero(key_copy, (uint32_t)sizeof(key_copy));
        iter = 1u;
    }

    uint32_t end = iter + max_rounds;
    if (end > S5_AUTH_KDF_ROUNDS || end < iter) end = S5_AUTH_KDF_ROUNDS;
    uint8_t step[36];
    for (; iter < end; ++iter) {
        auth_copy(step, k, 32u);
        auth_put_le32(step + 32u, iter);
        s5_fw_sha256(step, (uint32_t)sizeof(step), k);
    }
    s5_auth_zero(step, (uint32_t)sizeof(step));

    int done = (iter >= S5_AUTH_KDF_ROUNDS) ? 1 : 0;
    s5_mutex_lock(&s_auth_lock);
    if (s_auth.epoch == snap_epoch && !s_auth.kauth_ok) {
        if (done) {
            auth_copy(s_auth.kauth, k, 32u);
            s_auth.kauth_ok    = 1u;
            s_auth.kdf_step_ok = 0u;
            s_auth.kdf_iter    = 0u;
            s5_auth_zero(s_auth.kdf_state, (uint32_t)sizeof(s_auth.kdf_state));
        } else {
            auth_copy(s_auth.kdf_state, k, 32u);
            s_auth.kdf_step_ok = 1u;
            s_auth.kdf_epoch   = snap_epoch;
            s_auth.kdf_iter    = iter;
        }
    }
    int is_done = s_auth.kauth_ok ? 1 : 0;
    s5_mutex_unlock(&s_auth_lock);
    s5_auth_zero(k, (uint32_t)sizeof(k));
    return is_done;
}

void s5_auth_get_key(char out[S5_AUTH_KEY_LEN + 1u]) {
    if (!out) return;
    s5_mutex_lock(&s_auth_lock);
    auth_ensure_key_locked();
    for (uint32_t i = 0u; i <= S5_AUTH_KEY_LEN; ++i) out[i] = s_auth.key[i];
    s5_mutex_unlock(&s_auth_lock);
}

uint32_t s5_auth_get_epoch(void) {
    return __atomic_load_n(&s_auth.epoch, __ATOMIC_ACQUIRE);
}

static volatile uint32_t s_auth_rotating = 0u;

int s5_auth_rotate_epoch(char out_new_key[S5_AUTH_KEY_LEN + 1u]) {
    if (__sync_lock_test_and_set(&s_auth_rotating, 1u) != 0u)
        return S5_AUTH_ERR_PERSIST;

    uint32_t old_ep, new_ep;
    s5_mutex_lock(&s_auth_lock);
    old_ep = s_auth.epoch;
    new_ep = old_ep + 1u;
    if (new_ep == 0u) new_ep = 1u; /* Never wrap back to factory-default epoch 0 */
    s5_mutex_unlock(&s_auth_lock);

    /* Persist new epoch BEFORE mutating RAM state or revoking active sessions,
     * so SD-card removal / full / write-protect never leaves RAM & NAND split-brained. */
    S5KvHandle kv = s5_kv_open_internal(S5_KV_SYS_MOD_NAME, 1u);
    s5_kv_auto_flush_pause();
    int set_rc = (kv != S5_KV_INVALID_HANDLE)
        ? s5_kv_set_u32(kv, S5_AUTH_KV_EPOCH_KEY, new_ep) : S5_KV_ERR_PERM;
    s5_kv_auto_flush_resume();
    if (set_rc != S5_KV_OK) {
        __atomic_store_n(&s_auth_rotating, 0u, __ATOMIC_RELEASE);
        return S5_AUTH_ERR_PERSIST;
    }
    if (s5_kv_flush() != S5_KV_OK) {
        s5_kv_auto_flush_pause();
        (void)s5_kv_set_u32(kv, S5_AUTH_KV_EPOCH_KEY, old_ep);
        s5_kv_auto_flush_resume();
        __atomic_store_n(&s_auth_rotating, 0u, __ATOMIC_RELEASE);
        return S5_AUTH_ERR_PERSIST;
    }

    s5_mutex_lock(&s_auth_lock);
    __atomic_store_n(&s_auth.epoch, new_ep, __ATOMIC_RELEASE);
    s_auth.key_ok        = 0u;
    s_auth.kauth_ok      = 0u;
    s_auth.kdf_step_ok   = 0u;
    s_auth.kdf_iter      = 0u;
    s_auth.fail_count    = 0u;
    s_auth.lock_active   = 0u;
    s_auth.lock_until_ms = 0u;
    s5_auth_zero(s_auth.kauth, (uint32_t)sizeof(s_auth.kauth));
    s5_auth_zero(s_auth.kdf_state, (uint32_t)sizeof(s_auth.kdf_state));
    auth_ensure_key_locked();
    if (out_new_key) {
        for (uint32_t i = 0u; i <= S5_AUTH_KEY_LEN; ++i) out_new_key[i] = s_auth.key[i];
    }
    s5_mutex_unlock(&s_auth_lock);
    __atomic_store_n(&s_auth_rotating, 0u, __ATOMIC_RELEASE);
    return S5_AUTH_OK;
}

void s5_auth_gen_nonce(uint8_t out16[S5_AUTH_NONCE_LEN]) {
    if (!out16) return;
    static const uint8_t k_dom[12] = {
        'L','A','T','H','-','N','O','N','C','E','1',0
    };
    uint8_t ent[32];
    (void)s5_net_get_entropy(ent);
    uint32_t tick = auth_now_ms();

    uint8_t mix[68];
    auth_copy(mix, k_dom, 12u);
    auth_copy(mix + 12u, ent, 32u);
    auth_put_le32(mix + 44u, tick);
    s5_auth_zero(ent, (uint32_t)sizeof(ent));

    uint8_t dig[32];
    s5_mutex_lock(&s_auth_lock);
    if (!s_auth.nonce_init) {
        auth_ensure_eep_locked();
        auth_copy(s_auth.nonce_chain, s_auth.eep_hash, 16u);
        s_auth.nonce_init = 1u;
    }
    uint32_t ctr = ++s_auth.nonce_ctr;
    auth_put_le32(mix + 48u, ctr);
    auth_copy(mix + 52u, s_auth.nonce_chain, 16u);
    s5_fw_sha256(mix, (uint32_t)sizeof(mix), dig);
    auth_copy(s_auth.nonce_chain, dig + 16u, 16u);
    s5_mutex_unlock(&s_auth_lock);

    auth_copy(out16, dig, S5_AUTH_NONCE_LEN);
    s5_auth_zero(dig, (uint32_t)sizeof(dig));
    s5_auth_zero(mix, (uint32_t)sizeof(mix));
}

int s5_auth_verify(uint8_t xport_id,
                   const uint8_t server_nonce[S5_AUTH_NONCE_LEN],
                   const uint8_t client_nonce[S5_AUTH_NONCE_LEN],
                   const uint8_t proof[S5_AUTH_PROOF_LEN],
                   uint32_t *out_retry_sec) {
    if (!server_nonce || !client_nonce || !proof) return S5_AUTH_ERR_INVAL;
    if (out_retry_sec) *out_retry_sec = 0u;

    uint32_t now_ms = auth_now_ms();
    s5_mutex_lock(&s_auth_lock);
    if (auth_check_lockout_locked(now_ms, out_retry_sec)) {
        s5_mutex_unlock(&s_auth_lock);
        return S5_AUTH_ERR_LOCKED;
    }
    s5_mutex_unlock(&s_auth_lock);

    uint8_t k_copy[32];
    auth_ensure_kauth_outside(k_copy);

    static const uint8_t k_pfx[7] = { 'L','A','T','H','V','1',0 };
    uint8_t msg[40];
    auth_copy(msg, k_pfx, 7u);
    msg[7] = xport_id;
    auth_copy(msg + 8u, server_nonce, S5_AUTH_NONCE_LEN);
    auth_copy(msg + 24u, client_nonce, S5_AUTH_NONCE_LEN);

    /* Safe to alias key32 == out32: s5_auth_hmac_sha256 reads key32 before writing out32. */
    (void)s5_auth_hmac_sha256(k_copy, msg, (uint32_t)sizeof(msg), k_copy);
    int ok = auth_ct_eq(k_copy, proof, 32u);
    s5_auth_zero(k_copy, (uint32_t)sizeof(k_copy));

    int do_toast = 0;
    int rc = S5_AUTH_OK;
    s5_mutex_lock(&s_auth_lock);
    now_ms = auth_now_ms();
    if (auth_check_lockout_locked(now_ms, out_retry_sec)) {
        rc = S5_AUTH_ERR_LOCKED;
    } else if (ok) {
        s_auth.fail_count  = 0u;
        s_auth.lock_active = 0u;
        rc = S5_AUTH_OK;
    } else {
        rc = auth_record_fail_locked(now_ms, out_retry_sec, &do_toast);
    }
    s5_mutex_unlock(&s_auth_lock);

    if (do_toast)
        s5_ui_toast("CORE.net.auth_warn", 4000u);
    return rc;
}

static char auth_norm_char(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - ('a' - 'A'));
    if (c == 'O') return '0';
    if (c == 'I' || c == 'L') return '1';
    return c;
}

int s5_auth_verify_secret(const char *input, uint32_t len,
                          const char *custom_secret,
                          uint32_t *out_retry_sec) {
    if (!input) return S5_AUTH_ERR_INVAL;
    if (out_retry_sec) *out_retry_sec = 0u;

    uint32_t now_ms = auth_now_ms();
    int use_custom = (custom_secret && custom_secret[0] != '\0') ? 1 : 0;
    uint8_t norm[S5_AUTH_MAX_CUSTOM + 1u];
    uint8_t exp[S5_AUTH_MAX_CUSTOM + 1u];
    s5_auth_zero(norm, (uint32_t)sizeof(norm));
    s5_auth_zero(exp, (uint32_t)sizeof(exp));

    uint32_t n = 0u, exp_len = 0u;
    if (use_custom) {
        uint32_t cpy = (len < (uint32_t)sizeof(norm)) ? len : (uint32_t)sizeof(norm);
        if (cpy > 0u) auth_copy(norm, (const uint8_t *)input, cpy);
        n = len;
        while (custom_secret[exp_len] && exp_len < S5_AUTH_MAX_CUSTOM) {
            exp[exp_len] = (uint8_t)custom_secret[exp_len];
            exp_len++;
        }
    } else {
        for (uint32_t i = 0u; i < len; ++i) {
            char c = input[i];
            if (c == ' ' || c == '-' || c == '\t') continue;
            if (n < S5_AUTH_KEY_LEN) norm[n] = (uint8_t)auth_norm_char(c);
            n++;
        }
    }

    int do_toast = 0;
    int rc = S5_AUTH_ERR_DENIED;
    s5_mutex_lock(&s_auth_lock);
    if (auth_check_lockout_locked(now_ms, out_retry_sec)) {
        s5_mutex_unlock(&s_auth_lock);
        s5_auth_zero(norm, (uint32_t)sizeof(norm));
        s5_auth_zero(exp, (uint32_t)sizeof(exp));
        return S5_AUTH_ERR_LOCKED;
    }
    int ok = 0;
    if (use_custom) {
        ok = (auth_ct_eq(norm, exp, (uint32_t)sizeof(exp)) && n == exp_len && exp_len > 0u) ? 1 : 0;
    } else {
        auth_ensure_key_locked();
        ok = (auth_ct_eq(norm, (const uint8_t *)s_auth.key, S5_AUTH_KEY_LEN) && n == S5_AUTH_KEY_LEN) ? 1 : 0;
    }
    if (ok) {
        s_auth.fail_count  = 0u;
        s_auth.lock_active = 0u;
        rc = S5_AUTH_OK;
    } else {
        rc = auth_record_fail_locked(now_ms, out_retry_sec, &do_toast);
    }
    s5_mutex_unlock(&s_auth_lock);

    s5_auth_zero(norm, (uint32_t)sizeof(norm));
    s5_auth_zero(exp, (uint32_t)sizeof(exp));
    if (do_toast)
        s5_ui_toast("CORE.net.auth_warn", 4000u);
    return rc;
}

int s5_auth_verify_plain_key(const char *input, uint32_t len, uint32_t *out_retry_sec) {
    return s5_auth_verify_secret(input, len, 0, out_retry_sec);
}

#ifdef S5_HOST_TEST
void s5_auth_test_reset(void) {
    s_test_now_set = 0u;
    s_test_now_ms  = 0u;
    s5_auth_init();
}

void s5_auth_test_set_now_ms(uint32_t now_ms) {
    s_test_now_set = 1u;
    s_test_now_ms  = now_ms;
}

void s5_auth_test_derive_kauth(const char key[S5_AUTH_KEY_LEN], uint8_t out32[32]) {
    auth_compute_kauth(key, out32);
}
#endif
