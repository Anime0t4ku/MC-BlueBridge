#pragma once
#include "controller_input.h"

/* Physical inputs follow the existing N64 slots, with Minus at slot 8.
 * C Right owns the input also emitted by the stick click; no L3/R3 or Capture. */
#define BB_BRAWLER64_BUTTONS 0x00001fffu

bb_controller_kind_t bb_brawler64_identify(uint16_t vid, uint16_t pid,
                                         const uint8_t* descriptor, uint16_t length);
bool bb_brawler64_decode(bb_controller_kind_t kind, const uint8_t* report,
                        uint16_t length, bool* home_pressed, bb_input_state_t* state);
