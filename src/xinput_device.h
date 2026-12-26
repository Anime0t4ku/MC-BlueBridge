#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "tusb.h"
#include "device/usbd_pvt.h"
bool bb_xinput_ready(void);
bool bb_xinput_send(const uint8_t report[20]);
const usbd_class_driver_t* bb_xinput_class_driver(void);
