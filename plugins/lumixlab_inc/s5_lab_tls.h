#ifndef S5_LAB_TLS_H
#define S5_LAB_TLS_H

/* ============================================================================
 * s5_lab_tls.h — Zero-Heap, Zero-FPU TLS 1.2 Server for LUMIX Lab Route C
 *
 * Cipher Suite : TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256 (0xCCA9, RFC 7905)
 * Key Exchange : X25519 (named_curve 0x001D, RFC 7748)
 * Auth / Cert  : Self-signed ECDSA P-256 X.509 v3 (SAN IP:192.168.54.1),
 *                signed with ecdsa_secp256r1_sha256 (0x0403) via 256-bit Mont
 * Compatibility: Android Conscrypt/OkHttp (API 24+), iOS NSURLSession,
 *                OpenSSL 1.1/3.x, Python ssl, curl
 *
 * Stack Discipline: All multi-limb crypto & record scratch buffers live in
 * `LabTlsCtx` / `LabTlsConn` (single-threaded uiTSK) so every function stays
 * well below Luminol Gate 3's 1024 B stack limit.
 * ============================================================================ */

#include <stdint.h>
#include "s5_net_abi.h"
#include "s5_lab_cert.h"

#define LAB_TLS_RX_RAW_CAP   5120u  /* >= 5 + 4608 + 16 B */
#define LAB_TLS_TX_RAW_CAP   4096u  /* Exact 1:1 fit into 1 s5_net 4096 B IPC frame */
#define LAB_TLS_MAX_PT_TX    3840u  /* 3840 + 5 hdr + 16 tag = 3861 B <= 4096 B */
#define LAB_TLS_MAX_PT_DMA   16384u /* RFC 5246 max TLS 1.2 record plaintext for Plan B SEND_PHYS */

#define LAB_TLS_REC_CCS      20u
#define LAB_TLS_REC_ALERT    21u
#define LAB_TLS_REC_HS       22u
#define LAB_TLS_REC_APP      23u

#define LAB_TLS_ST_CLOSED       0u
#define LAB_TLS_ST_WAIT_CH      1u  /* Waiting for ClientHello */
#define LAB_TLS_ST_SEND_SH      2u  /* Flushing full ServerHello..ServerHelloDone */
#define LAB_TLS_ST_WAIT_CKE     3u  /* Waiting for ClientKeyExchange */
#define LAB_TLS_ST_WAIT_CCS     4u  /* Waiting for ChangeCipherSpec */
#define LAB_TLS_ST_WAIT_FIN     5u  /* Waiting for encrypted client Finished */
#define LAB_TLS_ST_SEND_FIN     6u  /* Flushing server CCS + Finished */
#define LAB_TLS_ST_APP          7u  /* Established: Application Data */
#define LAB_TLS_ST_SEND_RES_FIN 8u  /* Flushing resumed ServerHello + CCS + Finished */

#define LAB_TLS_SID_LEN         32u
#define LAB_TLS_SESS_CACHE_N    16u

#if defined(__GNUC__) && !defined(__clang__)
#define LTLS_HOT_O2 __attribute__((optimize("O2")))
#else
#define LTLS_HOT_O2
#endif

/* ========================= Portable SHA-256 ============================== */

typedef struct {
    uint32_t h[8];
    uint32_t total_lo;
    uint32_t total_hi;
    uint8_t  buf[64];
    uint32_t buf_len;
} LabSha256;

static inline uint32_t ltls_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}
static inline uint32_t ltls_rotl32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32u - n));
}
static inline uint16_t ltls_rd16be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline uint32_t ltls_rd24be(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}
static inline uint32_t ltls_rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint32_t ltls_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void ltls_wr16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)(v & 0xFFu);
}
static inline void ltls_wr24be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 16) & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)(v & 0xFFu);
}
static inline void ltls_wr32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu); p[3] = (uint8_t)(v & 0xFFu);
}
static inline void ltls_wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu); p[3] = (uint8_t)(v >> 24);
}
static inline void ltls_wr64be(uint8_t *p, uint64_t v) {
    ltls_wr32be(p, (uint32_t)(v >> 32));
    ltls_wr32be(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static void ltls_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)dst;
        const uint32_t *sw = (const uint32_t *)src;
        uint32_t words = n >> 2;
        for (uint32_t w = 0u; w < words; ++w) dw[w] = sw[w];
        uint32_t done = words << 2;
        d += done; s += done; n -= done;
    }
    while (n--) *d++ = *s++;
}
static void ltls_memmove(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
}
static void ltls_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

static const uint32_t k_ltls_sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

/* Shared single-threaded crypto scratch (keeps every stack frame < 256 B!) */
typedef struct {
    uint32_t sha_w[64];
    int64_t  x_a[16], x_b[16], x_c[16], x_d[16], x_e[16], x_f[16], x_x[16];
    int64_t  x_t[32];
    uint32_t ec_t[10];
    uint32_t ec_tmp[16][8]; /* Shared scratch registers for NIST P-256 ECDSA */
    uint8_t  hs_buf[1600];  /* Builds ServerHello + Certificate + ServerKeyExchange + SHD */
} LabTlsScratch;

typedef struct {
    uint8_t  valid;
    uint8_t  ems;
    uint8_t  pad[2];
    uint8_t  sid[LAB_TLS_SID_LEN];
    uint8_t  master_sec[48];
} LabTlsSessEntry;

static LabTlsScratch   s_ltls_sc;
static LabTlsSessEntry s_ltls_sess[LAB_TLS_SESS_CACHE_N];
static uint32_t        s_ltls_sess_wr = 0u;
static uint8_t         s_ltls_ecdh_valid = 0u;
static uint32_t        s_ltls_ecdh_ts_ms = 0u;
static uint8_t         s_ltls_ecdh_priv[32];
static uint8_t         s_ltls_ecdh_pub[32];

static void lab_tls_sess_cache_clear(void) {
    ltls_memset(s_ltls_sess, 0u, (uint32_t)sizeof(s_ltls_sess));
    s_ltls_sess_wr    = 0u;
    s_ltls_ecdh_valid = 0u;
    s_ltls_ecdh_ts_ms = 0u;
    ltls_memset(s_ltls_ecdh_priv, 0u, 32u);
    ltls_memset(s_ltls_ecdh_pub,  0u, 32u);
}

static int lab_tls_sess_find(const uint8_t *sid, uint32_t sid_len, uint8_t ems, uint8_t out_ms[48]) {
    if (!sid || sid_len != LAB_TLS_SID_LEN) return 0;
    for (uint32_t i = 0u; i < LAB_TLS_SESS_CACHE_N; ++i) {
        if (!s_ltls_sess[i].valid || s_ltls_sess[i].ems != ems) continue;
        uint8_t diff = 0u;
        for (uint32_t k = 0u; k < LAB_TLS_SID_LEN; ++k)
            diff |= (uint8_t)(s_ltls_sess[i].sid[k] ^ sid[k]);
        if (diff == 0u) {
            ltls_memcpy(out_ms, s_ltls_sess[i].master_sec, 48u);
            return 1;
        }
    }
    return 0;
}

static void lab_tls_sess_store(const uint8_t sid[LAB_TLS_SID_LEN], uint8_t ems, const uint8_t ms[48]) {
    for (uint32_t i = 0u; i < LAB_TLS_SESS_CACHE_N; ++i) {
        if (!s_ltls_sess[i].valid) continue;
        uint8_t diff = 0u;
        for (uint32_t k = 0u; k < LAB_TLS_SID_LEN; ++k)
            diff |= (uint8_t)(s_ltls_sess[i].sid[k] ^ sid[k]);
        if (diff == 0u) {
            s_ltls_sess[i].ems = ems;
            ltls_memcpy(s_ltls_sess[i].master_sec, ms, 48u);
            return;
        }
    }
    uint32_t slot = s_ltls_sess_wr++ % LAB_TLS_SESS_CACHE_N;
    s_ltls_sess[slot].valid = 1u;
    s_ltls_sess[slot].ems   = ems;
    ltls_memcpy(s_ltls_sess[slot].sid, sid, LAB_TLS_SID_LEN);
    ltls_memcpy(s_ltls_sess[slot].master_sec, ms, 48u);
}

static void ltls_sha256_compress(LabSha256 *c, const uint8_t blk[64]) {
    uint32_t *w = s_ltls_sc.sha_w;
    for (uint32_t i = 0u; i < 16u; ++i) w[i] = ltls_rd32be(blk + i * 4u);
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = ltls_rotr32(w[i - 15u], 7u) ^ ltls_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = ltls_rotr32(w[i - 2u], 17u) ^ ltls_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t S1 = ltls_rotr32(e, 6u) ^ ltls_rotr32(e, 11u) ^ ltls_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k_ltls_sha256_k[i] + w[i];
        uint32_t S0 = ltls_rotr32(a, 2u) ^ ltls_rotr32(a, 13u) ^ ltls_rotr32(a, 22u);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g;  c->h[7] += h;
}

static void ltls_sha256_init(LabSha256 *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total_lo = 0u; c->total_hi = 0u; c->buf_len = 0u;
}

static void ltls_sha256_update(LabSha256 *c, const uint8_t *data, uint32_t len) {
    uint32_t prev = c->total_lo;
    c->total_lo += len;
    if (c->total_lo < prev) c->total_hi++;
    while (len > 0u) {
        if (c->buf_len == 0u && len >= 64u) {
            ltls_sha256_compress(c, data);
            data += 64u; len -= 64u;
        } else {
            uint32_t take = 64u - c->buf_len;
            if (take > len) take = len;
            ltls_memcpy(c->buf + c->buf_len, data, take);
            c->buf_len += take;
            data += take; len -= take;
            if (c->buf_len == 64u) {
                ltls_sha256_compress(c, c->buf);
                c->buf_len = 0u;
            }
        }
    }
}

static void ltls_sha256_final(const LabSha256 *orig, uint8_t out[32]) {
    LabSha256 c = *orig;
    uint64_t bits = (((uint64_t)c.total_hi << 32) | c.total_lo) << 3;
    uint8_t pad = 0x80u;
    ltls_sha256_update(&c, &pad, 1u);
    uint8_t zero = 0u;
    while (c.buf_len != 56u) ltls_sha256_update(&c, &zero, 1u);
    uint8_t lb[8];
    ltls_wr64be(lb, bits);
    ltls_sha256_update(&c, lb, 8u);
    for (uint32_t i = 0u; i < 8u; ++i) ltls_wr32be(out + i * 4u, c.h[i]);
}

static void ltls_hmac_sha256(const uint8_t *key, uint32_t klen,
                             const uint8_t *m1, uint32_t m1len,
                             const uint8_t *m2, uint32_t m2len,
                             uint8_t out[32]) {
    uint8_t kb[64];
    ltls_memset(kb, 0u, 64u);
    if (klen > 64u) {
        LabSha256 tk; ltls_sha256_init(&tk); ltls_sha256_update(&tk, key, klen); ltls_sha256_final(&tk, kb);
    } else {
        ltls_memcpy(kb, key, klen);
    }
    uint8_t pad[64];
    for (uint32_t i = 0u; i < 64u; ++i) pad[i] = (uint8_t)(kb[i] ^ 0x36u);
    LabSha256 c;
    ltls_sha256_init(&c);
    ltls_sha256_update(&c, pad, 64u);
    if (m1len) ltls_sha256_update(&c, m1, m1len);
    if (m2len) ltls_sha256_update(&c, m2, m2len);
    uint8_t inner[32];
    ltls_sha256_final(&c, inner);

    for (uint32_t i = 0u; i < 64u; ++i) pad[i] = (uint8_t)(kb[i] ^ 0x5Cu);
    ltls_sha256_init(&c);
    ltls_sha256_update(&c, pad, 64u);
    ltls_sha256_update(&c, inner, 32u);
    ltls_sha256_final(&c, out);
}

/* TLS 1.2 PRF_SHA256(secret, label, seed) -> out[out_len] */
static void ltls_prf_sha256(const uint8_t *sec, uint32_t slen,
                            const char *label,
                            const uint8_t *seed, uint32_t seed_len,
                            uint8_t *out, uint32_t out_len) {
    uint8_t lseed[96];
    uint32_t llen = 0u;
    while (label[llen] && llen < 32u) { lseed[llen] = (uint8_t)label[llen]; llen++; }
    if (llen + seed_len > sizeof(lseed)) return;
    ltls_memcpy(lseed + llen, seed, seed_len);
    uint32_t tot = llen + seed_len;

    uint8_t A[32];
    ltls_hmac_sha256(sec, slen, lseed, tot, 0, 0u, A); /* A(1) = HMAC(sec, label+seed) */
    uint32_t pos = 0u;
    while (pos < out_len) {
        uint8_t blk[32];
        ltls_hmac_sha256(sec, slen, A, 32u, lseed, tot, blk);
        uint32_t take = out_len - pos;
        if (take > 32u) take = 32u;
        ltls_memcpy(out + pos, blk, take);
        pos += take;
        if (pos < out_len) {
            uint8_t Anext[32];
            ltls_hmac_sha256(sec, slen, A, 32u, 0, 0u, Anext);
            ltls_memcpy(A, Anext, 32u);
        }
    }
}

/* ====================== ChaCha20-Poly1305 (RFC 8439/7905) ================ */

#define LTLS_QR(a, b, c, d) do { \
    a += b; d ^= a; d = ltls_rotl32(d, 16u); \
    c += d; b ^= c; b = ltls_rotl32(b, 12u); \
    a += b; d ^= a; d = ltls_rotl32(d, 8u);  \
    c += d; b ^= c; b = ltls_rotl32(b, 7u);  \
} while (0)

static void ltls_chacha20_block(const uint8_t key[32], uint32_t ctr, const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t st[16], x[16];
    st[0] = 0x61707865u; st[1] = 0x3320646eu; st[2] = 0x79622d32u; st[3] = 0x6b206574u;
    for (uint32_t i = 0u; i < 8u; ++i) st[4u + i] = ltls_rd32le(key + i * 4u);
    st[12] = ctr;
    st[13] = ltls_rd32le(nonce + 0u);
    st[14] = ltls_rd32le(nonce + 4u);
    st[15] = ltls_rd32le(nonce + 8u);
    for (uint32_t i = 0u; i < 16u; ++i) x[i] = st[i];
    for (uint32_t r = 0u; r < 10u; ++r) {
        LTLS_QR(x[0], x[4], x[8],  x[12]);
        LTLS_QR(x[1], x[5], x[9],  x[13]);
        LTLS_QR(x[2], x[6], x[10], x[14]);
        LTLS_QR(x[3], x[7], x[11], x[15]);
        LTLS_QR(x[0], x[5], x[10], x[15]);
        LTLS_QR(x[1], x[6], x[11], x[12]);
        LTLS_QR(x[2], x[7], x[8],  x[13]);
        LTLS_QR(x[3], x[4], x[9],  x[14]);
    }
    for (uint32_t i = 0u; i < 16u; ++i) ltls_wr32le(out + i * 4u, x[i] + st[i]);
}

static void ltls_chacha20_xor(const uint8_t key[32], uint32_t ctr, const uint8_t nonce[12],
                              const uint8_t *in, uint8_t *out, uint32_t len) {
    uint32_t st[16];
    st[0] = 0x61707865u; st[1] = 0x3320646eu; st[2] = 0x79622d32u; st[3] = 0x6b206574u;
    for (uint32_t i = 0u; i < 8u; ++i) st[4u + i] = ltls_rd32le(key + i * 4u);
    st[12] = ctr;
    st[13] = ltls_rd32le(nonce + 0u);
    st[14] = ltls_rd32le(nonce + 4u);
    st[15] = ltls_rd32le(nonce + 8u);

    uint32_t off = 0u;
    while (off < len) {
        uint32_t x[16];
        for (uint32_t i = 0u; i < 16u; ++i) x[i] = st[i];
        for (uint32_t r = 0u; r < 10u; ++r) {
            LTLS_QR(x[0], x[4], x[8],  x[12]);
            LTLS_QR(x[1], x[5], x[9],  x[13]);
            LTLS_QR(x[2], x[6], x[10], x[14]);
            LTLS_QR(x[3], x[7], x[11], x[15]);
            LTLS_QR(x[0], x[5], x[10], x[15]);
            LTLS_QR(x[1], x[6], x[11], x[12]);
            LTLS_QR(x[2], x[7], x[8],  x[13]);
            LTLS_QR(x[3], x[4], x[9],  x[14]);
        }
        uint32_t rem = len - off;
        if (rem >= 64u) {
            const uint8_t *ip = in + off;
            uint8_t *op = out + off;
            for (uint32_t i = 0u; i < 16u; ++i)
                ltls_wr32le(op + i * 4u, ltls_rd32le(ip + i * 4u) ^ (x[i] + st[i]));
            off += 64u;
        } else {
            uint8_t ks[64];
            for (uint32_t i = 0u; i < 16u; ++i) ltls_wr32le(ks + i * 4u, x[i] + st[i]);
            for (uint32_t i = 0u; i < rem; ++i) out[off + i] = (uint8_t)(in[off + i] ^ ks[i]);
            off += rem;
        }
        st[12]++;
    }
}

typedef struct {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
    uint8_t  buf[16];
    uint32_t buf_len;
} LabPoly1305;

static void ltls_poly_init(LabPoly1305 *st, const uint8_t key[32]) {
    uint32_t t0 = ltls_rd32le(key + 0u)  & 0x0fffffffu;
    uint32_t t1 = ltls_rd32le(key + 4u)  & 0x0ffffffcu;
    uint32_t t2 = ltls_rd32le(key + 8u)  & 0x0ffffffcu;
    uint32_t t3 = ltls_rd32le(key + 12u) & 0x0ffffffcu;
    st->r[0] = t0 & 0x3ffffffu;
    st->r[1] = ((t0 >> 26) | (t1 << 6)) & 0x3ffffffu;
    st->r[2] = ((t1 >> 20) | (t2 << 12)) & 0x3ffffffu;
    st->r[3] = ((t2 >> 14) | (t3 << 18)) & 0x3ffffffu;
    st->r[4] = (t3 >> 8);
    st->h[0] = st->h[1] = st->h[2] = st->h[3] = st->h[4] = 0u;
    st->pad[0] = ltls_rd32le(key + 16u);
    st->pad[1] = ltls_rd32le(key + 20u);
    st->pad[2] = ltls_rd32le(key + 24u);
    st->pad[3] = ltls_rd32le(key + 28u);
    st->buf_len = 0u;
}

static void ltls_poly_block(LabPoly1305 *st, const uint8_t m[16], uint32_t hibit) {
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
    uint32_t t0 = ltls_rd32le(m + 0u), t1 = ltls_rd32le(m + 4u);
    uint32_t t2 = ltls_rd32le(m + 8u), t3 = ltls_rd32le(m + 12u);
    uint32_t h0 = st->h[0] + (t0 & 0x3ffffffu);
    uint32_t h1 = st->h[1] + (((t0 >> 26) | (t1 << 6)) & 0x3ffffffu);
    uint32_t h2 = st->h[2] + (((t1 >> 20) | (t2 << 12)) & 0x3ffffffu);
    uint32_t h3 = st->h[3] + (((t2 >> 14) | (t3 << 18)) & 0x3ffffffu);
    uint32_t h4 = st->h[4] + ((t3 >> 8) | hibit);

    uint64_t d0 = (uint64_t)h0*r0 + (uint64_t)h1*s4 + (uint64_t)h2*s3 + (uint64_t)h3*s2 + (uint64_t)h4*s1;
    uint64_t d1 = (uint64_t)h0*r1 + (uint64_t)h1*r0 + (uint64_t)h2*s4 + (uint64_t)h3*s3 + (uint64_t)h4*s2;
    uint64_t d2 = (uint64_t)h0*r2 + (uint64_t)h1*r1 + (uint64_t)h2*r0 + (uint64_t)h3*s4 + (uint64_t)h4*s3;
    uint64_t d3 = (uint64_t)h0*r3 + (uint64_t)h1*r2 + (uint64_t)h2*r1 + (uint64_t)h3*r0 + (uint64_t)h4*s4;
    uint64_t d4 = (uint64_t)h0*r4 + (uint64_t)h1*r3 + (uint64_t)h2*r2 + (uint64_t)h3*r1 + (uint64_t)h4*r0;

    uint32_t c;
    c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffffu;
    d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffffu;
    d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffffu;
    d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffffu;
    d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffffu;
    h0 += c * 5u; c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;
    st->h[0] = h0; st->h[1] = h1; st->h[2] = h2; st->h[3] = h3; st->h[4] = h4;
}

static void ltls_poly_update(LabPoly1305 *st, const uint8_t *m, uint32_t len) {
    if (st->buf_len > 0u && len > 0u) {
        uint32_t take = 16u - st->buf_len;
        if (take > len) take = len;
        ltls_memcpy(st->buf + st->buf_len, m, take);
        st->buf_len += take; m += take; len -= take;
        if (st->buf_len == 16u) {
            ltls_poly_block(st, st->buf, (1u << 24));
            st->buf_len = 0u;
        }
    }
    if (len >= 16u) {
        uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
        uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
        uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
        while (len >= 16u) {
            uint32_t t0 = ltls_rd32le(m + 0u), t1 = ltls_rd32le(m + 4u);
            uint32_t t2 = ltls_rd32le(m + 8u), t3 = ltls_rd32le(m + 12u);
            h0 += (t0 & 0x3ffffffu);
            h1 += (((t0 >> 26) | (t1 << 6)) & 0x3ffffffu);
            h2 += (((t1 >> 20) | (t2 << 12)) & 0x3ffffffu);
            h3 += (((t2 >> 14) | (t3 << 18)) & 0x3ffffffu);
            h4 += ((t3 >> 8) | (1u << 24));

            uint64_t d0 = (uint64_t)h0*r0 + (uint64_t)h1*s4 + (uint64_t)h2*s3 + (uint64_t)h3*s2 + (uint64_t)h4*s1;
            uint64_t d1 = (uint64_t)h0*r1 + (uint64_t)h1*r0 + (uint64_t)h2*s4 + (uint64_t)h3*s3 + (uint64_t)h4*s2;
            uint64_t d2 = (uint64_t)h0*r2 + (uint64_t)h1*r1 + (uint64_t)h2*r0 + (uint64_t)h3*s4 + (uint64_t)h4*s3;
            uint64_t d3 = (uint64_t)h0*r3 + (uint64_t)h1*r2 + (uint64_t)h2*r1 + (uint64_t)h3*r0 + (uint64_t)h4*s4;
            uint64_t d4 = (uint64_t)h0*r4 + (uint64_t)h1*r3 + (uint64_t)h2*r2 + (uint64_t)h3*r1 + (uint64_t)h4*r0;

            uint32_t c;
            c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffffu;
            d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffffu;
            d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffffu;
            d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffffu;
            d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffffu;
            h0 += c * 5u; c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;

            m += 16u; len -= 16u;
        }
        st->h[0] = h0; st->h[1] = h1; st->h[2] = h2; st->h[3] = h3; st->h[4] = h4;
    }
    if (len > 0u) {
        ltls_memcpy(st->buf, m, len);
        st->buf_len = len;
    }
}

static void ltls_poly_pad16(LabPoly1305 *st) {
    if (st->buf_len > 0u) {
        uint8_t z[16];
        ltls_memset(z, 0u, 16u);
        ltls_poly_update(st, z, 16u - st->buf_len);
    }
}

static void ltls_poly_finish(LabPoly1305 *st, uint8_t tag[16]) {
    if (st->buf_len > 0u) {
        st->buf[st->buf_len] = 1u;
        for (uint32_t i = st->buf_len + 1u; i < 16u; ++i) st->buf[i] = 0u;
        ltls_poly_block(st, st->buf, 0u);
    }
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint32_t c;
    c = h1 >> 26; h1 &= 0x3ffffffu; h2 += c;
    c = h2 >> 26; h2 &= 0x3ffffffu; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffffu; h4 += c;
    c = h4 >> 26; h4 &= 0x3ffffffu; h0 += c * 5u;
    c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;

    uint32_t g0 = h0 + 5u; c = g0 >> 26; g0 &= 0x3ffffffu;
    uint32_t g1 = h1 + c;  c = g1 >> 26; g1 &= 0x3ffffffu;
    uint32_t g2 = h2 + c;  c = g2 >> 26; g2 &= 0x3ffffffu;
    uint32_t g3 = h3 + c;  c = g3 >> 26; g3 &= 0x3ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1u;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0; h1 = (h1 & mask) | g1; h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3; h4 = (h4 & mask) | g4;

    uint64_t f;
    uint32_t w0 = (h0) | (h1 << 26);
    uint32_t w1 = (h1 >> 6) | (h2 << 20);
    uint32_t w2 = (h2 >> 12) | (h3 << 14);
    uint32_t w3 = (h3 >> 18) | (h4 << 8);
    f = (uint64_t)w0 + st->pad[0];                  w0 = (uint32_t)f;
    f = (uint64_t)w1 + st->pad[1] + (f >> 32);      w1 = (uint32_t)f;
    f = (uint64_t)w2 + st->pad[2] + (f >> 32);      w2 = (uint32_t)f;
    f = (uint64_t)w3 + st->pad[3] + (f >> 32);      w3 = (uint32_t)f;
    ltls_wr32le(tag + 0u, w0); ltls_wr32le(tag + 4u, w1);
    ltls_wr32le(tag + 8u, w2); ltls_wr32le(tag + 12u, w3);
}

/* RFC 7905 nonce = iv[12] XOR (0x00000000 || seq_be64) */
static void ltls_make_nonce(const uint8_t iv[12], uint64_t seq, uint8_t out[12]) {
    ltls_memcpy(out, iv, 12u);
    uint8_t sb[8];
    ltls_wr64be(sb, seq);
    for (uint32_t i = 0u; i < 8u; ++i) out[4u + i] ^= sb[i];
}

static void ltls_aead_tag(const uint8_t key[32], const uint8_t nonce[12],
                          const uint8_t aad[13], const uint8_t *ct, uint32_t ct_len,
                          uint8_t tag[16]) {
    uint8_t otk[64];
    ltls_chacha20_block(key, 0u, nonce, otk);
    LabPoly1305 p;
    ltls_poly_init(&p, otk);
    ltls_poly_update(&p, aad, 13u);
    ltls_poly_pad16(&p);
    ltls_poly_update(&p, ct, ct_len);
    ltls_poly_pad16(&p);
    uint8_t lens[16];
    ltls_wr32le(lens + 0u, 13u);     ltls_wr32le(lens + 4u, 0u);
    ltls_wr32le(lens + 8u, ct_len);  ltls_wr32le(lens + 12u, 0u);
    ltls_poly_update(&p, lens, 16u);
    ltls_poly_finish(&p, tag);
}

/* =========================== X25519 (RFC 7748) =========================== */

LTLS_HOT_O2
static void ltls_gf_car(int64_t o[16]) {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= (int64_t)((uint64_t)c << 16);
    }
}

LTLS_HOT_O2
static void ltls_gf_sel(int64_t p[16], int64_t q[16], int b) {
    int64_t c = ~(b - 1);
    for (int i = 0; i < 16; ++i) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t; q[i] ^= t;
    }
}

LTLS_HOT_O2
static void ltls_gf_add(int64_t o[16], const int64_t a[16], const int64_t b[16]) {
    for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i];
}
LTLS_HOT_O2
static void ltls_gf_sub(int64_t o[16], const int64_t a[16], const int64_t b[16]) {
    for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i];
}
LTLS_HOT_O2
static void ltls_gf_mul(int64_t o[16], const int64_t a[16], const int64_t b[16]) {
    int64_t *t = s_ltls_sc.x_t;
    int32_t a32[16], b32[16];
    for (int i = 0; i < 16; ++i) { a32[i] = (int32_t)a[i]; b32[i] = (int32_t)b[i]; }
    for (int i = 0; i < 31; ++i) t[i] = 0;
    for (int i = 0; i < 16; ++i) {
        int32_t ai = a32[i];
        for (int j = 0; j < 16; ++j)
            t[i + j] += (int64_t)ai * (int64_t)b32[j];
    }
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    ltls_gf_car(o);
    ltls_gf_car(o);
}

static void ltls_gf_inv(int64_t o[16], const int64_t i_in[16]) {
    int64_t *c = s_ltls_sc.x_e;
    for (int i = 0; i < 16; ++i) c[i] = i_in[i];
    for (int a = 253; a >= 0; --a) {
        ltls_gf_mul(c, c, c);
        if (a != 2 && a != 4) ltls_gf_mul(c, c, i_in);
    }
    for (int i = 0; i < 16; ++i) o[i] = c[i];
}

LTLS_HOT_O2
static void ltls_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    uint8_t z[32];
    ltls_memcpy(z, scalar, 32u);
    z[0] &= 248u;
    z[31] = (uint8_t)((z[31] & 127u) | 64u);

    int64_t *a = s_ltls_sc.x_a, *b = s_ltls_sc.x_b, *c = s_ltls_sc.x_c;
    int64_t *d = s_ltls_sc.x_d, *e = s_ltls_sc.x_e, *f = s_ltls_sc.x_f, *x = s_ltls_sc.x_x;
    static const int64_t k_121665[16] = { 0xdb41, 1, 0,0,0,0,0,0,0,0,0,0,0,0,0,0 };

    for (int i = 0; i < 16; ++i) {
        x[i] = (int64_t)point[2 * i] + ((int64_t)point[2 * i + 1] << 8);
        a[i] = 0; b[i] = x[i]; c[i] = 0; d[i] = 0;
    }
    x[15] &= 0x7FFF;
    b[15] &= 0x7FFF;
    a[0] = 1; d[0] = 1;

    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        ltls_gf_sel(a, b, r);
        ltls_gf_sel(c, d, r);
        ltls_gf_add(e, a, c);
        ltls_gf_sub(a, a, c);
        ltls_gf_add(c, b, d);
        ltls_gf_sub(b, b, d);
        ltls_gf_mul(d, e, e);
        ltls_gf_mul(f, a, a);
        ltls_gf_mul(a, c, a);
        ltls_gf_mul(c, b, e);
        ltls_gf_add(e, a, c);
        ltls_gf_sub(a, a, c);
        ltls_gf_mul(b, a, a);
        ltls_gf_sub(c, d, f);
        ltls_gf_mul(a, c, k_121665);
        ltls_gf_add(a, a, d);
        ltls_gf_mul(c, c, a);
        ltls_gf_mul(a, d, f);
        ltls_gf_mul(d, b, x);
        ltls_gf_mul(b, e, e);
        ltls_gf_sel(a, b, r);
        ltls_gf_sel(c, d, r);
    }
    ltls_gf_inv(c, c);
    ltls_gf_mul(a, a, c);

    /* Pack to canonical 32 bytes (TweetNaCl pack25519) */
    ltls_gf_car(a); ltls_gf_car(a); ltls_gf_car(a);
    for (int j = 0; j < 2; ++j) {
        b[0] = a[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            b[i] = a[i] - 0xffff - ((b[i - 1] >> 16) & 1);
            b[i - 1] &= 0xffff;
        }
        b[15] = a[15] - 0x7fff - ((b[14] >> 16) & 1);
        int carry = (int)((b[15] >> 16) & 1);
        b[14] &= 0xffff;
        ltls_gf_sel(a, b, 1 - carry);
    }
    for (int i = 0; i < 16; ++i) {
        out[2 * i]     = (uint8_t)(a[i] & 0xff);
        out[2 * i + 1] = (uint8_t)((a[i] >> 8) & 0xff);
    }
}

/* ============ ECDSA P-256 Sign (8-limb Montgomery, ~3 ms on A7) ========== */

static const uint32_t k_p256_p[8] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0xFFFFFFFFu
};
static const uint32_t k_p256_p_r[8] = {
    0x00000001u, 0x00000000u, 0x00000000u, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFEu, 0x00000000u
};
static const uint32_t k_p256_p_r2[8] = {
    0x00000003u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFBu,
    0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFDu, 0x00000004u
};
static const uint32_t k_p256_p_m2[8] = {
    0xFFFFFFFDu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0xFFFFFFFFu
};
static const uint32_t k_p256_n[8] = {
    0xFC632551u, 0xF3B9CAC2u, 0xA7179E84u, 0xBCE6FAADu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu
};
static const uint32_t k_p256_n_r[8] = {
    0x039CDAAFu, 0x0C46353Du, 0x58E8617Bu, 0x43190552u,
    0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0x00000000u
};
static const uint32_t k_p256_n_r2[8] = {
    0xBE79EEA2u, 0x83244C95u, 0x49BD6FA6u, 0x4699799Cu,
    0x2B6BEC59u, 0x2845B239u, 0xF3D95620u, 0x66E12D94u
};
static const uint32_t k_p256_n_m2[8] = {
    0xFC63254Fu, 0xF3B9CAC2u, 0xA7179E84u, 0xBCE6FAADu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu
};
static const uint32_t k_p256_n_half[8] = {
    0x7E3192A8u, 0x79DCE561u, 0xD38BCF42u, 0xDE737D56u,
    0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u, 0x7FFFFFFFu
};
#define LAB_P256_P_N0 0x00000001u
#define LAB_P256_N_N0 0xEE00BC4Fu

static int p256_is_zero(const uint32_t a[8]) {
    uint32_t o = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) o |= a[i];
    return o == 0u;
}

static void p256_copy(uint32_t d[8], const uint32_t s[8]) {
    for (uint32_t i = 0u; i < 8u; ++i) d[i] = s[i];
}

static int p256_ge(const uint32_t a[8], const uint32_t b[8]) {
    for (int i = 7; i >= 0; --i) {
        if (a[i] != b[i]) return (a[i] > b[i]) ? 1 : 0;
    }
    return 1;
}

static uint32_t p256_raw_add(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    uint64_t c = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint64_t s = (uint64_t)a[i] + b[i] + c;
        r[i] = (uint32_t)s;
        c = s >> 32;
    }
    return (uint32_t)c;
}

static uint32_t p256_raw_sub(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    uint64_t br = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        uint64_t d = (uint64_t)a[i] - b[i] - br;
        r[i] = (uint32_t)d;
        br = (d >> 63) & 1u;
    }
    return (uint32_t)br;
}

static void p256_mod_add(uint32_t r[8], const uint32_t a[8], const uint32_t b[8], const uint32_t m[8]) {
    uint32_t c = p256_raw_add(r, a, b);
    if (c || p256_ge(r, m)) (void)p256_raw_sub(r, r, m);
}

static void p256_mod_sub(uint32_t r[8], const uint32_t a[8], const uint32_t b[8], const uint32_t m[8]) {
    if (p256_raw_sub(r, a, b)) (void)p256_raw_add(r, r, m);
}

/* 8-limb CIOS Montgomery multiplication: out = a * b * R^-1 mod m */
LTLS_HOT_O2
static void p256_mont_mul(uint32_t out[8], const uint32_t a[8], const uint32_t b[8],
                          const uint32_t m[8], uint32_t n0inv) {
    uint32_t *t = s_ltls_sc.ec_t;
    for (uint32_t i = 0u; i < 10u; ++i) t[i] = 0u;

    for (uint32_t i = 0u; i < 8u; ++i) {
        uint64_t carry = 0u;
        uint32_t ai = a[i];
        for (uint32_t j = 0u; j < 8u; ++j) {
            uint64_t prod = (uint64_t)ai * b[j] + t[j] + carry;
            t[j] = (uint32_t)prod;
            carry = prod >> 32;
        }
        uint64_t s = (uint64_t)t[8] + carry;
        t[8] = (uint32_t)s;
        t[9] = (uint32_t)(s >> 32);

        uint32_t u = t[0] * n0inv;
        carry = ((uint64_t)u * m[0] + t[0]) >> 32;
        for (uint32_t j = 1u; j < 8u; ++j) {
            uint64_t prod = (uint64_t)u * m[j] + t[j] + carry;
            t[j - 1u] = (uint32_t)prod;
            carry = prod >> 32;
        }
        s = (uint64_t)t[8] + carry;
        t[7] = (uint32_t)s;
        t[8] = t[9] + (uint32_t)(s >> 32);
    }

    if (t[8] || p256_ge(t, m)) (void)p256_raw_sub(out, t, m);
    else p256_copy(out, t);
}

/* Modular exponentiation in Montgomery domain: out = base_mont^exp mod m */
static void p256_mont_pow(uint32_t out[8], const uint32_t base_m[8], const uint32_t exp[8],
                          const uint32_t m[8], const uint32_t r_m[8], uint32_t n0inv) {
    uint32_t *acc = s_ltls_sc.ec_tmp[14];
    uint32_t *bm  = s_ltls_sc.ec_tmp[15];
    p256_copy(acc, r_m);
    p256_copy(bm, base_m);
    for (int bit = 255; bit >= 0; --bit) {
        p256_mont_mul(acc, acc, acc, m, n0inv);
        if ((exp[bit >> 5] >> (bit & 31)) & 1u)
            p256_mont_mul(acc, acc, bm, m, n0inv);
    }
    p256_copy(out, acc);
}

/* Jacobian point doubling for a = -3 (EFD dbl-2001-b, Montgomery domain mod p) */
LTLS_HOT_O2
static void p256_jac_dbl(uint32_t X[8], uint32_t Y[8], uint32_t Z[8]) {
    if (p256_is_zero(Z) || p256_is_zero(Y)) {
        for (uint32_t i = 0u; i < 8u; ++i) Z[i] = 0u;
        return;
    }
    uint32_t *delta = s_ltls_sc.ec_tmp[0];
    uint32_t *gamma = s_ltls_sc.ec_tmp[1];
    uint32_t *beta  = s_ltls_sc.ec_tmp[2];
    uint32_t *alpha = s_ltls_sc.ec_tmp[3];
    uint32_t *t1    = s_ltls_sc.ec_tmp[4];
    uint32_t *t2    = s_ltls_sc.ec_tmp[5];

    p256_mont_mul(delta, Z, Z, k_p256_p, LAB_P256_P_N0);           /* delta = Z^2 */
    p256_mont_mul(gamma, Y, Y, k_p256_p, LAB_P256_P_N0);           /* gamma = Y^2 */
    p256_mont_mul(beta,  X, gamma, k_p256_p, LAB_P256_P_N0);       /* beta  = X*gamma */

    p256_mod_sub(t1, X, delta, k_p256_p);                          /* X - delta */
    p256_mod_add(t2, X, delta, k_p256_p);                          /* X + delta */
    p256_mont_mul(t1, t1, t2, k_p256_p, LAB_P256_P_N0);            /* (X-delta)(X+delta) */
    p256_mod_add(alpha, t1, t1, k_p256_p);
    p256_mod_add(alpha, alpha, t1, k_p256_p);                      /* alpha = 3*(X-d)(X+d) */

    p256_mod_add(t1, Y, Z, k_p256_p);                              /* Y + Z */
    p256_mont_mul(Z, t1, t1, k_p256_p, LAB_P256_P_N0);             /* (Y+Z)^2 */
    p256_mod_sub(Z, Z, gamma, k_p256_p);
    p256_mod_sub(Z, Z, delta, k_p256_p);                           /* Z3 = (Y+Z)^2 - g - d */

    p256_mod_add(t1, beta, beta, k_p256_p);                        /* 2*beta */
    p256_mod_add(t1, t1, t1, k_p256_p);                            /* 4*beta */
    p256_mod_add(t2, t1, t1, k_p256_p);                            /* 8*beta */
    p256_mont_mul(X, alpha, alpha, k_p256_p, LAB_P256_P_N0);       /* alpha^2 */
    p256_mod_sub(X, X, t2, k_p256_p);                              /* X3 = alpha^2 - 8*beta */

    p256_mod_sub(t1, t1, X, k_p256_p);                             /* 4*beta - X3 */
    p256_mont_mul(Y, alpha, t1, k_p256_p, LAB_P256_P_N0);          /* alpha*(4*beta - X3) */
    p256_mont_mul(t2, gamma, gamma, k_p256_p, LAB_P256_P_N0);      /* gamma^2 */
    p256_mod_add(t2, t2, t2, k_p256_p);                            /* 2*gamma^2 */
    p256_mod_add(t2, t2, t2, k_p256_p);                            /* 4*gamma^2 */
    p256_mod_add(t2, t2, t2, k_p256_p);                            /* 8*gamma^2 */
    p256_mod_sub(Y, Y, t2, k_p256_p);                              /* Y3 */
}

/* Jacobian + Affine mixed addition (EFD madd-2007-bl, Montgomery domain mod p) */
LTLS_HOT_O2
static void p256_jac_madd(uint32_t X1[8], uint32_t Y1[8], uint32_t Z1[8],
                          const uint32_t x2[8], const uint32_t y2[8]) {
    if (p256_is_zero(Z1)) {
        p256_copy(X1, x2);
        p256_copy(Y1, y2);
        p256_copy(Z1, k_p256_p_r);
        return;
    }
    uint32_t *z1z1 = s_ltls_sc.ec_tmp[0];
    uint32_t *u2   = s_ltls_sc.ec_tmp[1];
    uint32_t *s2   = s_ltls_sc.ec_tmp[2];
    uint32_t *H    = s_ltls_sc.ec_tmp[3];
    uint32_t *HH   = s_ltls_sc.ec_tmp[4];
    uint32_t *I    = s_ltls_sc.ec_tmp[5];
    uint32_t *J    = s_ltls_sc.ec_tmp[6];
    uint32_t *r    = s_ltls_sc.ec_tmp[7];
    uint32_t *V    = s_ltls_sc.ec_tmp[8];
    uint32_t *t1   = s_ltls_sc.ec_tmp[9];

    p256_mont_mul(z1z1, Z1, Z1, k_p256_p, LAB_P256_P_N0);          /* Z1Z1 = Z1^2 */
    p256_mont_mul(u2, x2, z1z1, k_p256_p, LAB_P256_P_N0);          /* U2 = x2*Z1Z1 */
    p256_mont_mul(t1, Z1, z1z1, k_p256_p, LAB_P256_P_N0);          /* Z1^3 */
    p256_mont_mul(s2, y2, t1, k_p256_p, LAB_P256_P_N0);            /* S2 = y2*Z1^3 */
    p256_mod_sub(H, u2, X1, k_p256_p);                             /* H = U2 - X1 */
    p256_mod_sub(t1, s2, Y1, k_p256_p);
    p256_mod_add(r, t1, t1, k_p256_p);                             /* r = 2*(S2 - Y1) */

    if (p256_is_zero(H)) {
        if (p256_is_zero(r)) {
            p256_jac_dbl(X1, Y1, Z1);
        } else {
            for (uint32_t i = 0u; i < 8u; ++i) Z1[i] = 0u;
        }
        return;
    }
    p256_mont_mul(HH, H, H, k_p256_p, LAB_P256_P_N0);              /* HH = H^2 */
    p256_mod_add(I, HH, HH, k_p256_p);
    p256_mod_add(I, I, I, k_p256_p);                               /* I = 4*HH */
    p256_mont_mul(J, H, I, k_p256_p, LAB_P256_P_N0);               /* J = H*I */
    p256_mont_mul(V, X1, I, k_p256_p, LAB_P256_P_N0);              /* V = X1*I */

    p256_mod_add(t1, Z1, H, k_p256_p);                             /* Z1 + H */
    p256_mont_mul(Z1, t1, t1, k_p256_p, LAB_P256_P_N0);            /* (Z1+H)^2 */
    p256_mod_sub(Z1, Z1, z1z1, k_p256_p);
    p256_mod_sub(Z1, Z1, HH, k_p256_p);                            /* Z3 = (Z1+H)^2 - Z1Z1 - HH */

    p256_mont_mul(X1, r, r, k_p256_p, LAB_P256_P_N0);              /* r^2 */
    p256_mod_sub(X1, X1, J, k_p256_p);
    p256_mod_add(t1, V, V, k_p256_p);
    p256_mod_sub(X1, X1, t1, k_p256_p);                            /* X3 = r^2 - J - 2*V */

    p256_mod_sub(t1, V, X1, k_p256_p);                             /* V - X3 */
    p256_mont_mul(V, r, t1, k_p256_p, LAB_P256_P_N0);              /* r*(V - X3) */
    p256_mont_mul(t1, Y1, J, k_p256_p, LAB_P256_P_N0);             /* Y1*J */
    p256_mod_add(t1, t1, t1, k_p256_p);                            /* 2*Y1*J */
    p256_mod_sub(Y1, V, t1, k_p256_p);                             /* Y3 = r*(V-X3) - 2*Y1*J */
}

/* Scalar multiplication k * G -> affine x (standard domain mod p) via 4-bit fixed-base table */
static int p256_scalar_mul_g_x(uint32_t out_x[8], const uint32_t k[8]) {
    uint32_t *X = s_ltls_sc.ec_tmp[10];
    uint32_t *Y = s_ltls_sc.ec_tmp[11];
    uint32_t *Z = s_ltls_sc.ec_tmp[12];
    for (uint32_t i = 0u; i < 8u; ++i) { X[i] = 0u; Y[i] = 0u; Z[i] = 0u; }

    for (int w = 63; w >= 0; --w) {
        if (w < 63) {
            p256_jac_dbl(X, Y, Z);
            p256_jac_dbl(X, Y, Z);
            p256_jac_dbl(X, Y, Z);
            p256_jac_dbl(X, Y, Z);
        }
        uint32_t nib = (k[w >> 3] >> ((uint32_t)(w & 7) * 4u)) & 0xFu;
        if (nib != 0u)
            p256_jac_madd(X, Y, Z, k_lab_p256_g_mont[nib - 1u][0], k_lab_p256_g_mont[nib - 1u][1]);
    }
    if (p256_is_zero(Z)) return -1;

    /* Convert X/Z^2 from Montgomery domain to standard domain mod p */
    uint32_t *zi  = s_ltls_sc.ec_tmp[13];
    uint32_t *one = s_ltls_sc.ec_tmp[0];
    for (uint32_t i = 0u; i < 8u; ++i) one[i] = 0u;
    one[0] = 1u;

    p256_mont_pow(zi, Z, k_p256_p_m2, k_p256_p, k_p256_p_r, LAB_P256_P_N0);
    p256_mont_mul(zi, zi, zi, k_p256_p, LAB_P256_P_N0);            /* Z^-2 (mont) */
    p256_mont_mul(X,  X,  zi, k_p256_p, LAB_P256_P_N0);            /* x = X*Z^-2 (mont) */
    p256_mont_mul(out_x, X, one, k_p256_p, LAB_P256_P_N0);         /* x (standard) */
    return 0;
}

static uint32_t p256_encode_der_int(uint8_t *dst, const uint32_t v[8]) {
    uint8_t be[32];
    for (uint32_t i = 0u; i < 8u; ++i) ltls_wr32be(be + (7u - i) * 4u, v[i]);
    uint32_t s = 0u;
    while (s < 31u && be[s] == 0u) s++;
    uint32_t pad = (be[s] & 0x80u) ? 1u : 0u;
    uint32_t n = 32u - s;
    uint32_t p = 0u;
    dst[p++] = 0x02u;
    dst[p++] = (uint8_t)(n + pad);
    if (pad) dst[p++] = 0x00u;
    ltls_memcpy(dst + p, be + s, n);
    return p + n;
}

/* ECDSA P-256 SHA-256 DER signature -> out_der[0..71], returns exact DER byte length */
__attribute__((noinline))
static uint32_t ltls_ecdsa_p256_sign_sha256(const uint8_t digest[32], const uint8_t rand_seed[32],
                                            uint8_t out_der[72]) {
    uint32_t z[8], k[8], r[8], s[8];
    for (uint32_t i = 0u; i < 8u; ++i) z[i] = ltls_rd32be(digest + (7u - i) * 4u);
    if (p256_ge(z, k_p256_n)) (void)p256_raw_sub(z, z, k_p256_n);

    uint32_t one[8];
    for (uint32_t i = 0u; i < 8u; ++i) one[i] = 0u;
    one[0] = 1u;

    for (uint32_t ctr = 1u; ctr <= 16u; ++ctr) {
        /* Hedged deterministic nonce: k = SHA256(d || digest || rand_seed || ctr) */
        LabSha256 kh;
        uint8_t kb[32], cb[4];
        ltls_wr32be(cb, ctr);
        ltls_sha256_init(&kh);
        for (uint32_t i = 0u; i < 8u; ++i) {
            uint8_t db[4];
            ltls_wr32be(db, k_lab_tls_ec_d[7u - i]);
            ltls_sha256_update(&kh, db, 4u);
        }
        ltls_sha256_update(&kh, digest, 32u);
        ltls_sha256_update(&kh, rand_seed, 32u);
        ltls_sha256_update(&kh, cb, 4u);
        ltls_sha256_final(&kh, kb);

        for (uint32_t i = 0u; i < 8u; ++i) k[i] = ltls_rd32be(kb + (7u - i) * 4u);
        if (p256_ge(k, k_p256_n)) (void)p256_raw_sub(k, k, k_p256_n);
        if (p256_is_zero(k)) continue;

        if (p256_scalar_mul_g_x(r, k) != 0) continue;
        if (p256_ge(r, k_p256_n)) (void)p256_raw_sub(r, r, k_p256_n);
        if (p256_is_zero(r)) continue;

        /* s = k^-1 * (z + r * d) mod n using 8-limb Montgomery mod n */
        uint32_t *km   = s_ltls_sc.ec_tmp[0];
        uint32_t *kinv = s_ltls_sc.ec_tmp[1];
        uint32_t *rm   = s_ltls_sc.ec_tmp[2];
        uint32_t *dm   = s_ltls_sc.ec_tmp[3];
        uint32_t *zm   = s_ltls_sc.ec_tmp[4];

        p256_mont_mul(km,   k,              k_p256_n_r2, k_p256_n, LAB_P256_N_N0);
        p256_mont_pow(kinv, km, k_p256_n_m2, k_p256_n, k_p256_n_r, LAB_P256_N_N0);
        p256_mont_mul(rm,   r,              k_p256_n_r2, k_p256_n, LAB_P256_N_N0);
        p256_mont_mul(dm,   k_lab_tls_ec_d, k_p256_n_r2, k_p256_n, LAB_P256_N_N0);
        p256_mont_mul(zm,   z,              k_p256_n_r2, k_p256_n, LAB_P256_N_N0);

        p256_mont_mul(rm,   rm, dm, k_p256_n, LAB_P256_N_N0);      /* r*d (mont) */
        p256_mod_add(rm,    zm, rm, k_p256_n);                     /* z + r*d (mont) */
        p256_mont_mul(rm,   kinv, rm, k_p256_n, LAB_P256_N_N0);    /* s (mont) */
        p256_mont_mul(s,    rm, one, k_p256_n, LAB_P256_N_N0);     /* s (standard) */
        if (p256_is_zero(s)) continue;

        /* Low-S canonicalization: s <= n/2 */
        if (p256_ge(s, k_p256_n_half) && !p256_ge(k_p256_n_half, s))
            (void)p256_raw_sub(s, k_p256_n, s);

        uint32_t rlen = p256_encode_der_int(out_der + 2u, r);
        uint32_t slen = p256_encode_der_int(out_der + 2u + rlen, s);
        out_der[0] = 0x30u;
        out_der[1] = (uint8_t)(rlen + slen);
        return 2u + rlen + slen;
    }
    return 0u;
}

/* =========================== TLS 1.2 Connection ========================== */

typedef int (*lab_tls_raw_tx_fn)(void *ctx, int32_t conn_id, const void *data, uint32_t len);
typedef void (*lab_tls_app_rx_fn)(void *ctx, int32_t slot, const uint8_t *pt, uint32_t len);

typedef struct {
    uint8_t   state;
    uint8_t   has_reneg_ext;
    uint8_t   tx_pending;     /* 1 = tx_raw has unsent bytes */
    uint8_t   resumed;        /* 1 = abbreviated TLS 1.2 session resumption */
    uint8_t   has_ems;        /* 1 = RFC 7627 extended_master_secret (0x0017) */
    uint8_t   pad_tls[3];
    int32_t   conn_id;

    /* Handshake transcript & secrets */
    LabSha256 hs_hash;
    uint8_t   sess_id[LAB_TLS_SID_LEN];
    uint8_t   cli_rand[32];
    uint8_t   srv_rand[32];
    uint8_t   srv_priv[32];
    uint8_t   master_sec[48];
    uint8_t   cli_key[32];
    uint8_t   srv_key[32];
    uint8_t   cli_iv[12];
    uint8_t   srv_iv[12];
    uint64_t  cli_seq;
    uint64_t  srv_seq;

    /* Raw TCP buffers */
    uint8_t   rx_raw[LAB_TLS_RX_RAW_CAP];
    uint32_t  rx_raw_len;
    uint8_t   tx_raw[LAB_TLS_TX_RAW_CAP];
    uint32_t  tx_raw_off;
    uint32_t  tx_raw_len;
} LabTlsConn;

static void lab_tls_conn_reset(LabTlsConn *c, int32_t conn_id) {
    ltls_memset(c, 0u, (uint32_t)sizeof(*c));
    c->conn_id = conn_id;
    c->state   = (conn_id >= 0) ? LAB_TLS_ST_WAIT_CH : LAB_TLS_ST_CLOSED;
    ltls_sha256_init(&c->hs_hash);
}

/* Flush pending raw TCP bytes; returns 0=all flushed, 1=would-block, -1=fatal */
static int lab_tls_flush(LabTlsConn *c, lab_tls_raw_tx_fn raw_tx, void *tx_ctx) {
    while (c->tx_raw_off < c->tx_raw_len) {
        uint32_t rem = c->tx_raw_len - c->tx_raw_off;
        int rc = raw_tx(tx_ctx, c->conn_id, c->tx_raw + c->tx_raw_off, rem);
        if (rc > 0) {
            c->tx_raw_off += (uint32_t)rc;
        } else if (rc == -3) {
            c->tx_pending = 1u;
            return 1;
        } else {
            c->state = LAB_TLS_ST_CLOSED;
            return -1;
        }
    }
    c->tx_raw_off = 0u;
    c->tx_raw_len = 0u;
    c->tx_pending = 0u;
    return 0;
}

/* Queue raw bytes into tx_raw & try to flush; caller must ensure !tx_pending */
static int lab_tls_send_raw(LabTlsConn *c, const uint8_t *buf, uint32_t len,
                            lab_tls_raw_tx_fn raw_tx, void *tx_ctx) {
    if (len > LAB_TLS_TX_RAW_CAP || c->tx_raw_len > 0u) return -1;
    ltls_memcpy(c->tx_raw, buf, len);
    c->tx_raw_off = 0u;
    c->tx_raw_len = len;
    return lab_tls_flush(c, raw_tx, tx_ctx);
}

/* Encrypt one TLS 1.2 record (up to LAB_TLS_MAX_PT_DMA = 16384 B plaintext) directly
 * into caller's DMA buffer `dst` (must hold 5 + pt_len + 16 B). Returns encoded length or 0. */
static uint32_t lab_tls_encrypt_rec_to(LabTlsConn *c, uint8_t rtype,
                                       const uint8_t *pt, uint32_t pt_len, uint8_t *dst) {
    if (!c || !dst || pt_len > LAB_TLS_MAX_PT_DMA) return 0u;

    uint8_t nonce[12];
    ltls_make_nonce(c->srv_iv, c->srv_seq, nonce);

    uint8_t aad[13];
    ltls_wr64be(aad + 0u, c->srv_seq);
    aad[8] = rtype;
    aad[9] = 0x03u; aad[10] = 0x03u;
    ltls_wr16be(aad + 11u, (uint16_t)pt_len);

    dst[0] = rtype;
    dst[1] = 0x03u; dst[2] = 0x03u;
    ltls_wr16be(dst + 3u, (uint16_t)(pt_len + 16u));

    if (pt_len > 0u)
        ltls_chacha20_xor(c->srv_key, 1u, nonce, pt, dst + 5u, pt_len);
    ltls_aead_tag(c->srv_key, nonce, aad, dst + 5u, pt_len, dst + 5u + pt_len);

    c->srv_seq++;
    return 5u + pt_len + 16u;
}

/* Encrypt & send one TLS 1.2 record (<= LAB_TLS_MAX_PT_TX plaintext bytes).
 * Returns 0=sent, 1=queued/backpressure (flush before next send), -1=error. */
static int lab_tls_send_enc(LabTlsConn *c, uint8_t rtype, const uint8_t *pt, uint32_t pt_len,
                            lab_tls_raw_tx_fn raw_tx, void *tx_ctx) {
    if (c->tx_pending) {
        int fr = lab_tls_flush(c, raw_tx, tx_ctx);
        if (fr != 0) return fr;
    }
    if (pt_len > LAB_TLS_MAX_PT_TX) return -1;

    uint32_t enc_len = lab_tls_encrypt_rec_to(c, rtype, pt, pt_len, c->tx_raw);
    if (enc_len == 0u) return -1;
    c->tx_raw_off = 0u;
    c->tx_raw_len = enc_len;
    return lab_tls_flush(c, raw_tx, tx_ctx);
}

/* SHA-256 DRBG seeded from CPU3 Linux /dev/urandom (S5NetShmHdr.entropy),
 * per-body eep_adj, RTOS 1ms systick, and peer ClientHello random */
static uint8_t  s_ltls_rng_pool[32];
static uint32_t s_ltls_rng_ctr = 0u;

static void ltls_rng_mix(const void *data, uint32_t len) {
    LabSha256 c;
    ltls_sha256_init(&c);
    ltls_sha256_update(&c, s_ltls_rng_pool, sizeof(s_ltls_rng_pool));
    if (data && len > 0u) ltls_sha256_update(&c, (const uint8_t *)data, len);
    uint8_t ctr_b[4];
    s_ltls_rng_ctr++;
    ltls_wr32be(ctr_b, s_ltls_rng_ctr);
    ltls_sha256_update(&c, ctr_b, 4u);
    ltls_sha256_final(&c, s_ltls_rng_pool);
}

static void ltls_rand_bytes(uint8_t *out, uint32_t len, uint32_t salt) {
    uint8_t mix[8];
#ifndef S5_HOST_TEST
    /* Pull fresh Linux /dev/urandom entropy from s5_net SHM + 1ms RTOS systick */
    const volatile S5NetShmHdr *hdr = (const volatile S5NetShmHdr *)(uintptr_t)S5_NET_SHM_PHYS_ADDR;
    if (hdr->magic == S5_NET_SHM_MAGIC) {
        uint8_t ent[32];
        for (uint32_t i = 0u; i < 32u; ++i) ent[i] = hdr->entropy[i];
        ltls_rng_mix(ent, sizeof(ent));
    }
    uint32_t now_ms = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
    ltls_wr32be(mix + 0u, now_ms);
#else
    ltls_wr32be(mix + 0u, s_ltls_rng_ctr ^ 0x5A3C96E1u);
#endif
    ltls_wr32be(mix + 4u, salt);
    ltls_rng_mix(mix, sizeof(mix));

    LabSha256 c;
    uint32_t pos = 0u;
    while (pos < len) {
        s_ltls_rng_ctr++;
        uint8_t blk[36];
        ltls_memcpy(blk, s_ltls_rng_pool, 32u);
        ltls_wr32be(blk + 32u, s_ltls_rng_ctr);
        ltls_sha256_init(&c);
        ltls_sha256_update(&c, blk, sizeof(blk));
        uint8_t d[32];
        ltls_sha256_final(&c, d);
        uint32_t take = len - pos;
        if (take > 32u) take = 32u;
        ltls_memcpy(out + pos, d, take);
        pos += take;
    }
    /* Forward secrecy: ratchet pool after output */
    ltls_rng_mix(mix, sizeof(mix));
}

static void lab_tls_derive_keys(LabTlsConn *c) {
    uint8_t seed[64];
    ltls_memcpy(seed + 0u,  c->srv_rand, 32u);
    ltls_memcpy(seed + 32u, c->cli_rand, 32u);
    uint8_t kb[88];
    ltls_prf_sha256(c->master_sec, 48u, "key expansion", seed, 64u, kb, 88u);
    ltls_memcpy(c->cli_key, kb + 0u,  32u);
    ltls_memcpy(c->srv_key, kb + 32u, 32u);
    ltls_memcpy(c->cli_iv,  kb + 64u, 12u);
    ltls_memcpy(c->srv_iv,  kb + 76u, 12u);
    c->cli_seq = 0u;
    c->srv_seq = 0u;
}

/* Parse ClientHello & build either:
 *   - Abbreviated ServerHello + CCS + ServerFinished (session_id cache hit: ~3 ms, 0 ECDSA/X25519!), OR
 *   - Full ServerHello (with 32B session_id) + Certificate + ServerKeyExchange + ServerHelloDone. */
__attribute__((noinline))
static int lab_tls_handle_client_hello(LabTlsConn *c, const uint8_t *hs, uint32_t hs_len,
                                       uint32_t salt, lab_tls_raw_tx_fn raw_tx, void *tx_ctx) {
    if (hs_len < 42u || hs[0] != 0x01u) return -1;
    uint32_t body_len = ltls_rd24be(hs + 1u);
    if (4u + body_len != hs_len || body_len < 38u) return -1;

    ltls_sha256_update(&c->hs_hash, hs, 4u + body_len);

    const uint8_t *p = hs + 4u;
    const uint8_t *end = p + body_len;
    p += 2u; /* client_version */
    ltls_memcpy(c->cli_rand, p, 32u);
    p += 32u;

    if (p >= end) return -1;
    uint32_t sid_len = *p++;
    if (p + sid_len + 2u > end) return -1;
    const uint8_t *cli_sid = p;
    p += sid_len;

    uint32_t cs_len = ltls_rd16be(p); p += 2u;
    if (p + cs_len + 1u > end) return -1;
    int has_cca9 = 0;
    c->has_reneg_ext  = 0u;
    c->has_ems        = 0u;
    for (uint32_t i = 0u; i + 1u < cs_len; i += 2u) {
        uint16_t cs = ltls_rd16be(p + i);
        if (cs == 0xCCA9u) has_cca9 = 1;
        if (cs == 0x00FFu) c->has_reneg_ext = 1u; /* TLS_EMPTY_RENEGOTIATION_INFO_SCSV */
    }
    if (!has_cca9) return -1;
    p += cs_len;

    uint32_t comp_len = *p++;
    if (p + comp_len > end) return -1;
    p += comp_len;

    if (p + 2u <= end) {
        uint32_t ext_len = ltls_rd16be(p); p += 2u;
        const uint8_t *eend = (p + ext_len <= end) ? (p + ext_len) : end;
        while (p + 4u <= eend) {
            uint16_t et = ltls_rd16be(p);
            uint16_t el = ltls_rd16be(p + 2u);
            p += 4u;
            if (p + el > eend) break;
            if (et == 0xFF01u) c->has_reneg_ext = 1u;
            else if (et == 0x0017u && el == 0u) c->has_ems = 1u; /* RFC 7627 Extended Master Secret */
            p += el;
        }
    }

    /* Mix peer ClientHello random into DRBG before deriving server_random */
    ltls_rng_mix(c->cli_rand, 32u);
    /* Generate server_random (avoid RFC 8446 downgrade sentinel in last 8B!) */
    ltls_rand_bytes(c->srv_rand, 32u, salt);
    c->srv_rand[24] = 0x53u; c->srv_rand[25] = 0x35u; /* 'S','5' != "DOWNGRD" */

    uint32_t sh_ext_bytes = (c->has_reneg_ext ? 5u : 0u) + (c->has_ems ? 4u : 0u);
    uint32_t sh_ext_total = (sh_ext_bytes > 0u) ? (2u + sh_ext_bytes) : 0u;

    /* Fast path: RFC 5246 §7.3 + RFC 7627 TLS 1.2 Session ID Resumption (zero ECDSA, zero X25519!) */
    if (sid_len == LAB_TLS_SID_LEN && lab_tls_sess_find(cli_sid, sid_len, c->has_ems, c->master_sec)) {
        c->resumed = 1u;
        ltls_memcpy(c->sess_id, cli_sid, LAB_TLS_SID_LEN);
        lab_tls_derive_keys(c);

        uint8_t *out = s_ltls_sc.hs_buf;
        uint32_t pos = 5u;

        /* 1. ServerHello echoing cached 32B session_id (+ EMS/reneg extensions) */
        uint32_t sh_off  = pos;
        uint32_t sh_body = 38u + LAB_TLS_SID_LEN + sh_ext_total;
        out[pos++] = 0x02u;
        ltls_wr24be(out + pos, sh_body); pos += 3u;
        out[pos++] = 0x03u; out[pos++] = 0x03u; /* TLS 1.2 */
        ltls_memcpy(out + pos, c->srv_rand, 32u); pos += 32u;
        out[pos++] = LAB_TLS_SID_LEN;
        ltls_memcpy(out + pos, c->sess_id, LAB_TLS_SID_LEN); pos += LAB_TLS_SID_LEN;
        ltls_wr16be(out + pos, 0xCCA9u); pos += 2u;
        out[pos++] = 0u;
        if (sh_ext_bytes > 0u) {
            ltls_wr16be(out + pos, (uint16_t)sh_ext_bytes); pos += 2u;
            if (c->has_reneg_ext) {
                ltls_wr16be(out + pos, 0xFF01u); pos += 2u;
                ltls_wr16be(out + pos, 1u);      pos += 2u;
                out[pos++] = 0u;
            }
            if (c->has_ems) {
                ltls_wr16be(out + pos, 0x0017u); pos += 2u;
                ltls_wr16be(out + pos, 0u);      pos += 2u;
            }
        }
        ltls_sha256_update(&c->hs_hash, out + sh_off, pos - sh_off);

        out[0] = LAB_TLS_REC_HS;
        out[1] = 0x03u; out[2] = 0x03u;
        ltls_wr16be(out + 3u, (uint16_t)(pos - 5u));

        /* 2. ChangeCipherSpec (6 B) */
        out[pos++] = LAB_TLS_REC_CCS; out[pos++] = 0x03u; out[pos++] = 0x03u;
        out[pos++] = 0x00u; out[pos++] = 0x01u; out[pos++] = 0x01u;

        /* 3. Encrypted Server Finished (37 B); update hs_hash for client Finished check! */
        uint8_t hs_dig[32], sfin[16];
        ltls_sha256_final(&c->hs_hash, hs_dig);
        sfin[0] = 0x14u; ltls_wr24be(sfin + 1u, 12u);
        ltls_prf_sha256(c->master_sec, 48u, "server finished", hs_dig, 32u, sfin + 4u, 12u);
        ltls_sha256_update(&c->hs_hash, sfin, 16u);

        uint32_t enc = lab_tls_encrypt_rec_to(c, LAB_TLS_REC_HS, sfin, 16u, out + pos);
        if (enc == 0u) return -1;
        pos += enc;

        int sr = lab_tls_send_raw(c, out, pos, raw_tx, tx_ctx);
        if (sr < 0) return -1;
        c->state = (sr == 1) ? LAB_TLS_ST_SEND_RES_FIN : LAB_TLS_ST_WAIT_CCS;
        return 0;
    }

    /* Full handshake: generate fresh session_id; reuse cached ephemeral X25519 keypair
     * across connections (rotated every 300 s and on AP restart) to save ~25 ms/handshake! */
    c->resumed = 0u;
    ltls_rand_bytes(c->sess_id, LAB_TLS_SID_LEN, salt ^ 0x5E55104Du);
    uint8_t srv_pub[32];
    uint32_t ecdh_now = 0u;
#ifndef S5_HOST_TEST
    ecdh_now = *(const volatile uint32_t *)(uintptr_t)0x08AB6394u;
#endif
    if (!s_ltls_ecdh_valid || (ecdh_now != 0u && s_ltls_ecdh_ts_ms != 0u &&
                               (ecdh_now - s_ltls_ecdh_ts_ms) >= 300000u)) {
        static const uint8_t k_x25519_base[32] = { 9u };
        ltls_rand_bytes(s_ltls_ecdh_priv, 32u, salt ^ 0x13579BDFu);
        ltls_x25519(s_ltls_ecdh_pub, s_ltls_ecdh_priv, k_x25519_base);
        s_ltls_ecdh_valid = 1u;
        s_ltls_ecdh_ts_ms = ecdh_now;
    }
    ltls_memcpy(c->srv_priv, s_ltls_ecdh_priv, 32u);
    ltls_memcpy(srv_pub,     s_ltls_ecdh_pub,  32u);

    /* Build ServerHello + Certificate + ServerKeyExchange + ServerHelloDone into s_ltls_sc.hs_buf
     * wrapped in a single TLS 1.2 handshake record (compile-time verified <= sizeof(hs_buf)!) */
    _Static_assert(5u + 56u + LAB_TLS_SID_LEN + 4u + 10u + LAB_TLS_CERT_LEN + 300u + 4u <= sizeof(s_ltls_sc.hs_buf),
                   "s_ltls_sc.hs_buf too small for TLS ServerHello flight");
    uint8_t *out = s_ltls_sc.hs_buf;
    uint32_t pos = 5u; /* Reserve 5-byte TLS record header */

    /* 1. ServerHello (type=0x02) */
    uint32_t sh_off = pos;
    uint32_t sh_body = 38u + LAB_TLS_SID_LEN + sh_ext_total;
    out[pos++] = 0x02u;
    ltls_wr24be(out + pos, sh_body); pos += 3u;
    out[pos++] = 0x03u; out[pos++] = 0x03u; /* TLS 1.2 */
    ltls_memcpy(out + pos, c->srv_rand, 32u); pos += 32u;
    out[pos++] = LAB_TLS_SID_LEN;
    ltls_memcpy(out + pos, c->sess_id, LAB_TLS_SID_LEN); pos += LAB_TLS_SID_LEN;
    ltls_wr16be(out + pos, 0xCCA9u); pos += 2u; /* TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256 */
    out[pos++] = 0u;                        /* compression = null */
    if (sh_ext_bytes > 0u) {
        ltls_wr16be(out + pos, (uint16_t)sh_ext_bytes); pos += 2u;
        if (c->has_reneg_ext) {
            ltls_wr16be(out + pos, 0xFF01u); pos += 2u; /* renegotiation_info */
            ltls_wr16be(out + pos, 1u);      pos += 2u;
            out[pos++] = 0u;
        }
        if (c->has_ems) {
            ltls_wr16be(out + pos, 0x0017u); pos += 2u; /* extended_master_secret */
            ltls_wr16be(out + pos, 0u);      pos += 2u;
        }
    }
    ltls_sha256_update(&c->hs_hash, out + sh_off, pos - sh_off);

    /* 2. Certificate (type=0x0B) */
    uint32_t cert_off = pos;
    uint32_t cert_list_len = 3u + LAB_TLS_CERT_LEN;
    uint32_t cert_body_len = 3u + cert_list_len;
    out[pos++] = 0x0Bu;
    ltls_wr24be(out + pos, cert_body_len); pos += 3u;
    ltls_wr24be(out + pos, cert_list_len); pos += 3u;
    ltls_wr24be(out + pos, LAB_TLS_CERT_LEN); pos += 3u;
    ltls_memcpy(out + pos, k_lab_tls_cert_der, LAB_TLS_CERT_LEN);
    pos += LAB_TLS_CERT_LEN;
    ltls_sha256_update(&c->hs_hash, out + cert_off, pos - cert_off);

    /* 3. ServerKeyExchange (type=0x0C): ec_params(36B) + sig_alg(2B) + sig_len(2B) + DER ECDSA sig(<=72B) */
    uint32_t ske_off = pos;
    uint8_t ec_params[36];
    ec_params[0] = 0x03u;        /* named_curve */
    ec_params[1] = 0x00u; ec_params[2] = 0x1Du; /* x25519 */
    ec_params[3] = 32u;
    ltls_memcpy(ec_params + 4u, srv_pub, 32u);

    LabSha256 sig_h;
    ltls_sha256_init(&sig_h);
    ltls_sha256_update(&sig_h, c->cli_rand, 32u);
    ltls_sha256_update(&sig_h, c->srv_rand, 32u);
    ltls_sha256_update(&sig_h, ec_params, 36u);
    uint8_t sig_dig[32];
    ltls_sha256_final(&sig_h, sig_dig);

    uint8_t ec_sig[72];
    uint32_t ec_sig_len = ltls_ecdsa_p256_sign_sha256(sig_dig, c->srv_rand, ec_sig);
    if (ec_sig_len < 8u || ec_sig_len > sizeof(ec_sig)) return -1;

    out[pos++] = 0x0Cu;
    ltls_wr24be(out + pos, 36u + 4u + ec_sig_len); pos += 3u;
    ltls_memcpy(out + pos, ec_params, 36u); pos += 36u;
    out[pos++] = 0x04u; out[pos++] = 0x03u; /* sha256 + ecdsa */
    ltls_wr16be(out + pos, (uint16_t)ec_sig_len); pos += 2u;
    ltls_memcpy(out + pos, ec_sig, ec_sig_len);
    pos += ec_sig_len;
    ltls_sha256_update(&c->hs_hash, out + ske_off, pos - ske_off);

    /* 4. ServerHelloDone (type=0x0E) */
    uint32_t shd_off = pos;
    out[pos++] = 0x0Eu;
    out[pos++] = 0u; out[pos++] = 0u; out[pos++] = 0u;
    ltls_sha256_update(&c->hs_hash, out + shd_off, 4u);

    /* Fill outer TLS record header */
    out[0] = LAB_TLS_REC_HS;
    out[1] = 0x03u; out[2] = 0x03u;
    ltls_wr16be(out + 3u, (uint16_t)(pos - 5u));

    int sr = lab_tls_send_raw(c, out, pos, raw_tx, tx_ctx);
    if (sr < 0) return -1;
    c->state = (sr == 1) ? LAB_TLS_ST_SEND_SH : LAB_TLS_ST_WAIT_CKE;
    return 0;
}

__attribute__((noinline))
static int lab_tls_handle_cke(LabTlsConn *c, const uint8_t *hs, uint32_t hs_len) {
    if (hs_len < 37u || hs[0] != 0x10u) return -1;
    uint32_t body_len = ltls_rd24be(hs + 1u);
    if (4u + body_len != hs_len || body_len < 33u || hs[4] != 32u) return -1;

    ltls_sha256_update(&c->hs_hash, hs, 4u + body_len);

    uint8_t pms[32];
    ltls_x25519(pms, c->srv_priv, hs + 5u);
    /* RFC 7748 Section 6.1: reject low-order points yielding all-zero shared secret */
    uint8_t pms_or = 0u;
    for (uint32_t i = 0u; i < 32u; ++i) pms_or |= pms[i];
    if (pms_or == 0u) return -1;

    if (c->has_ems) {
        /* RFC 7627: master_secret = PRF(pms, "extended master secret", SHA256(ClientHello..CKE)) */
        LabSha256 snap = c->hs_hash;
        uint8_t sess_hash[32];
        ltls_sha256_final(&snap, sess_hash);
        ltls_prf_sha256(pms, 32u, "extended master secret", sess_hash, 32u, c->master_sec, 48u);
    } else {
        /* master_secret = PRF(pms, "master secret", cli_rand || srv_rand) */
        uint8_t seed[64];
        ltls_memcpy(seed + 0u,  c->cli_rand, 32u);
        ltls_memcpy(seed + 32u, c->srv_rand, 32u);
        ltls_prf_sha256(pms, 32u, "master secret", seed, 64u, c->master_sec, 48u);
    }

    lab_tls_derive_keys(c);
    c->state = LAB_TLS_ST_WAIT_CCS;
    return 0;
}

static int lab_tls_decrypt_rec(LabTlsConn *c, uint8_t rtype, uint8_t *buf, uint32_t ct_plus_tag,
                               uint32_t *out_pt_len) {
    if (ct_plus_tag < 16u) return -1;
    uint32_t pt_len = ct_plus_tag - 16u;
    uint8_t nonce[12];
    ltls_make_nonce(c->cli_iv, c->cli_seq, nonce);

    uint8_t aad[13];
    ltls_wr64be(aad + 0u, c->cli_seq);
    aad[8] = rtype;
    aad[9] = 0x03u; aad[10] = 0x03u;
    ltls_wr16be(aad + 11u, (uint16_t)pt_len);

    uint8_t calc[16];
    ltls_aead_tag(c->cli_key, nonce, aad, buf, pt_len, calc);
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) diff |= (uint8_t)(calc[i] ^ buf[pt_len + i]);
    if (diff != 0u) return -1;

    ltls_chacha20_xor(c->cli_key, 1u, nonce, buf, buf, pt_len);
    c->cli_seq++;
    *out_pt_len = pt_len;
    return 0;
}

__attribute__((noinline))
static int lab_tls_handle_client_fin(LabTlsConn *c, uint8_t *rec_body, uint32_t rec_len,
                                     lab_tls_raw_tx_fn raw_tx, void *tx_ctx) {
    uint32_t pt_len = 0u;
    if (lab_tls_decrypt_rec(c, LAB_TLS_REC_HS, rec_body, rec_len, &pt_len) != 0) return -1;
    if (pt_len != 16u || rec_body[0] != 0x14u || ltls_rd24be(rec_body + 1u) != 12u) return -1;

    uint8_t hs_dig[32], exp_fin[12];
    ltls_sha256_final(&c->hs_hash, hs_dig);
    ltls_prf_sha256(c->master_sec, 48u, "client finished", hs_dig, 32u, exp_fin, 12u);
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < 12u; ++i) diff |= (uint8_t)(exp_fin[i] ^ rec_body[4u + i]);
    if (diff != 0u) return -1;

    if (c->resumed) {
        /* Abbreviated handshake complete: Server CCS + Finished were already sent! */
        c->state = LAB_TLS_ST_APP;
        return 0;
    }

    /* Cache verified session_id -> (ems, master_sec) for fast iOS concurrent socket resumption */
    lab_tls_sess_store(c->sess_id, c->has_ems, c->master_sec);

    /* Update transcript with client Finished, compute server Finished */
    ltls_sha256_update(&c->hs_hash, rec_body, 16u);
    ltls_sha256_final(&c->hs_hash, hs_dig);
    uint8_t sfin[16];
    sfin[0] = 0x14u; ltls_wr24be(sfin + 1u, 12u);
    ltls_prf_sha256(c->master_sec, 48u, "server finished", hs_dig, 32u, sfin + 4u, 12u);

    /* Pack CCS (6 B) + encrypted server Finished (5 + 16 + 16 = 37 B) = 43 B */
    uint8_t out[48];
    out[0] = LAB_TLS_REC_CCS; out[1] = 0x03u; out[2] = 0x03u;
    out[3] = 0x00u; out[4] = 0x01u; out[5] = 0x01u;

    uint8_t nonce[12];
    ltls_make_nonce(c->srv_iv, c->srv_seq, nonce);
    uint8_t aad[13];
    ltls_wr64be(aad + 0u, c->srv_seq);
    aad[8] = LAB_TLS_REC_HS; aad[9] = 0x03u; aad[10] = 0x03u;
    ltls_wr16be(aad + 11u, 16u);

    out[6] = LAB_TLS_REC_HS; out[7] = 0x03u; out[8] = 0x03u;
    ltls_wr16be(out + 9u, 32u);
    ltls_chacha20_xor(c->srv_key, 1u, nonce, sfin, out + 11u, 16u);
    ltls_aead_tag(c->srv_key, nonce, aad, out + 11u, 16u, out + 27u);
    c->srv_seq++;

    int sr = lab_tls_send_raw(c, out, 43u, raw_tx, tx_ctx);
    if (sr < 0) return -1;
    c->state = (sr == 1) ? LAB_TLS_ST_SEND_FIN : LAB_TLS_ST_APP;
    return 0;
}

/* Poll/flush pending handshake TX; call periodically from tick */
static int lab_tls_poll(LabTlsConn *c, lab_tls_raw_tx_fn raw_tx, void *tx_ctx) {
    if (c->state == LAB_TLS_ST_CLOSED || !c->tx_pending) return 0;
    int fr = lab_tls_flush(c, raw_tx, tx_ctx);
    if (fr == 0) {
        if (c->state == LAB_TLS_ST_SEND_SH)      c->state = LAB_TLS_ST_WAIT_CKE;
        if (c->state == LAB_TLS_ST_SEND_RES_FIN) c->state = LAB_TLS_ST_WAIT_CCS;
        if (c->state == LAB_TLS_ST_SEND_FIN)     c->state = LAB_TLS_ST_APP;
    }
    return fr;
}

/* Feed raw TCP RX bytes into TLS state machine (len==0 drains already-buffered rx_raw).
 * Returns 0=ok, 1=clean close_notify EOF, -1=fatal error. */
static int lab_tls_on_rx(LabTlsConn *c, int32_t slot, const uint8_t *data, uint32_t len,
                         uint32_t salt, lab_tls_raw_tx_fn raw_tx, void *tx_ctx,
                         lab_tls_app_rx_fn on_app_rx, void *app_ctx) {
    if (c->state == LAB_TLS_ST_CLOSED) return -1;
    int first = 1;
    while (len > 0u || (first && c->rx_raw_len >= 5u)) {
        first = 0;
        if (len > 0u) {
            uint32_t space = LAB_TLS_RX_RAW_CAP - c->rx_raw_len;
            if (space == 0u) return -1;
            uint32_t take = (len > space) ? space : len;
            ltls_memcpy(c->rx_raw + c->rx_raw_len, data, take);
            c->rx_raw_len += take;
            data += take;
            len  -= take;
        }

        while (c->rx_raw_len >= 5u) {
            uint8_t  rtype = c->rx_raw[0];
            uint32_t rlen  = ltls_rd16be(c->rx_raw + 3u);
            if (rlen > LAB_TLS_RX_RAW_CAP - 5u) return -1;
            if (c->rx_raw_len < 5u + rlen) break;

            uint8_t *body = c->rx_raw + 5u;
            int err = 0;

            if (c->state == LAB_TLS_ST_WAIT_CH) {
                if (rtype != LAB_TLS_REC_HS) err = -1;
                else err = lab_tls_handle_client_hello(c, body, rlen, salt, raw_tx, tx_ctx);
            } else if (c->state == LAB_TLS_ST_WAIT_CKE || c->state == LAB_TLS_ST_SEND_SH) {
                if (c->state == LAB_TLS_ST_SEND_SH) {
                    int pr = lab_tls_poll(c, raw_tx, tx_ctx);
                    if (pr < 0) err = -1;
                    else if (pr == 1) break; /* Wait for ServerHello flight; keep appending any remaining RX bytes */
                }
                if (!err) {
                    if (rtype == LAB_TLS_REC_ALERT) err = -1;
                    else if (rtype != LAB_TLS_REC_HS) err = -1;
                    else err = lab_tls_handle_cke(c, body, rlen);
                }
            } else if (c->state == LAB_TLS_ST_WAIT_CCS || c->state == LAB_TLS_ST_SEND_RES_FIN) {
                if (c->state == LAB_TLS_ST_SEND_RES_FIN) {
                    int pr = lab_tls_poll(c, raw_tx, tx_ctx);
                    if (pr < 0) err = -1;
                    else if (pr == 1) break;
                }
                if (!err) {
                    if (rtype == LAB_TLS_REC_CCS && rlen == 1u && body[0] == 1u) {
                        c->state = LAB_TLS_ST_WAIT_FIN;
                    } else {
                        err = -1;
                    }
                }
            } else if (c->state == LAB_TLS_ST_WAIT_FIN) {
                if (rtype != LAB_TLS_REC_HS) err = -1;
                else err = lab_tls_handle_client_fin(c, body, rlen, raw_tx, tx_ctx);
            } else if (c->state == LAB_TLS_ST_APP || c->state == LAB_TLS_ST_SEND_FIN) {
                if (c->state == LAB_TLS_ST_SEND_FIN && lab_tls_poll(c, raw_tx, tx_ctx) < 0) err = -1;
                else {
                    uint32_t pt_len = 0u;
                    if (lab_tls_decrypt_rec(c, rtype, body, rlen, &pt_len) != 0) {
                        err = -1;
                    } else if (rtype == LAB_TLS_REC_ALERT) {
                        /* RFC 5246: AlertDescription close_notify == 0 -> clean EOF (1), else fatal (-1) */
                        err = (pt_len >= 2u && body[1] == 0u) ? 1 : -1;
                    } else if (rtype == LAB_TLS_REC_APP && pt_len > 0u && on_app_rx) {
                        on_app_rx(app_ctx, slot, body, pt_len);
                    }
                }
            } else {
                err = -1;
            }

            uint32_t consumed = 5u + rlen;
            if (consumed < c->rx_raw_len)
                ltls_memmove(c->rx_raw, c->rx_raw + consumed, c->rx_raw_len - consumed);
            c->rx_raw_len -= consumed;
            if (err != 0 || c->state == LAB_TLS_ST_CLOSED) {
                c->state = LAB_TLS_ST_CLOSED;
                return (err > 0) ? 1 : -1;
            }
        }
        if (c->state == LAB_TLS_ST_CLOSED) return -1;
    }
    return 0;
}

#endif /* S5_LAB_TLS_H */
