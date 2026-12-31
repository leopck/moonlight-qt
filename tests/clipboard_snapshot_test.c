// Tests the portable snapshot codec that the phone clients use. The expected
// bytes are written out by hand from the layout in Sunshine's clipboard.cpp.
#include "ClipboardSnapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(condition)                                                \
    do {                                                                \
        if (!(condition)) {                                             \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            failures++;                                                 \
        }                                                               \
    } while (0)

// One text item: "a\r\nb" plus its terminator, 10 bytes.
static const uint8_t golden[] = {
    'P', 'C', 'B', 'B', 1, 0, 1, 0, 32, 0, 0, 0, 1, 0, 0, 0,
    58, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 0, 0, 0, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0, 0, 0,
    'a', 0, '\r', 0, '\n', 0, 'b', 0, 0, 0};

// Parses a heap copy of the exact size, so ASan catches any overread.
static int parseExact(const uint8_t* bytes, size_t size, LI_CLIP_ITEM* items) {
    uint8_t* copy = malloc(size ? size : 1);
    int result;
    memcpy(copy, bytes, size);
    result = LiClipboardParseSnapshot(copy, size, items);
    free(copy);
    return result;
}

static void testGolden(void) {
    const uint16_t text[] = {'a', '\n', 'b'};
    uint8_t encoded[64], snapshot[128];
    uint16_t decoded[8];
    LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS];
    LI_CLIP_ITEM item = {LI_CLIP_TEXT, encoded, 0};

    item.size = LiClipboardEncodeText(text, 3, encoded, sizeof(encoded));
    CHECK(item.size == 10);
    CHECK(LiClipboardBuildSnapshot(&item, 1, snapshot, sizeof(snapshot)) == sizeof(golden));
    CHECK(memcmp(snapshot, golden, sizeof(golden)) == 0);

    CHECK(LiClipboardParseSnapshot(golden, sizeof(golden), items) == 1);
    CHECK(items[0].kind == LI_CLIP_TEXT && items[0].size == 10);
    CHECK(LiClipboardDecodeText(items[0].data, items[0].size, decoded, 8) == 3);
    CHECK(memcmp(decoded, text, sizeof(text)) == 0);
}

static void testLineEnds(void) {
    const uint16_t mixed[] = {'\n', '\r', '\n', '\r', 'x', 0, 'y'};
    const uint8_t expected[] = {'\r', 0, '\n', 0, '\r', 0, '\n', 0, '\r', 0, 'x', 0, 0, 0};
    uint8_t out[32];
    uint16_t back[8];

    // Existing CRLF is not doubled, a lone CR stays, and text ends at NUL.
    CHECK(LiClipboardEncodeText(mixed, 7, out, sizeof(out)) == sizeof(expected));
    CHECK(memcmp(out, expected, sizeof(expected)) == 0);
    CHECK(LiClipboardDecodeText(out, sizeof(expected), back, 8) == 4);
    CHECK(back[0] == '\n' && back[1] == '\n' && back[2] == '\r' && back[3] == 'x');

    // A short buffer is never overrun and the size is still reported.
    memset(out, 0xee, sizeof(out));
    CHECK(LiClipboardEncodeText(mixed, 7, out, 13) == sizeof(expected));
    CHECK(out[0] == 0xee);
    back[1] = 0xeeee;
    CHECK(LiClipboardDecodeText(expected, sizeof(expected), back, 1) == 4);
    CHECK(back[1] == 0xeeee);
}

static void testMalformed(void) {
    LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS];
    uint8_t bytes[sizeof(golden)];
    size_t i;

    for (i = 0; i < sizeof(golden); i++) {
        CHECK(parseExact(golden, i, items) == -1);
    }
    // Any change in either header or the terminator is rejected, except the
    // kind, where another value is another valid or unknown kind.
    for (i = 0; i < sizeof(golden); i++) {
        int payload = i >= 48 && i < 56;
        int kind = i >= 32 && i < 36;
        if (payload || kind) {
            continue;
        }
        memcpy(bytes, golden, sizeof(golden));
        bytes[i] ^= 0x40;
        CHECK(parseExact(bytes, sizeof(bytes), items) == -1);
    }
    // A declared size near 2^64 must not wrap.
    memcpy(bytes, golden, sizeof(golden));
    memset(bytes + 40, 0xff, 8);
    CHECK(parseExact(bytes, sizeof(bytes), items) == -1);
    // An unknown kind is skipped, not an error.
    memcpy(bytes, golden, sizeof(golden));
    bytes[32] = 77;
    CHECK(parseExact(bytes, sizeof(bytes), items) == 0);
}

static void testMultipleItems(void) {
    const uint8_t text[] = {'h', 0, 0, 0};
    const uint8_t png[] = {0x89, 'P', 'N', 'G', 1, 2, 3};
    LI_CLIP_ITEM in[2] = {{LI_CLIP_TEXT, text, sizeof(text)}, {LI_CLIP_PNG, png, sizeof(png)}};
    LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS];
    uint8_t out[128];
    size_t size = LiClipboardBuildSnapshot(in, 2, out, sizeof(out));

    CHECK(size == 32 + 16 + 4 + 16 + 7);
    CHECK(LiClipboardParseSnapshot(out, size, items) == 2);
    CHECK(items[1].kind == LI_CLIP_PNG && items[1].size == 7 && memcmp(items[1].data, png, 7) == 0);

    // The PNG item starts after both headers and the text.
    out[32 + 16 + 4] = LI_CLIP_TEXT; // odd size, not terminated
    CHECK(LiClipboardParseSnapshot(out, size, items) == -1);
    in[1].data = text;
    in[1].size = sizeof(text);
    size = LiClipboardBuildSnapshot(in, 2, out, sizeof(out));
    CHECK(LiClipboardParseSnapshot(out, size, items) == 2);
    out[32 + 16 + 4] = LI_CLIP_TEXT; // valid text, but a second one
    CHECK(LiClipboardParseSnapshot(out, size, items) == -1);
    in[1].kind = LI_CLIP_TEXT;
    CHECK(LiClipboardBuildSnapshot(in, 2, out, sizeof(out)) == 0);
    in[1].kind = LI_CLIP_PNG;
    in[1].size = LI_CLIP_MAX_SNAPSHOT_BYTES;
    CHECK(LiClipboardBuildSnapshot(in, 2, NULL, 0) == 0);
    in[1].size = 0;
    CHECK(LiClipboardBuildSnapshot(in, 2, NULL, 0) == 0);
}

static void testBmp(void) {
    uint8_t dib[40 + 1024 + 64] = {40};
    uint8_t header[LI_CLIP_BMP_HEADER_BYTES];

    dib[14] = 32;
    CHECK(LiClipboardBmpHeader(dib, 40 + 64, header) == 0);
    CHECK(header[0] == 'B' && header[1] == 'M' && header[2] == 118 && header[10] == 54);
    dib[16] = 3; // three color masks follow the header
    CHECK(LiClipboardBmpHeader(dib, 40 + 64, header) == 0 && header[10] == 66);
    dib[0] = 124; // a V5 header already contains them
    CHECK(LiClipboardBmpHeader(dib, 200, header) == 0 && header[10] == 138);
    dib[0] = 40;
    dib[16] = 0;
    dib[14] = 8; // full 256 color palette
    CHECK(LiClipboardBmpHeader(dib, sizeof(dib), header) == 0);
    CHECK(header[10] == (1078 & 0xff) && header[11] == (1078 >> 8));

    CHECK(LiClipboardBmpHeader(dib, 1064, header) == -1); // palette, no pixels
    CHECK(LiClipboardBmpHeader(dib, 39, header) == -1);
    memset(dib + 32, 0xff, 4); // palette size must not wrap
    CHECK(LiClipboardBmpHeader(dib, sizeof(dib), header) == -1);
    dib[0] = 12;
    CHECK(LiClipboardBmpHeader(dib, sizeof(dib), header) == -1);
}

static void testRandom(void) {
    LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS];
    uint8_t header[LI_CLIP_BMP_HEADER_BYTES];
    int round, i, count, flips;

    srand(1);
    for (round = 0; round < 200000; round++) {
        uint8_t* bytes = malloc(sizeof(golden));
        memcpy(bytes, golden, sizeof(golden));
        flips = 1 + rand() % 6;
        while (flips--) {
            bytes[(size_t)rand() % sizeof(golden)] = (uint8_t)rand();
        }
        count = LiClipboardParseSnapshot(bytes, sizeof(golden), items);
        for (i = 0; i < count; i++) {
            const uint8_t* start = items[i].data;
            CHECK(start >= bytes && items[i].size <= (size_t)(bytes + sizeof(golden) - start));
        }
        LiClipboardBmpHeader(bytes, sizeof(golden), header);
        free(bytes);
    }
}

int main(void) {
    testGolden();
    testLineEnds();
    testMalformed();
    testMultipleItems();
    testBmp();
    testRandom();
    if (failures) {
        printf("%d clipboard snapshot checks failed\n", failures);
        return 1;
    }
    printf("clipboard snapshot tests passed\n");
    return 0;
}
