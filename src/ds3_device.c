// PS3 output mode: presents BlueBridge as a wired DualShock 3 controller.
//
// The report layout and the GET_REPORT handling follow GP2040-CE's PS3 driver
// (src/drivers/ps3/PS3Driver.cpp, MIT). The feature report replies are those of
// a genuine controller; see ds3_descriptors.h and THIRD_PARTY_LICENSES.md.
//
// The console reads several feature reports whose replies start with a byte
// other than the report ID (0x01 starts with 0x00). TinyUSB's HID driver always
// prefixes GET_REPORT replies with the report ID, so a thin class driver wraps
// the HID driver and answers those requests itself.

#include "ds3_device.h"
#include "ds3_descriptors.h"
#include "bt_host.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include <string.h>

#define DS3_RUMBLE_REFRESH_MS 1000u
#define DS3_FEATURE_REPLY_SIZE 64

// Offsets inside the input report body (after the report ID).
#define DS3_IN_BUTTONS0 1
#define DS3_IN_BUTTONS1 2
#define DS3_IN_BUTTONS2 3
#define DS3_IN_LX 5
#define DS3_IN_LY 6
#define DS3_IN_RX 7
#define DS3_IN_RY 8
#define DS3_IN_PRESSURE 13
#define DS3_IN_PLUGGED 28
#define DS3_IN_POWER 29
#define DS3_IN_RUMBLE 30
#define DS3_IN_MOTION 40

// Offsets inside the output report body (after the report ID).
#define DS3_OUT_RIGHT_MOTOR 2
#define DS3_OUT_LEFT_MOTOR 4
#define DS3_OUT_SIZE 48

static uint8_t last_input[1 + BB_DS3_INPUT_SIZE];
static uint8_t ef_byte;
static uint8_t device_address[6];
static uint8_t host_address[6];
static uint8_t rumble_left;
static uint8_t rumble_right;
static uint32_t rumble_refresh_at;
static uint8_t feature_reply[DS3_FEATURE_REPLY_SIZE];

static uint32_t now_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static uint8_t stick(int8_t v) {
    return (uint8_t)((int)v + 128);
}

void bb_ds3_build_input(const bb_gamepad_report_t* r, uint8_t out[BB_DS3_INPUT_SIZE]) {
    memset(out, 0, BB_DS3_INPUT_SIZE);
    uint8_t l2 = r->lt ? r->lt : (r->buttons & (1u << 6)) ? 255 : 0;
    uint8_t r2 = r->rt ? r->rt : (r->buttons & (1u << 7)) ? 255 : 0;
    // BlueBridge hat: 0 neutral, 1..8 clockwise from up.
    bool up = r->hat == 1 || r->hat == 2 || r->hat == 8;
    bool right = r->hat >= 2 && r->hat <= 4;
    bool down = r->hat >= 4 && r->hat <= 6;
    bool left = r->hat >= 6 && r->hat <= 8;

    uint8_t b0 = 0;
    if (r->buttons & (1u << 8)) b0 |= 0x01;   // Select
    if (r->buttons & (1u << 10)) b0 |= 0x02;  // L3
    if (r->buttons & (1u << 11)) b0 |= 0x04;  // R3
    if (r->buttons & (1u << 9)) b0 |= 0x08;   // Start
    if (up) b0 |= 0x10;
    if (right) b0 |= 0x20;
    if (down) b0 |= 0x40;
    if (left) b0 |= 0x80;
    out[DS3_IN_BUTTONS0] = b0;

    uint8_t b1 = 0;
    if (l2 >= 64) b1 |= 0x01;                 // L2
    if (r2 >= 64) b1 |= 0x02;                 // R2
    if (r->buttons & (1u << 4)) b1 |= 0x04;   // L1
    if (r->buttons & (1u << 5)) b1 |= 0x08;   // R1
    if (r->buttons & (1u << 3)) b1 |= 0x10;   // North: triangle
    if (r->buttons & (1u << 1)) b1 |= 0x20;   // East: circle
    if (r->buttons & (1u << 0)) b1 |= 0x40;   // South: cross
    if (r->buttons & (1u << 2)) b1 |= 0x80;   // West: square
    out[DS3_IN_BUTTONS1] = b1;

    if (r->buttons & (1u << 12)) out[DS3_IN_BUTTONS2] = 0x01; // Home: PS

    out[DS3_IN_LX] = stick(r->x);
    out[DS3_IN_LY] = stick(r->y);
    out[DS3_IN_RX] = stick(r->rx);
    out[DS3_IN_RY] = stick(r->ry);

    // Pressure: up, right, down, left, L2, R2, L1, R1, triangle, circle, cross, square.
    uint8_t* p = &out[DS3_IN_PRESSURE];
    p[0] = up ? 255 : 0;
    p[1] = right ? 255 : 0;
    p[2] = down ? 255 : 0;
    p[3] = left ? 255 : 0;
    p[4] = l2;
    p[5] = r2;
    p[6] = (b1 & 0x04) ? 255 : 0;
    p[7] = (b1 & 0x08) ? 255 : 0;
    p[8] = (b1 & 0x10) ? 255 : 0;
    p[9] = (b1 & 0x20) ? 255 : 0;
    p[10] = (b1 & 0x40) ? 255 : 0;
    p[11] = (b1 & 0x80) ? 255 : 0;

    out[DS3_IN_PLUGGED] = 0x02;               // plugged in
    out[DS3_IN_POWER] = 0x05;                 // battery full
    out[DS3_IN_RUMBLE] = 0x10;                // wired, rumble available
    // Controller lying level and still: accelerometer X and Y at zero, Z at 1 g
    // (matching calibration page 0xA0), gyroscope at rest. Big-endian.
    static const uint8_t motion_at_rest[8] = {0x01, 0xfc, 0x01, 0xf7, 0x01, 0x8c, 0x01, 0xff};
    memcpy(&out[DS3_IN_MOTION], motion_at_rest, sizeof(motion_at_rest));

    last_input[0] = BB_DS3_REPORT_ID_INPUT;
    memcpy(&last_input[1], out, BB_DS3_INPUT_SIZE);
}

static void handle_output(const uint8_t* buffer, uint16_t length) {
    uint8_t body[DS3_OUT_SIZE] = {0};
    // Linux hid-sony sends this report without the report ID, so it starts with
    // the 0x01 padding byte, which TinyUSB strips as the report ID. Put it back.
    if (length == 34) {
        body[0] = 0x01;
        memcpy(&body[1], buffer, length);
    } else {
        memcpy(body, buffer, length < sizeof(body) ? length : sizeof(body));
    }
    uint8_t left = body[DS3_OUT_LEFT_MOTOR];
    uint8_t right = body[DS3_OUT_RIGHT_MOTOR] ? 255 : 0;
    // Only act on changes here and let bb_ds3_task() keep a sustained rumble alive.
    if (left == rumble_left && right == rumble_right) return;
    rumble_left = left;
    rumble_right = right;
    bb_bt_host_set_output_rumble(left, right);
    rumble_refresh_at = now_ms() + DS3_RUMBLE_REFRESH_MS;
}

void bb_ds3_set_report(uint8_t report_id, hid_report_type_t report_type, const uint8_t* buffer, uint16_t length) {
    if (!buffer || !length) return;
    if (report_type == HID_REPORT_TYPE_FEATURE) {
        if (report_id == 0xef && length > 6) ef_byte = buffer[6];
        else if (report_id == 0xf5 && length >= 8) memcpy(host_address, &buffer[2], sizeof(host_address));
        return;
    }
    if (report_type != HID_REPORT_TYPE_OUTPUT && report_type != HID_REPORT_TYPE_INVALID) return;
    if (!report_id) {
        report_id = buffer[0];
        ++buffer;
        --length;
    }
    if (report_id == BB_DS3_REPORT_ID_OUTPUT && length) handle_output(buffer, length);
}

void bb_ds3_task(void) {
    if (!rumble_left && !rumble_right) return;
    uint32_t now = now_ms();
    if ((int32_t)(now - rumble_refresh_at) < 0) return;
    bb_bt_host_set_output_rumble(rumble_left, rumble_right);
    rumble_refresh_at = now + DS3_RUMBLE_REFRESH_MS;
}

void bb_ds3_reset(void) {
    if (rumble_left || rumble_right) bb_bt_host_set_output_rumble(0, 0);
    rumble_left = 0;
    rumble_right = 0;
    ef_byte = 0;
    memset(host_address, 0, sizeof(host_address));
    // A stable Bluetooth device address for feature 0xF2, derived from the board ID.
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    device_address[0] = 0x20;
    device_address[1] = 0x40;
    device_address[2] = 0xce;
    memcpy(&device_address[3], &id.id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES - 3], 3);
    bb_gamepad_report_t neutral = {0};
    uint8_t body[BB_DS3_INPUT_SIZE];
    bb_ds3_build_input(&neutral, body);
}

// Writes the complete reply frame for a feature report; false if unknown.
static bool write_feature_reply(uint8_t report_id, uint8_t* reply) {
    memset(reply, 0, DS3_FEATURE_REPLY_SIZE);
    switch (report_id) {
        case 0x01:
            memcpy(reply, bb_ds3_feature_01, sizeof(bb_ds3_feature_01));
            return true;
        case 0xf2:
            // Bluetooth address of the controller.
            reply[0] = 0xf2;
            reply[1] = 0xff;
            reply[2] = 0xff;
            memcpy(reply + 4, device_address, sizeof(device_address));
            memcpy(reply + 10, bb_ds3_feature_address_tail, sizeof(bb_ds3_feature_address_tail));
            return true;
        case 0xf5:
            // Bluetooth address of the console this controller is paired with.
            reply[0] = 0x01;
            memcpy(reply + 2, host_address, sizeof(host_address));
            memcpy(reply + 8, device_address + 4, 2);
            memcpy(reply + 10, bb_ds3_feature_address_tail, sizeof(bb_ds3_feature_address_tail));
            return true;
        case 0xef:
        case 0xf8:
            memcpy(reply, bb_ds3_feature_ef, sizeof(bb_ds3_feature_ef));
            reply[7] = ef_byte;
            if (ef_byte == 0xa0) memcpy(reply + 17, bb_ds3_calibration_a0, sizeof(bb_ds3_calibration_a0));
            else if (ef_byte == 0xb0) memcpy(reply + 17, bb_ds3_calibration_b0, sizeof(bb_ds3_calibration_b0));
            reply[48] = 0x05;
            if (report_id == 0xf8) {
                // Status of the last page access, followed by the same page.
                reply[1] = 0x01;
                reply[2] = 0x00;
                reply[3] = 0x00;
            }
            return true;
        case 0xf7:
            memcpy(reply, bb_ds3_feature_f7, sizeof(bb_ds3_feature_f7));
            reply[48] = 0x05;
            return true;
        default:
            return false;
    }
}

static bool control_xfer(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
    if (stage == CONTROL_STAGE_SETUP &&
        request->bmRequestType_bit.direction == TUSB_DIR_IN &&
        request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS &&
        request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_INTERFACE &&
        request->wIndex == 0 && request->bRequest == HID_REQ_CONTROL_GET_REPORT) {
        uint8_t report_type = tu_u16_high(request->wValue);
        uint8_t report_id = tu_u16_low(request->wValue);
        if (report_type == HID_REPORT_TYPE_FEATURE && write_feature_reply(report_id, feature_reply))
            return tud_control_xfer(rhport, request, feature_reply, sizeof(feature_reply));
        if (report_type == HID_REPORT_TYPE_INPUT && report_id == BB_DS3_REPORT_ID_INPUT)
            return tud_control_xfer(rhport, request, last_input, sizeof(last_input));
    }
    return hidd_control_xfer_cb(rhport, stage, request);
}

static uint16_t open_interface(uint8_t rhport, tusb_desc_interface_t const* itf, uint16_t max_len) {
    if (bb_output_mode() != BB_OUTPUT_PS3 || bb_multi_mode() || itf->bInterfaceClass != TUSB_CLASS_HID) return 0;
    return hidd_open(rhport, itf, max_len);
}

// The built-in HID driver shares its state with this wrapper; calling its init
// and reset functions again is harmless because they only clear that state.
static const usbd_class_driver_t driver = {
    .name = "BlueBridge DS3",
    .init = hidd_init,
    .deinit = hidd_deinit,
    .reset = hidd_reset,
    .open = open_interface,
    .control_xfer_cb = control_xfer,
    .xfer_cb = hidd_xfer_cb,
    .sof = NULL
};

const usbd_class_driver_t* bb_ds3_class_driver(void) {
    return &driver;
}
