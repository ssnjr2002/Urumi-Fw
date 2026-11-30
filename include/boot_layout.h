#pragma once
// Flash layout shared by the node bootloader and the node application.
// See docs/plans/node-bootloader.md.

#define FLASH_PAGE_SIZE  512UL
#define FLASH_SIZE       0x20000UL     // AVR128DB: 128 KB

// BOOTSIZE = 6: the bootloader owns 0x0000–0x0BFF.
#define APP_START        0x0C00UL

// The node id, one byte at the end of the boot section, written only over UPDI.
#define BOOT_ID_ADDR     0x0BF0UL
#define BOOT_ID_NONE     0xFF          // no identity; also the broadcast address

// The node type (NODE_TYPE_*), the byte after the id: which outputs the
// bootloader drives safe. Erased (0xFF) or unknown drives none.
#define BOOT_TYPE_ADDR   0x0BF1UL
#define BOOT_TYPE_NONE   0xFF

// The trailer: the last flash page, written by CMD_BOOT_COMMIT.
//   [magic u32][length u32][crc u32], little-endian in flash.
// crc = CRC-32 over identity ‖ APP_START (u32 LE) ‖ the image's `length` bytes.
#define APP_TRAILER_ADDR (FLASH_SIZE - FLASH_PAGE_SIZE)
#define APP_TRAILER_MAGIC 0x55524D49UL // "URMI"
#define APP_MAX_LEN      (APP_TRAILER_ADDR - APP_START)
