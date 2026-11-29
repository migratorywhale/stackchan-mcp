#include <unity.h>
#include <limits>
#include <string>
#include "power_status_json.h"

using namespace power_diagnostics;
void setUp() {}
void tearDown() {}

static void test_voltage_and_bsp_current_units() {
    JsonDocument doc;
    writePowerStatus(doc, false, [] { return Readings{4.05f, -0.08f}; });
    TEST_ASSERT_TRUE(doc["battery_voltage_available"].as<bool>());
    TEST_ASSERT_FLOAT_WITHIN(0.0001, 4.05, doc["battery_voltage_v"].as<float>());
    TEST_ASSERT_FLOAT_WITHIN(0.0001, -0.08, doc["battery_current_a"].as<float>());
    TEST_ASSERT_EQUAL_STRING("into_battery", doc["battery_current_direction"]);
    TEST_ASSERT_EQUAL_STRING("stackchan_bsp_ina226", doc["battery_source"]);
    TEST_ASSERT_TRUE(doc["battery_level_percent"].isNull());
    TEST_ASSERT_TRUE(doc["battery_charging"].isNull());
    std::string json;
    serializeJson(doc, json);
    TEST_ASSERT_LESS_THAN_UINT(1024, json.size());
}

static void test_positive_and_zero_current_do_not_invent_charger_state() {
    JsonDocument doc;
    writePowerStatus(doc, false, [] { return Readings{4.0f, 0.2f}; });
    TEST_ASSERT_EQUAL_STRING("out_of_battery", doc["battery_current_direction"]);
    TEST_ASSERT_TRUE(doc["battery_charging"].isNull());
    writePowerStatus(doc, false, [] { return Readings{4.0f, 0.0f}; });
    TEST_ASSERT_EQUAL_STRING("zero_or_unavailable", doc["battery_current_direction"]);
    TEST_ASSERT_TRUE(doc["battery_charging"].isNull());
}

static void test_invalid_voltage_never_becomes_empty_battery() {
    for (float voltage : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity()}) {
        JsonDocument doc;
        writePowerStatus(doc, false, [voltage] { return Readings{voltage, -0.1f}; });
        TEST_ASSERT_FALSE(doc["battery_voltage_available"].as<bool>());
        TEST_ASSERT_TRUE(doc["battery_voltage_v"].isNull());
        TEST_ASSERT_TRUE(doc["battery_current_a"].isNull());
        TEST_ASSERT_TRUE(doc["battery_level_percent"].isNull());
        TEST_ASSERT_TRUE(doc["battery_charging"].isNull());
        TEST_ASSERT_EQUAL_STRING("no_valid_voltage", doc["battery_status_reason"]);
    }
}

static void test_invalid_current_is_unknown() {
    JsonDocument doc;
    writePowerStatus(doc, false, [] {
        return Readings{4.0f, std::numeric_limits<float>::quiet_NaN()};
    });
    TEST_ASSERT_TRUE(doc["battery_voltage_available"].as<bool>());
    TEST_ASSERT_TRUE(doc["battery_current_a"].isNull());
    TEST_ASSERT_EQUAL_STRING("unknown", doc["battery_current_direction"]);
}

static void test_camera_ownership_skips_hardware_and_clears_old_sample() {
    JsonDocument doc;
    writePowerStatus(doc, false, [] { return Readings{4.05f, -0.08f}; });
    int reads = 0;
    writePowerStatus(doc, true, [&reads] {
        ++reads;
        return Readings{4.0f, 0.1f};
    });
    TEST_ASSERT_EQUAL_INT(0, reads);
    TEST_ASSERT_FALSE(doc["battery_voltage_available"].as<bool>());
    TEST_ASSERT_TRUE(doc["battery_voltage_v"].isNull());
    TEST_ASSERT_TRUE(doc["battery_current_a"].isNull());
    TEST_ASSERT_EQUAL_STRING("camera_owns_i2c", doc["battery_status_reason"]);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_voltage_and_bsp_current_units);
    RUN_TEST(test_positive_and_zero_current_do_not_invent_charger_state);
    RUN_TEST(test_invalid_voltage_never_becomes_empty_battery);
    RUN_TEST(test_invalid_current_is_unknown);
    RUN_TEST(test_camera_ownership_skips_hardware_and_clears_old_sample);
    return UNITY_END();
}
