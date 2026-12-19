#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Bluetooth LE management: the same BB1 line protocol as the USB serial port,
// carried by a GATT service so a phone can manage the adapter without a cable.
// The adapter advertises the service only while no controller is connected and
// pairing is off, and drops the management link as soon as a controller connects,
// so management never shares the radio with a controller in use.
//
// Service  7b1e0001-4f5c-4b8e-9d2a-8c3e5b6a1f00
//   RX     7b1e0002-...  write / write without response: command bytes, lines end with '\n'
//   TX     7b1e0003-...  notify: response bytes, lines end with '\n'

// Core 0 (BTstack).
void bb_ble_mgmt_add_service(void);   // while the ATT database is being built
bool bb_ble_mgmt_owns_attribute(uint16_t attribute);
uint16_t bb_ble_mgmt_att_read(uint16_t handle, uint16_t attribute, uint16_t offset, uint8_t* buffer, uint16_t size);
int bb_ble_mgmt_att_write(uint16_t handle, uint16_t attribute, uint16_t transaction, uint16_t offset, uint8_t* buffer, uint16_t size);
// Returns true for events of the management link, which the controller logic must not see.
bool bb_ble_mgmt_hci_event(const uint8_t* packet, uint16_t size);
// Called periodically. Advertises only with no controller connected and pairing
// off; the link stays up while pairing and is dropped when a controller connects.
void bb_ble_mgmt_service(bool controller_connected, bool pairing);

// Diagnostics as JSON (for the BLE_DIAG serial command).
void bb_ble_mgmt_diagnostics(char* out, size_t size);

// Core 1 (USB and protocol).
bool bb_ble_mgmt_take_command(char* out, size_t size);
bool bb_ble_mgmt_link_up(void);
// Queues response bytes for the phone; returns how many were accepted (0 when the
// queue is full or the link is down).
size_t bb_ble_mgmt_write_some(const char* text, size_t length);
