// safe_pins.h — each node type's outputs at their safe levels, on AVR128DB32.
// Plain C: the bootloader drives these first thing after reset, from the type
// byte at BOOT_TYPE_ADDR, and node_make_safe() applies the same levels. A type
// it doesn't know drives nothing.
//
// Pins are shared between types with opposite meanings (PD1: knife oscillator
// output, stepper limit/Hall input; PD6: stepper EN, high = off, vacuum servo
// 6), so nothing is driven without the type.
#pragma once
#include <avr/io.h>
#include <stdint.h>
#include "common.h"

//   stepper: EN (PD6) high disables every driver; STEP (PD4) low.
//   vacuum:  the SSR (PD5) and the six servo outputs low.
//   knife:   the oscillator (PD1) and the blower (PD2) low.
static inline void board_safe_pins(uint8_t type) {
    switch (type) {
    case NODE_TYPE_STEPPER:
        PORTD.OUTSET = PIN6_bm;
        PORTD.OUTCLR = PIN4_bm;
        PORTD.DIRSET = PIN6_bm | PIN4_bm;
        break;
    case NODE_TYPE_VACUUM:
        PORTC.OUTCLR = PIN2_bm | PIN3_bm;
        PORTC.DIRSET = PIN2_bm | PIN3_bm;
        PORTD.OUTCLR = PIN1_bm | PIN2_bm | PIN4_bm | PIN5_bm | PIN6_bm;
        PORTD.DIRSET = PIN1_bm | PIN2_bm | PIN4_bm | PIN5_bm | PIN6_bm;
        break;
    case NODE_TYPE_KNIFE_OSC:
        PORTD.OUTCLR = PIN1_bm | PIN2_bm;
        PORTD.DIRSET = PIN1_bm | PIN2_bm;
        break;
    default:
        break;
    }
}
