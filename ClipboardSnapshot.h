#pragma once

// Reads and writes LI_CLIPBOARD_FORMAT_SNAPSHOT transfers for clients that do
// not have the native Windows clipboard. All functions are pure: they do no I/O,
// allocate nothing, and may be called from any thread.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LI_CLIP_TEXT 1 // UTF-16LE, CRLF line ends, NUL terminated
#define LI_CLIP_HTML 2 // Windows CF_HTML
#define LI_CLIP_RTF  3
#define LI_CLIP_DIB  4 // BMP file without its 14-byte file header
#define LI_CLIP_PNG  5
#define LI_CLIP_JPEG 6
#define LI_CLIP_JFIF 7

#define LI_CLIP_MAX_ITEMS 9
#define LI_CLIP_MAX_SNAPSHOT_BYTES (64u * 1024u * 1024u)
#define LI_CLIP_BMP_HEADER_BYTES 14

typedef struct _LI_CLIP_ITEM {
    uint32_t kind;
    const void* data;
    size_t size;
} LI_CLIP_ITEM, *PLI_CLIP_ITEM;

// Validates a whole snapshot and lists its items in the sender's order. The
// items point into data. Unknown kinds are skipped. Returns the item count, or
// -1 when the snapshot is malformed.
int LiClipboardParseSnapshot(const void* data, size_t size, LI_CLIP_ITEM items[LI_CLIP_MAX_ITEMS]);

// Writes a snapshot. Returns the bytes needed, or 0 for invalid items or a
// snapshot over the size limit. Nothing is written unless the result is
// nonzero and at most capacity, so call once with capacity 0 for the size.
size_t LiClipboardBuildSnapshot(const LI_CLIP_ITEM* items, int count, void* out, size_t capacity);

// Converts LI_CLIP_TEXT to UTF-16 units in host byte order with LF line ends
// and no terminator. Text stops at the first NUL. Returns the units needed;
// writes at most capacity units.
size_t LiClipboardDecodeText(const void* data, size_t size, uint16_t* out, size_t capacity);

// Converts UTF-16 units in host byte order to LI_CLIP_TEXT. Text stops at the
// first NUL. Returns the bytes needed; writes nothing if capacity is smaller.
size_t LiClipboardEncodeText(const uint16_t* text, size_t units, void* out, size_t capacity);

// Fills in the file header which turns LI_CLIP_DIB bytes into a BMP file.
// Returns 0, or -1 when the DIB is malformed.
int LiClipboardBmpHeader(const void* dib, size_t size, uint8_t header[LI_CLIP_BMP_HEADER_BYTES]);

#ifdef __cplusplus
}
#endif
