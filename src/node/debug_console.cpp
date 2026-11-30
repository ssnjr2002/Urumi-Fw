// debug_console.cpp — the node's console on the board's free USART
// (HAL_DEBUG_SERIAL), built only with -DNODE_DEBUG_CONSOLE: a second front end
// to the bus's handlers, so a PC can drive a node with no controller.
//
// Binary bus frames over 8N1 (include/console_frame.h), filtered as on the
// bus: a frame for another id is ignored, a bad CRC is dropped, and a
// broadcast is never answered. The PC side is scripts/node_console.py.
#ifdef NODE_DEBUG_CONSOLE
#include <Arduino.h>
#include "board.h"      // HAL_DEBUG_SERIAL
#include "common.h"
#include "console_frame.h"
#include "protocol.h"

// Defined in dispatch.cpp.
uint8_t dispatchCommand(const uint8_t* pkt, uint8_t len, bool broadcast,
                        uint8_t* reply);

// The serial port wired to the board's USB adapter, never the bus USART.
#ifndef HAL_DEBUG_SERIAL
#error "board.h must define HAL_DEBUG_SERIAL (the free USART wired to the USB-serial adapter) to use the debug console"
#endif

#define DBG HAL_DEBUG_SERIAL

static uint8_t      rxBuf[MAX_PACKET_LEN];
static ConsoleFrame rx = { rxBuf, sizeof rxBuf, 0, 0 };

void debugConsoleBegin() {
    DBG.begin(CONSOLE_BAUD);
}

void debugConsolePoll() {
    while (DBG.available()) {
        uint16_t len = console_frame_byte(&rx, (uint8_t)DBG.read(), (uint16_t)millis());
        if (!len) continue;

        bool broadcast = (rxBuf[0] == BUS_ADDR_BROADCAST);
        if (rxBuf[0] != g_nodeId && !broadcast) continue;
        if (rxBuf[len - 1] != crc8(rxBuf, len - 1)) continue;

        uint8_t reply[MAX_PACKET_LEN];
        uint8_t replyLen = dispatchCommand(rxBuf, (uint8_t)len, broadcast, reply);
        if (!replyLen) continue;
        reply[replyLen - 1] = crc8(reply, replyLen - 1);
        DBG.write(reply, replyLen);
        DBG.flush();    // out before loop() acts on CMD_ENTER_BOOT
    }
}
#endif // NODE_DEBUG_CONSOLE
