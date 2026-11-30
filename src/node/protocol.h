#pragma once
#include <stdint.h>

#define MAX_COMMANDS   4
#define MAX_PACKET_LEN 32

// This node's bus id, read from BOOT_ID_ADDR before interrupts start (main.cpp).
extern uint8_t g_nodeId;

typedef struct {
    uint8_t data[MAX_PACKET_LEN];
    uint8_t length;
} CommandPacket;
