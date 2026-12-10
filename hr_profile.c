#include "hr_profile.h"

#include <furi.h>
#include <furi_hal_power.h>
#include <furi_hal_version.h>
#include <furi_ble/gatt.h>
#include <furi_ble/event_dispatcher.h>
#include <ble/core/ble_defs.h>
#include <ble/core/ble_std.h>

#define TAG "HrProfile"

#define HR_SERVICE_UUID                0x180D
#define HR_MEASUREMENT_CHAR_UUID       0x2A37
#define BODY_SENSOR_LOCATION_CHAR_UUID 0x2A38
#define BATTERY_SERVICE_UUID           0x180F
#define BATTERY_LEVEL_CHAR_UUID        0x2A19
#define DEVICE_INFO_SERVICE_UUID       0x180A
#define MODEL_NUMBER_CHAR_UUID         0x2A24
#define FIRMWARE_REVISION_CHAR_UUID    0x2A26
#define MANUFACTURER_NAME_CHAR_UUID    0x2A29
#define APPEARANCE_HEART_RATE_BELT     0x0341
#define BODY_SENSOR_LOCATION_CHEST     0x01

#define HRM_FLAG_CONTACT_DETECTED  (1 << 1)
#define HRM_FLAG_CONTACT_SUPPORTED (1 << 2)
#define HRM_FLAG_RR_PRESENT        (1 << 4)

#define HRM_MAX_LEN (2 + 2 * HR_MAX_RR_INTERVALS)

#define MAX_CHARS_PER_SERVICE 3

// ST stack event layouts (tl.h, ble_types.h, ble_vs_codes.h). The app SDK ships the event
// codes but not these structs.
#define ACI_GATT_ATTRIBUTE_MODIFIED_VSEVT_CODE 0x0C01

typedef struct __attribute__((packed)) {
    uint8_t type;
    uint8_t data[];
} HciUartPacket;

typedef struct __attribute__((packed)) {
    uint8_t evt;
    uint8_t plen;
    uint8_t data[];
} HciEventPacket;

typedef struct __attribute__((packed)) {
    uint8_t subevent;
    uint8_t data[];
} HciLeMetaEvent;

typedef struct __attribute__((packed)) {
    uint16_t ecode;
    uint8_t data[];
} AciVendorEvent;

typedef struct __attribute__((packed)) {
    uint16_t connection_handle;
    uint16_t attr_handle;
    uint16_t offset;
    uint16_t data_length;
    uint8_t data[];
} AciAttributeModifiedEvent;

#define CCCD_NOTIFY_BIT 0x01

typedef struct {
    uint8_t data[HRM_MAX_LEN];
    uint16_t len;
} HrmPacket;

typedef struct {
    uint16_t uuid;
    const BleGattCharacteristicParams* chars;
    size_t char_count;
} ServiceDef;

typedef struct {
    const ServiceDef* def;
    uint16_t handle;
    bool ok;
    BleGattCharacteristicInstance chars[MAX_CHARS_PER_SERVICE];
} ServiceInstance;

typedef enum {
    SvcHeartRate,
    SvcBattery,
    SvcDeviceInfo,
    SvcCount,
} Svc;

typedef enum {
    HrCharMeasurement,
    HrCharBodySensorLocation,
    HrCharCount,
} HrChar;

typedef struct {
    FuriHalBleProfileBase base;
    ServiceInstance services[SvcCount];
    uint8_t battery_level;
    GapSvcEventHandler* event_handler;
    // Written from the BLE event thread, read from the app thread
    volatile bool connected;
    volatile bool hrm_subscribed;
} BleProfileHr;

// Called with no context at registration time to learn the max value length
static bool hrm_data_callback(const void* context, const uint8_t** data, uint16_t* data_len) {
    const HrmPacket* packet = context;
    if(!packet) {
        *data_len = HRM_MAX_LEN;
        if(data) *data = NULL;
        return false;
    }
    *data = packet->data;
    *data_len = packet->len;
    return false;
}

// The stock Flipper battery and device info services require an authenticated read,
// which makes iOS prompt for pairing. Real straps don't, so these are all open.
#define OPEN_CHAR(char_uuid, props, evt_mask)                                   \
    .uuid.Char_UUID_16 = (char_uuid), .uuid_type = UUID_TYPE_16, .char_properties = (props), \
    .security_permissions = ATTR_PERMISSION_NONE, .gatt_evt_mask = (evt_mask)

#define FIXED_STRING(str) \
    .data_prop_type = FlipperGattCharacteristicDataFixed, .data.fixed.ptr = (const uint8_t*)(str), \
    .data.fixed.length = sizeof(str) - 1, .is_variable = CHAR_VALUE_LEN_CONSTANT

static const uint8_t body_sensor_location = BODY_SENSOR_LOCATION_CHEST;
static const uint8_t battery_level_placeholder = 100;

static const BleGattCharacteristicParams hr_chars[HrCharCount] = {
    [HrCharMeasurement] =
        {
            .name = "Heart Rate Measurement",
            // Write events on so we hear about CCCD writes
            OPEN_CHAR(HR_MEASUREMENT_CHAR_UUID, CHAR_PROP_NOTIFY, GATT_NOTIFY_ATTRIBUTE_WRITE),
            .data_prop_type = FlipperGattCharacteristicDataCallback,
            .data.callback.fn = hrm_data_callback,
            .data.callback.context = NULL,
            .is_variable = CHAR_VALUE_LEN_VARIABLE,
        },
    [HrCharBodySensorLocation] =
        {
            .name = "Body Sensor Location",
            OPEN_CHAR(BODY_SENSOR_LOCATION_CHAR_UUID, CHAR_PROP_READ, GATT_DONT_NOTIFY_EVENTS),
            .data_prop_type = FlipperGattCharacteristicDataFixed,
            .data.fixed.ptr = &body_sensor_location,
            .data.fixed.length = 1,
            .is_variable = CHAR_VALUE_LEN_CONSTANT,
        },
};

static const BleGattCharacteristicParams battery_chars[] = {
    {
        .name = "Battery Level",
        OPEN_CHAR(BATTERY_LEVEL_CHAR_UUID, CHAR_PROP_READ | CHAR_PROP_NOTIFY, GATT_DONT_NOTIFY_EVENTS),
        .data_prop_type = FlipperGattCharacteristicDataFixed,
        .data.fixed.ptr = &battery_level_placeholder,
        .data.fixed.length = 1,
        .is_variable = CHAR_VALUE_LEN_CONSTANT,
    },
};

static const BleGattCharacteristicParams dev_info_chars[] = {
    {
        .name = "Manufacturer Name",
        OPEN_CHAR(MANUFACTURER_NAME_CHAR_UUID, CHAR_PROP_READ, GATT_DONT_NOTIFY_EVENTS),
        FIXED_STRING("Flipper Devices Inc."),
    },
    {
        .name = "Model Number",
        OPEN_CHAR(MODEL_NUMBER_CHAR_UUID, CHAR_PROP_READ, GATT_DONT_NOTIFY_EVENTS),
        FIXED_STRING("HR Sim"),
    },
    {
        .name = "Firmware Revision",
        OPEN_CHAR(FIRMWARE_REVISION_CHAR_UUID, CHAR_PROP_READ, GATT_DONT_NOTIFY_EVENTS),
        FIXED_STRING(HR_SIM_VERSION),
    },
};

static const ServiceDef service_defs[SvcCount] = {
    [SvcHeartRate] = {HR_SERVICE_UUID, hr_chars, COUNT_OF(hr_chars)},
    [SvcBattery] = {BATTERY_SERVICE_UUID, battery_chars, COUNT_OF(battery_chars)},
    [SvcDeviceInfo] = {DEVICE_INFO_SERVICE_UUID, dev_info_chars, COUNT_OF(dev_info_chars)},
};

static void service_start(ServiceInstance* svc, const ServiceDef* def) {
    furi_check(def->char_count <= MAX_CHARS_PER_SERVICE);
    svc->def = def;
    const Service_UUID_t uuid = {.Service_UUID_16 = def->uuid};
    // Declaration + 3 attributes (decl, value, CCCD) per characteristic is the worst case
    uint8_t max_attributes = 1 + 3 * def->char_count;
    svc->ok =
        ble_gatt_service_add(UUID_TYPE_16, &uuid, PRIMARY_SERVICE, max_attributes, &svc->handle);
    if(!svc->ok) {
        FURI_LOG_E(TAG, "Failed to add service %04X", def->uuid);
        return;
    }
    for(size_t i = 0; i < def->char_count; i++) {
        ble_gatt_characteristic_init(svc->handle, &def->chars[i], &svc->chars[i]);
        if(def->chars[i].data_prop_type == FlipperGattCharacteristicDataFixed) {
            ble_gatt_characteristic_update(svc->handle, &svc->chars[i], NULL);
        }
    }
}

static void service_stop(ServiceInstance* svc) {
    if(!svc->ok) return;
    for(size_t i = 0; i < svc->def->char_count; i++) {
        ble_gatt_characteristic_delete(svc->handle, &svc->chars[i]);
    }
    ble_gatt_service_delete(svc->handle);
}

// Firmware's own "Connected" status only fires after pairing, so watch the raw events instead.
// Everything except our CCCD write is passed on untouched, GAP still needs those events.
static BleEventAckStatus hr_profile_event_handler(void* event, void* context) {
    BleProfileHr* profile = context;
    const HciEventPacket* packet = (const HciEventPacket*)((const HciUartPacket*)event)->data;

    switch(packet->evt) {
    case HCI_LE_META_EVT_CODE: {
        const HciLeMetaEvent* meta = (const HciLeMetaEvent*)packet->data;
        bool is_connect = meta->subevent == HCI_LE_CONNECTION_COMPLETE_SUBEVT_CODE ||
                          meta->subevent == HCI_LE_ENHANCED_CONNECTION_COMPLETE_SUBEVT_CODE;
        if(is_connect && meta->data[0] == 0) {
            profile->connected = true;
            profile->hrm_subscribed = false;
        }
        break;
    }
    case HCI_DISCONNECTION_COMPLETE_EVT_CODE:
        profile->connected = false;
        profile->hrm_subscribed = false;
        break;
    case HCI_VENDOR_SPECIFIC_DEBUG_EVT_CODE: {
        const AciVendorEvent* vendor = (const AciVendorEvent*)packet->data;
        if(vendor->ecode != ACI_GATT_ATTRIBUTE_MODIFIED_VSEVT_CODE) break;
        const AciAttributeModifiedEvent* modified = (const AciAttributeModifiedEvent*)vendor->data;
        const ServiceInstance* svc = &profile->services[SvcHeartRate];
        // Characteristic handle is the declaration; value is +1, CCCD is +2
        if(svc->ok && modified->attr_handle == svc->chars[HrCharMeasurement].handle + 2 &&
           modified->data_length >= 1) {
            profile->hrm_subscribed = modified->data[0] & CCCD_NOTIFY_BIT;
            return BleEventAckFlowEnable;
        }
        break;
    }
    default:
        break;
    }
    return BleEventNotAck;
}

static FuriHalBleProfileBase* hr_profile_start(FuriHalBleProfileParams params) {
    UNUSED(params);
    BleProfileHr* profile = malloc(sizeof(BleProfileHr));
    profile->base.config = ble_profile_hr;
    profile->battery_level = UINT8_MAX; // forces the first update
    for(size_t i = 0; i < SvcCount; i++) {
        service_start(&profile->services[i], &service_defs[i]);
    }
    ble_profile_hr_update_battery(&profile->base);
    profile->event_handler =
        ble_event_dispatcher_register_svc_handler(hr_profile_event_handler, profile);
    return &profile->base;
}

static void hr_profile_stop(FuriHalBleProfileBase* base) {
    furi_check(base);
    furi_check(base->config == ble_profile_hr);
    BleProfileHr* profile = (BleProfileHr*)base;
    ble_event_dispatcher_unregister_svc_handler(profile->event_handler);
    for(size_t i = 0; i < SvcCount; i++) {
        service_stop(&profile->services[i]);
    }
    free(profile);
}

static const GapConfig hr_gap_template = {
    .adv_service =
        {
            .UUID_Type = UUID_TYPE_16,
            .Service_UUID_16 = HR_SERVICE_UUID,
        },
    .appearance_char = APPEARANCE_HEART_RATE_BELT,
    // Real straps connect without pairing, so the app under test should too
    .bonding_mode = false,
    .pairing_method = GapPairingNone,
    .conn_param =
        {
            .conn_int_min = 0x18, // 30 ms
            .conn_int_max = 0x24, // 45 ms
            .slave_latency = 0,
            .supervisor_timeout = 0,
        },
};

static void hr_profile_get_gap_config(GapConfig* config, FuriHalBleProfileParams params) {
    UNUSED(params);
    furi_check(config);
    memcpy(config, &hr_gap_template, sizeof(GapConfig));

    // Own address, so iOS doesn't reuse its GATT cache of Flipper's default serial profile
    memcpy(config->mac_address, furi_hal_version_get_ble_mac(), sizeof(config->mac_address));
    config->mac_address[2] ^= 0x48;

    const char* name = furi_hal_version_get_name_ptr();
    config->adv_name[0] = AD_TYPE_COMPLETE_LOCAL_NAME;
    snprintf(
        config->adv_name + 1, sizeof(config->adv_name) - 1, "HR %s", name ? name : "Flipper");
}

static const FuriHalBleProfileTemplate hr_profile_template = {
    .start = hr_profile_start,
    .stop = hr_profile_stop,
    .get_gap_config = hr_profile_get_gap_config,
};

const FuriHalBleProfileTemplate* const ble_profile_hr = &hr_profile_template;

static BleProfileHr* profile_cast(FuriHalBleProfileBase* base) {
    furi_check(base);
    furi_check(base->config == ble_profile_hr);
    return (BleProfileHr*)base;
}

void ble_profile_hr_notify(FuriHalBleProfileBase* base, const HrMeasurement* measurement) {
    BleProfileHr* profile = profile_cast(base);
    furi_check(measurement);
    ServiceInstance* svc = &profile->services[SvcHeartRate];
    if(!svc->ok) return;

    HrmPacket packet = {0};
    uint8_t flags = 0;
    if(measurement->contact_supported) {
        flags |= HRM_FLAG_CONTACT_SUPPORTED;
        if(measurement->contact_detected) flags |= HRM_FLAG_CONTACT_DETECTED;
    }
    uint8_t rr_count = MIN(measurement->rr_count, HR_MAX_RR_INTERVALS);
    if(rr_count) flags |= HRM_FLAG_RR_PRESENT;

    packet.data[packet.len++] = flags;
    packet.data[packet.len++] = measurement->bpm;
    for(uint8_t i = 0; i < rr_count; i++) {
        packet.data[packet.len++] = measurement->rr[i] & 0xFF;
        packet.data[packet.len++] = measurement->rr[i] >> 8;
    }

    // Note: the return value of this is inverted in firmware (true on failure), so it's ignored
    ble_gatt_characteristic_update(svc->handle, &svc->chars[HrCharMeasurement], &packet);
}

void ble_profile_hr_update_battery(FuriHalBleProfileBase* base) {
    BleProfileHr* profile = profile_cast(base);
    ServiceInstance* svc = &profile->services[SvcBattery];
    if(!svc->ok) return;

    uint8_t level = furi_hal_power_get_pct();
    if(level == profile->battery_level) return;
    profile->battery_level = level;
    ble_gatt_characteristic_update(svc->handle, &svc->chars[0], &level);
}

HrLinkState ble_profile_hr_get_link_state(FuriHalBleProfileBase* base) {
    BleProfileHr* profile = profile_cast(base);
    if(!profile->connected) return HrLinkAdvertising;
    return profile->hrm_subscribed ? HrLinkSubscribed : HrLinkConnected;
}
