// bus.h — the bootloader's polled 9-bit RS-485 link on USART2.
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define BUS_FRAME_MAX (3 + 255 + 1)   // [id][cmd][len][payload][crc]

void bus_init(void);
void bus_deinit(void);

// Polls the USART. Returns the frame's length once a whole frame addressed to
// `id` or to broadcast has arrived, else 0. The CRC is not checked.
uint16_t bus_poll(uint8_t id, uint8_t *frame);

// Appends the CRC into frame[len - 1] and sends it; returns once the last
// stop bit has left and DE is released.
void bus_send(uint8_t *frame, uint16_t len);

// The bus CRC-8 (common.h's polynomial), bitwise: the table costs 256 bytes.
uint8_t bus_crc8(const uint8_t *d, uint16_t n);
