#pragma once
// console_frame.h — framing for a node's console: the bus frame
// [id][cmd][len][payload][crc8] over 8N1, with no 9th bit to mark a start.
// A frame ends at its length; a gap of CONSOLE_GAP_MS with no byte drops a
// partial one, so a lost byte costs one frame. Shared by the application and
// the bootloader; the caller checks the CRC and the id, as on the bus.
#include <stdint.h>
#include <stdbool.h>

#define CONSOLE_BAUD   115200UL
#define CONSOLE_GAP_MS 5

typedef struct {
    uint8_t *buf;
    uint16_t cap;        // a longer frame is counted to its end and dropped
    uint16_t n;
    uint16_t last;       // time of the last byte, in the caller's ms
} ConsoleFrame;

// Feeds one byte received at `now` (ms, wrapping). Returns the frame's length
// once a whole frame that fits `buf` has arrived, else 0.
static inline uint16_t console_frame_byte(ConsoleFrame *cf, uint8_t b, uint16_t now) {
    if (cf->n && (uint16_t)(now - cf->last) >= CONSOLE_GAP_MS) cf->n = 0;
    cf->last = now;
    if (cf->n < cf->cap) cf->buf[cf->n] = b;
    cf->n++;
    if (cf->n < 4) return 0;
    // The length byte is lost if it did not fit; cap is always at least 3.
    if (cf->n != 3u + cf->buf[2] + 1u) return 0;
    const uint16_t len = cf->n;
    cf->n = 0;
    return len <= cf->cap ? len : 0;
}
