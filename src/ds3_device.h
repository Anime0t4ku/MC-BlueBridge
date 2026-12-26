#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "bluebridge_state.h"
#include "tusb.h"
#include "device/usbd_pvt.h"

#define BB_DS3_INPUT_SIZE 48

// Builds the 48-byte body of input report 0x01 (without the report ID) and
// keeps a copy for GET_REPORT requests.
void bb_ds3_build_input(const bb_gamepad_report_t* r, uint8_t out[BB_DS3_INPUT_SIZE]);
// Host SET_REPORT and interrupt OUT data. report_id 0 means the ID is the first
// byte of the buffer (interrupt OUT endpoint).
void bb_ds3_set_report(uint8_t report_id, hid_report_type_t report_type, const uint8_t* buffer, uint16_t length);
void bb_ds3_task(void);
void bb_ds3_reset(void);
// Wraps TinyUSB's HID class driver so that GET_REPORT replies can be sent as
// complete DS3 frames; it only claims the interface in PS3 output mode.
const usbd_class_driver_t* bb_ds3_class_driver(void);
