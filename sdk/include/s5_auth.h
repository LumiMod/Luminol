#ifndef S5_AUTH_H
#define S5_AUTH_H

/* ============================================================================
 * Luminol Core Hardware Pairing Key Authentication (Stage 1)
 *
 * Derives a 6-character Crockford Base32 key from factory calibration region
 * `eep_adj @ 0x062E0000` (4,096 B) + rotatable `auth.epoch` stored in Core KV
 * (`__core__`). All BLE Bus (7C4E0006), non-exempt plugin TCP listeners
 * ("LATH"), and Core SSH (:2222) share one global KDF, HMAC-SHA256 verifier,
 * epoch counter, and brute-force lockout table inside S5_DK.BIN.
 * ============================================================================ */

#include <stdint.h>

#define S5_AUTH_KEY_LEN       6u
#define S5_AUTH_NONCE_LEN     16u
#define S5_AUTH_PROOF_LEN     32u

#define S5_AUTH_XPORT_BLE     1u
#define S5_AUTH_XPORT_TCP     2u

#define S5_AUTH_OK            0
#define S5_AUTH_ERR_DENIED   -1
#define S5_AUTH_ERR_LOCKED   -2
#define S5_AUTH_ERR_INVAL    -3
#define S5_AUTH_ERR_PERSIST  -4

void     s5_auth_zero(void *p, uint32_t n);
void     s5_auth_init(void);
void     s5_auth_load_kv(void);
void     s5_auth_prewarm(void);
int      s5_auth_prewarm_step(uint32_t max_rounds);
void     s5_auth_get_key(char out[S5_AUTH_KEY_LEN + 1u]);
uint32_t s5_auth_get_epoch(void);
int      s5_auth_rotate_epoch(char out_new_key[S5_AUTH_KEY_LEN + 1u]);

void     s5_auth_gen_nonce(uint8_t out16[S5_AUTH_NONCE_LEN]);
int      s5_auth_hmac_sha256(const uint8_t key32[32],
                             const uint8_t *msg, uint32_t msg_len,
                             uint8_t out32[32]);

int      s5_auth_verify(uint8_t xport_id,
                        const uint8_t server_nonce[S5_AUTH_NONCE_LEN],
                        const uint8_t client_nonce[S5_AUTH_NONCE_LEN],
                        const uint8_t proof[S5_AUTH_PROOF_LEN],
                        uint32_t *out_retry_sec);

int      s5_auth_verify_secret(const char *input, uint32_t len,
                               const char *custom_secret,
                               uint32_t *out_retry_sec);

int      s5_auth_verify_plain_key(const char *input, uint32_t len,
                                  uint32_t *out_retry_sec);

#ifdef S5_HOST_TEST
void     s5_auth_test_reset(void);
void     s5_auth_test_set_now_ms(uint32_t now_ms);
void     s5_auth_test_derive_kauth(const char key[S5_AUTH_KEY_LEN], uint8_t out32[32]);
#endif

#endif /* S5_AUTH_H */
