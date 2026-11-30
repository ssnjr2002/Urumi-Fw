// flash.h — the bootloader's NVM access and image check.
#pragma once
#include <stdint.h>
#include <stdbool.h>

// Erase the 512-byte page at `addr`, then write `data` to it.
void flash_page_program(uint32_t addr, const uint8_t *data);

uint8_t flash_read(uint32_t addr);

// CRC-32 (IEEE, reflected) continued from `crc` over flash [addr, addr + n).
uint32_t crc32_update(uint32_t crc, uint32_t addr, uint32_t n);
uint32_t crc32_byte(uint32_t crc, uint8_t b);
