// main.c — the node bootloader. Waits in bootloader mode after every reset
// until CMD_BOOT_RUN; answers ping and type, writes and checks the
// application, and NAKs every application command with NAK_IN_BOOTLOADER.
// See docs/plans/node-bootloader.md.
#include <avr/io.h>
#include <avr/pgmspace.h>
#include <stdbool.h>
#include <string.h>
#include "boot_layout.h"
#include "bus.h"
#include "common.h"
#include "console.h"
#include "flash.h"
#include "../node/board/avr128db32/safe_pins.h"

#define BOOT_VERSION 1

#ifndef BOOT_NODE_ID
#define BOOT_NODE_ID BOOT_ID_NONE
#endif
#ifndef BOOT_NODE_TYPE
#define BOOT_NODE_TYPE BOOT_TYPE_NONE
#endif

// The id and type, placed at BOOT_ID_ADDR by the linker (node_boot_base).
struct boot_ident { uint8_t id, type; };
const struct boot_ident bootIdent __attribute__((section(".bootid"), used)) =
    { BOOT_NODE_ID, BOOT_NODE_TYPE };

static uint8_t frame[BUS_FRAME_MAX];
static uint8_t page[FLASH_PAGE_SIZE];
static uint32_t pageAddr;            // the page `page` is filling
static uint16_t pageFill;            // bytes of it received, in order

static bool     imageValid;          // trailer present and CRC matched
static uint32_t imageLen;
static uint32_t imageCrc;

static uint8_t myId;
static uint8_t myType;

static __attribute__((noinline)) uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static __attribute__((noinline)) void put_be32(uint8_t *p, uint32_t v) {
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static uint32_t flash_le32(uint32_t a) { return pgm_read_dword_far(a); }

// CRC-32 over identity ‖ APP_START (u32 LE) ‖ the first `len` bytes of the image.
static uint32_t folded_crc(uint32_t len) {
    uint32_t c = 0xFFFFFFFFUL;
    c = crc32_byte(c, myId);
    for (uint8_t i = 0; i < 4; i++) c = crc32_byte(c, (uint8_t)(APP_START >> (8 * i)));
    c = crc32_update(c, APP_START, len);
    return ~c;
}

// Reads the trailer and checks the image against it.
static void check_image(void) {
    imageValid = false;
    if (flash_le32(APP_TRAILER_ADDR) != APP_TRAILER_MAGIC) return;
    imageLen = flash_le32(APP_TRAILER_ADDR + 4);
    imageCrc = flash_le32(APP_TRAILER_ADDR + 8);
    if (imageLen == 0 || imageLen > APP_MAX_LEN) return;
    imageValid = (folded_crc(imageLen) == imageCrc);
}

static void fill_page(uint8_t v) {
    for (uint16_t i = 0; i < FLASH_PAGE_SIZE; i++) page[i] = v;
}

static void invalidate(void) {
    fill_page(0xFF);
    flash_page_program(APP_TRAILER_ADDR, page);
    imageValid = false;
    pageFill = 0;
}

// Writes the page being filled, its unwritten tail erased.
static void flush_page(void) {
    if (!pageFill) return;
    for (uint16_t i = pageFill; i < FLASH_PAGE_SIZE; i++) page[i] = 0xFF;
    flash_page_program(pageAddr, page);
    pageFill = 0;
}

static void jump(void) {
    bus_deinit();
#ifdef BOOT_DEBUG_CONSOLE
    console_deinit();
#endif
    _PROTECTED_WRITE(CLKCTRL.OSCHFCTRLA, 0x0C);   // reset value: 4 MHz
    __asm__ __volatile__("jmp %0" :: "i"(APP_START));
}

// Reply header [id][cmd][len]; returns the frame length through the CRC slot.
static __attribute__((noinline)) uint16_t reply(uint8_t cmd, uint8_t len) {
    frame[0] = myId;
    frame[1] = cmd;
    frame[2] = len;
    return 3u + len + 1u;
}

static uint16_t nak(uint8_t cmd, uint8_t reason) {
    frame[3] = cmd;
    frame[4] = reason;
    return reply(CMD_NAK, 2);
}

// Handles one checked frame in `frame`; returns the reply length, 0 for none.
// `run` is set when the reply is an ack to CMD_BOOT_RUN.
static uint16_t handle(bool *run) {
    const uint8_t cmd = frame[1];
    const uint8_t n   = frame[2];
    const uint8_t *p  = &frame[3];

    switch (cmd) {
    case CMD_PING:
        return reply(CMD_PONG, 0);

    case CMD_GET_TYPE:
        frame[3] = NODE_TYPE_BOOT;
        return reply(CMD_GET_TYPE, 1);

    case CMD_BOOT_INFO:
        frame[3] = myId;
        frame[4] = BOOT_VERSION;
        frame[5] = imageValid;
        put_be32(&frame[6], imageValid ? imageLen : 0);
        put_be32(&frame[10], imageValid ? imageCrc : 0);
        frame[14] = myType;
        return reply(CMD_BOOT_INFO, 12);

    case CMD_BOOT_INVALIDATE:
        invalidate();
        return reply(CMD_BOOT_INVALIDATE, 0);

    case CMD_BOOT_WRITE: {
        if (n < 5) return nak(cmd, NAK_BAD_ARG);
        const uint32_t addr = be32(p);
        const uint8_t  len  = n - 4;
        const uint16_t off  = addr % FLASH_PAGE_SIZE;
        // Inside the application, inside one page, and in order within it.
        if (addr < APP_START || addr + len > APP_TRAILER_ADDR ||
            off + len > FLASH_PAGE_SIZE)
            return nak(cmd, NAK_BAD_ARG);
        // A write changes the image: the trailer goes before any page does.
        if (imageValid) invalidate();
        if (off == 0) {
            pageAddr = addr;
            pageFill = 0;
        } else if (addr != pageAddr + pageFill) {
            return nak(cmd, NAK_BAD_ARG);
        }
        for (uint8_t i = 0; i < len; i++) page[pageFill++] = p[4 + i];
        if (pageFill == FLASH_PAGE_SIZE) flush_page();
        return reply(CMD_BOOT_WRITE, 0);
    }

    case CMD_BOOT_COMMIT: {
        if (n != 8) return nak(cmd, NAK_BAD_ARG);
        const uint32_t len = be32(p);
        const uint32_t crc = be32(p + 4);
        if (len == 0 || len > APP_MAX_LEN) return nak(cmd, NAK_BAD_ARG);
        flush_page();
        // Written, then checked as at boot: a mismatch leaves a trailer that
        // check_image() rejects.
        fill_page(0xFF);
        const uint32_t t[3] = { APP_TRAILER_MAGIC, len, crc };
        memcpy(page, t, sizeof t);              // little-endian, as in flash
        flash_page_program(APP_TRAILER_ADDR, page);
        check_image();
        return imageValid ? reply(CMD_BOOT_COMMIT, 0) : nak(cmd, NAK_BOOT_BAD_CRC);
    }

    case CMD_BOOT_READ: {
        if (n != 5) return nak(cmd, NAK_BAD_ARG);
        const uint32_t addr = be32(p);
        const uint8_t  len  = p[4];
        if (len > 251 || addr + len > FLASH_SIZE) return nak(cmd, NAK_BAD_ARG);
        for (uint8_t i = 0; i < len; i++) frame[7 + i] = flash_read(addr + i);
        return reply(CMD_BOOT_READ, 4 + len);   // the address stays in frame[3..6]
    }

    case CMD_BOOT_RUN:
        if (myId == BOOT_ID_NONE) return nak(cmd, NAK_BOOT_NO_IDENTITY);
        if (!imageValid)          return nak(cmd, NAK_BOOT_NO_IMAGE);
        *run = true;
        return reply(CMD_BOOT_RUN, 0);

    case CMD_NAK:
        return 0;                                // reply-only

    default:
        if (cmd >= 0x80 && cmd <= 0x8F) return nak(cmd, NAK_UNSUPPORTED);
        return nak(cmd, NAK_IN_BOOTLOADER);
    }
}

// Startup, linked with -nostartfiles: the bootloader polls and has no vector
// table. The reset vector's one jump comes first: the linker puts .progmem
// before .init. SP is at RAMEND from reset; libgcc's .init4 clears .bss.
__attribute__((naked, used, section(".init2"))) static void init2(void);
__attribute__((naked, used, section(".vectors"))) static void reset(void) {
    __asm__ __volatile__("jmp %x0" :: "i"(init2));
}
__attribute__((naked, used, section(".init2"))) static void init2(void) {
    __asm__ __volatile__("clr __zero_reg__\n\tout __SREG__, __zero_reg__");
}
__attribute__((naked, used, section(".init9"))) static void init9(void) {
    __asm__ __volatile__("jmp main");
}

// Kept visible for init9's jump: under LTO nothing else references it.
__attribute__((used, externally_visible)) int main(void) {
    myType = pgm_read_byte(&bootIdent.type);
    board_safe_pins(myType);
    _PROTECTED_WRITE(CLKCTRL.OSCHFCTRLA, CLKCTRL_FREQSEL_24M_gc);
    _PROTECTED_WRITE(CLKCTRL.MCLKCTRLB, 0);
    // RSTCTRL.RSTFR is left set: DxCore's startup resets the chip if it reads 0.

    myId = pgm_read_byte(&bootIdent.id);
    check_image();
    bus_init();
#ifdef BOOT_DEBUG_CONSOLE
    console_init();
#endif

    for (;;) {
        uint16_t len = bus_poll(myId, frame);
        bool console = false;
#ifdef BOOT_DEBUG_CONSOLE
        if (!len) console = (len = console_poll(frame)) != 0;
#endif
        // The console is filtered as the bus is.
        if (!len || (frame[0] != myId && frame[0] != BUS_ADDR_BROADCAST)) continue;
        if (frame[len - 1] != bus_crc8(frame, len - 1)) continue;

        const bool broadcast = (frame[0] == BUS_ADDR_BROADCAST);
        if (broadcast && frame[1] != CMD_BOOT_RUN) continue;

        bool run = false;
        const uint16_t out = handle(&run);
        if (broadcast) {
            if (run) jump();
            continue;
        }
        if (out) {
#ifdef BOOT_DEBUG_CONSOLE
            if (console) console_send(frame, out); else
#endif
            bus_send(frame, out);
        }
        if (run) jump();
    }
}
