#ifndef RANGE_RATING_H
#define RANGE_RATING_H

/* The DC-S5 V2.90 reads and writes the xmp:Rating XML element as one digit.
 * JPEGs store the packet in APP1. RW2 files use TIFF tag 700 in IFD0.
 * Keep files with unknown metadata and check Windows EXIF ratings as well. */
static uint32_t exif_u16(const uint8_t *bytes, int little) {
    return little ? bytes[0] | ((uint32_t)bytes[1] << 8)
                  : bytes[1] | ((uint32_t)bytes[0] << 8);
}

static uint32_t exif_u32(const uint8_t *bytes, int little) {
    uint32_t first = exif_u16(bytes, little), second = exif_u16(bytes + 2, little);
    return little ? first | (second << 16) : second | (first << 16);
}

static int bytes_start_with(const uint8_t *data, uint32_t len, const char *s) {
    while (*s) {
        if (!len || *data != (uint8_t)*s) return 0;
        --len;
        ++data;
        ++s;
    }
    return 1;
}

static int xmp_is_unrated(const uint8_t *data, uint32_t size) {
    static const char binding[] = "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\"";
    static const char zero[] = "<xmp:Rating>0</xmp:Rating>";
    uint32_t declarations = 0, ratings = 0, zero_elements = 0;
    for (uint32_t i = 0u; i < size; ++i) {
        if (data[i] == '\0') {
            /* Firmware places a single NUL at the end of the packet. */
            if (i + 1u != size) return 0;
            break;
        }
        if (bytes_start_with(data + i, size - i, "xmlns:xmp")) {
            if (!bytes_start_with(data + i, size - i, binding)) return 0;
            ++declarations;
        } else if (bytes_start_with(data + i, size - i, "Rating")) {
            ++ratings;
        } else if (bytes_start_with(data + i, size - i, zero)) {
            ++zero_elements;
        }
    }
    return declarations == 1u && ratings == 2u && zero_elements == 1u;
}

static inline int rw2_is_unrated(const uint8_t *data, uint32_t len) {
    if (len < 26u || data[0] != 'I' || data[1] != 'I' || exif_u16(data + 2, 1) != 0x55u)
        return 0;
    uint32_t offset = exif_u32(data + 4, 1);
    if (offset < 8u || offset > len - 6u) return 0;
    uint32_t count = exif_u16(data + offset, 1);
    if (!count || count > (len - offset - 6u) / 12u) return 0;
    uint32_t packets = 0;
    const uint8_t *entry = data + offset + 2u;
    for (uint32_t i = 0u; i < count; ++i, entry += 12u) {
        uint32_t tag = exif_u16(entry, 1);
        if (tag == 0x4746u || tag == 0x4749u) return 0;
        if (tag != 700u) continue;
        uint32_t bytes = exif_u32(entry + 4, 1);
        uint32_t start = exif_u32(entry + 8, 1);
        if (++packets != 1u || exif_u16(entry + 2, 1) != 7u ||
            start > len || bytes > len - start || !xmp_is_unrated(data + start, bytes))
            return 0;
    }
    return packets == 1u;
}

static int exif_is_unrated(const uint8_t *tiff, uint32_t len) {
    if (len < 14u) return 0;
    int little = tiff[0] == 'I' && tiff[1] == 'I';
    if (!little && (tiff[0] != 'M' || tiff[1] != 'M')) return 0;
    if (exif_u16(tiff + 2, little) != 42u) return 0;
    uint32_t offset = exif_u32(tiff + 4, little);
    if (offset < 8u || offset > len - 6u) return 0;
    uint32_t count = exif_u16(tiff + offset, little);
    if (!count || count > (len - offset - 6u) / 12u) return 0;
    const uint8_t *entry = tiff + offset + 2u;
    for (uint32_t i = 0u; i < count; ++i, entry += 12u) {
        uint32_t tag = exif_u16(entry, little);
        if (tag == 0x4746u || tag == 0x4749u) {
            if (exif_u16(entry + 2, little) != 3u ||
                exif_u32(entry + 4, little) != 1u ||
                exif_u16(entry + 8, little) != 0u)
                return 0;
        }
        /* TIFF tag 700 is embedded XMP. Treat it as potentially rated. */
        if (tag == 700u) return 0;
    }
    return 1;
}

static int jpeg_is_unrated(const uint8_t *data, uint32_t size) {
    if (size < 4u || data[0] != 0xffu || data[1] != 0xd8u) return 0;
    uint32_t pos = 2u;
    int found_exif = 0, found_xmp = 0;
    while (pos < size) {
        if (data[pos++] != 0xffu) return 0;
        while (pos < size && data[pos] == 0xffu) ++pos;
        if (pos == size) return 0;
        uint32_t marker = data[pos++];
        if (marker < 0xc0u || marker == 0xd8u || marker == 0xd9u ||
            (marker >= 0xd0u && marker <= 0xd7u) || size - pos < 2u)
            return 0;
        uint32_t length = exif_u16(data + pos, 0);
        if (length < 2u || length > size - pos) return 0;
        if (marker == 0xdau) return found_exif && found_xmp && length >= 8u;
        if (marker == 0xe1u) {
            const uint8_t *payload = data + pos + 2u;
            uint32_t bytes = length - 2u;
            static const char xmp_id[] = "http://ns.adobe.com/xap/1.0/";
            if (bytes >= 6u && bytes_start_with(payload, bytes, "Exif") &&
                payload[4] == 0u && payload[5] == 0u) {
                if (found_exif || !exif_is_unrated(payload + 6u, bytes - 6u)) return 0;
                found_exif = 1;
            } else if (bytes >= sizeof(xmp_id) && bytes_start_with(payload, bytes, xmp_id) &&
                       payload[sizeof(xmp_id) - 1u] == 0u) {
                if (found_xmp || !xmp_is_unrated(payload + sizeof(xmp_id), bytes - sizeof(xmp_id)))
                    return 0;
                found_xmp = 1;
            } else {
                return 0;
            }
        }
        pos += length;
    }
    return 0;
}

#endif
