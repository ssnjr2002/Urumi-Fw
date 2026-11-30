// bus.c — USART2 on PF0 (TX) / PF1 (RX), DE on PF3 driven by XDIR. XDIR is on
// the same pin every DB32 board uses for DE, with or without RS485_USE_XDIR.
#include <avr/io.h>
#include "bus.h"      // first: common.h needs stdbool in C
#include "common.h"

#define BUS_BAUD_REG ((uint16_t)((64UL * F_CPU + 8UL * RS485_BAUD) / (16UL * RS485_BAUD)))

static uint16_t rxIdx;
static bool     inFrame;
static bool     discard;

void bus_init(void) {
    PORTF.OUTSET = PIN0_bm;
    PORTF.DIRSET = PIN0_bm | PIN3_bm;
    USART2.BAUD  = BUS_BAUD_REG;
    USART2.CTRLC = USART_CHSIZE_9BITH_gc;
    USART2.CTRLA = USART_RS485_ENABLE_gc;
    USART2.CTRLB = USART_RXEN_bm | USART_TXEN_bm;
}

// Back to reset state, so the application starts from a clean USART.
void bus_deinit(void) {
    USART2.CTRLB = 0;
    USART2.CTRLA = 0;
    USART2.CTRLC = USART_CHSIZE_8BIT_gc;
    USART2.BAUD  = 0;
    PORTF.DIRCLR = PIN0_bm | PIN3_bm;
    PORTF.OUTCLR = PIN0_bm;
}

uint16_t bus_poll(uint8_t id, uint8_t *f) {
    while (USART2.STATUS & USART_RXCIF_bm) {
        uint8_t h = USART2.RXDATAH;
        uint8_t b = USART2.RXDATAL;
        if ((h & USART_FERR_bm) || !(h & 1)) {   // bad byte, or a stream byte
            inFrame = false;
            continue;
        }
        if (!inFrame) { inFrame = true; rxIdx = 0; discard = false; }
        f[rxIdx++] = b;
        if (rxIdx == 1 && b != id && b != BUS_ADDR_BROADCAST) discard = true;
        if (rxIdx < 4 || rxIdx != 3u + f[2] + 1u) continue;
        inFrame = false;
        if (!discard) return rxIdx;
    }
    return 0;
}

uint8_t bus_crc8(const uint8_t *d, uint16_t n) {
    uint8_t c = 0;
    while (n--) {
        c ^= *d++;
        for (uint8_t k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0x8C : c >> 1;
    }
    return c;
}

void bus_send(uint8_t *f, uint16_t len) {
    f[len - 1] = bus_crc8(f, len - 1);
    USART2.STATUS = USART_TXCIF_bm;
    // A stream byte first: it resets the parser on every listening node.
    while (!(USART2.STATUS & USART_DREIF_bm)) {}
    USART2.TXDATAH = 0;
    USART2.TXDATAL = 0;
    for (uint16_t i = 0; i < len; i++) {
        while (!(USART2.STATUS & USART_DREIF_bm)) {}
        USART2.TXDATAH = 1;
        USART2.TXDATAL = f[i];
    }
    while (!(USART2.STATUS & USART_TXCIF_bm)) {}
    USART2.STATUS = USART_TXCIF_bm;
}
