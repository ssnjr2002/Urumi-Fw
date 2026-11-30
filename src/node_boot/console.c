// console.c — the bootloader's console on USART1, PC0 (TX) / PC1 (RX), built
// only with -DBOOT_DEBUG_CONSOLE (node_boot_dbg). Polled; the RTC, at 1024 Hz
// from the 32 kHz oscillator, times the gap that drops a partial frame.
#ifdef BOOT_DEBUG_CONSOLE
#include <avr/io.h>
#include <string.h>
#include "bus.h"
#include "console.h"
#include "console_frame.h"

#define CON_BAUD_REG ((uint16_t)((64UL * F_CPU + 8UL * CONSOLE_BAUD) / (16UL * CONSOLE_BAUD)))

static uint8_t      rxBuf[BUS_FRAME_MAX];
static ConsoleFrame rx;      // set in console_init: no .data to copy

void console_init(void) {
    rx.buf = rxBuf;
    rx.cap = sizeof rxBuf;
    RTC.CTRLA = RTC_PRESCALER_DIV32_gc | RTC_RTCEN_bm;
    PORTC.OUTSET = PIN0_bm;
    PORTC.DIRSET = PIN0_bm;
    USART1.BAUD  = CON_BAUD_REG;
    USART1.CTRLC = USART_CHSIZE_8BIT_gc;
    USART1.CTRLB = USART_RXEN_bm | USART_TXEN_bm;
}

void console_deinit(void) {
    USART1.CTRLB = 0;
    USART1.BAUD  = 0;
    PORTC.DIRCLR = PIN0_bm;
    PORTC.OUTCLR = PIN0_bm;
    RTC.CTRLA = 0;
}

uint16_t console_poll(uint8_t *frame) {
    while (USART1.STATUS & USART_RXCIF_bm) {
        const uint8_t b = USART1.RXDATAL;
        const uint16_t len = console_frame_byte(&rx, b, RTC.CNT);
        if (len) { memcpy(frame, rxBuf, len); return len; }
    }
    return 0;
}

void console_send(uint8_t *f, uint16_t len) {
    f[len - 1] = bus_crc8(f, len - 1);
    USART1.STATUS = USART_TXCIF_bm;
    for (uint16_t i = 0; i < len; i++) {
        while (!(USART1.STATUS & USART_DREIF_bm)) {}
        USART1.TXDATAL = f[i];
    }
    while (!(USART1.STATUS & USART_TXCIF_bm)) {}
}
#endif
