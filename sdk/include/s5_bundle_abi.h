#ifndef S5_BUNDLE_ABI_H
#define S5_BUNDLE_ABI_H

#include <stdint.h>

/* ============================================================================
 * Luminol S5_DK.BIN Trailing Bundle Container ABI (S5BD v1)
 *
 * Appended at B = ALIGN4(sizeof(S5DevKitHeader) + hdr.payload_size) in
 * A:\S5_DK.BIN. Stage-1 loader reads only [0 .. 0x20 + payload_size), so S5BD
 * adds 0 B to the 256 KiB Core RAM slot and 0 ms to Stage-1 boot.
 * ============================================================================ */

#define S5_BUNDLE_MAGIC         0x44423553u /* "S5BD" */
#define S5_BUNDLE_VERSION       1u
#define S5_BUNDLE_MAX_ENTRIES   8u

/* Entry types */
#define S5_BD_TYPE_C3_STAGE2    1u /* CPU3 Stage-2 main ELF (launched by s5ldr) */
#define S5_BD_TYPE_C3_ASSET     2u /* Companion asset / LKM (e.g. s5_sae.ko) */

/* Entry launch policy flags */
#define S5_BD_FLAG_ONDEMAND     0u        /* Load on demand (default, e.g. when net enabled) */
#define S5_BD_FLAG_AUTOSTART    (1u << 0) /* Auto-launch once CPU3 s5ldr reports ready */

typedef struct {
    uint32_t magic;        /* +0x00: S5_BUNDLE_MAGIC ("S5BD") */
    uint16_t version;      /* +0x04: S5_BUNDLE_VERSION (1) */
    uint16_t entry_count;  /* +0x06: 1..S5_BUNDLE_MAX_ENTRIES */
    uint32_t total_size;   /* +0x08: Total bytes from this header to bundle EOF */
    uint32_t hdr_crc32;    /* +0x0C: IEEE CRC32 over header(hdr_crc32=0) + entries[0..N) */
    uint32_t reserved[2];  /* +0x10..0x17: 0 */
} S5BundleHeader;          /* 24 B */

typedef struct {
    char     name[16];     /* +0x00: Strict ASCII [a-z0-9._-], e.g. "s5netd", "s5_sae.ko" */
    uint16_t type;         /* +0x10: S5_BD_TYPE_* */
    uint16_t flags;        /* +0x12: S5_BD_FLAG_* */
    uint32_t data_off;     /* +0x14: Byte offset relative to S5BundleHeader (16B aligned) */
    uint32_t data_size;    /* +0x18: Payload byte length */
    uint32_t crc32;        /* +0x1C: Payload IEEE 802.3 CRC32 */
    uint32_t version;      /* +0x20: Semantic version 0x00MMmmpp */
} S5BundleEntry;           /* 36 B */

_Static_assert(sizeof(S5BundleHeader) == 24u, "S5BundleHeader size drift");
_Static_assert(sizeof(S5BundleEntry)  == 36u, "S5BundleEntry size drift");

#endif /* S5_BUNDLE_ABI_H */
