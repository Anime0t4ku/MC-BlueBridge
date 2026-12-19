// Bluetooth LE management transport (see ble_mgmt.h).
//
// Core 0 (BTstack) owns the radio: it assembles command lines from GATT writes
// and streams responses back as notifications. Core 1 runs the protocol, as for
// the USB serial port. They share one command slot (core 0 -> core 1) and a
// single-producer/single-consumer ring for the response bytes (core 1 -> core 0).

#include "ble_mgmt.h"
#include "btstack.h"
#include "bluebridge_state.h"
#include "ble/att_db_util.h"
#include "ble/att_server.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"
#include <stdio.h>
#include <string.h>

#define MGMT_LINE_MAX 2048u
#define MGMT_PREPARE_MAX 512u
#define MGMT_RING_SIZE 4096u          // power of two
#define MGMT_PUMP_MS 5u
#define MGMT_NOTIFY_MAX 244u

// UUIDs in big-endian (string) order.
static const uint8_t service_uuid[16] = {0x7b, 0x1e, 0x00, 0x01, 0x4f, 0x5c, 0x4b, 0x8e, 0x9d, 0x2a, 0x8c, 0x3e, 0x5b, 0x6a, 0x1f, 0x00};
static const uint8_t rx_uuid[16]      = {0x7b, 0x1e, 0x00, 0x02, 0x4f, 0x5c, 0x4b, 0x8e, 0x9d, 0x2a, 0x8c, 0x3e, 0x5b, 0x6a, 0x1f, 0x00};
static const uint8_t tx_uuid[16]      = {0x7b, 0x1e, 0x00, 0x03, 0x4f, 0x5c, 0x4b, 0x8e, 0x9d, 0x2a, 0x8c, 0x3e, 0x5b, 0x6a, 0x1f, 0x00};

static uint16_t rx_value_handle;
static uint16_t tx_value_handle;
static uint16_t tx_ccc_handle;
static uint16_t tx_ccc;

// --- core 0 state ---
static hci_con_handle_t link = HCI_CON_HANDLE_INVALID;
static bool advertising;
static char rx_line[MGMT_LINE_MAX];
static size_t rx_used;
static bool rx_overflow;
static uint8_t prepare_buffer[MGMT_PREPARE_MAX];
static uint16_t prepare_used;
static bool prepare_failed;
static bool send_requested;
static btstack_timer_source_t pump_timer;

// --- diagnostics (plain counters, read from core 1) ---
static volatile uint32_t d_adv_on, d_adv_off, d_links, d_links_refused, d_closes, d_last_close_reason;
static volatile uint32_t d_ccc_writes, d_ccc_value, d_rx_writes, d_rx_bytes, d_rx_rejected, d_lines, d_lines_busy;
static volatile uint32_t d_taken, d_queued, d_dropped_no_ccc, d_can_send_req, d_can_send_events;
static volatile uint32_t d_notify_ok, d_notify_fail, d_notify_last_err, d_sent_bytes, d_mtu, d_last_rx_handle, d_link_handle;

// --- shared between the cores ---
static volatile bool link_up;
static volatile bool cmd_ready;
static char cmd_slot[MGMT_LINE_MAX];
static uint8_t ring[MGMT_RING_SIZE];
static volatile uint32_t ring_head;   // written by core 1
static volatile uint32_t ring_tail;   // written by core 0

// ---------------------------------------------------------------- core 1

bool bb_ble_mgmt_take_command(char* out, size_t size) {
    if (!cmd_ready || !out || !size) return false;
    __dmb();
    size_t n = strnlen(cmd_slot, sizeof(cmd_slot));
    if (n >= size) n = size - 1;
    memcpy(out, cmd_slot, n);
    out[n] = 0;
    __dmb();
    cmd_ready = false;
    ++d_taken;
    return true;
}

bool bb_ble_mgmt_link_up(void) {
    return link_up;
}

size_t bb_ble_mgmt_write_some(const char* text, size_t length) {
    if (!link_up || !text) return 0;
    uint32_t head = ring_head;
    uint32_t space = MGMT_RING_SIZE - (head - ring_tail);
    uint32_t index = head & (MGMT_RING_SIZE - 1u);
    uint32_t n = MGMT_RING_SIZE - index;
    if (n > space) n = space;
    if (n > length) n = (uint32_t)length;
    if (!n) return 0;
    memcpy(&ring[index], text, n);
    __dmb();
    ring_head = head + n;
    d_queued += n;
    return n;
}

// ---------------------------------------------------------------- core 0

static void ring_drop(void) {
    ring_tail = ring_head;
}

static void pump(void) {
    if (link == HCI_CON_HANDLE_INVALID || send_requested) return;
    if (ring_head == ring_tail) return;
    if (!(tx_ccc & 1u)) {
        d_dropped_no_ccc += ring_head - ring_tail;
        ring_drop();   // nobody listening
        return;
    }
    ++d_can_send_req;
    send_requested = true;
    att_server_request_can_send_now_event(link);
}

static void send_chunk(void) {
    send_requested = false;
    if (link == HCI_CON_HANDLE_INVALID) return;
    uint32_t head = ring_head;
    __dmb();
    uint32_t tail = ring_tail;
    uint32_t available = head - tail;
    if (!available) return;
    uint16_t mtu = att_server_get_mtu(link);
    d_mtu = mtu;
    // An attribute value is at most 512 bytes and Android drops longer notifications
    // even when the MTU allows them; 244 bytes also fill exactly one LE data packet.
    uint32_t n = mtu > 3 ? (uint32_t)(mtu - 3) : 20u;
    if (n > MGMT_NOTIFY_MAX) n = MGMT_NOTIFY_MAX;
    uint32_t index = tail & (MGMT_RING_SIZE - 1u);
    if (n > MGMT_RING_SIZE - index) n = MGMT_RING_SIZE - index;
    if (n > available) n = available;
    uint8_t status = att_server_notify(link, tx_value_handle, &ring[index], (uint16_t)n);
    if (status != ERROR_CODE_SUCCESS) {
        ++d_notify_fail;
        d_notify_last_err = status;
        pump();   // retry on the next can-send-now
        return;
    }
    ++d_notify_ok;
    d_sent_bytes += n;
    __dmb();
    ring_tail = tail + n;
    pump();
}

static void pump_handler(btstack_timer_source_t* ts) {
    if (link == HCI_CON_HANDLE_INVALID) return;
    pump();
    btstack_run_loop_set_timer(ts, MGMT_PUMP_MS);
    btstack_run_loop_add_timer(ts);
}

static void att_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t* packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) == ATT_EVENT_CAN_SEND_NOW) {
        ++d_can_send_events;
        send_chunk();
    }
}

static void link_opened(hci_con_handle_t handle) {
    link = handle;
    ++d_links;
    d_link_handle = handle;
    tx_ccc = 0;
    rx_used = 0;
    rx_overflow = false;
    prepare_used = 0;
    prepare_failed = false;
    send_requested = false;
    ring_drop();
    __dmb();
    link_up = true;
    btstack_run_loop_remove_timer(&pump_timer);
    btstack_run_loop_set_timer_handler(&pump_timer, pump_handler);
    btstack_run_loop_set_timer(&pump_timer, MGMT_PUMP_MS);
    btstack_run_loop_add_timer(&pump_timer);
}

static void link_closed(void) {
    ++d_closes;
    link_up = false;
    cmd_ready = false;   // a command not taken yet would run with nobody to answer
    link = HCI_CON_HANDLE_INVALID;
    tx_ccc = 0;
    send_requested = false;
    btstack_run_loop_remove_timer(&pump_timer);
    __dmb();
    ring_drop();
}

static void feed(const uint8_t* data, uint16_t size) {
    for (uint16_t i = 0; i < size; ++i) {
        char c = (char)data[i];
        if (c == '\r') continue;
        if (c != '\n') {
            if (rx_used + 1 < sizeof(rx_line)) rx_line[rx_used++] = c;
            else rx_overflow = true;
            continue;
        }
        // One command at a time: clients wait for the answer before sending the next.
        if (rx_used && !rx_overflow && cmd_ready) ++d_lines_busy;
        if (rx_used && !rx_overflow && !cmd_ready) {
            ++d_lines;
            memcpy(cmd_slot, rx_line, rx_used);
            cmd_slot[rx_used] = 0;
            __dmb();
            cmd_ready = true;
        }
        rx_used = 0;
        rx_overflow = false;
    }
}

void bb_ble_mgmt_add_service(void) {
    att_db_util_add_service_uuid128(service_uuid);
    rx_value_handle = att_db_util_add_characteristic_uuid128(rx_uuid,
        ATT_PROPERTY_WRITE | ATT_PROPERTY_WRITE_WITHOUT_RESPONSE | ATT_PROPERTY_DYNAMIC,
        ATT_SECURITY_NONE, ATT_SECURITY_NONE, NULL, 0);
    tx_value_handle = att_db_util_add_characteristic_uuid128(tx_uuid,
        ATT_PROPERTY_NOTIFY | ATT_PROPERTY_DYNAMIC,
        ATT_SECURITY_NONE, ATT_SECURITY_NONE, NULL, 0);
    tx_ccc_handle = tx_value_handle + 1;
    att_server_register_packet_handler(att_packet_handler);
}

bool bb_ble_mgmt_owns_attribute(uint16_t attribute) {
    return attribute && (attribute == rx_value_handle || attribute == tx_value_handle || attribute == tx_ccc_handle);
}

uint16_t bb_ble_mgmt_att_read(uint16_t handle, uint16_t attribute, uint16_t offset, uint8_t* buffer, uint16_t size) {
    if (attribute != tx_ccc_handle) return 0;
    uint8_t value[2] = {(uint8_t)(handle == link ? tx_ccc : 0), 0};
    return att_read_callback_handle_blob(value, sizeof(value), offset, buffer, size);
}

int bb_ble_mgmt_att_write(uint16_t handle, uint16_t attribute, uint16_t transaction, uint16_t offset, uint8_t* buffer, uint16_t size) {
    d_last_rx_handle = handle;
    if (handle != link || link == HCI_CON_HANDLE_INVALID) {
        ++d_rx_rejected;
        return ATT_ERROR_WRITE_NOT_PERMITTED;
    }
    if (attribute == tx_ccc_handle) {
        ++d_ccc_writes;
        if (transaction != ATT_TRANSACTION_MODE_NONE) return ATT_ERROR_REQUEST_NOT_SUPPORTED;
        if (offset) return ATT_ERROR_INVALID_OFFSET;
        if (size != 2) return ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH;
        tx_ccc = little_endian_read_16(buffer, 0);
        d_ccc_value = tx_ccc;
        return ATT_ERROR_SUCCESS;
    }
    if (attribute != rx_value_handle) return ATT_ERROR_WRITE_NOT_PERMITTED;
    switch (transaction) {
        case ATT_TRANSACTION_MODE_NONE:
            ++d_rx_writes;
            d_rx_bytes += size;
            feed(buffer, size);
            return ATT_ERROR_SUCCESS;
        case ATT_TRANSACTION_MODE_ACTIVE:
            // Long write (prepare/execute): collect the pieces, apply them on execute.
            if (offset + size > sizeof(prepare_buffer)) {
                prepare_failed = true;
                return ATT_ERROR_PREPARE_QUEUE_FULL;
            }
            memcpy(&prepare_buffer[offset], buffer, size);
            if (offset + size > prepare_used) prepare_used = (uint16_t)(offset + size);
            return ATT_ERROR_SUCCESS;
        case ATT_TRANSACTION_MODE_EXECUTE:
            if (!prepare_failed) feed(prepare_buffer, prepare_used);
            prepare_used = 0;
            prepare_failed = false;
            return ATT_ERROR_SUCCESS;
        case ATT_TRANSACTION_MODE_CANCEL:
            prepare_used = 0;
            prepare_failed = false;
            return ATT_ERROR_SUCCESS;
        default:
            return ATT_ERROR_REQUEST_NOT_SUPPORTED;
    }
}

bool bb_ble_mgmt_hci_event(const uint8_t* packet, uint16_t size) {
    if (!packet || size < 2) return false;
    switch (hci_event_packet_get_type(packet)) {
        case HCI_EVENT_META_GAP: {
            if (size < 4 || hci_event_gap_meta_get_subevent_code(packet) != GAP_SUBEVENT_LE_CONNECTION_COMPLETE) return false;
            if (gap_subevent_le_connection_complete_get_status(packet) != ERROR_CODE_SUCCESS) return false;
            // The adapter is the peripheral only for links opened by a phone through
            // our advertising; controllers are always connected as central.
            if (gap_subevent_le_connection_complete_get_role(packet) != HCI_ROLE_SLAVE) return false;
            hci_con_handle_t handle = gap_subevent_le_connection_complete_get_connection_handle(packet);
            // Legacy advertising stops on connection; keep BTstack from restarting it
            // by itself after the link closes (bb_ble_mgmt_service decides).
            gap_advertisements_enable(0);
            advertising = false;
            if (link != HCI_CON_HANDLE_INVALID) {
                ++d_links_refused;
                gap_disconnect(handle);
            } else link_opened(handle);
            return true;
        }
        case HCI_EVENT_DISCONNECTION_COMPLETE: {
            hci_con_handle_t handle = hci_event_disconnection_complete_get_connection_handle(packet);
            if (link == HCI_CON_HANDLE_INVALID || handle != link) return false;
            d_last_close_reason = hci_event_disconnection_complete_get_reason(packet);
            link_closed();
            return true;
        }
        default:
            return false;
    }
}

static void configure_advertising(void) {
    static uint8_t adv[31];
    static uint8_t scan_response[31];
    uint8_t n = 0;
    adv[n++] = 2;
    adv[n++] = BLUETOOTH_DATA_TYPE_FLAGS;
    adv[n++] = 0x06;   // LE general discoverable, BR/EDR not offered on this advertisement
    adv[n++] = 17;
    adv[n++] = BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_128_BIT_SERVICE_CLASS_UUIDS;
    reverse_128(service_uuid, &adv[n]);
    n += 16;
    gap_advertisements_set_data(n, adv);

    char name[BB_MAX_NAME];
    bb_adapter_name_get(name, sizeof(name));
    size_t len = strlen(name);
    if (len > sizeof(scan_response) - 2) len = sizeof(scan_response) - 2;
    scan_response[0] = (uint8_t)(len + 1);
    scan_response[1] = BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME;
    memcpy(&scan_response[2], name, len);
    gap_scan_response_set_data((uint8_t)(len + 2), scan_response);

    bd_addr_t null_addr = {0};
    // 100-160 ms: found quickly by a phone, little air time taken from the controllers.
    gap_advertisements_set_params(0x00a0, 0x0100, 0 /* ADV_IND */, 0, null_addr, 0x07, 0);
}

void bb_ble_mgmt_service(bool controller_connected, bool pairing) {
    if (hci_get_state() != HCI_STATE_WORKING) {
        advertising = false;
        return;
    }
    if (link != HCI_CON_HANDLE_INVALID) {
        // The link stays up while pairing (it may have been started from the phone)
        // and is dropped as soon as a controller connects.
        if (controller_connected) gap_disconnect(link);
        if (advertising) {
            gap_advertisements_enable(0);
            advertising = false;
        }
        return;
    }
    bool allowed = !controller_connected && !pairing;
    if (allowed && !advertising) {
        configure_advertising();   // picks up a renamed adapter
        gap_advertisements_enable(1);
        ++d_adv_on;
        advertising = true;
    } else if (!allowed && advertising) {
        gap_advertisements_enable(0);
        advertising = false;
        ++d_adv_off;
    }
}

void bb_ble_mgmt_diagnostics(char* out, size_t size) {
    snprintf(out, size,
        "{\"advertising\":%s,\"adv_on\":%lu,\"adv_off\":%lu,\"link_up\":%s,\"link_handle\":%lu,"
        "\"links\":%lu,\"links_refused\":%lu,\"closes\":%lu,\"last_close_reason\":%lu,"
        "\"rx_handle\":%u,\"tx_handle\":%u,\"ccc_handle\":%u,"
        "\"ccc_writes\":%lu,\"ccc_value\":%lu,\"rx_writes\":%lu,\"rx_bytes\":%lu,\"rx_rejected\":%lu,\"last_rx_conn\":%lu,"
        "\"lines\":%lu,\"lines_busy\":%lu,\"cmd_pending\":%s,\"taken\":%lu,\"queued\":%lu,\"dropped_no_ccc\":%lu,"
        "\"can_send_req\":%lu,\"can_send_events\":%lu,\"notify_ok\":%lu,\"notify_fail\":%lu,\"notify_last_err\":%lu,"
        "\"sent_bytes\":%lu,\"mtu\":%lu,\"ring_pending\":%lu}",
        advertising ? "true" : "false", (unsigned long)d_adv_on, (unsigned long)d_adv_off,
        link_up ? "true" : "false", (unsigned long)d_link_handle,
        (unsigned long)d_links, (unsigned long)d_links_refused, (unsigned long)d_closes, (unsigned long)d_last_close_reason,
        rx_value_handle, tx_value_handle, tx_ccc_handle,
        (unsigned long)d_ccc_writes, (unsigned long)d_ccc_value, (unsigned long)d_rx_writes, (unsigned long)d_rx_bytes,
        (unsigned long)d_rx_rejected, (unsigned long)d_last_rx_handle,
        (unsigned long)d_lines, (unsigned long)d_lines_busy, cmd_ready ? "true" : "false", (unsigned long)d_taken,
        (unsigned long)d_queued, (unsigned long)d_dropped_no_ccc,
        (unsigned long)d_can_send_req, (unsigned long)d_can_send_events, (unsigned long)d_notify_ok,
        (unsigned long)d_notify_fail, (unsigned long)d_notify_last_err,
        (unsigned long)d_sent_bytes, (unsigned long)d_mtu, (unsigned long)(ring_head - ring_tail));
}
