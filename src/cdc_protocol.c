#include "cdc_protocol.h"
#include "xbox360_auth.h"
#include "bluebridge_state.h"
#include "bluebridge_platform.h"
#include "usb_device.h"
#include "led_status.h"
#include "controller_input.h"
#include "controller_driver.h"
#include "bt_host.h"
#include "ble_mgmt.h"
#include "pico/bootrom.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "tusb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BB_CDC_LINE_MAX 2048
#define BB_IMPORT_CHUNK_MAX 128

static char line[BB_CDC_LINE_MAX];
static size_t used;
static bool adapter_rename_reenumeration_pending;
static uint32_t adapter_rename_reenumeration_at;
static bb_config_t import_cfg;
static uint8_t* import_bytes = (uint8_t*)&import_cfg;
static size_t import_received;
static size_t import_size;
static uint32_t import_schema;
static uint32_t import_checksum;
static bool import_active;
static bb_config_t export_cfg;
// Set while running a command received over Bluetooth (ble_mgmt.c): the answer goes back there.
static bool reply_over_ble;
static char ble_line[BB_CDC_LINE_MAX];

static void write_text(const char* text) {
    size_t len = strlen(text);
    if (reply_over_ble) {
        // Same pacing as the serial port below: keep USB serviced while the phone catches up.
        size_t sent = 0;
        uint32_t waits = 0;
        while (sent < len && bb_ble_mgmt_link_up() && waits < 15000) {
            size_t n = bb_ble_mgmt_write_some(text + sent, len - sent);
            if (n) {
                sent += n;
                waits = 0;
            } else {
                tud_task();
                bb_usb_service_pending();
                sleep_us(200);
                waits++;
            }
        }
        return;
    }
    size_t off = 0;
    uint32_t idle = 0;
    while (off < len && idle < 2000) {
        tud_task();
        bb_usb_service_pending();
        uint32_t n = tud_cdc_write(text + off, (uint32_t)(len - off));
        if (n) {
            off += n;
            idle = 0;
            tud_cdc_write_flush();
        } else {
            tud_task();
            sleep_us(100);
            idle++;
        }
    }
}

static void send_result(const char* id, const char* status, const char* payload) {
    static char out[8192];
    snprintf(out, sizeof(out), "BB1|%s|%s|%s\n", id && id[0] ? id : "0", status, payload ? payload : "");
    write_text(out);
}

static void send_ok(const char* id, const char* payload) {
    send_result(id, "OK", payload);
}

static void send_err(const char* id, const char* payload) {
    send_result(id, "ERR", payload);
}

static bool parse_unsigned(const char* text, uint32_t maximum, uint32_t* out) {
    if (!text || !*text) return false;
    uint32_t value=0;
    for (const char* p=text; *p; ++p) {
        if (*p<'0'||*p>'9') return false;
        uint32_t digit=(uint32_t)(*p-'0');
        if (digit>maximum || value>(maximum-digit)/10u) return false;
        value=value*10u+digit;
    }
    *out=value;return true;
}

static void send_controller_output(const char* id, uint8_t index) {
    uint32_t controller_id;uint8_t mode;
    if(!bb_controller_output_get(index,&controller_id,&mode)){send_err(id,"controller_index");return;}
    char out[192];
    snprintf(out,sizeof(out),"{\"index\":%u,\"id\":%lu,\"mode\":%u,\"name\":\"%s\",\"apply_on_reconnect\":true}",
        index,(unsigned long)controller_id,mode,mode?bb_output_mode_name((bb_output_mode_t)mode):"Default");
    send_ok(id,out);
}

static void send_controller_model(const char* id, uint8_t index, bool disconnect_requested) {
    uint32_t controller_id;
    uint8_t model;
    bool available;
    if (!bb_controller_model_get(index, &controller_id, &model, &available)) {send_err(id,"controller_index");return;}
    bb_controller_kind_t kind = bb_controller_kind_get(index);
    bool applied = bb_controller_slot(index) >= 0 && bb_controller_is_brawler64(kind);
    char out[512];
    snprintf(out,sizeof(out),"{\"index\":%u,\"id\":%lu,\"model_override\":%u,\"model_override_available\":%s,\"kind\":%u,\"kind_name\":\"%s\",\"brawler64_applied\":%s,\"apply_on_reconnect\":true,\"disconnect_requested\":%s,\"models\":[{\"value\":0,\"name\":\"Automatic\"},{\"value\":1,\"name\":\"Brawler64 NSO Edition\"}]}",
        index,(unsigned long)controller_id,model,available?"true":"false",(unsigned)kind,bb_controller_kind_name(kind),applied?"true":"false",disconnect_requested?"true":"false");
    send_ok(id,out);
}

static void send_status(const char* id) {
    bb_runtime_state_t state;
    bb_profile_t profile;
    bb_state_get(&state);
    if (state.controller_connected && state.controller_index >= 0) bb_controller_name_get((uint8_t)state.controller_index, state.controller_name, sizeof(state.controller_name));
    bb_active_profile_get(&profile);
    uint8_t active_profile = bb_active_profile_index();
    uint8_t output_mode = bb_output_mode_value();
    char bt_address[18];
    bb_bt_host_local_address(bt_address, sizeof(bt_address));
    char out[1536];
    snprintf(out, sizeof(out), "{\"protocol\":%d,\"firmware\":\"%s\",\"hardware\":\"%s\",\"bt_ready\":%s,\"usb_ready\":%s,\"controller_connected\":%s,\"pairing\":%s,\"controller\":\"%s\",\"controller_index\":%d,\"active_profile\":%u,\"profile\":\"%s\",\"output_mode\":%u,\"output\":\"%s\",\"bt_reports\":%lu,\"usb_reports\":%lu,\"dropped_usb_reports\":%lu,\"raw_buttons\":%lu,\"button_capabilities\":%lu,\"battery_supported\":%s,\"battery_percent\":%u,\"battery_state\":%u,\"rumble_supported\":%s,\"capture_mode\":%u,\"xbox360_authenticated\":%s,\"bt_address\":\"%s\"}", BLUEBRIDGE_PROTOCOL_VERSION, BLUEBRIDGE_VERSION, BLUEBRIDGE_HARDWARE, state.bt_ready ? "true" : "false", state.usb_ready ? "true" : "false", state.controller_connected ? "true" : "false", state.pairing ? "true" : "false", state.controller_name, state.controller_index, active_profile, profile.name, output_mode, bb_output_mode_name((bb_output_mode_t)output_mode), (unsigned long)state.bt_reports, (unsigned long)state.usb_reports, (unsigned long)state.dropped_usb_reports, (unsigned long)state.raw_buttons, (unsigned long)state.button_capabilities, state.battery_supported ? "true" : "false", state.battery_percent, state.battery_state, state.rumble_supported ? "true" : "false", state.capture_mode,
#if BB_LITE
        "false",
#else
        bb_xbox360_authenticated() ? "true" : "false",
#endif
        bt_address);
    size_t pos = strlen(out);
    if (pos && out[pos - 1] == '}') {
        snprintf(out + pos - 1, sizeof(out) - pos + 1, ",\"multi_controller\":%s,\"max_connected\":%u,\"slot\":%u,\"turbo_available\":%s,\"macros_available\":%s,\"multi_controller_enabled\":%s,\"default_output_mode\":%u,\"output_slot\":%u}", bb_multi_mode() ? "true" : "false", bb_multi_mode() ? BB_MAX_SLOTS : 1, bb_slot_current(), (BB_LITE || bb_multi_mode()) ? "false" : "true", (BB_LITE || bb_multi_mode()) ? "false" : "true", bb_multi_transport_mode()?"true":"false", bb_output_default(), bb_output_slot());
    }
    send_ok(id, out);
}

static int shared_with_index(const bb_controller_t* controller, uint8_t index) {
    if (!controller || index >= controller->profile_count) return -1;
    uint16_t identity = controller->profiles[index].mister_identity;
    for (uint8_t i = 0; i < controller->profile_count; ++i) {
        if (i != index && controller->profiles[i].mister_identity == identity) return i;
    }
    return -1;
}

static int hex_value(char c);
static bool decode_hex(const char* src, uint8_t* dst, size_t max, size_t* written);

static void format_address(const uint8_t address[6], char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", address[0], address[1], address[2], address[3], address[4], address[5]);
}

static bool parse_address(const char* text, uint8_t out[6]) {
    if (!text || !out) return false;
    char hex[13];
    size_t n = 0;
    for (const char* p = text; *p; ++p) {
        if (*p == ':' || *p == '-') continue;
        if (n >= 12 || hex_value(*p) < 0) return false;
        hex[n++] = *p;
    }
    if (n != 12) return false;
    hex[12] = 0;
    size_t written = 0;
    return decode_hex(hex, out, 6, &written) && written == 6;
}

static void send_blocked_devices(const char* id) {
    bb_blocked_device_t entries[BB_MAX_BLOCKED_DEVICES];
    uint8_t count = bb_blocked_devices_get(entries, BB_MAX_BLOCKED_DEVICES);
    char out[2048];
    size_t pos = (size_t)snprintf(out, sizeof(out), "{\"blocked_devices\":[");
    for (uint8_t i = 0; i < count && pos + 120 < sizeof(out); ++i) {
        char address[18];
        format_address(entries[i].bluetooth_address, address);
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s{\"id\":\"%s\",\"name\":\"%s\"}", i ? "," : "", address, entries[i].name);
    }
    snprintf(out + pos, sizeof(out) - pos, "]}");
    send_ok(id, out);
}

static void send_controllers(const char* id) {
    bb_config_t cfg;
    bb_runtime_state_t runtime;
    bb_config_get(&cfg);
    bb_state_get(&runtime);
    static char out[6144];
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "{\"active\":%u,\"connected_index\":%d,\"controllers\":[", bb_selected_controller_index(), runtime.controller_connected ? runtime.controller_index : -1);
    for (uint8_t i = 0; i < cfg.controller_count && pos + 650 < sizeof(out); ++i) {
        const bb_controller_t* c = &cfg.controllers[i];
        char display[BB_MAX_NAME];
        bb_controller_name_get(i, display, sizeof(display));
        bb_controller_kind_t automatic = bb_controller_identify(c->native_vendor_id, c->native_product_id, c->name);
        bb_controller_kind_t kind = bb_controller_kind_get(i);
        bool available = bb_controller_model_available(automatic, c->native_vendor_id);
        const char* model_name = bb_controller_is_brawler64(kind) ? bb_controller_kind_name(kind) : c->name;
        char bluetooth_id[18];
        format_address(c->bluetooth_address, bluetooth_id);
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s{\"index\":%u,\"id\":%lu,\"bluetooth_id\":\"%s\",\"name\":\"%s\",\"model_name\":\"%s\",\"custom_name\":\"%s\",\"kind\":%u,\"kind_name\":\"%s\",\"native_vid\":%u,\"native_pid\":%u,\"profiles\":%u,\"active_profile\":%u,\"connected\":%s,\"slot\":%d,\"output_override\":%u,\"model_override\":%u,\"model_override_available\":%s,\"automatic_kind\":%u,\"automatic_model_name\":\"%s\"}", i ? "," : "", i, (unsigned long)c->id, bluetooth_id, display, model_name, cfg.controller_names[i], (unsigned)kind, bb_controller_kind_name(kind), c->native_vendor_id, c->native_product_id, c->profile_count, c->active_profile, bb_controller_slot(i) >= 0 ? "true" : "false", bb_controller_slot(i), cfg.controller_output_overrides[i], cfg.controller_model_overrides[i], available ? "true" : "false", (unsigned)automatic, c->name);
    }
    snprintf(out + pos, sizeof(out) - pos, "]}");
    send_ok(id, out);
}

static void send_profiles(const char* id) {
    bb_controller_t controller_value;
    uint8_t controller_index = 0;
    bb_active_controller_get(&controller_value, &controller_index);
    const bb_controller_t* controller = &controller_value;
    if (!controller->profile_count) {
        send_err(id, "no_controller_profile_store");
        return;
    }
    char display[BB_MAX_NAME];
    bb_controller_name_get(controller_index, display, sizeof(display));
    bb_controller_kind_t kind = bb_controller_kind_get(controller_index);
    bb_controller_capabilities_t caps = bb_controller_capabilities(kind, controller->name);
    if (kind == BB_CONTROLLER_GENERIC || kind == BB_CONTROLLER_XBOX_WIRELESS ||
        (kind == BB_CONTROLLER_8BITDO && strstr(controller->name, "Pro 2"))) {
        bb_runtime_state_t runtime;
        bb_state_get(&runtime);
        if (runtime.controller_connected && runtime.controller_index == controller_index && runtime.button_capabilities) caps.buttons = runtime.button_capabilities & ((kind == BB_CONTROLLER_8BITDO) ? ~(1u << 13) : 0x03ffffffu);
    }
    char out[2048];
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "{\"controller_index\":%u,\"controller_id\":%lu,\"controller_name\":\"%s\",\"kind\":%u,\"kind_name\":\"%s\",\"native_vid\":%u,\"native_pid\":%u,\"active\":%u,\"capabilities\":{\"buttons\":%lu,\"dpad\":%s,\"left_stick\":%s,\"right_stick\":%s,\"left_trigger\":%s,\"right_trigger\":%s},\"labels\":[", controller_index, (unsigned long)controller->id, display, (unsigned)kind, bb_controller_kind_name(kind), controller->native_vendor_id, controller->native_product_id, controller->active_profile, (unsigned long)caps.buttons, caps.dpad ? "true" : "false", caps.left_stick ? "true" : "false", caps.right_stick ? "true" : "false", caps.left_trigger ? "true" : "false", caps.right_trigger ? "true" : "false");
    for (uint8_t i = 0; i < BB_BUTTON_COUNT; ++i) pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s\"%s\"", i ? "," : "", bb_controller_button_label(kind, controller->name, i));
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "],\"profiles\":[");
    for (uint8_t i = 0; i < controller->profile_count && pos + 150 < sizeof(out); ++i) {
        const bb_profile_t* p = &controller->profiles[i];
        int shared = shared_with_index(controller, i);
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s{\"index\":%u,\"id\":%lu,\"name\":\"%s\",\"mister_identity\":%u,\"mapping_mode\":\"%s\",\"shared_with\":%d}", i ? "," : "", i, (unsigned long)p->id, p->name, p->mister_identity, shared >= 0 ? "shared" : "separate", shared);
    }
    snprintf(out + pos, sizeof(out) - pos, "]}");
    send_ok(id, out);
}

static void send_profile(const char* id, uint8_t index) {
    bb_controller_t controller_value;
    bb_active_controller_get(&controller_value, NULL);
    const bb_controller_t* controller = &controller_value;
    if (!controller->profile_count || index >= controller->profile_count) {
        send_err(id, "profile");
        return;
    }
    const bb_profile_t* p = &controller->profiles[index];
    int shared = shared_with_index(controller, index);
    char out[2048];
    size_t pos = (size_t)snprintf(out, sizeof(out), "{\"index\":%u,\"id\":%lu,\"name\":\"%s\",\"mister_identity\":%u,\"mapping_mode\":\"%s\",\"shared_with\":%d,\"invert_x\":%s,\"invert_y\":%s,\"invert_rx\":%s,\"invert_ry\":%s,\"deadzone_left\":%u,\"deadzone_right\":%u,\"trigger_deadzone\":%u,\"turbo_rate_hz\":%u,\"turbo_modifier\":%u,\"turbo_enabled\":%s,\"turbo_control_mode\":%u,\"turbo_control_button\":%u,\"turbo_mask\":%u,\"map\":[", index, (unsigned long)p->id, p->name, p->mister_identity, shared >= 0 ? "shared" : "separate", shared, p->invert_x ? "true" : "false", p->invert_y ? "true" : "false", p->invert_rx ? "true" : "false", p->invert_ry ? "true" : "false", p->deadzone_left, p->deadzone_right, p->trigger_deadzone, p->turbo_rate_hz, p->turbo_modifier, p->turbo_enabled ? "true" : "false", p->turbo_control_mode, p->turbo_control_button, p->turbo_mask);
    for (uint8_t i = 0; i < BB_BUTTON_COUNT && pos + 8 < sizeof(out); ++i) pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s%u", i ? "," : "", p->button_map[i]);
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "],\"macros\":[");
    for (uint8_t i = 0; i < BB_MACRO_COUNT && pos + 100 < sizeof(out); ++i) {
        const bb_macro_t* m = &p->macros[i];
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "%s{\"index\":%u,\"enabled\":%s,\"name\":\"%s\",\"output_mask\":%u}", i ? "," : "", i, m->enabled ? "true" : "false", m->name, m->output_mask);
    }
    snprintf(out + pos, sizeof(out) - pos, "]}");
    send_ok(id, out);
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode_hex(const char* src, uint8_t* dst, size_t max, size_t* written) {
    size_t n = strlen(src);
    if ((n & 1u) || n / 2 > max) return false;
    for (size_t i = 0; i < n; i += 2) {
        int a = hex_value(src[i]);
        int b = hex_value(src[i + 1]);
        if (a < 0 || b < 0) return false;
        dst[i / 2] = (uint8_t)((a << 4) | b);
    }
    *written = n / 2;
    return true;
}

static void send_export(const char* id) {
    bb_config_get(&export_cfg);
    uint32_t checksum = bb_config_checksum(&export_cfg);
    char header[160];
    snprintf(header, sizeof(header), "BB1|%s|DATA_BEGIN|%u|%u|%lu\n", id, BB_CONFIG_SCHEMA, (unsigned)sizeof(export_cfg), (unsigned long)checksum);
    write_text(header);
    const uint8_t* bytes = (const uint8_t*)&export_cfg;
    for (size_t offset = 0; offset < sizeof(export_cfg); offset += BB_IMPORT_CHUNK_MAX) {
        size_t count = sizeof(export_cfg) - offset;
        if (count > BB_IMPORT_CHUNK_MAX) count = BB_IMPORT_CHUNK_MAX;
        char out[2 * BB_IMPORT_CHUNK_MAX + 96];
        int pos = snprintf(out, sizeof(out), "BB1|%s|DATA|%u|", id, (unsigned)offset);
        for (size_t i = 0; i < count; ++i) pos += snprintf(out + pos, sizeof(out) - (size_t)pos, "%02X", bytes[offset + i]);
        snprintf(out + pos, sizeof(out) - (size_t)pos, "\n");
        write_text(out);
    }
    char end[64];
    snprintf(end, sizeof(end), "BB1|%s|DATA_END|\n", id);
    write_text(end);
}

static char* next_field(char** cursor) {
    if (!cursor || !*cursor) return NULL;
    char* start = *cursor;
    char* sep = strchr(start, '|');
    if (sep) {
        *sep = 0;
        *cursor = sep + 1;
    } else {
        *cursor = NULL;
    }
    return start;
}

static bool next_unsigned(char** cursor,uint32_t limit,uint32_t* out) {
    char* field=next_field(cursor);uint32_t n=0;
    if(!field||!*field)return false;
    for(const char* p=field;*p;p++) {
        if(*p<'0'||*p>'9')return false;
        uint32_t digit=(uint32_t)(*p-'0');
        if(digit>limit || n>(limit-digit)/10u)return false;
        n=n*10u+digit;
    }
    *out=n;return true;
}
static void send_lightbar(const char* id) {
    bb_lightbar_config_t cfg;bb_lightbar_get(&cfg);
    static char out[2048];
    size_t pos=(size_t)snprintf(out,sizeof(out),"{\"theme\":%u,\"players\":[",cfg.theme);
    for(unsigned i=0;i<4;i++)pos+=(size_t)snprintf(out+pos,sizeof(out)-pos,"%s[%u,%u,%u]",i?",":"",cfg.players[i].r,cfg.players[i].g,cfg.players[i].b);
    pos+=(size_t)snprintf(out+pos,sizeof(out)-pos,"],\"controllers\":[");
    bool first=true;
    for(uint8_t i=0;i<BB_MAX_CONTROLLERS;i++) {
        uint32_t cid;bb_lightbar_choice_t choice;
        if(!bb_lightbar_controller_get(i,&cid,&choice))continue;
        int slot=bb_controller_slot(i);
        bb_rgb_t rgb=bb_lightbar_colour(i,slot>=0?(unsigned)slot:0);
        pos+=(size_t)snprintf(out+pos,sizeof(out)-pos,"%s{\"index\":%u,\"id\":%lu,\"player\":%u,\"custom_enabled\":%s,\"rgb\":[%u,%u,%u],\"slot\":%d,\"effective_rgb\":[%u,%u,%u]}",
            first?"":",",i,(unsigned long)cid,choice.player,choice.custom_enabled?"true":"false",choice.rgb.r,choice.rgb.g,choice.rgb.b,slot,rgb.r,rgb.g,rgb.b);
        first=false;
    }
    snprintf(out+pos,sizeof(out)-pos,"]}");send_ok(id,out);
}

static void handle_command(char* text) {
    char* cursor = text;
    char* proto = next_field(&cursor);
    char* id = next_field(&cursor);
    char* cmd = next_field(&cursor);
    if (!proto || strcmp(proto, "BB1") || !id || !cmd) return;

#if BB_LITE
    if (!strcmp(cmd, "PROFILE_TUNE") || !strcmp(cmd, "PROFILE_MACRO") ||
        !strcmp(cmd, "PROFILE_TURBO_MODIFIER") || !strcmp(cmd, "PROFILE_TURBO_CONTROL") ||
        !strcmp(cmd, "CONTROLLER_OUTPUT_SET")) {
        send_err(id, "unsupported_in_lite");
        return;
    }
#endif
    if(!strcmp(cmd,"LIGHTBAR_GET")) {
        if(cursor){send_err(id,"lightbar");return;}send_lightbar(id);return;
    }
    if(!strcmp(cmd,"LIGHTBAR_PALETTE_SET")) {
        uint32_t theme,v;bb_rgb_t rgb[4];
        if(!next_unsigned(&cursor,2,&theme)){send_err(id,"lightbar_theme");return;}
        for(unsigned i=0;i<12;i++) {
            if(!next_unsigned(&cursor,255,&v)){send_err(id,"lightbar_colour");return;}
            ((uint8_t*)rgb)[i]=(uint8_t)v;
        }
        if(cursor||!bb_lightbar_palette_set((uint8_t)theme,rgb)){send_err(id,"lightbar_palette");return;}
        send_ok(id,"saved");return;
    }
    if(!strcmp(cmd,"LIGHTBAR_SET")) {
        uint32_t v[7];const uint32_t limits[]={BB_MAX_CONTROLLERS-1,UINT32_MAX,4,1,255,255,255};
        for(unsigned i=0;i<7;i++)if(!next_unsigned(&cursor,limits[i],&v[i])){send_err(id,"lightbar");return;}
        bb_lightbar_choice_t choice={(uint8_t)v[2],(uint8_t)v[3],{(uint8_t)v[4],(uint8_t)v[5],(uint8_t)v[6]}};
        if(cursor||!bb_lightbar_controller_set((uint8_t)v[0],v[1],choice)){send_err(id,"lightbar_controller");return;}
        send_ok(id,"saved");return;
    }

    if(!strcmp(cmd,"DS4_MOUSE_GET")) {
        if(cursor){send_err(id,"ds4_mouse");return;}
        send_ok(id,bb_ds4_right_click_get()?"{\"right_click\":true}":"{\"right_click\":false}");return;
    }
    if(!strcmp(cmd,"DS4_MOUSE_SET")) {
        char* value=next_field(&cursor);
        if(!value||cursor||(strcmp(value,"0")&&strcmp(value,"1"))){send_err(id,"ds4_mouse");return;}
        bb_ds4_right_click_set(value[0]=='1');send_ok(id,"saved");return;
    }
    if(!strcmp(cmd,"DS4_AIM_GET")) {
        bb_ds4_aim_t a=bb_ds4_aim_get(),active=bb_ds4_aim_current();
        char out[256];snprintf(out,sizeof(out),"{\"enabled\":%u,\"sensitivity\":%u,\"activation\":%u,\"flags\":%u,\"pause_button\":%u,\"restart_required\":%s}",
            a.enabled,a.sensitivity,a.activation,a.flags,a.pause_button,memcmp(&a,&active,sizeof(a))?"true":"false");
        send_ok(id,out);return;
    }
    if(!strcmp(cmd,"DS4_AIM_SET")) {
        uint8_t fields[6];
        for(unsigned i=0;i<6;i++) {
            char* field=next_field(&cursor);char* end;
            if(!field||!*field){send_err(id,"ds4_aim");return;}
            for(char* p=field;*p;p++)if(*p<'0'||*p>'9'){send_err(id,"ds4_aim");return;}
            unsigned long n=strtoul(field,&end,10);
            if(*end||n>255){send_err(id,"ds4_aim");return;}fields[i]=(uint8_t)n;
        }
        bb_ds4_aim_t a={fields[0],fields[1],fields[2],fields[3],fields[4]};
        if(cursor||fields[5]>1||!bb_ds4_pointer_settings_set(a,fields[5]!=0)){send_err(id,"ds4_aim");return;}
        bb_ds4_aim_t active=bb_ds4_aim_current();char out[64];
        snprintf(out,sizeof(out),"{\"restart_required\":%s}",(memcmp(&a,&active,sizeof(a))||bb_touch_mouse_get()!=bb_touch_mouse_current())?"true":"false");send_ok(id,out);return;
    }
    if(!strcmp(cmd,"TOUCH_MOUSE_GET")) {
        char out[160];snprintf(out,sizeof(out),"{\"enabled\":%s,\"active\":%s,\"available\":%s}",
            bb_touch_mouse_get()?"true":"false",bb_touch_mouse_current()?"true":"false",
            !bb_multi_mode()&&bb_output_mode()==BB_OUTPUT_MISTER?"true":"false");send_ok(id,out);return;
    }
    if(!strcmp(cmd,"TOUCH_MOUSE_SET")) {
        char* value=next_field(&cursor);
        if(!value||cursor||(strcmp(value,"0")&&strcmp(value,"1"))){send_err(id,"touch_mouse");return;}
        bb_touch_mouse_set(value[0]=='1');
        char out[80];snprintf(out,sizeof(out),"{\"restart_required\":%s}",bb_touch_mouse_get()!=bb_touch_mouse_current()?"true":"false");
        send_ok(id,out);return;
    }
    if (!strcmp(cmd, "BLE_DIAG")) {
        char out[1024];
        bb_ble_mgmt_diagnostics(out, sizeof(out));
        send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "HELLO")) {
        char out[1536], adapter_name[BB_MAX_NAME], custom_name[BB_MAX_NAME];
        char adapter_id[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
        bb_adapter_name_get(adapter_name, sizeof(adapter_name));
        bb_adapter_custom_name_get(custom_name, sizeof(custom_name));
        pico_get_unique_board_id_string(adapter_id, sizeof(adapter_id));
        char bt_address[18];
        bb_bt_host_local_address(bt_address, sizeof(bt_address));
#if BB_LITE
        snprintf(out, sizeof(out), "{\"protocol\":%d,\"firmware\":\"%s\",\"hardware\":\"%s\",\"edition\":\"lite\",\"config_schema\":%d,\"capabilities\":{\"controller_rename\":true,\"remapped_tester\":true,\"adapter_rename\":true,\"multi_controller_mode\":false,\"multi_controller_diagnostics\":false,\"device_blacklist\":true,\"bluetooth_device_id\":true,\"controller_model_override\":true,\"touch_mouse\":true,\"ds4_gyro\":true,\"ds4_lightbar\":true,\"ds4_right_click\":true,\"bluetooth_address\":true,\"controller_output_override\":false,\"native_xinput_modes\":false,\"output_modes\":true,\"bootsel_output_recovery\":true,\"turbo\":false,\"macros\":false,\"profile_tuning\":false},\"max_connected_controllers\":1,\"max_remembered_controllers\":8,\"firmware_id\":\"%s\",\"adapter_id\":\"%s\",\"adapter_name\":\"%s\",\"adapter_custom_name\":\"%s\",\"bt_address\":\"%s\"}", BLUEBRIDGE_PROTOCOL_VERSION, BLUEBRIDGE_VERSION, BLUEBRIDGE_HARDWARE, BB_CONFIG_SCHEMA, BLUEBRIDGE_FIRMWARE_MANIFEST, adapter_id, adapter_name, custom_name, bt_address);
#else
        snprintf(out, sizeof(out), "{\"protocol\":%d,\"firmware\":\"%s\",\"hardware\":\"%s\",\"config_schema\":%d,\"capabilities\":{\"controller_rename\":true,\"remapped_tester\":true,\"adapter_rename\":true,\"multi_controller_mode\":true,\"multi_controller_diagnostics\":true,\"device_blacklist\":true,\"bluetooth_device_id\":true,\"controller_model_override\":true,\"touch_mouse\":true,\"ds4_gyro\":true,\"ds4_lightbar\":true,\"ds4_right_click\":true,\"bluetooth_address\":true,\"controller_output_override\":true,\"native_xinput_modes\":true,\"output_modes\":true,\"bootsel_output_recovery\":true},\"firmware_id\":\"%s\",\"adapter_id\":\"%s\",\"adapter_name\":\"%s\",\"adapter_custom_name\":\"%s\",\"bt_address\":\"%s\"}", BLUEBRIDGE_PROTOCOL_VERSION, BLUEBRIDGE_VERSION, BLUEBRIDGE_HARDWARE, BB_CONFIG_SCHEMA, BLUEBRIDGE_FIRMWARE_MANIFEST, adapter_id, adapter_name, custom_name, bt_address);
#endif
        send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "ADAPTER_RENAME")) {
        char* name = next_field(&cursor);
        if (!bb_adapter_rename(name ? name : "")) send_err(id, "adapter_name");
        else {
            send_ok(id, "renamed");
            tud_cdc_write_flush();
            adapter_rename_reenumeration_at = to_ms_since_boot(get_absolute_time()) + 150u;
            adapter_rename_reenumeration_pending = true;
        }
        return;
    }
    if (!strcmp(cmd, "BT_DIAGNOSTICS")) {
        // Static storage avoids growing Lite's USB-core command stack.
        static char out[3072];
        char* value = next_field(&cursor);
        char* end = NULL;
        long slot = value ? strtol(value, &end, 10) : -1;
        if (value && (!value[0] || *end || slot < 0 || slot >= (bb_multi_transport_mode() ? BB_MAX_SLOTS : 1))) { send_err(id, "slot"); return; }
        if (value ? bb_bt_host_diagnostics_slot((uint8_t)slot, out, sizeof(out)) : bb_bt_host_diagnostics(out, sizeof(out))) send_ok(id, out);
        else send_err(id, "bt_diagnostics");
        return;
    }
    if (!strcmp(cmd, "HID_DIAGNOSTICS")) {
        char* value = next_field(&cursor);
        long offset = value ? strtol(value, NULL, 10) : 0;
        char out[1024];
        if (offset < 0 || offset > 65535 || !bb_driver_hid_diagnostics((uint16_t)offset, out, sizeof(out))) send_err(id, "hid_offset");
        else send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "MODE_GET")) {
        char out[192];
        snprintf(out, sizeof(out), "{\"multi_controller\":%s,\"max_connected\":%u,\"mister_only\":%s,\"multi_controller_enabled\":%s}", bb_multi_mode() ? "true" : "false", bb_multi_mode() ? BB_MAX_SLOTS : 1, (BB_LITE || bb_multi_mode()) ? "true" : "false", bb_multi_transport_mode()?"true":"false");
        send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "MODE_SET")) {
        char* value = next_field(&cursor);
        if (!value || (strcmp(value, "0") && strcmp(value, "1"))) send_err(id, "controller_mode");
        else { bb_multi_mode_set(value[0] == '1'); send_ok(id, "restarting"); }
        return;
    }
    if (bb_multi_mode() && (!strcmp(cmd, "PROFILE_MACRO") || !strcmp(cmd, "PROFILE_TURBO_MODIFIER") || !strcmp(cmd, "PROFILE_TURBO_CONTROL") || !strcmp(cmd, "PROFILE_MAPPING_SEPARATE") || !strcmp(cmd, "PROFILE_MAPPING_SHARE") || !strcmp(cmd, "PROFILE_UNIQUE"))) {
        send_err(id, "unavailable_in_multi_mode");
        return;
    }
    if (!strcmp(cmd, "STATUS")) {
        send_status(id);
        return;
    }
    if (!strcmp(cmd, "PAIR_START")) {
        if (!bb_bt_host_pairing_available()) { send_err(id, "Controller limit reached; disconnect a controller before pairing"); return; }
        bb_platform_start_pairing();
        send_ok(id, "pairing");
        return;
    }
    if (!strcmp(cmd, "PAIR_STOP")) {
        bb_platform_stop_pairing();
        send_ok(id, "stopped");
        return;
    }
    if (!strcmp(cmd, "FORGET_ALL")) {
        bb_platform_forget_all();
        send_ok(id, "forgotten");
        return;
    }
    if (!strcmp(cmd, "CONTROLLERS")) {
        send_controllers(id);
        return;
    }
    if (!strcmp(cmd, "BLOCKED_DEVICES")) {
        send_blocked_devices(id);
        return;
    }
    if (!strcmp(cmd, "DEVICE_BLOCK")) {
        char* value = next_field(&cursor);
        char* name = next_field(&cursor);
        uint8_t address[6];
        if (!parse_address(value, address)) { send_err(id, "device_id"); return; }
        bb_config_t cfg;
        bb_config_get(&cfg);
        int controller_index = -1;
        for (uint8_t i = 0; i < cfg.controller_count; ++i) if (memcmp(cfg.controllers[i].bluetooth_address, address, 6) == 0) { controller_index = i; break; }
        if (!bb_blocked_device_add(address, name ? name : "Bluetooth Device")) { send_err(id, "blacklist_full"); return; }
        if (controller_index >= 0) bb_platform_forget_controller((uint8_t)controller_index);
        else bb_bt_host_forget_device(address);
        send_ok(id, "blocked");
        return;
    }
    if (!strcmp(cmd, "DEVICE_UNBLOCK")) {
        char* value = next_field(&cursor);
        uint8_t address[6];
        if (!parse_address(value, address) || !bb_blocked_device_remove(address)) send_err(id, "device_id");
        else send_ok(id, "unblocked");
        return;
    }
    if (!strcmp(cmd, "CONTROLLER_FORGET")) {
        char* a = next_field(&cursor);
        if (!a || !bb_platform_forget_controller((uint8_t)atoi(a))) send_err(id, "controller"); else send_ok(id, "forgotten");
        return;
    }
    if (!strcmp(cmd, "CONTROLLER_DISCONNECT")) {
        if (!bb_platform_disconnect_controller()) send_err(id, "not_connected"); else send_ok(id, "disconnecting");
        return;
    }
    if (!strcmp(cmd, "CONTROLLER_SELECT")) {
        char* a = next_field(&cursor);
        if (!a || !bb_controller_select((uint8_t)atoi(a))) send_err(id, "controller"); else send_ok(id, "selected");
        return;
    }
    if (!strcmp(cmd, "CAPTURE_START")) {
        char* mode = next_field(&cursor);
        bb_capture_mode_t capture = mode && !strcmp(mode, "TESTER") ? BB_CAPTURE_TESTER : BB_CAPTURE_ONCE;
        if (!bb_capture_start(capture)) {
            send_err(id, "capture");
        } else {
            bb_gamepad_report_t neutral = {0};
            bb_usb_submit(&neutral);
            send_ok(id, capture == BB_CAPTURE_TESTER ? "tester" : "once");
        }
        return;
    }
    if (!strcmp(cmd, "CAPTURE_STOP")) {
        bb_capture_stop();
        bb_capture_clear_result();
        send_ok(id, "stopped");
        return;
    }
    if (!strcmp(cmd, "CAPTURE_STATUS")) {
        bb_runtime_state_t state;
        bb_state_get(&state);
        char out[768];
        snprintf(out, sizeof(out), "{\"mode\":%u,\"ready\":%s,\"button\":%u,\"buttons\":%lu,\"dpad\":%u,\"x\":%d,\"y\":%d,\"rx\":%d,\"ry\":%d,\"lt\":%u,\"rt\":%u,\"battery_supported\":%s,\"battery_percent\":%u,\"battery_state\":%u,\"rumble_supported\":%s,\"output\":{\"buttons\":%u,\"hat\":%u,\"x\":%d,\"y\":%d,\"rx\":%d,\"ry\":%d,\"lt\":%u,\"rt\":%u}}", state.capture_mode, state.capture_ready ? "true" : "false", state.captured_button, (unsigned long)state.raw_buttons, state.raw_dpad, state.raw_x, state.raw_y, state.raw_rx, state.raw_ry, state.raw_lt, state.raw_rt, state.battery_supported ? "true" : "false", state.battery_percent, state.battery_state, state.rumble_supported ? "true" : "false", state.report.buttons, state.report.hat, state.report.x, state.report.y, state.report.rx, state.report.ry, state.report.lt, state.report.rt);
        send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "CAPTURE_CLEAR")) {
        bb_capture_clear_result();
        send_ok(id, "cleared");
        return;
    }
    if (!strcmp(cmd, "RUMBLE_GAIN")) {
        char* value = next_field(&cursor);
        if (value) bb_bt_host_set_ds3_big_gain((uint16_t)strtoul(value, NULL, 10));
        char out[32];
        snprintf(out, sizeof(out), "{\"ds3_big_gain\":%u}", bb_bt_host_ds3_big_gain());
        send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "CONTROLLER_RUMBLE")) {
        char* strength = next_field(&cursor);
        char* duration = next_field(&cursor);
        if (!strength || !duration || !bb_bt_host_rumble_test((uint8_t)atoi(strength), (uint16_t)atoi(duration))) send_err(id, "rumble_unsupported"); else send_ok(id, "started");
        return;
    }
    if (!strcmp(cmd, "PROFILES")) {
        send_profiles(id);
        return;
    }
    if (!strcmp(cmd, "PROFILE_GET")) {
        char* a = next_field(&cursor);
        if (!a) send_err(id, "profile"); else send_profile(id, (uint8_t)atoi(a));
        return;
    }
    if (!strcmp(cmd, "PROFILE_DUPLICATE")) {
        char* a = next_field(&cursor);
        const char* name = cursor && cursor[0] ? cursor : "Copy";
        uint8_t index = 0;
        if (!a || !bb_profile_duplicate((uint8_t)atoi(a), name, &index)) send_err(id, "profile_limit");
        else {
            char out[48];
            snprintf(out, sizeof(out), "{\"index\":%u}", index);
            send_ok(id, out);
        }
        return;
    }
    if (!strcmp(cmd, "PROFILE_CREATE")) {
        uint8_t index = 0;
        const char* name = cursor && cursor[0] ? cursor : "Profile";
        if (!bb_profile_create(name, &index)) send_err(id, "profile_limit");
        else {
            char out[48];
            snprintf(out, sizeof(out), "{\"index\":%u}", index);
            send_ok(id, out);
        }
        return;
    }
    if (!strcmp(cmd, "PROFILE_SELECT")) {
        char* a = next_field(&cursor);
        if (!a) { send_err(id, "profile"); return; }
        uint16_t old_identity = bb_current_mister_identity();
        if (!bb_profile_select((uint8_t)atoi(a))) send_err(id, "profile");
        else {
            if (bb_output_mode() == BB_OUTPUT_MISTER && old_identity != bb_current_mister_identity()) bb_usb_request_reenumeration();
            bb_led_signal_profile_changed();
            send_ok(id, "selected");
        }
        return;
    }
    if (!strcmp(cmd, "PROFILE_DELETE")) {
        char* a = next_field(&cursor);
        if (!a || !bb_profile_delete((uint8_t)atoi(a))) send_err(id, "profile"); else send_ok(id, "deleted");
        return;
    }
    if (!strcmp(cmd, "CONTROLLER_RENAME")) {
        char* index = next_field(&cursor);
        if (!index || !bb_controller_rename((uint8_t)atoi(index), cursor ? cursor : "")) send_err(id, "controller_name");
        else send_ok(id, "renamed");
        return;
    }
    if (!strcmp(cmd, "PROFILE_RENAME")) {
        char* a = next_field(&cursor);
        const char* name = cursor;
        if (!a || !name || !bb_profile_rename((uint8_t)atoi(a), name)) send_err(id, "profile"); else send_ok(id, "renamed");
        return;
    }
    if (!strcmp(cmd, "PROFILE_MAP")) {
        char* a = next_field(&cursor);
        char* b = next_field(&cursor);
        char* c = next_field(&cursor);
        if (!a || !b || !c || !bb_profile_set_mapping((uint8_t)atoi(a), (uint8_t)atoi(b), (uint8_t)atoi(c))) send_err(id, "mapping"); else send_ok(id, "mapped");
        return;
    }
    if (!strcmp(cmd, "PROFILE_TUNE")) {
        char* pidx = next_field(&cursor);
        char* ix = next_field(&cursor);
        char* iy = next_field(&cursor);
        char* irx = next_field(&cursor);
        char* iry = next_field(&cursor);
        char* dzl = next_field(&cursor);
        char* dzr = next_field(&cursor);
        char* dzt = next_field(&cursor);
        char* rate = next_field(&cursor);
        char* mask = next_field(&cursor);
        if (!pidx || !ix || !iy || !irx || !iry || !dzl || !dzr || !dzt || !rate || !mask || !bb_profile_set_tuning((uint8_t)atoi(pidx), (uint8_t)atoi(ix), (uint8_t)atoi(iy), (uint8_t)atoi(irx), (uint8_t)atoi(iry), (uint8_t)atoi(dzl), (uint8_t)atoi(dzr), (uint8_t)atoi(dzt), (uint8_t)atoi(rate), (uint16_t)strtoul(mask, NULL, 10))) send_err(id, "tuning"); else send_ok(id, "updated");
        return;
    }
    if (!strcmp(cmd, "PROFILE_MACRO")) {
        char* pidx = next_field(&cursor);
        char* midx = next_field(&cursor);
        char* enabled = next_field(&cursor);
        char* name = next_field(&cursor);
        char* outputs = next_field(&cursor);
        if (!pidx || !midx || !enabled || !name || !outputs || !bb_profile_set_macro((uint8_t)atoi(pidx), (uint8_t)atoi(midx), (uint8_t)atoi(enabled), name, (uint16_t)strtoul(outputs, NULL, 10))) send_err(id, "macro"); else send_ok(id, "updated");
        return;
    }
    if (!strcmp(cmd, "PROFILE_TURBO_MODIFIER")) {
        char* pidx = next_field(&cursor);
        char* modifier = next_field(&cursor);
        if (!pidx || !modifier || !bb_profile_set_turbo_modifier((uint8_t)atoi(pidx), (uint8_t)atoi(modifier))) send_err(id, "turbo_modifier"); else send_ok(id, "updated");
        return;
    }
    if (!strcmp(cmd, "PROFILE_TURBO_CONTROL")) {
        char* pidx = next_field(&cursor);
        char* enabled = next_field(&cursor);
        char* mode = next_field(&cursor);
        char* button = next_field(&cursor);
        if (!pidx || !enabled || !mode || !button || !bb_profile_set_turbo_control((uint8_t)atoi(pidx), (uint8_t)atoi(enabled), (uint8_t)atoi(mode), (uint8_t)atoi(button))) send_err(id, "turbo_control"); else send_ok(id, "updated");
        return;
    }
    if (!strcmp(cmd, "PROFILE_MAPPING_SEPARATE")) {
        char* a = next_field(&cursor);
        if (!a) { send_err(id, "profile"); return; }
        uint16_t old_identity = bb_current_mister_identity();
        if (!bb_profile_set_separate_mapping((uint8_t)atoi(a))) send_err(id, "profile");
        else {
            if (bb_output_mode() == BB_OUTPUT_MISTER && old_identity != bb_current_mister_identity()) bb_usb_request_reenumeration();
            send_ok(id, "updated");
        }
        return;
    }
    if (!strcmp(cmd, "PROFILE_MAPPING_SHARE")) {
        char* a = next_field(&cursor);
        char* b = next_field(&cursor);
        if (!a || !b) { send_err(id, "profile"); return; }
        uint16_t old_identity = bb_current_mister_identity();
        if (!bb_profile_share_mapping((uint8_t)atoi(a), (uint8_t)atoi(b))) send_err(id, "profile");
        else {
            if (bb_output_mode() == BB_OUTPUT_MISTER && old_identity != bb_current_mister_identity()) bb_usb_request_reenumeration();
            send_ok(id, "updated");
        }
        return;
    }
    if (!strcmp(cmd, "PROFILE_UNIQUE")) {
        char* a = next_field(&cursor);
        char* b = next_field(&cursor);
        if (!a || !b) { send_err(id, "profile"); return; }
        uint16_t old_identity = bb_current_mister_identity();
        bool ok = atoi(b) != 0 ? bb_profile_set_separate_mapping((uint8_t)atoi(a)) : bb_profile_share_mapping((uint8_t)atoi(a), 0);
        if (!ok) send_err(id, "profile");
        else {
            if (bb_output_mode() == BB_OUTPUT_MISTER && old_identity != bb_current_mister_identity()) bb_usb_request_reenumeration();
            send_ok(id, "updated");
        }
        return;
    }
    if (!strcmp(cmd, "CONTROLLER_MODEL_GET") || !strcmp(cmd, "CONTROLLER_MODEL_SET")) {
        uint32_t index, controller_id, model;
        uint8_t previous_model = 0;
        bool disconnect_requested = false;
        if(!parse_unsigned(next_field(&cursor),BB_MAX_CONTROLLERS-1,&index)) {send_err(id,"controller_index");return;}
        if(!strcmp(cmd,"CONTROLLER_MODEL_SET")) {
            if(!parse_unsigned(next_field(&cursor),UINT32_MAX,&controller_id) ||
               !parse_unsigned(next_field(&cursor),BB_CONTROLLER_MODEL_BRAWLER64,&model) || cursor ||
               !bb_controller_model_get((uint8_t)index,NULL,&previous_model,NULL) ||
               !bb_controller_model_set((uint8_t)index,controller_id,(uint8_t)model)) {send_err(id,"controller_model");return;}
            if (previous_model != model) disconnect_requested = bb_bt_host_disconnect_controller((uint8_t)index,controller_id);
        } else if(cursor) {send_err(id,"controller_model");return;}
        send_controller_model(id,(uint8_t)index,disconnect_requested);return;
    }
    if (!strcmp(cmd, "CONTROLLER_OUTPUT_GET") || !strcmp(cmd,"CONTROLLER_OUTPUT_SET")) {
        uint32_t index, controller_id, mode;
        if(!parse_unsigned(next_field(&cursor),BB_MAX_CONTROLLERS-1,&index)) {send_err(id,"controller_index");return;}
        if(!strcmp(cmd,"CONTROLLER_OUTPUT_SET")) {
            if(!parse_unsigned(next_field(&cursor),UINT32_MAX,&controller_id) ||
               !parse_unsigned(next_field(&cursor),BB_OUTPUT_LAST,&mode) || cursor ||
               !bb_controller_output_set((uint8_t)index,controller_id,(uint8_t)mode)) {send_err(id,"controller_output");return;}
        } else if(cursor) {send_err(id,"controller_output");return;}
        send_controller_output(id,(uint8_t)index);return;
    }
    if (!strcmp(cmd,"OUTPUT_MODES")) {
        char out[1536];
        size_t pos=(size_t)snprintf(out,sizeof(out),"{\"modes\":[");
        for(uint8_t mode=BB_OUTPUT_MISTER;mode<=BB_OUTPUT_LAST;++mode) {
            bool limited=mode==BB_OUTPUT_X360||mode==BB_OUTPUT_XBOX360||mode==BB_OUTPUT_PS3;
            pos+=(size_t)snprintf(out+pos,sizeof(out)-pos,"%s{\"mode\":%u,\"name\":\"%s\",\"usb_management_may_be_unavailable\":%s}",
                mode>BB_OUTPUT_MISTER?",":"",mode,bb_output_mode_name((bb_output_mode_t)mode),limited?"true":"false");
        }
        snprintf(out+pos,sizeof(out)-pos,"],\"override_default\":0,\"recovery_hold_ms\":5000}");send_ok(id,out);return;
    }
    if (!strcmp(cmd, "OUTPUT_GET")) {
        char out[96];
        bb_output_mode_t mode = bb_output_mode();
        snprintf(out, sizeof(out), "{\"mode\":%u,\"name\":\"%s\"}", (unsigned)mode, bb_output_mode_name(mode));
        send_ok(id, out);
        return;
    }
    if (!strcmp(cmd, "OUTPUT_SET")) {
        char* a = next_field(&cursor);
        bb_output_mode_t old_mode = bb_output_mode();
        uint32_t mode;
        if (!parse_unsigned(a,BB_OUTPUT_LAST,&mode) || cursor || !bb_output_mode_set((bb_output_mode_t)mode)) send_err(id, "output_mode");
        else {
            if (old_mode != bb_output_mode()) bb_usb_request_reenumeration();
            send_ok(id, "updated");
        }
        return;
    }
    if (!strcmp(cmd, "CONFIG_EXPORT")) {
        send_export(id);
        return;
    }
    if (!strcmp(cmd, "CONFIG_IMPORT_BEGIN")) {
        char* schema = next_field(&cursor);
        char* size = next_field(&cursor);
        char* checksum = next_field(&cursor);
        int schema_value = schema ? atoi(schema) : 0;
        if (!schema || !size || !checksum || ((schema_value == BB_CONFIG_SCHEMA && (size_t)strtoul(size, NULL, 10) != sizeof(bb_config_t)) || ((schema_value == 8 || schema_value == 9) && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_LEGACY_SIZE) || (schema_value == 10 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V10_SIZE) || (schema_value == 11 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V11_SIZE) || (schema_value == 12 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V12_SIZE) || (schema_value == 16 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V16_SIZE) || (schema_value == 15 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V15_SIZE) || (schema_value == 14 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V14_SIZE) || (schema_value == 13 && (size_t)strtoul(size, NULL, 10) != BB_CONFIG_V13_SIZE) || (schema_value != BB_CONFIG_SCHEMA && schema_value != 16 && schema_value != 15 && schema_value != 14 && schema_value != 13 && schema_value != 8 && schema_value != 9 && schema_value != 10 && schema_value != 11 && schema_value != 12))) {
            import_active = false;
            send_err(id, "config_header");
            return;
        }
        memset(&import_cfg, 0, sizeof(import_cfg));
        import_received = 0;
        import_size = (size_t)strtoul(size, NULL, 10);
        import_schema = (uint32_t)schema_value;
        import_checksum = (uint32_t)strtoul(checksum, NULL, 10);
        import_active = true;
        send_ok(id, "ready");
        return;
    }
    if (!strcmp(cmd, "CONFIG_IMPORT_CHUNK")) {
        char* off = next_field(&cursor);
        const char* hex = cursor;
        if (!import_active || !off || !hex) { send_err(id, "config_chunk"); return; }
        size_t offset = (size_t)strtoul(off, NULL, 10);
        uint8_t chunk[BB_IMPORT_CHUNK_MAX];
        size_t count = 0;
        if (offset != import_received || !decode_hex(hex, chunk, sizeof(chunk), &count) || offset + count > import_size) {
            import_active = false;
            send_err(id, "config_chunk");
            return;
        }
        memcpy(import_bytes + offset, chunk, count);
        import_received += count;
        send_ok(id, "chunk");
        return;
    }
    if (!strcmp(cmd, "CONFIG_IMPORT_COMMIT")) {
        uint32_t hash = 2166136261u;
        for (size_t i = 0; i < import_received; ++i) { hash ^= import_bytes[i]; hash *= 16777619u; }
        if (!import_active || import_received != import_size || hash != import_checksum || import_cfg.schema != import_schema || !bb_config_import(&import_cfg, bb_config_checksum(&import_cfg))) {
            import_active = false;
            send_err(id, "config_import");
            return;
        }
        import_active = false;
        bb_usb_request_reenumeration();
        send_ok(id, "imported");
        return;
    }
    if (!strcmp(cmd, "CONFIG_RESET")) {
        if (!bb_config_reset()) send_err(id, "config_reset");
        else {
            bb_usb_request_reenumeration();
            send_ok(id, "reset");
        }
        return;
    }
    if (!strcmp(cmd, "REBOOT_BOOTSEL")) {
        send_ok(id, "rebooting");
        tud_cdc_write_flush();
        reset_usb_boot(0, 0);
        return;
    }
    send_err(id, "unknown_command");
}

void bb_cdc_poll(void) {
    if (adapter_rename_reenumeration_pending && (int32_t)(to_ms_since_boot(get_absolute_time()) - adapter_rename_reenumeration_at) >= 0) {
        adapter_rename_reenumeration_pending = false;
        bb_usb_request_reenumeration();
    }
    while (tud_cdc_available()) {
        char c;
        if (tud_cdc_read(&c, 1) != 1) break;
        if (c == '\r') continue;
        if (c == '\n') {
            line[used] = 0;
            if (used) handle_command(line);
            bb_usb_service_pending();
            used = 0;
        } else if (used + 1 < sizeof(line)) {
            line[used++] = c;
        } else {
            used = 0;
        }
    }
    if (bb_ble_mgmt_take_command(ble_line, sizeof(ble_line))) {
        reply_over_ble = true;
        handle_command(ble_line);
        reply_over_ble = false;
        bb_usb_service_pending();
    }
}
