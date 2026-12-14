#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Diagnostic data only: never used to select a controller parser. Strings are
 * exported as hex so untrusted device names cannot break the JSON response. */
#define BB_BT_CAPTURE_TEXT 32
#define BB_BT_CAPTURE_ADV 64

typedef struct {
    uint16_t record, spec, vendor, product, version, primary, source;
    uint8_t fields;
} bb_bt_capture_record_t;

typedef struct {
    bb_bt_capture_record_t records[4];
    uint32_t attempt;
    uint8_t address[6];
    bool ble;
    char name[BB_BT_CAPTURE_TEXT + 1];
    uint8_t name_source; /* 0 unavailable, 1 discovery, 2 remembered, 3 remote name, 4 inferred */
    uint8_t strings[6][BB_BT_CAPTURE_TEXT];
    uint8_t string_lengths[6]; /* manufacturer, model, serial, hardware, firmware, software */
    uint8_t strings_present;
    uint8_t system_id[8];
    bool system_id_present;
    uint8_t advertisement[BB_BT_CAPTURE_ADV];
    uint8_t advertisement_length;
    uint16_t advertisement_original_length;
    uint32_t class_of_device;
    bool class_of_device_present;
    bool dis_started, dis_complete;
    int16_t dis_status;
    bool sdp_started, sdp_complete;
    int16_t sdp_status;
    uint16_t sdp_records;
    uint16_t pnp_record;
    uint8_t pnp_fields; /* bits 0..5: spec, vendor, product, version, primary, source */
    uint16_t pnp_spec, pnp_vendor, pnp_product, pnp_version, pnp_primary, pnp_source;
} bb_bt_identity_capture_t;

static inline void bb_bt_capture_name(bb_bt_identity_capture_t* c, const char* name, size_t length, uint8_t source) {
    if (!name) length = 0;
    if (length > BB_BT_CAPTURE_TEXT) length = BB_BT_CAPTURE_TEXT;
    memset(c->name, 0, sizeof(c->name));
    if (length) memcpy(c->name, name, length);
    c->name_source = length ? source : 0;
}

static inline void bb_bt_capture_begin(bb_bt_identity_capture_t* c, const uint8_t addr[6], bool ble,
                                        const char* name, uint8_t source) {
    uint32_t attempt = c->attempt + 1u;
    memset(c, 0, sizeof(*c));
    c->attempt = attempt;
    memcpy(c->address, addr, 6);
    c->ble = ble;
    c->dis_status = c->sdp_status = -1;
    c->pnp_record = 0xffff;
    bb_bt_capture_name(c, name, name ? strlen(name) : 0, source);
}

static inline void bb_bt_capture_string(bb_bt_identity_capture_t* c, unsigned field, const uint8_t* data, size_t length) {
    if (field >= 6 || !data) return;
    size_t n = 0;
    while (n < length && n < BB_BT_CAPTURE_TEXT && data[n]) ++n;
    memset(c->strings[field], 0, BB_BT_CAPTURE_TEXT);
    memcpy(c->strings[field], data, n);
    c->string_lengths[field] = (uint8_t)n;
    c->strings_present |= (uint8_t)(1u << field);
}

static inline void bb_bt_capture_advertisement(bb_bt_identity_capture_t* c, const uint8_t* data, uint16_t length) {
    if (!data) return;
    c->advertisement_original_length = length;
    if (length > BB_BT_CAPTURE_ADV) length = BB_BT_CAPTURE_ADV;
    memcpy(c->advertisement, data, length);
    c->advertisement_length = (uint8_t)length;
}

static inline void bb_bt_capture_record(bb_bt_identity_capture_t* c, uint16_t record) {
    if (record == c->pnp_record) return;
    c->pnp_record = record;
    ++c->sdp_records;
    if (c->sdp_records <= 4) c->records[c->sdp_records - 1u].record = record;
    c->pnp_fields = 0;
    c->pnp_spec = c->pnp_vendor = c->pnp_product = c->pnp_version = c->pnp_primary = c->pnp_source = 0;
}

static inline void bb_bt_capture_pnp_attribute(bb_bt_identity_capture_t* c, uint16_t attribute, uint16_t value) {
    if (attribute < 0x0200 || attribute > 0x0205) return;
    c->pnp_fields |= (uint8_t)(1u << (attribute - 0x0200));
    switch (attribute) {
        case 0x0200: c->pnp_spec = value; break;
        case 0x0201: c->pnp_vendor = value; break;
        case 0x0202: c->pnp_product = value; break;
        case 0x0203: c->pnp_version = value; break;
        case 0x0204: c->pnp_primary = value; break;
        case 0x0205: c->pnp_source = value; break;
    }
    for (unsigned i = 0; i < c->sdp_records && i < 4; ++i) {
        bb_bt_capture_record_t* r = &c->records[i];
        if (r->record != c->pnp_record) continue;
        r->spec = c->pnp_spec; r->vendor = c->pnp_vendor; r->product = c->pnp_product;
        r->version = c->pnp_version; r->primary = c->pnp_primary; r->source = c->pnp_source;
        r->fields = c->pnp_fields;
        break;
    }
}

static inline bool bb_bt_capture_hex(char* out, size_t size, size_t* used, const uint8_t* data, size_t length) {
    static const char digits[] = "0123456789abcdef";
    if (*used >= size || length > (size - *used - 1u) / 2u) return false;
    for (size_t i = 0; i < length; ++i) {
        out[(*used)++] = digits[data[i] >> 4];
        out[(*used)++] = digits[data[i] & 15u];
    }
    out[*used] = 0;
    return true;
}

/* Append a nested object after the legacy diagnostics fields. Its address and
 * attempt counter remain available after disconnect, until the next attempt. */
static inline bool bb_bt_capture_json(const bb_bt_identity_capture_t* c, char* out, size_t size, size_t* used) {
#define BB_CAPTURE_PRINT(...) do { \
    if (*used >= size) return false; \
    int n = snprintf(out + *used, size - *used, __VA_ARGS__); \
    if (n < 0 || (size_t)n >= size - *used) return false; \
    *used += (size_t)n; \
} while (0)
    static const char* const names[] = {"manufacturer", "model", "serial", "hardware", "firmware", "software"};
    BB_CAPTURE_PRINT(",\"identity_capture\":{\"schema\":1,\"attempt\":%lu,\"transport\":\"%s\",\"address\":\"",
                     (unsigned long)c->attempt, c->attempt ? (c->ble ? "ble" : "classic") : "none");
    if (!bb_bt_capture_hex(out, size, used, c->address, 6)) return false;
    BB_CAPTURE_PRINT("\",\"name_source\":%u,\"name_hex\":\"", c->name_source);
    size_t name_length = 0;
    while (name_length < BB_BT_CAPTURE_TEXT && c->name[name_length]) ++name_length;
    if (!bb_bt_capture_hex(out, size, used, (const uint8_t*)c->name, name_length)) return false;
    BB_CAPTURE_PRINT("\",\"class_of_device_present\":%s,\"class_of_device\":%lu,\"dis_started\":%s,\"dis_complete\":%s,\"dis_status\":%d,\"strings_present\":%u",
        c->class_of_device_present ? "true" : "false", (unsigned long)c->class_of_device,
        c->dis_started ? "true" : "false", c->dis_complete ? "true" : "false", c->dis_status, c->strings_present);
    for (unsigned i = 0; i < 6; ++i) {
        BB_CAPTURE_PRINT(",\"%s_hex\":\"", names[i]);
        size_t length = c->string_lengths[i];
        if (length > BB_BT_CAPTURE_TEXT) length = BB_BT_CAPTURE_TEXT;
        if (!bb_bt_capture_hex(out, size, used, c->strings[i], length)) return false;
        BB_CAPTURE_PRINT("\"");
    }
    BB_CAPTURE_PRINT(",\"system_id_present\":%s,\"system_id_hex\":\"", c->system_id_present ? "true" : "false");
    if (!bb_bt_capture_hex(out, size, used, c->system_id, c->system_id_present ? 8 : 0)) return false;
    BB_CAPTURE_PRINT("\",\"advertisement_original_length\":%u,\"advertisement_hex\":\"", c->advertisement_original_length);
    size_t adv_length = c->advertisement_length;
    if (adv_length > BB_BT_CAPTURE_ADV) adv_length = BB_BT_CAPTURE_ADV;
    if (!bb_bt_capture_hex(out, size, used, c->advertisement, adv_length)) return false;
    BB_CAPTURE_PRINT("\",\"sdp_started\":%s,\"sdp_complete\":%s,\"sdp_status\":%d,\"sdp_records\":%u,\"pnp_fields\":%u,\"pnp_spec\":%u,\"pnp_vendor\":%u,\"pnp_product\":%u,\"pnp_version\":%u,\"pnp_primary\":%u,\"pnp_source\":%u}",
        c->sdp_started ? "true" : "false", c->sdp_complete ? "true" : "false", c->sdp_status, c->sdp_records,
        c->pnp_fields, c->pnp_spec, c->pnp_vendor, c->pnp_product, c->pnp_version, c->pnp_primary, c->pnp_source);
    // Replace the object terminator to append the bounded record list.
    --*used;
    BB_CAPTURE_PRINT(",\"sdp_records_truncated\":%s,\"sdp_record_values\":[", c->sdp_records > 4 ? "true" : "false");
    for (unsigned i = 0; i < c->sdp_records && i < 4; ++i) {
        const bb_bt_capture_record_t* r = &c->records[i];
        BB_CAPTURE_PRINT("%s{\"record\":%u,\"fields\":%u,\"spec\":%u,\"vendor\":%u,\"product\":%u,\"version\":%u,\"primary\":%u,\"source\":%u}",
            i ? "," : "", r->record, r->fields, r->spec, r->vendor, r->product, r->version, r->primary, r->source);
    }
    BB_CAPTURE_PRINT("]}");
#undef BB_CAPTURE_PRINT
    return true;
}
