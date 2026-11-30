// main.cpp — the node core's setup() and loop(), type-agnostic.
// Brings up the bus and LED, calls node_setup(), then drains the command queue
// into dispatchCommand(). See docs/system/nodes.md §3.
#include <Arduino.h>
#include <avr/pgmspace.h>
#include "board.h"
#include "boot_layout.h"
#include "common.h"
#include "protocol.h"
#include "node_hooks.h"
#include "rs485/rs485.h"

// Defined in dispatch.cpp.
uint8_t dispatchCommand(const uint8_t* pkt, uint8_t len, bool broadcast,
                        uint8_t* reply);

#ifdef NODE_DEBUG_CONSOLE
// Bench console on the board's free USART (debug_console.cpp).
void debugConsoleBegin(void);
void debugConsolePoll(void);
#endif

uint8_t g_nodeId = BOOT_ID_NONE;

// Set by CMD_ENTER_BOOT; loop() resets once the ack is out.
bool g_enterBoot = false;

void setup() {
    g_nodeId = pgm_read_byte(BOOT_ID_ADDR);

    #ifdef NODE_DEBUG_CONSOLE
        debugConsoleBegin();
    #endif
    pinMode(HAL_RS485_DE_PIN, OUTPUT); digitalWrite(HAL_RS485_DE_PIN, LOW);
    HAL_USART_TX_IDLE_INIT();
    pinMode(HAL_LED_PIN, OUTPUT); digitalWrite(HAL_LED_PIN, LOW);

    node_setup();
    // With no identity the node stays off the bus; its console still answers.
    if (g_nodeId != BOOT_ID_NONE) HAL_USART_INIT();
    sei();
}

#ifdef NODE_HAS_SILENCE_TIMEOUT
// Make safe once after BUS_SILENCE_MS without a byte; the next byte re-arms it.
static void busSilenceCheck(void) {
    static uint32_t lastHeardMs = 0;
    static bool     safe        = false;
    if (busHeard) {
        busHeard    = false;
        lastHeardMs = millis();
        safe        = false;
    } else if (!safe && millis() - lastHeardMs >= BUS_SILENCE_MS) {
        node_make_safe();
        safe = true;
    }
}
#endif

void loop() {
    node_loop();

#ifdef NODE_HAS_SILENCE_TIMEOUT
    busSilenceCheck();
#endif

#ifdef NODE_DEBUG_CONSOLE
    debugConsolePoll();
#endif

    // The ack has left: sendCommandPacket returns after TX complete.
    if (g_enterBoot) _PROTECTED_WRITE(RSTCTRL.SWRR, RSTCTRL_SWRST_bm);

    if (cmdHead == cmdTail) return;

    CommandPacket* pkt = &cmdQueue[cmdTail];
    uint8_t len = pkt->length;

    bool broadcast = (pkt->data[0] == BUS_ADDR_BROADCAST);
    bool validNode = (pkt->data[0] == g_nodeId || broadcast);
    bool validCrc  = (pkt->data[len - 1] == crc8(pkt->data, len - 1));

    if (validNode && validCrc) {
        uint8_t reply[MAX_PACKET_LEN];
        uint8_t replyLen = dispatchCommand(pkt->data, len, broadcast, reply);
        if (replyLen) sendCommandPacket(reply, replyLen);
    } else if (validNode)
        busCrcCount++;

    cmdTail = (cmdTail + 1) % MAX_COMMANDS;
}
