#ifndef JPEG_SW_H
#define JPEG_SW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * jpeg_encode_nv12 - standalone integer-only baseline JPEG encoder.
 *
 * Input is one standard, unsigned NV12 frame:
 *   y          Y plane, w * h bytes, row stride y_stride (>= w)
 *   uv         interleaved Cb,Cr plane, w * (h/2) bytes,
 *              row stride uv_stride (>= w); Cb is at even byte offsets
 *              and Cr at odd byte offsets; both are unsigned 0..255,
 *              centred at 128 (no input XOR is performed by default).
 *   w, h       even dimensions in pixels, 2 <= w,h <= 65534.
 *              The intended production frame is 2880x1920.
 *   out        caller-provided output buffer, not necessarily aligned
 *   out_cap    capacity of out in bytes
 *   quality    baseline quality, 1..100 inclusive
 *
 * Output is a complete standard baseline JPEG (SOI, APP0/JFIF, DQT,
 * SOF0 with 4:2:0 sampling, four Annex-K DHTs, SOS, entropy-coded scan,
 * EOI).  On success the JPEG size in bytes is returned.  On invalid
 * arguments or insufficient output capacity, 0 is returned; the output
 * contents are then unspecified (possibly partially written).
 *
 * The 4:2:0 vertical/horizontal sampling is a 2x2 box at the source
 * resolution: one Cb/Cr sample per 2x2 Y pixels, encoded in 16x16 MCUs
 * as Y00,Y01,Y10,Y11,Cb,Cr (each an 8x8 tile).
 *
 * Properties:
 *   - Integer/fixed-point arithmetic only; no floating point or libm.
 *   - No heap allocation and no large global buffers.
 *   - No writable static/global state; safe to re-enter from one call
 *     at a time per core (the function itself is thread-safe).
 *   - No dependency on the C library beyond stdint.h/stddef.h types
 *     (not even memcpy/memset is required by this implementation).
 *
 * Optional build-time override:
 *   Compile jpeg_sw.c with -DJPEG_SW_UV_SIGNED_INPUT=1 if the caller's
 *   chroma bytes are signed int8 with stored = CbCr - 128 (the hardware
 *   layout before compaction).  In that mode each byte is converted with
 *   byte ^ 0x80.  The default is 0: plain unsigned NV12.
 */
uint32_t jpeg_encode_nv12(const uint8_t *y, const uint8_t *uv,
                          uint32_t w, uint32_t h,
                          uint32_t y_stride, uint32_t uv_stride,
                          uint8_t *out, uint32_t out_cap,
                          uint32_t quality);

#ifdef __cplusplus
}
#endif

#endif /* JPEG_SW_H */

/*
 * jpeg_sw.c - standalone integer-only baseline JPEG encoder for one NV12
 * frame.  See jpeg_sw.h for the API and contract.
 *
 * No heap, no floating point, no libm, no writable global state, and no
 * C-library calls are needed.  Only a 64-entry int32 block plus small
 * locals lives on the stack in the frame loop.  The four standard
 * Annex-K Huffman tables are emitted verbatim; precomputed canonical
 * (code,length) lookup arrays avoid rebuilding them at run time.
 */

#include <stddef.h>

#ifndef JPEG_SW_UV_SIGNED_INPUT
#define JPEG_SW_UV_SIGNED_INPUT 0
#endif

#if JPEG_SW_UV_SIGNED_INPUT
#define JPEG_SW_UV_TO_UNSIGNED(v) ((uint8_t)((uint8_t)(v) ^ 0x80u))
#else
#define JPEG_SW_UV_TO_UNSIGNED(v) ((uint8_t)(v))
#endif

/* ------------------------------------------------------------------ */
/* Standard Annex-K Huffman tables (bits counts and symbol lists).     */
/* code[]/size[] are generated offline from bits[]/vals[] using the    */
/* canonical JPEG Huffman procedure; unused entries have size 0.       */
/* ------------------------------------------------------------------ */

static const uint8_t jpeg_dc_luma_bits[16] = {
    0, 1, 5, 1, 1, 1, 1, 1,
    1, 0, 0, 0, 0, 0, 0, 0
};
static const uint8_t jpeg_dc_luma_vals[12] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b
};
static const uint16_t jpeg_dc_luma_code[12] = {
    0x0000, 0x0002, 0x0003, 0x0004, 0x0005, 0x0006, 0x000e, 0x001e, 0x003e, 0x007e, 0x00fe, 0x01fe
};
static const uint8_t jpeg_dc_luma_size[12] = {
     2,  3,  3,  3,  3,  3,  4,  5,  6,  7,  8,  9
};

static const uint8_t jpeg_dc_chroma_bits[16] = {
    0, 3, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 0, 0, 0, 0, 0
};
static const uint8_t jpeg_dc_chroma_vals[12] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b
};
static const uint16_t jpeg_dc_chroma_code[12] = {
    0x0000, 0x0001, 0x0002, 0x0006, 0x000e, 0x001e, 0x003e, 0x007e, 0x00fe, 0x01fe, 0x03fe, 0x07fe
};
static const uint8_t jpeg_dc_chroma_size[12] = {
     2,  2,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11
};

static const uint8_t jpeg_ac_luma_bits[16] = {
    0, 2, 1, 3, 3, 2, 4, 3,
    5, 5, 4, 4, 0, 0, 1, 125
};
static const uint8_t jpeg_ac_luma_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa
};
static const uint16_t jpeg_ac_luma_code[256] = {
    0x000a, 0x0000, 0x0001, 0x0004, 0x000b, 0x001a, 0x0078, 0x00f8, 0x03f6, 0xff82, 0xff83, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x000c, 0x001b, 0x0079, 0x01f6, 0x07f6, 0xff84, 0xff85, 0xff86, 0xff87, 0xff88, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x001c, 0x00f9, 0x03f7, 0x0ff4, 0xff89, 0xff8a, 0xff8b, 0xff8c, 0xff8d, 0xff8e, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x003a, 0x01f7, 0x0ff5, 0xff8f, 0xff90, 0xff91, 0xff92, 0xff93, 0xff94, 0xff95, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x003b, 0x03f8, 0xff96, 0xff97, 0xff98, 0xff99, 0xff9a, 0xff9b, 0xff9c, 0xff9d, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x007a, 0x07f7, 0xff9e, 0xff9f, 0xffa0, 0xffa1, 0xffa2, 0xffa3, 0xffa4, 0xffa5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x007b, 0x0ff6, 0xffa6, 0xffa7, 0xffa8, 0xffa9, 0xffaa, 0xffab, 0xffac, 0xffad, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x00fa, 0x0ff7, 0xffae, 0xffaf, 0xffb0, 0xffb1, 0xffb2, 0xffb3, 0xffb4, 0xffb5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01f8, 0x7fc0, 0xffb6, 0xffb7, 0xffb8, 0xffb9, 0xffba, 0xffbb, 0xffbc, 0xffbd, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01f9, 0xffbe, 0xffbf, 0xffc0, 0xffc1, 0xffc2, 0xffc3, 0xffc4, 0xffc5, 0xffc6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01fa, 0xffc7, 0xffc8, 0xffc9, 0xffca, 0xffcb, 0xffcc, 0xffcd, 0xffce, 0xffcf, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x03f9, 0xffd0, 0xffd1, 0xffd2, 0xffd3, 0xffd4, 0xffd5, 0xffd6, 0xffd7, 0xffd8, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x03fa, 0xffd9, 0xffda, 0xffdb, 0xffdc, 0xffdd, 0xffde, 0xffdf, 0xffe0, 0xffe1, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x07f8, 0xffe2, 0xffe3, 0xffe4, 0xffe5, 0xffe6, 0xffe7, 0xffe8, 0xffe9, 0xffea, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0xffeb, 0xffec, 0xffed, 0xffee, 0xffef, 0xfff0, 0xfff1, 0xfff2, 0xfff3, 0xfff4, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x07f9, 0xfff5, 0xfff6, 0xfff7, 0xfff8, 0xfff9, 0xfffa, 0xfffb, 0xfffc, 0xfffd, 0xfffe, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
};
static const uint8_t jpeg_ac_luma_size[256] = {
     4,  2,  2,  3,  4,  5,  7,  8, 10, 16, 16,  0,  0,  0,  0,  0,
     0,  4,  5,  7,  9, 11, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  5,  8, 10, 12, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  6,  9, 12, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  6, 10, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  7, 11, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  7, 12, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  8, 12, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 15, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0, 10, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0, 10, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0, 11, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
    11, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
};

static const uint8_t jpeg_ac_chroma_bits[16] = {
    0, 2, 1, 2, 4, 4, 3, 4,
    7, 5, 4, 4, 0, 1, 2, 119
};
static const uint8_t jpeg_ac_chroma_vals[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa
};
static const uint16_t jpeg_ac_chroma_code[256] = {
    0x0000, 0x0001, 0x0004, 0x000a, 0x0018, 0x0019, 0x0038, 0x0078, 0x01f4, 0x03f6, 0x0ff4, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x000b, 0x0039, 0x00f6, 0x01f5, 0x07f6, 0x0ff5, 0xff88, 0xff89, 0xff8a, 0xff8b, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x001a, 0x00f7, 0x03f7, 0x0ff6, 0x7fc2, 0xff8c, 0xff8d, 0xff8e, 0xff8f, 0xff90, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x001b, 0x00f8, 0x03f8, 0x0ff7, 0xff91, 0xff92, 0xff93, 0xff94, 0xff95, 0xff96, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x003a, 0x01f6, 0xff97, 0xff98, 0xff99, 0xff9a, 0xff9b, 0xff9c, 0xff9d, 0xff9e, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x003b, 0x03f9, 0xff9f, 0xffa0, 0xffa1, 0xffa2, 0xffa3, 0xffa4, 0xffa5, 0xffa6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0079, 0x07f7, 0xffa7, 0xffa8, 0xffa9, 0xffaa, 0xffab, 0xffac, 0xffad, 0xffae, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x007a, 0x07f8, 0xffaf, 0xffb0, 0xffb1, 0xffb2, 0xffb3, 0xffb4, 0xffb5, 0xffb6, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x00f9, 0xffb7, 0xffb8, 0xffb9, 0xffba, 0xffbb, 0xffbc, 0xffbd, 0xffbe, 0xffbf, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01f7, 0xffc0, 0xffc1, 0xffc2, 0xffc3, 0xffc4, 0xffc5, 0xffc6, 0xffc7, 0xffc8, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01f8, 0xffc9, 0xffca, 0xffcb, 0xffcc, 0xffcd, 0xffce, 0xffcf, 0xffd0, 0xffd1, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01f9, 0xffd2, 0xffd3, 0xffd4, 0xffd5, 0xffd6, 0xffd7, 0xffd8, 0xffd9, 0xffda, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x01fa, 0xffdb, 0xffdc, 0xffdd, 0xffde, 0xffdf, 0xffe0, 0xffe1, 0xffe2, 0xffe3, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x07f9, 0xffe4, 0xffe5, 0xffe6, 0xffe7, 0xffe8, 0xffe9, 0xffea, 0xffeb, 0xffec, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x3fe0, 0xffed, 0xffee, 0xffef, 0xfff0, 0xfff1, 0xfff2, 0xfff3, 0xfff4, 0xfff5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x03fa, 0x7fc3, 0xfff6, 0xfff7, 0xfff8, 0xfff9, 0xfffa, 0xfffb, 0xfffc, 0xfffd, 0xfffe, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
};
static const uint8_t jpeg_ac_chroma_size[256] = {
     2,  2,  3,  4,  5,  5,  6,  7,  9, 10, 12,  0,  0,  0,  0,  0,
     0,  4,  6,  8,  9, 11, 12, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  5,  8, 10, 12, 15, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  5,  8, 10, 12, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  6,  9, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  6, 10, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  7, 11, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  7, 11, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  8, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0,  9, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0, 11, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
     0, 14, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
    10, 15, 16, 16, 16, 16, 16, 16, 16, 16, 16,  0,  0,  0,  0,  0,
};

typedef struct {
    const uint8_t *bits;    /* 16 code-length counts (bits for lengths 1..16) */
    const uint8_t *vals;    /* symbols in canonical-code order */
    const uint16_t *code;   /* canonical code indexed by symbol */
    const uint8_t *size;    /* code length indexed by symbol; 0 = invalid */
    uint16_t nvals;         /* number of entries in bits[]/vals[] stream */
    uint16_t max_symbol;    /* highest symbol index valid in code[]/size[] */
} jpeg_huff_table;

static const jpeg_huff_table jpeg_dc_luma = {
    jpeg_dc_luma_bits, jpeg_dc_luma_vals, jpeg_dc_luma_code,
    jpeg_dc_luma_size, 12u, 11u
};
static const jpeg_huff_table jpeg_ac_luma = {
    jpeg_ac_luma_bits, jpeg_ac_luma_vals, jpeg_ac_luma_code,
    jpeg_ac_luma_size, 162u, 255u
};
static const jpeg_huff_table jpeg_dc_chroma = {
    jpeg_dc_chroma_bits, jpeg_dc_chroma_vals, jpeg_dc_chroma_code,
    jpeg_dc_chroma_size, 12u, 11u
};
static const jpeg_huff_table jpeg_ac_chroma = {
    jpeg_ac_chroma_bits, jpeg_ac_chroma_vals, jpeg_ac_chroma_code,
    jpeg_ac_chroma_size, 162u, 255u
};

typedef struct {
    const jpeg_huff_table *table;
    uint8_t class_id;       /* DHT Tc<<4 | Th */
} jpeg_dht_desc;

static const jpeg_dht_desc jpeg_dht_list[4] = {
    { &jpeg_dc_luma,   0x00u },   /* DC luminance, table 0   */
    { &jpeg_ac_luma,   0x10u },   /* AC luminance, table 0   */
    { &jpeg_dc_chroma, 0x01u },   /* DC chrominance, table 1 */
    { &jpeg_ac_chroma, 0x11u }    /* AC chrominance, table 1 */
};

/* ------------------------------------------------------------------ */
/* JPEG zig-zag order: scan index -> 8x8 natural (row-major) index.    */
/* ------------------------------------------------------------------ */
static const uint8_t jpeg_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* Annex-K Table K.1 / K.2, natural (row-major) order. */
static const uint8_t jpeg_qbase_luma[64] = {
    16, 11, 10, 16, 24, 40, 51, 61,
    12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56,
    14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77,
    24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103, 99
};

static const uint8_t jpeg_qbase_chroma[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

static const uint8_t jpeg_app0[18] = {
    0xFFu, 0xE0u, 0x00u, 0x10u,             /* APP0, length 16 */
    0x4Au, 0x46u, 0x49u, 0x46u, 0x00u,      /* "JFIF\0" */
    0x01u, 0x01u,                           /* version 1.01 */
    0x00u,                                  /* density units: none */
    0x00u, 0x01u, 0x00u, 0x01u,             /* X/Y density = 1 */
    0x00u, 0x00u                            /* no thumbnail */
};

/* ------------------------------------------------------------------ */
/* Output buffer and bit writer.                                       */
/* ------------------------------------------------------------------ */
typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t pos;
    uint32_t acc;           /* partial entropy byte, right-aligned */
    uint32_t nbits;         /* number of valid low bits in acc (0..7) */
    uint8_t error;          /* nonzero once any write did not fit */
} jpeg_bw;

/* Raw (header/marker) byte, no 0xFF stuffing. */
static void jpeg_bw_raw_byte(jpeg_bw *bw, uint8_t v)
{
    if (bw->error || bw->pos >= bw->cap) {
        bw->error = 1u;
        return;
    }
    bw->buf[bw->pos++] = v;
}

static void jpeg_bw_raw_bytes(jpeg_bw *bw, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++)
        jpeg_bw_raw_byte(bw, p[i]);
}

static void jpeg_bw_marker(jpeg_bw *bw, uint8_t marker, uint16_t length)
{
    jpeg_bw_raw_byte(bw, 0xFFu);
    jpeg_bw_raw_byte(bw, marker);
    jpeg_bw_raw_byte(bw, (uint8_t)(length >> 8));
    jpeg_bw_raw_byte(bw, (uint8_t)(length & 0xFFu));
}

/* Entropy-coded byte: insert 0x00 after 0xFF (byte stuffing). */
static void jpeg_bw_scan_byte(jpeg_bw *bw, uint8_t v)
{
    uint32_t need;
    if (bw->error)
        return;
    need = (v == 0xFFu) ? 2u : 1u;
    if (bw->cap - bw->pos < need) {
        bw->error = 1u;
        return;
    }
    bw->buf[bw->pos++] = v;
    if (v == 0xFFu)
        bw->buf[bw->pos++] = 0x00u;
}

/* Append nbits (1..16) of bits, most-significant bit first. */
static void jpeg_bw_put_bits(jpeg_bw *bw, uint32_t bits, uint32_t nbits)
{
    uint32_t acc;
    if (bw->error || nbits == 0u)
        return;
    acc = (bw->acc << nbits) |
          (bits & ((1u << nbits) - 1u));
    nbits += bw->nbits;
    while (nbits >= 8u) {
        nbits -= 8u;
        jpeg_bw_scan_byte(bw, (uint8_t)((acc >> nbits) & 0xFFu));
        if (bw->error)
            return;
    }
    bw->acc = acc & ((1u << nbits) - 1u);
    bw->nbits = nbits;
}

/* Pad the last entropy byte with 1-bits. */
static void jpeg_bw_flush_bits(jpeg_bw *bw)
{
    uint32_t pad;
    if (bw->error || bw->nbits == 0u)
        return;
    pad = 8u - bw->nbits;
    jpeg_bw_put_bits(bw, (1u << pad) - 1u, pad);
}

/* ------------------------------------------------------------------ */
/* Quantisation table construction.                                    */
/* ------------------------------------------------------------------ */
static void jpeg_make_quant_tables(uint8_t q[2][64], uint32_t quality)
{
    uint32_t scale;
    uint32_t table;
    uint32_t k;
    const uint8_t *base;

    /* libjpeg's Annex-K scaling rule, entirely integer. */
    if (quality < 50u)
        scale = 5000u / quality;
    else
        scale = 200u - 2u * quality;

    for (table = 0u; table < 2u; table++) {
        base = (table == 0u) ? jpeg_qbase_luma : jpeg_qbase_chroma;
        for (k = 0u; k < 64u; k++) {
            uint32_t v = ((uint32_t)base[jpeg_zigzag[k]] * scale + 50u) / 100u;
            if (v < 1u)
                v = 1u;
            else if (v > 255u)
                v = 255u;
            q[table][k] = (uint8_t)v;   /* stored in zig-zag order */
        }
    }
}

/* ------------------------------------------------------------------ */
/* JPEG headers.                                                       */
/* ------------------------------------------------------------------ */
static void jpeg_write_headers(jpeg_bw *bw, uint32_t w, uint32_t h,
                               const uint8_t q[2][64])
{
    uint32_t t;
    uint32_t k;
    uint32_t i;

    jpeg_bw_raw_bytes(bw, jpeg_app0, (uint32_t)sizeof(jpeg_app0));

    /* DQT: one 8-bit quantisation table per marker, in zig-zag order. */
    for (t = 0u; t < 2u; t++) {
        jpeg_bw_marker(bw, 0xDBu, 67u);
        jpeg_bw_raw_byte(bw, (uint8_t)t);
        for (k = 0u; k < 64u; k++)
            jpeg_bw_raw_byte(bw, q[t][k]);
    }

    /* SOF0: 8-bit precision, three components, Y 2x2, Cb/Cr 1x1. */
    jpeg_bw_marker(bw, 0xC0u, 17u);
    jpeg_bw_raw_byte(bw, 8u);
    jpeg_bw_raw_byte(bw, (uint8_t)(h >> 8));
    jpeg_bw_raw_byte(bw, (uint8_t)h);
    jpeg_bw_raw_byte(bw, (uint8_t)(w >> 8));
    jpeg_bw_raw_byte(bw, (uint8_t)w);
    jpeg_bw_raw_byte(bw, 3u);
    jpeg_bw_raw_byte(bw, 1u);       /* component id: Y */
    jpeg_bw_raw_byte(bw, 0x22u);    /* H=2, V=2 */
    jpeg_bw_raw_byte(bw, 0u);       /* quant table 0 */
    jpeg_bw_raw_byte(bw, 2u);       /* component id: Cb */
    jpeg_bw_raw_byte(bw, 0x11u);    /* H=1, V=1 */
    jpeg_bw_raw_byte(bw, 1u);       /* quant table 1 */
    jpeg_bw_raw_byte(bw, 3u);       /* component id: Cr */
    jpeg_bw_raw_byte(bw, 0x11u);    /* H=1, V=1 */
    jpeg_bw_raw_byte(bw, 1u);       /* quant table 1 */

    /* DHT: standard Annex-K DC/AC luminance and chrominance tables. */
    for (i = 0u; i < 4u; i++) {
        const jpeg_huff_table *ht = jpeg_dht_list[i].table;
        uint16_t length = (uint16_t)(19u + ht->nvals);
        jpeg_bw_marker(bw, 0xC4u, length);
        jpeg_bw_raw_byte(bw, jpeg_dht_list[i].class_id);
        jpeg_bw_raw_bytes(bw, ht->bits, 16u);
        jpeg_bw_raw_bytes(bw, ht->vals, ht->nvals);
    }

    /* SOS: interleaved scan of all three components, full spectrum. */
    jpeg_bw_marker(bw, 0xDAu, 12u);
    jpeg_bw_raw_byte(bw, 3u);
    jpeg_bw_raw_byte(bw, 1u);
    jpeg_bw_raw_byte(bw, 0x00u);    /* Y: DC table 0, AC table 0 */
    jpeg_bw_raw_byte(bw, 2u);
    jpeg_bw_raw_byte(bw, 0x11u);    /* Cb: DC table 1, AC table 1 */
    jpeg_bw_raw_byte(bw, 3u);
    jpeg_bw_raw_byte(bw, 0x11u);    /* Cr: DC table 1, AC table 1 */
    jpeg_bw_raw_byte(bw, 0u);       /* Ss */
    jpeg_bw_raw_byte(bw, 63u);      /* Se */
    jpeg_bw_raw_byte(bw, 0u);       /* Ah=0, Al=0 */
}

/* ------------------------------------------------------------------ */
/* Integer fixed-point 8x8 forward DCT.                                */
/*                                                                     */
/* 1-D pass: orthonormal DCT-II scaled by 32768 (Q15).  Constants are  */
/* a single 1-D DCT:                                                   */
/*   even: E0=C0*(s0+s1+s2+s3), E2=D1*(s0-s3)+D3*(s1-s2), ...          */
/*   odd:  O1=a0*d0+a1*d1+a2*d2+a3*d3, ...                             */
/* with C0=11585, D1=15137, D3=6270, a={16069,13623,9102,3196}.        */
/* After the row pass values are rounded from Q15 to Q5 (resolution    */
/* 1/32 coefficient); the column pass then yields Q20 and is rounded   */
/* to an integer coefficient.  Max |1-D coefficient| is <= 362, so     */
/* the Q5 intermediates and all 32-bit products stay in range.         */
/* ------------------------------------------------------------------ */

/* Logical (arithmetic) right shift without relying on signed >>. */
static int32_t jpeg_sar32(int32_t x, uint32_t n)
{
    uint32_t ux = (uint32_t)x;
    if (x < 0)
        return (int32_t)~((~ux) >> n);
    return (int32_t)(ux >> n);
}

/* Arithmetic right shift by n with round-to-nearest (half up). */
static int32_t jpeg_round_shift(int32_t x, uint32_t n)
{
    return jpeg_sar32(x + (int32_t)(1u << (n - 1u)), n);
}

static void jpeg_dct1d(const int32_t *in, int32_t *out)
{
    int32_t s0 = in[0] + in[7];
    int32_t s1 = in[1] + in[6];
    int32_t s2 = in[2] + in[5];
    int32_t s3 = in[3] + in[4];
    int32_t d0 = in[0] - in[7];
    int32_t d1 = in[1] - in[6];
    int32_t d2 = in[2] - in[5];
    int32_t d3 = in[3] - in[4];

    out[0] = (s0 + s1 + s2 + s3) * 11585;
    out[2] = (s0 - s3) * 15137 + (s1 - s2) * 6270;
    out[4] = (s0 - s1 - s2 + s3) * 11585;
    out[6] = (s0 - s3) * 6270 - (s1 - s2) * 15137;

    out[1] = d0 * 16069 + d1 * 13623 + d2 * 9102 + d3 * 3196;
    out[3] = d0 * 13623 - d1 * 3196 - d2 * 16069 - d3 * 9102;
    out[5] = d0 * 9102 - d1 * 16069 + d2 * 3196 + d3 * 13623;
    out[7] = d0 * 3196 - d1 * 9102 + d2 * 13623 - d3 * 16069;
}

/* In-place-ish 8x8 DCT: on entry block[] holds 8-bit samples-128 in
 * natural order; on return it holds unquantised integer DCT
 * coefficients in natural order. */
static void jpeg_dct8x8(int32_t *block)
{
    int32_t v[8];
    int32_t t[8];
    uint32_t r;
    uint32_t c;

    /* Rows: samples -> Q15, then rounded to Q5 for the column pass. */
    for (r = 0u; r < 8u; r++) {
        int32_t *row = block + (r << 3);
        for (c = 0u; c < 8u; c++)
            v[c] = row[c];
        jpeg_dct1d(v, t);
        for (c = 0u; c < 8u; c++)
            row[c] = jpeg_round_shift(t[c], 10u);   /* Q15 -> Q5 */
    }

    /* Columns: Q5 -> Q20, then rounded to the integer coefficient. */
    for (c = 0u; c < 8u; c++) {
        for (r = 0u; r < 8u; r++)
            v[r] = block[(r << 3) + c];
        jpeg_dct1d(v, t);
        for (r = 0u; r < 8u; r++)
            block[(r << 3) + c] = jpeg_round_shift(t[r], 20u); /* Q20 */
    }
}

/* ------------------------------------------------------------------ */
/* Entropy coding of one DCT block.                                    */
/* ------------------------------------------------------------------ */
static uint32_t jpeg_bit_length(uint32_t v)
{
    uint32_t n = 0u;
    while (v != 0u) {
        n++;
        v >>= 1;
    }
    return n;
}

static void jpeg_emit_huff(jpeg_bw *bw, const jpeg_huff_table *ht,
                           uint32_t symbol, uint32_t extra, uint32_t extra_nbits)
{
    uint32_t nbits;
    if (bw->error)
        return;
    if (symbol > ht->max_symbol) {
        bw->error = 1u;
        return;
    }
    nbits = ht->size[symbol];
    if (nbits == 0u) {
        bw->error = 1u;
        return;
    }
    jpeg_bw_put_bits(bw, ht->code[symbol], nbits);
    if (extra_nbits != 0u)
        jpeg_bw_put_bits(bw, extra, extra_nbits);
}

/* Quantise one coefficient with round-to-nearest (away from zero on
 * exact halves), using integer division only. */
static int32_t jpeg_quantize_one(int32_t coef, uint32_t step)
{
    uint32_t half = step >> 1;
    if (coef >= 0)
        return (int32_t)(((uint32_t)coef + half) / step);
    return -(int32_t)(((uint32_t)(-coef) + half) / step);
}

/* block[] is in natural order; quant[] is in zig-zag order. */
static void jpeg_encode_block(jpeg_bw *bw, const int32_t *block,
                              const uint8_t *quant,
                              int32_t *prev_dc,
                              const jpeg_huff_table *dc_table,
                              const jpeg_huff_table *ac_table)
{
    int32_t dc = jpeg_quantize_one(block[0], quant[0]);
    int32_t diff = dc - *prev_dc;
    uint32_t mag = (diff < 0) ? (uint32_t)(-diff) : (uint32_t)diff;
    uint32_t category = jpeg_bit_length(mag);
    uint32_t extra;
    uint32_t run = 0u;
    uint32_t k;

    if (category > 11u) {       /* Annex-K DC category limit */
        bw->error = 1u;
        return;
    }
    if (category == 0u)
        extra = 0u;
    else if (diff >= 0)
        extra = (uint32_t)diff;
    else
        extra = (uint32_t)diff + ((1u << category) - 1u);

    jpeg_emit_huff(bw, dc_table, category, extra, category);
    *prev_dc = dc;
    if (bw->error)
        return;

    for (k = 1u; k < 64u; k++) {
        int32_t coef = block[jpeg_zigzag[k]];
        int32_t q = jpeg_quantize_one(coef, quant[k]);
        uint32_t amag;
        uint32_t size;
        uint32_t symbol;

        if (q == 0) {
            run++;
            continue;
        }
        while (run >= 16u) {
            jpeg_emit_huff(bw, ac_table, 0xF0u, 0u, 0u);  /* ZRL */
            if (bw->error)
                return;
            run -= 16u;
        }

        amag = (q < 0) ? (uint32_t)(-q) : (uint32_t)q;
        size = jpeg_bit_length(amag);
        if (size > 10u) {       /* Annex-K AC category limit */
            bw->error = 1u;
            return;
        }
        symbol = (run << 4) | size;
        if (q >= 0)
            extra = (uint32_t)q;
        else
            extra = (uint32_t)q + ((1u << size) - 1u);

        jpeg_emit_huff(bw, ac_table, symbol, extra, size);
        if (bw->error)
            return;
        run = 0u;
    }

    if (run != 0u) {
        jpeg_emit_huff(bw, ac_table, 0x00u, 0u, 0u);  /* EOB */
    }
}

/* ------------------------------------------------------------------ */
/* NV12 tile loading.                                                  */
/* ------------------------------------------------------------------ */
static void jpeg_load_luma(int32_t *block, const uint8_t *y,
                           uint32_t w, uint32_t h,
                           uint32_t y_stride,
                           uint32_t x0, uint32_t y0)
{
    uint32_t r;
    uint32_t c;
    for (r = 0u; r < 8u; r++) {
        uint32_t sy = y0 + r;
        const uint8_t *row;
        if (sy >= h)
            sy = h - 1u;        /* replicate the last line */
        row = y + (size_t)sy * (size_t)y_stride;
        for (c = 0u; c < 8u; c++) {
            uint32_t sx = x0 + c;
            if (sx >= w)
                sx = w - 1u;    /* replicate the last pixel */
            block[(r << 3) + c] = (int32_t)row[sx] - 128;
        }
    }
}

/* channel: 0 = Cb, 1 = Cr.  (x0,y0) are chroma-sample coordinates. */
static void jpeg_load_chroma(int32_t *block, const uint8_t *uv,
                             uint32_t cw, uint32_t ch,
                             uint32_t uv_stride,
                             uint32_t x0, uint32_t y0,
                             uint32_t channel)
{
    uint32_t r;
    uint32_t c;
    for (r = 0u; r < 8u; r++) {
        uint32_t sy = y0 + r;
        const uint8_t *row;
        if (sy >= ch)
            sy = ch - 1u;
        row = uv + (size_t)sy * (size_t)uv_stride;
        for (c = 0u; c < 8u; c++) {
            uint32_t sx = x0 + c;
            uint8_t s;
            if (sx >= cw)
                sx = cw - 1u;
            s = row[(size_t)sx * 2u + channel];
            s = JPEG_SW_UV_TO_UNSIGNED(s);
            block[(r << 3) + c] = (int32_t)s - 128;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Scan: raster order of 16x16 MCUs; inside an MCU the six blocks are  */
/* Y top-left, Y top-right, Y bottom-left, Y bottom-right, Cb, Cr.     */
/* ------------------------------------------------------------------ */
static void jpeg_encode_scan(jpeg_bw *bw,
                             const uint8_t *y, const uint8_t *uv,
                             uint32_t w, uint32_t h,
                             uint32_t y_stride, uint32_t uv_stride,
                             const uint8_t q[2][64])
{
    uint32_t mcu_w = (w + 15u) >> 4;
    uint32_t mcu_h = (h + 15u) >> 4;
    uint32_t cw = w >> 1;
    uint32_t ch = h >> 1;
    int32_t block[64];
    int32_t prev_dc[3];
    uint32_t mx;
    uint32_t my;

    prev_dc[0] = 0;
    prev_dc[1] = 0;
    prev_dc[2] = 0;

    for (my = 0u; my < mcu_h; my++) {
        for (mx = 0u; mx < mcu_w; mx++) {
            uint32_t by;
            uint32_t bx;

            for (by = 0u; by < 2u; by++) {
                for (bx = 0u; bx < 2u; bx++) {
                    jpeg_load_luma(block, y, w, h, y_stride,
                                   (mx << 4) + (bx << 3),
                                   (my << 4) + (by << 3));
                    jpeg_dct8x8(block);
                    jpeg_encode_block(bw, block, q[0], &prev_dc[0],
                                      &jpeg_dc_luma, &jpeg_ac_luma);
                    if (bw->error)
                        return;
                }
            }

            jpeg_load_chroma(block, uv, cw, ch, uv_stride,
                             mx << 3, my << 3, 0u);
            jpeg_dct8x8(block);
            jpeg_encode_block(bw, block, q[1], &prev_dc[1],
                              &jpeg_dc_chroma, &jpeg_ac_chroma);
            if (bw->error)
                return;

            jpeg_load_chroma(block, uv, cw, ch, uv_stride,
                             mx << 3, my << 3, 1u);
            jpeg_dct8x8(block);
            jpeg_encode_block(bw, block, q[1], &prev_dc[2],
                              &jpeg_dc_chroma, &jpeg_ac_chroma);
            if (bw->error)
                return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public entry point.                                                 */
/* ------------------------------------------------------------------ */
uint32_t jpeg_encode_nv12(const uint8_t *y, const uint8_t *uv,
                          uint32_t w, uint32_t h,
                          uint32_t y_stride, uint32_t uv_stride,
                          uint8_t *out, uint32_t out_cap,
                          uint32_t quality)
{
    uint8_t qtables[2][64];
    jpeg_bw bw;

    if (y == NULL || uv == NULL || out == NULL)
        return 0u;
    if (w < 2u || h < 2u || w > 65534u || h > 65534u)
        return 0u;
    if ((w & 1u) != 0u || (h & 1u) != 0u)
        return 0u;
    if (y_stride < w || uv_stride < w)
        return 0u;
    if (quality < 1u || quality > 100u)
        return 0u;
    if (out_cap == 0u)
        return 0u;

    jpeg_make_quant_tables(qtables, quality);

    bw.buf = out;
    bw.cap = out_cap;
    bw.pos = 0u;
    bw.acc = 0u;
    bw.nbits = 0u;
    bw.error = 0u;

    /* SOI */
    jpeg_bw_raw_byte(&bw, 0xFFu);
    jpeg_bw_raw_byte(&bw, 0xD8u);

    jpeg_write_headers(&bw, w, h, qtables);
    if (!bw.error)
        jpeg_encode_scan(&bw, y, uv, w, h, y_stride, uv_stride, qtables);
    if (!bw.error) {
        jpeg_bw_flush_bits(&bw);
        if (!bw.error) {
            jpeg_bw_raw_byte(&bw, 0xFFu);
            jpeg_bw_raw_byte(&bw, 0xD9u);       /* EOI */
        }
    }

    if (bw.error)
        return 0u;
    return bw.pos;
}
