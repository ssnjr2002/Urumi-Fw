// flash.c — page erase and write from the boot section, CRC-32 over flash.
#include <avr/io.h>
#include <avr/pgmspace.h>
#include "boot_layout.h"
#include "flash.h"

static void nvm_wait(void) {
    while (NVMCTRL.STATUS & (NVMCTRL_FBUSY_bm | NVMCTRL_EEBUSY_bm)) {}
}

static void nvm_cmd(uint8_t cmd) {
    nvm_wait();
    _PROTECTED_WRITE_SPM(NVMCTRL.CTRLA, NVMCTRL_CMD_NONE_gc);
    _PROTECTED_WRITE_SPM(NVMCTRL.CTRLA, cmd);
}

// SPM at a 24-bit address: RAMPZ:Z, data in r1:r0.
static void spm_at(uint32_t addr, uint16_t word) {
    __asm__ __volatile__(
        "out %[rampz], %C[a]\n\t"
        "movw r0, %[w]\n\t"
        "movw r30, %A[a]\n\t"
        "spm\n\t"
        "clr r1\n\t"
        "out %[rampz], __zero_reg__\n\t"
        :: [a] "r"(addr), [w] "r"(word), [rampz] "I"(_SFR_IO_ADDR(RAMPZ))
        : "r0", "r30", "r31");
}

void flash_page_program(uint32_t addr, const uint8_t *data) {
    nvm_cmd(NVMCTRL_CMD_FLPER_gc);
    spm_at(addr, 0xFFFF);
    nvm_wait();
    nvm_cmd(NVMCTRL_CMD_FLWR_gc);
    for (uint16_t i = 0; i < FLASH_PAGE_SIZE; i += 2) {
        spm_at(addr + i, data[i] | ((uint16_t)data[i + 1] << 8));
        nvm_wait();
    }
    nvm_cmd(NVMCTRL_CMD_NONE_gc);
}

uint8_t flash_read(uint32_t addr) { return pgm_read_byte_far(addr); }

static const uint32_t nib[16] PROGMEM = {
    0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
    0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C};

uint32_t crc32_byte(uint32_t c, uint8_t b) {
    c ^= b;
    c = (c >> 4) ^ pgm_read_dword(&nib[c & 15]);
    c = (c >> 4) ^ pgm_read_dword(&nib[c & 15]);
    return c;
}

uint32_t crc32_update(uint32_t c, uint32_t addr, uint32_t n) {
    while (n--) c = crc32_byte(c, pgm_read_byte_far(addr++));
    return c;
}
