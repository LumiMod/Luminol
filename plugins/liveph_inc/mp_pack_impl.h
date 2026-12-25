/* mp_pack.h -- standalone Android "Motion Photo" packer (JPEG cover + MP4 trailer).
 *
 * Port of the OPPO/ColorOS-compatible path from the Panasonic S5 factory
 * liveph-r66.c (build_motion_xmp_app1 / build_oppo_minimal_exif / in-place
 * MP4 sanitizer / fmt_live_android).  No libc, no heap, no floating point,
 * no writable static state.  Host-testable and bare-metal friendly.
 *
 * Output layout:
 *
 *   FFD8  APP0(JFIF from input)  APP1(Exif, minimal OPPO UserComment)
 *         APP1(XMP, GCamera MotionPhoto v2 + OpCamera + Container Directory)
 *         <rest of the cover JPEG header up to SOS>
 *         <scan data> FFD9
 *         <sanitized MP4 trailer: ftyp/moov/free/mdat ...>
 *
 * The trailer is a byte-for-byte copy of the source MOV with only in-place
 * edits, so its length always equals MpSource.size and all stco/co64 chunk
 * offsets stay valid without relocation:
 *
 *   - top-level ftyp: brands rewritten to major "mp42", minor 0,
 *     compatible "isom","mp42" (box size kept)
 *   - top-level meta: replaced by a zero-filled 'free' box of the same size
 *   - top-level moov children: 'udta' and 'meta' replaced by same-size 'free';
 *     a 'trak' whose first stsd sample entry is 'twos'/'sowt'/'lpcm'/'in24'/
 *     'in32'/'fl32'/'tmcd' is replaced by a same-size 'free'; 'lpex' too
 *   - everything else (mdat, free, other traks) is copied verbatim
 *
 * XMP Item:Length for MotionPhoto and OpCamera:VideoLength are both set to
 * the exact trailer byte count (= MpSource.size).
 */
#ifndef MP_PACK_H
#define MP_PACK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Random-access read-only byte source (the MOV file on SD card). */
typedef struct {
    void    *ctx;
    uint32_t size;                                 /* total source length in bytes */
    /* Read exactly len bytes at off into dst.  Return 1 on success, 0 on error. */
    int (*read_at)(void *ctx, uint32_t off, void *dst, uint32_t len);
} MpSource;

/* Sequential sink (the output .jpg).  write must consume all len bytes. */
typedef struct {
    void *ctx;
    /* Return 1 on success, 0 on error.  len may be any size up to the full
     * JPEG (caller's implementation is expected to handle large buffers). */
    int (*write)(void *ctx, const void *src, uint32_t len);
} MpSink;

#define MP_OK          0
#define MP_EARG       -1   /* bad argument */
#define MP_ESCRATCH   -2   /* scratch_len < MP_SCRATCH_MIN */
#define MP_EJPEG      -3   /* jpeg is not a JPEG (no SOI) */
#define MP_EREAD      -4   /* MpSource.read_at failed */
#define MP_EWRITE     -5   /* MpSink.write failed */

/* Smallest usable scratch: one full 1569-byte APP1 XMP packet is assembled in
 * it.  Larger = fewer read/write round trips; 32..64 KiB is a good choice.
 * Scratch is only required during the call (no state kept). */
#define MP_SCRATCH_MIN         1569u
#define MP_SCRATCH_RECOMMENDED 32768u

/*
 * Pack one Motion Photo.
 *
 *   jpeg, jpg_len : whole cover JPEG in memory.  Its markers up to SOS are
 *                   walked; any existing APP1 Exif / XMP is dropped; the two
 *                   new APP1 segments are inserted after leading APP0s.
 *                   Trailing bytes after the final FFD9 (within the last
 *                   512 bytes) are trimmed.
 *   src           : MOV source (random access callbacks).
 *   sink          : output sink.  JPEG is written first, then the MOV.
 *   scratch       : caller-owned scratch, MP_SCRATCH_MIN <= scratch_len.
 *   out_video_len : optional; receives the exact sanitized trailer byte count
 *                   (= src->size), i.e. the value encoded in the XMP.
 *
 * Returns MP_OK (0) on success.  On any error a partial file may have been
 * written to sink; the caller must discard it.  On success the sink contains
 * exactly jpg_out_len + src->size bytes (jpg_out_len is not returned).
 */
int mp_pack_android(const uint8_t *jpeg, uint32_t jpg_len,
                    const MpSource *src, MpSink *sink,
                    uint8_t *scratch, uint32_t scratch_len,
                    uint32_t *out_video_len);

#ifdef __cplusplus
}
#endif

#endif /* MP_PACK_H */

/* mp_pack.c -- standalone Android Motion Photo packer.  See mp_pack.h.
 *
 * Ported from backup-r66/liveph-r66.c:
 *   build_motion_xmp_app1()        -> mp_build_xmp_app1()
 *   build_oppo_minimal_exif()      -> mp_build_exif_app1()
 *   mp4_trak_is_qt_incompatible()  -> mp_trak_incompatible()
 *   io_write_free_box()            -> mp_emit_free()
 *   io_copy_mp4_sanitized()        -> mp_emit_video() / mp_emit_moov()
 *   io_copy_jpeg_clean_eoi()       -> inline EOI trim in mp_pack_android()
 *   fmt_live_android()             -> mp_pack_android()
 *
 * Deliberate differences from the old file:
 *   - No faststart/relocation path; only the size-preserving in-place
 *     sanitizer is kept, so output trailer length == source length and all
 *     chunk offsets stay valid untouched.
 *   - moov children 'meta' and 'lpex' are also freed in place (the old
 *     fallback only freed 'udta' there; the 64 KiB Panasonic moov/meta was
 *     copied through).  Sizes are unchanged either way.
 *   - Existing APP1 Exif is dropped and replaced by the minimal OPPO Exif
 *     (the old code patched UserComment in place when it fitted).
 *   - The XMP is built with the final trailer length up front instead of
 *     writing 0 and seeking back to patch it.
 *
 * Constraints: no libc calls, no heap, no floating point, no writable static
 * state, small fixed stack (see host -fstack-usage results in README.md).
 */


#define MP_XMP_PAYLOAD_LEN 1536u
#define MP_XMP_APP1_LEN    (33u + MP_XMP_PAYLOAD_LEN)   /* 1569 bytes with FF E1 + len */
#define MP_EXIF_APP1_LEN   76u
#define MP_MAX_JPEG_SEGS   64u
#define MP_FREE_ZERO_CAP   32768u

#if MP_SCRATCH_MIN < MP_XMP_APP1_LEN
#error "MP_SCRATCH_MIN must hold a full APP1 XMP packet"
#endif

/* ====================================================================== */
/* Freestanding primitives (word copies; no compiler-visible libc calls)  */
/* ====================================================================== */

static void mp_memcpy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        while (n >= 16u) {
            uint32_t w0 = ((const uint32_t *)s)[0];
            uint32_t w1 = ((const uint32_t *)s)[1];
            uint32_t w2 = ((const uint32_t *)s)[2];
            uint32_t w3 = ((const uint32_t *)s)[3];
            ((uint32_t *)d)[0] = w0;
            ((uint32_t *)d)[1] = w1;
            ((uint32_t *)d)[2] = w2;
            ((uint32_t *)d)[3] = w3;
            d += 16u; s += 16u; n -= 16u;
        }
        while (n >= 4u) {
            *(uint32_t *)d = *(const uint32_t *)s;
            d += 4u; s += 4u; n -= 4u;
        }
    }
    while (n--) *d++ = *s++;
}

static void mp_memset(void *dst, uint8_t val, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = val;
}

static int mp_eq4(const uint8_t *p, const char *s)
{
    return p[0] == (uint8_t)s[0] && p[1] == (uint8_t)s[1] &&
           p[2] == (uint8_t)s[2] && p[3] == (uint8_t)s[3];
}

static int mp_memeq(const uint8_t *p, const char *s, uint32_t n)
{
    for (uint32_t i = 0u; i < n; ++i)
        if (p[i] != (uint8_t)s[i]) return 0;
    return 1;
}

static uint16_t mp_rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t mp_rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t mp_rd_be64(const uint8_t *p)
{
    return ((uint64_t)mp_rd_be32(p) << 32) | (uint64_t)mp_rd_be32(p + 4);
}

static void mp_wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void mp_wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void mp_wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void mp_wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static void mp_strcat(char *dst, uint32_t *pos, uint32_t cap, const char *s)
{
    if (!s) return;
    while (*s && *pos + 1u < cap)
        dst[(*pos)++] = *s++;
    dst[*pos] = '\0';
}

static void mp_strcat_u32(char *dst, uint32_t *pos, uint32_t cap, uint32_t v)
{
    char rev[12];
    uint32_t n = 0u;
    if (v == 0u) {
        rev[n++] = '0';
    } else {
        while (v > 0u && n < 12u) {
            rev[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0u && *pos + 1u < cap)
        dst[(*pos)++] = rev[--n];
    dst[*pos] = '\0';
}

/* ====================================================================== */
/* APP1 XMP: 1569-byte fixed packet (OPPO ColorOS compatible)             */
/* ====================================================================== */

static void mp_build_xmp_app1(uint8_t *out, uint32_t mp4_bytes)
{
    /* FF E1 [len_be16 = 2 + 29 + 1536] "http://ns.adobe.com/xap/1.0/\0" [1536 B XMP] */
    out[0] = 0xFFu; out[1] = 0xE1u;
    mp_wr_be16(out + 2, (uint16_t)(2u + 29u + MP_XMP_PAYLOAD_LEN));
    mp_memcpy(out + 4, "http://ns.adobe.com/xap/1.0/\0", 29u);

    char *x = (char *)(out + 33u);
    uint32_t pos = 0u;
    mp_strcat(x, &pos, MP_XMP_PAYLOAD_LEN,
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"Adobe XMP Core 5.1.0-jc003\">\n"
        "  <rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
        "    <rdf:Description rdf:about=\"\"\n"
        "        xmlns:GCamera=\"http://ns.google.com/photos/1.0/camera/\"\n"
        "        xmlns:OpCamera=\"http://ns.oplus.com/photos/1.0/camera/\"\n"
        "        xmlns:Container=\"http://ns.google.com/photos/1.0/container/\"\n"
        "        xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\"\n"
        "      GCamera:MotionPhoto=\"1\"\n"
        "      GCamera:MotionPhotoVersion=\"1\"\n"
        "      GCamera:MotionPhotoPresentationTimestampUs=\"33333\"\n"
        "      OpCamera:MotionPhotoPrimaryPresentationTimestampUs=\"33333\"\n"
        "      OpCamera:MotionPhotoOwner=\"oplus\"\n"
        "      OpCamera:OLivePhotoVersion=\"2\"\n"
        "      OpCamera:VideoLength=\"");
    mp_strcat_u32(x, &pos, MP_XMP_PAYLOAD_LEN, mp4_bytes);
    mp_strcat(x, &pos, MP_XMP_PAYLOAD_LEN,
        "\">\n"
        "      <Container:Directory>\n"
        "        <rdf:Seq>\n"
        "          <rdf:li rdf:parseType=\"Resource\">\n"
        "            <Container:Item\n"
        "              Item:Mime=\"image/jpeg\"\n"
        "              Item:Semantic=\"Primary\"\n"
        "              Item:Length=\"0\"\n"
        "              Item:Padding=\"0\"/>\n"
        "          </rdf:li>\n"
        "          <rdf:li rdf:parseType=\"Resource\">\n"
        "            <Container:Item\n"
        "              Item:Mime=\"video/mp4\"\n"
        "              Item:Semantic=\"MotionPhoto\"\n"
        "              Item:Length=\"");
    mp_strcat_u32(x, &pos, MP_XMP_PAYLOAD_LEN, mp4_bytes);
    mp_strcat(x, &pos, MP_XMP_PAYLOAD_LEN,
        "\"/>\n"
        "          </rdf:li>\n"
        "        </rdf:Seq>\n"
        "      </Container:Directory>\n"
        "    </rdf:Description>\n"
        "  </rdf:RDF>\n"
        "</x:xmpmeta>\n");
    while (pos < MP_XMP_PAYLOAD_LEN) x[pos++] = ' ';
}

/* ====================================================================== */
/* APP1 Exif: 66-byte TIFF with lowercase UserComment "ASCII\0\0\0oplus_8388608"
 * ====================================================================== */

static void mp_build_exif_app1(uint8_t *out)
{
    static const uint8_t k_uc[22] = {
        'A','S','C','I','I',0,0,0,
        'o','p','l','u','s','_','8','3','8','8','6','0','8',0
    };
    /* TIFF LE: hdr(8) + IFD0(18 @8) + ExifIFD(18 @26) + UserComment(22 @44) = 66 B */
    uint32_t tiff_len = 66u;
    out[0] = 0xFFu; out[1] = 0xE1u;
    mp_wr_be16(out + 2, (uint16_t)(8u + tiff_len));
    mp_memcpy(out + 4, "Exif\0\0", 6u);
    uint8_t *t = out + 10u;
    t[0] = 'I'; t[1] = 'I'; mp_wr_le16(t + 2, 42u); mp_wr_le32(t + 4, 8u);
    /* IFD0 @ 8: 1 entry -> ExifIFD (0x8769) @ 26 */
    mp_wr_le16(t + 8, 1u);
    mp_wr_le16(t + 10, 0x8769u); mp_wr_le16(t + 12, 4u); mp_wr_le32(t + 14, 1u); mp_wr_le32(t + 18, 26u);
    mp_wr_le32(t + 22, 0u);
    /* ExifIFD @ 26: 1 entry -> UserComment (0x9286) @ 44 */
    mp_wr_le16(t + 26, 1u);
    mp_wr_le16(t + 28, 0x9286u); mp_wr_le16(t + 30, 7u); mp_wr_le32(t + 32, 21u); mp_wr_le32(t + 36, 44u);
    mp_wr_le32(t + 40, 0u);
    mp_memcpy(t + 44, k_uc, 22u);
}

/* ====================================================================== */
/* MP4 sanitizer (in-place, size preserving)                              */
/* ====================================================================== */

static int mp_wr(MpSink *sink, const void *p, uint32_t n)
{
    return n == 0u || sink->write(sink->ctx, p, n);
}

/* Copy [off, off+len) of src to sink through scratch. */
static int mp_copy_range(const MpSource *src, MpSink *sink, uint8_t *scratch,
                         uint32_t scratch_len, uint32_t off, uint32_t len)
{
    if (off > src->size || len > src->size - off) return MP_EREAD;
    while (len > 0u) {
        uint32_t chunk = (len > scratch_len) ? scratch_len : len;
        if (!src->read_at(src->ctx, off, scratch, chunk)) return MP_EREAD;
        if (!mp_wr(sink, scratch, chunk)) return MP_EWRITE;
        off += chunk; len -= chunk;
    }
    return MP_OK;
}

/* Write a 'free' box of exactly sz bytes (8-byte header + zeros). */
static int mp_emit_free(MpSink *sink, uint8_t *scratch, uint32_t scratch_len, uint32_t sz)
{
    uint8_t hdr[8];
    uint32_t rem, zlen;
    if (sz < 8u) return MP_EARG;
    mp_wr_be32(hdr, sz);
    mp_memcpy(hdr + 4, "free", 4u);
    if (!mp_wr(sink, hdr, 8u)) return MP_EWRITE;
    rem = sz - 8u;
    if (rem == 0u) return MP_OK;
    zlen = (scratch_len > MP_FREE_ZERO_CAP) ? MP_FREE_ZERO_CAP : scratch_len;
    mp_memset(scratch, 0u, zlen);
    while (rem > 0u) {
        uint32_t w = (rem > zlen) ? zlen : rem;
        if (!mp_wr(sink, scratch, w)) return MP_EWRITE;
        rem -= w;
    }
    return MP_OK;
}

/* Scan a trak box for an stsd sample entry with a QuickTime-only format that
 * Android's MPEG4Extractor rejects: LPCM audio (twos/sowt/lpcm/in24/in32/fl32)
 * or tmcd timecode.  Same heuristic as the old mp4_trak_is_qt_incompatible. */
static int mp_trak_incompatible(const MpSource *src, uint8_t *scratch,
                                uint32_t scratch_len, uint32_t off, uint32_t sz)
{
    uint32_t end = off + sz;
    uint32_t cur = off + 8u;
    while (cur < end) {
        uint32_t want = end - cur;
        uint32_t i;
        if (want > scratch_len) want = scratch_len;
        if (!src->read_at(src->ctx, cur, scratch, want)) break;
        for (i = 0u; i + 20u <= want; ++i) {
            if (scratch[i] == 's' && scratch[i + 1u] == 't' &&
                scratch[i + 2u] == 's' && scratch[i + 3u] == 'd') {
                const uint8_t *cc = scratch + i + 16u;
                if (mp_eq4(cc, "twos") || mp_eq4(cc, "sowt") || mp_eq4(cc, "lpcm") ||
                    mp_eq4(cc, "in24") || mp_eq4(cc, "in32") || mp_eq4(cc, "fl32") ||
                    mp_eq4(cc, "tmcd"))
                    return 1;
                return 0;
            }
        }
        if (want >= 20u) {
            uint32_t back = (cur + want < end) ? 20u : 0u;
            cur += want - back;
        } else {
            cur += want;
        }
    }
    return 0;
}

/* Emit a 'moov' box in place: header copy, children copied or freed. */
static int mp_emit_moov(const MpSource *src, MpSink *sink, uint8_t *scratch,
                        uint32_t scratch_len, uint32_t off, uint32_t sz)
{
    uint8_t hdr[8];
    uint32_t cpos = off + 8u, cend = off + sz;
    int rc;

    mp_wr_be32(hdr, sz);
    mp_memcpy(hdr + 4, "moov", 4u);
    if (!mp_wr(sink, hdr, 8u)) return MP_EWRITE;

    for (uint32_t ci = 0u; ci < 4096u && cpos + 8u <= cend; ++ci) {
        uint8_t chdr[8];
        uint32_t csz;
        int drop = 0;
        if (!src->read_at(src->ctx, cpos, chdr, 8u)) return MP_EREAD;
        csz = mp_rd_be32(chdr);
        if (csz < 8u || csz > cend - cpos) {
            return mp_copy_range(src, sink, scratch, scratch_len, cpos, cend - cpos);
        }
        if (mp_eq4(chdr + 4, "trak") &&
            mp_trak_incompatible(src, scratch, scratch_len, cpos, csz))
            drop = 1;
        else if (mp_eq4(chdr + 4, "udta") || mp_eq4(chdr + 4, "meta") ||
                 mp_eq4(chdr + 4, "lpex"))
            drop = 1;
        rc = drop ? mp_emit_free(sink, scratch, scratch_len, csz)
                  : mp_copy_range(src, sink, scratch, scratch_len, cpos, csz);
        if (rc != MP_OK) return rc;
        cpos += csz;
    }
    if (cpos < cend)
        return mp_copy_range(src, sink, scratch, scratch_len, cpos, cend - cpos);
    return MP_OK;
}

/* Emit the sanitized trailer.  Every top-level box keeps its size, so the
 * emitted length equals src->size; *out_total is still accumulated and checked. */
static int mp_emit_video(const MpSource *src, MpSink *sink, uint8_t *scratch,
                         uint32_t scratch_len, uint32_t *out_total)
{
    uint32_t pos = 0u, total = 0u;
    uint8_t bhdr[16];
    int rc;

    for (uint32_t bi = 0u; bi < 64u && pos < src->size; ++bi) {
        uint32_t avail = src->size - pos;
        uint32_t gh = (avail < 16u) ? avail : 16u;
        uint32_t sz32, hsz, b;
        uint64_t bsz;

        if (gh < 8u || !src->read_at(src->ctx, pos, bhdr, gh)) break;
        sz32 = mp_rd_be32(bhdr);
        hsz = 8u;
        bsz = sz32;
        if (sz32 == 1u) {
            if (gh < 16u) break;
            bsz = mp_rd_be64(bhdr + 8u);
            hsz = 16u;
        }
        if (bsz < hsz || bsz > 0x7FFFFFFFull || bsz > (uint64_t)(src->size - pos))
            break;                                   /* malformed -> copy rest */
        b = (uint32_t)bsz;

        if (mp_eq4(bhdr + 4, "ftyp") && hsz == 8u && b >= 24u) {
            uint8_t f[24];
            if (!src->read_at(src->ctx, pos, f, 24u)) return MP_EREAD;
            mp_wr_be32(f, b);                        /* keep the box size */
            mp_memcpy(f + 8, "mp42", 4u);
            mp_wr_be32(f + 12, 0u);
            mp_memcpy(f + 16, "isom", 4u);
            mp_memcpy(f + 20, "mp42", 4u);
            if (!mp_wr(sink, f, 24u)) return MP_EWRITE;
            if (b > 24u) {
                rc = mp_copy_range(src, sink, scratch, scratch_len, pos + 24u, b - 24u);
                if (rc != MP_OK) return rc;
            }
        } else if (mp_eq4(bhdr + 4, "moov") && hsz == 8u && b >= 16u) {
            rc = mp_emit_moov(src, sink, scratch, scratch_len, pos, b);
            if (rc != MP_OK) return rc;
        } else if (mp_eq4(bhdr + 4, "meta") && b >= 8u) {
            rc = mp_emit_free(sink, scratch, scratch_len, b);
            if (rc != MP_OK) return rc;
        } else {
            rc = mp_copy_range(src, sink, scratch, scratch_len, pos, b);
            if (rc != MP_OK) return rc;
        }
        pos += b;
        total += b;
    }
    if (pos < src->size) {
        rc = mp_copy_range(src, sink, scratch, scratch_len, pos, src->size - pos);
        if (rc != MP_OK) return rc;
        total += src->size - pos;
    }
    if (total != src->size) return MP_EWRITE;
    *out_total = total;
    return MP_OK;
}

/* ====================================================================== */
/* Entry point                                                            */
/* ====================================================================== */

int mp_pack_android(const uint8_t *jpeg, uint32_t jpg_len,
                    const MpSource *src, MpSink *sink,
                    uint8_t *scratch, uint32_t scratch_len,
                    uint32_t *out_video_len)
{
    uint32_t video_len, jpg_end, sp;
    uint32_t tail, base;
    int wrote_xmp = 0, wrote_exif = 0;
    int rc;

    if (!jpeg || !src || !sink || !scratch || !out_video_len ||
        !src->read_at || !sink->write)
        return MP_EARG;
    if (scratch_len < MP_SCRATCH_MIN) return MP_ESCRATCH;
    if (src->size < 16u) return MP_EARG;
    if (jpg_len < 4u || jpeg[0] != 0xFFu || jpeg[1] != 0xD8u) return MP_EJPEG;

    video_len = src->size;                       /* sanitizer is size preserving */

    /* Trim trailing bytes after the final EOI found in the last 512 bytes. */
    jpg_end = jpg_len;
    tail = (jpg_len > 512u) ? 512u : jpg_len;
    base = jpg_len - tail;
    for (uint32_t i = tail - 1u; i >= 1u; --i) {
        if (jpeg[base + i - 1u] == 0xFFu && jpeg[base + i] == 0xD9u) {
            jpg_end = base + i + 1u;
            break;
        }
    }

    /* 1. SOI */
    if (!mp_wr(sink, jpeg, 2u)) return MP_EWRITE;

    /* 2. Walk JPEG marker segments until SOS / EOI, injecting Exif + XMP
     *    after leading APP0 segments and before the first other segment. */
    sp = 2u;
    for (uint32_t seg = 0u; seg < MP_MAX_JPEG_SEGS && sp + 4u <= jpg_end; ++seg) {
        uint8_t mk;
        uint32_t slen;
        if (jpeg[sp] != 0xFFu) break;
        mk = jpeg[sp + 1u];
        if (mk == 0xDAu || mk == 0xD9u) break;        /* SOS / EOI */
        slen = mp_rd_be16(jpeg + sp + 2u);
        if (slen < 2u || sp + 2u + slen > jpg_end) break;

        if (mk == 0xE0u) {                            /* APP0 JFIF: keep up front */
            if (!mp_wr(sink, jpeg + sp, 2u + slen)) return MP_EWRITE;
            sp += 2u + slen;
            continue;
        }
        if (mk == 0xE1u && slen >= 8u) {
            const uint8_t *sig = jpeg + sp + 4u;
            uint32_t sn = (slen - 2u < 29u) ? (slen - 2u) : 29u;
            if (sn >= 6u && mp_memeq(sig, "Exif\0\0", 6u)) {
                sp += 2u + slen;                      /* drop old Exif */
                continue;
            }
            if (sn >= 29u && mp_memeq(sig, "http://ns.adobe.com/xap/1.0/\0", 29u)) {
                sp += 2u + slen;                      /* drop old XMP */
                continue;
            }
        }
        if (!wrote_xmp) {
            if (!wrote_exif) {
                mp_build_exif_app1(scratch);
                if (!mp_wr(sink, scratch, MP_EXIF_APP1_LEN)) return MP_EWRITE;
                wrote_exif = 1;
            }
            mp_build_xmp_app1(scratch, video_len);
            if (!mp_wr(sink, scratch, MP_XMP_APP1_LEN)) return MP_EWRITE;
            wrote_xmp = 1;
        }
        if (!mp_wr(sink, jpeg + sp, 2u + slen)) return MP_EWRITE;
        sp += 2u + slen;
    }
    if (!wrote_xmp) {                                 /* reached SOS with no non-APP0 seg */
        if (!wrote_exif) {
            mp_build_exif_app1(scratch);
            if (!mp_wr(sink, scratch, MP_EXIF_APP1_LEN)) return MP_EWRITE;
            wrote_exif = 1;
        }
        mp_build_xmp_app1(scratch, video_len);
        if (!mp_wr(sink, scratch, MP_XMP_APP1_LEN)) return MP_EWRITE;
        wrote_xmp = 1;
    }

    /* 3. Remaining JPEG body (SOS .. final EOI), already in memory. */
    if (sp < jpg_end) {
        if (!mp_wr(sink, jpeg + sp, jpg_end - sp)) return MP_EWRITE;
    }

    /* 4. Sanitized MP4 trailer. */
    rc = mp_emit_video(src, sink, scratch, scratch_len, &video_len);
    if (rc != MP_OK) return rc;
    *out_video_len = video_len;
    return MP_OK;
}
