// console.h — the bootloader's console (node_boot_dbg only).
#pragma once
#include <stdint.h>

void console_init(void);
void console_deinit(void);

// Returns a whole frame's length, copied into `frame`, else 0. Neither the CRC
// nor the id is checked.
uint16_t console_poll(uint8_t *frame);

// Appends the CRC into frame[len - 1] and sends it; returns once it has left.
void console_send(uint8_t *frame, uint16_t len);
