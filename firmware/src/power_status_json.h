#pragma once

#include <ArduinoJson.h>
#include <cmath>

namespace power_diagnostics {

struct Readings {
    float voltageV;
    float currentA;
};

template <typename Read>
void writePowerStatus(JsonDocument& doc, bool cameraActive, Read read) {
    doc["battery_source"] = "stackchan_bsp_ina226";
    doc["battery_voltage_available"] = false;
    doc["battery_voltage_v"] = nullptr;
    doc["battery_current_a"] = nullptr;
    doc["battery_current_direction"] = "unknown";
    // The BSP exposes bus/shunt readings, not a fuel gauge or charger status.
    doc["battery_level_percent"] = nullptr;
    doc["battery_charging"] = nullptr;
    if (cameraActive) {
        doc["battery_status_reason"] = "camera_owns_i2c";
        return;
    }
    const Readings values = read();
    if (!std::isfinite(values.voltageV) || values.voltageV <= 0) {
        doc["battery_status_reason"] = "no_valid_voltage";
        return;
    }
    doc["battery_voltage_available"] = true;
    doc["battery_voltage_v"] = values.voltageV;
    doc["battery_status_reason"] = "bsp_reading";
    if (std::isfinite(values.currentA)) {
        doc["battery_current_a"] = values.currentA;
        doc["battery_current_direction"] = values.currentA < 0 ? "into_battery" :
            (values.currentA > 0 ? "out_of_battery" : "zero_or_unavailable");
    }
}

}  // namespace power_diagnostics
