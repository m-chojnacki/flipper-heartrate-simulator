#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <furi_ble/profile_interface.h>

#define HR_SIM_VERSION      "0.3"
#define HR_MAX_RR_INTERVALS 2

typedef struct {
    uint8_t bpm;
    bool contact_supported;
    bool contact_detected;
    uint8_t rr_count;
    uint16_t rr[HR_MAX_RR_INTERVALS]; // 1/1024 s units, per the HRS spec
} HrMeasurement;

typedef enum {
    HrLinkAdvertising,
    HrLinkConnected,
    HrLinkSubscribed, // client enabled notifications on Heart Rate Measurement
} HrLinkState;

extern const FuriHalBleProfileTemplate* const ble_profile_hr;

void ble_profile_hr_notify(FuriHalBleProfileBase* profile, const HrMeasurement* measurement);

// Cheap to call often, only sends when the percentage changed
void ble_profile_hr_update_battery(FuriHalBleProfileBase* profile);

HrLinkState ble_profile_hr_get_link_state(FuriHalBleProfileBase* profile);
