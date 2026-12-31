#include "ClipboardSnapshot.h"

#include <string.h>

// Snapshot layout, little endian:
//   "PCBB" | u16 version=1 | u16 operation=1 | u32 header size=32 |
//   u32 item count | u64 total bytes | u64 reserved=0
// then per item: u32 kind | u32 reserved=0 | u64 size | bytes
#define SNAPSHOT_HEADER_BYTES 32
#define ITEM_HEADER_BYTES 16
#define SNAPSHOT_VERSION 1
#define SNAPSHOT_OPERATION 1
#define LAST_KNOWN_KIND 9

#define DIB_INFO_HEADER_BYTES 40
#define DIB_MAX_HEADER_BYTES 124
#define DIB_BITFIELDS 3
#define DIB_ALPHABITFIELDS 6

static uint16_t load16(const uint8_t* p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t load32(const uint8_t* p) {
    return (uint32_t)load16(p) | ((uint32_t)load16(p + 2) << 16);
}

static uint64_t load64(const uint8_t* p) {
    return (uint64_t)load32(p) | ((uint64_t)load32(p + 4) << 32);
}

static void store16(uint8_t* p, uint16_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void store32(uint8_t* p, uint32_t value) {
    store16(p, (uint16_t)value);
    store16(p + 2, (uint16_t)(value >> 16));
}

static void store64(uint8_t* p, uint64_t value) {
    store32(p, (uint32_t)value);
    store32(p + 4, (uint32_t)(value >> 32));
}

static int itemValid(uint32_t kind, const uint8_t* data, size_t size) {
    if (kind == 0 || size == 0) {
        return 0;
    }
    if (kind == LI_CLIP_TEXT) {
        return size % 2 == 0 && load16(data + size - 2) == 0;
    }
    return 1;
}

int LiClipboardParseSnapshot(const void* data, size_t size, LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS]) {
    const uint8_t* p = data;
    size_t offset = SNAPSHOT_HEADER_BYTES;
    uint32_t count, i;
    int found = 0;

    if (p == NULL || size < SNAPSHOT_HEADER_BYTES || size > LI_CLIP_MAX_SNAPSHOT_BYTES ||
        memcmp(p, "PCBB", 4) != 0 || load16(p + 4) != SNAPSHOT_VERSION ||
        load16(p + 6) != SNAPSHOT_OPERATION || load32(p + 8) != SNAPSHOT_HEADER_BYTES ||
        load64(p + 16) != size || load64(p + 24) != 0) {
        return -1;
    }

    count = load32(p + 12);
    if (count == 0 || count > LI_CLIP_MAX_ITEMS) {
        return -1;
    }

    for (i = 0; i < count; i++) {
        uint32_t kind;
        uint64_t itemSize;
        int j;

        if (size - offset < ITEM_HEADER_BYTES) {
            return -1;
        }
        kind = load32(p + offset);
        itemSize = load64(p + offset + 8);
        if (load32(p + offset + 4) != 0) {
            return -1;
        }
        offset += ITEM_HEADER_BYTES;
        if (itemSize > size - offset || !itemValid(kind, p + offset, (size_t)itemSize)) {
            return -1;
        }
        for (j = 0; j < found; j++) {
            if (items[j].kind == kind) {
                return -1;
            }
        }
        if (kind <= LAST_KNOWN_KIND) {
            items[found].kind = kind;
            items[found].data = p + offset;
            items[found].size = (size_t)itemSize;
            found++;
        }
        offset += (size_t)itemSize;
    }

    return offset == size ? found : -1;
}

size_t LiClipboardBuildSnapshot(const LI_CLIP_ITEM* items, int count, void* out, size_t capacity) {
    size_t total = SNAPSHOT_HEADER_BYTES;
    uint8_t* p = out;
    int i, j;

    if (items == NULL || count <= 0 || count > LI_CLIP_MAX_ITEMS) {
        return 0;
    }

    for (i = 0; i < count; i++) {
        if (items[i].data == NULL || items[i].kind > LAST_KNOWN_KIND ||
            !itemValid(items[i].kind, items[i].data, items[i].size)) {
            return 0;
        }
        for (j = 0; j < i; j++) {
            if (items[j].kind == items[i].kind) {
                return 0;
            }
        }
        if (total + ITEM_HEADER_BYTES > LI_CLIP_MAX_SNAPSHOT_BYTES ||
            items[i].size > LI_CLIP_MAX_SNAPSHOT_BYTES - total - ITEM_HEADER_BYTES) {
            return 0;
        }
        total += ITEM_HEADER_BYTES + items[i].size;
    }

    if (p == NULL || capacity < total) {
        return total;
    }

    memcpy(p, "PCBB", 4);
    store16(p + 4, SNAPSHOT_VERSION);
    store16(p + 6, SNAPSHOT_OPERATION);
    store32(p + 8, SNAPSHOT_HEADER_BYTES);
    store32(p + 12, (uint32_t)count);
    store64(p + 16, total);
    store64(p + 24, 0);
    p += SNAPSHOT_HEADER_BYTES;

    for (i = 0; i < count; i++) {
        store32(p, items[i].kind);
        store32(p + 4, 0);
        store64(p + 8, items[i].size);
        memcpy(p + ITEM_HEADER_BYTES, items[i].data, items[i].size);
        p += ITEM_HEADER_BYTES + items[i].size;
    }

    return total;
}

size_t LiClipboardDecodeText(const void* data, size_t size, uint16_t* out, size_t capacity) {
    const uint8_t* p = data;
    size_t units = size / 2;
    size_t written = 0;
    size_t i;

    for (i = 0; i < units; i++) {
        uint16_t unit = load16(p + i * 2);
        if (unit == 0) {
            break;
        }
        if (unit == '\r' && i + 1 < units && load16(p + (i + 1) * 2) == '\n') {
            continue;
        }
        if (out != NULL && written < capacity) {
            out[written] = unit;
        }
        written++;
    }

    return written;
}

size_t LiClipboardEncodeText(const uint16_t* text, size_t units, void* out, size_t capacity) {
    uint8_t* p = out;
    size_t needed = 2;
    size_t end, i;

    for (end = 0; end < units && text[end] != 0; end++) {
        needed += (text[end] == '\n' && (end == 0 || text[end - 1] != '\r')) ? 4 : 2;
    }

    if (p == NULL || capacity < needed) {
        return needed;
    }

    for (i = 0; i < end; i++) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) {
            store16(p, '\r');
            p += 2;
        }
        store16(p, text[i]);
        p += 2;
    }
    store16(p, 0);

    return needed;
}

int LiClipboardBmpHeader(const void* dib, size_t size, uint8_t header[LI_CLIP_BMP_HEADER_BYTES]) {
    const uint8_t* p = dib;
    uint32_t headerSize, compression, colors;
    uint16_t bits;
    uint64_t pixels;

    if (p == NULL || size < DIB_INFO_HEADER_BYTES || size > UINT32_MAX - LI_CLIP_BMP_HEADER_BYTES) {
        return -1;
    }

    headerSize = load32(p);
    bits = load16(p + 14);
    compression = load32(p + 16);
    colors = load32(p + 32);
    if (headerSize < DIB_INFO_HEADER_BYTES || headerSize > DIB_MAX_HEADER_BYTES) {
        return -1;
    }

    pixels = headerSize;
    if (headerSize == DIB_INFO_HEADER_BYTES) {
        // Later headers hold the color masks themselves.
        if (compression == DIB_BITFIELDS) {
            pixels += 12;
        }
        else if (compression == DIB_ALPHABITFIELDS) {
            pixels += 16;
        }
    }
    if (colors == 0 && bits != 0 && bits <= 8) {
        colors = 1u << bits;
    }
    pixels += (uint64_t)colors * 4;
    if (pixels >= size) {
        return -1;
    }

    header[0] = 'B';
    header[1] = 'M';
    store32(header + 2, (uint32_t)(size + LI_CLIP_BMP_HEADER_BYTES));
    store32(header + 6, 0);
    store32(header + 10, (uint32_t)(pixels + LI_CLIP_BMP_HEADER_BYTES));
    return 0;
}
