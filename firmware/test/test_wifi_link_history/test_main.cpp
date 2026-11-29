#include <unity.h>
#include <string>
#include "config_loader.h"
#include "wifi_link_history.h"

using wifi_link::History;
using wifi_link::Kind;
void setUp() {}
void tearDown() {}

static void test_public_config_leaves_station_power_policy_alone() {
    TEST_ASSERT_EQUAL_INT(0, STACKCHAN_WIFI_DISABLE_POWER_SAVE);
}

static void test_empty_observer_does_not_report_link_state() {
    History h;
    JsonDocument doc;
    doc["playing"] = false;
    h.manualAttempts.push(5012);
    h.appendTo(doc);
    TEST_ASSERT_FALSE(doc["wifi_link"]["observer_registered"].as<bool>());
    TEST_ASSERT_EQUAL_UINT(0, doc["wifi_link"]["events"].size());
    TEST_ASSERT_EQUAL_UINT32(5012, doc["wifi_link"]["manual_reconnect_ms"][0].as<uint32_t>());
    TEST_ASSERT_EQUAL_UINT(3, doc["wifi_link"].size());
    h.observerRegistered = true;
    h.appendTo(doc);
    TEST_ASSERT_TRUE(doc["wifi_link"]["observer_registered"].as<bool>());
    TEST_ASSERT_EQUAL_UINT(0, doc["wifi_link"]["events"].size());
    TEST_ASSERT_EQUAL_UINT(1, doc["wifi_link"]["manual_reconnect_ms"].size());
    TEST_ASSERT_TRUE(doc["playing"].is<bool>());
}

static void test_distinct_ip_and_station_events_with_raw_reason_only_on_disconnect() {
    History h;
    h.observerRegistered = true;
    h.events.push({100, Kind::Associated, 0});
    h.events.push({200, Kind::GotIP, 0});
    h.events.push({300, Kind::LostIP, 0});
    h.events.push({300, Kind::Disconnected, 203});
    h.events.push({400, Kind::Disconnected, 0});
    JsonDocument doc;
    h.appendTo(doc);
    std::string json;
    serializeJson(doc, json);
    TEST_ASSERT_EQUAL_STRING(
        "{\"wifi_link\":{\"observer_registered\":true,\"events\":["
        "{\"ms\":100,\"event\":\"associated\"},{\"ms\":200,\"event\":\"got_ip\"},"
        "{\"ms\":300,\"event\":\"lost_ip\"},{\"ms\":300,\"event\":\"disconnected\",\"reason\":203},"
        "{\"ms\":400,\"event\":\"disconnected\",\"reason\":0}],\"manual_reconnect_ms\":[]}}",
        json.c_str());
}

static void test_retries_do_not_evict_events_and_uptime_wrap_does_not_reorder() {
    History h;
    for (uint32_t i = 0; i < 10; ++i) h.events.push({UINT32_MAX - 5 + i, Kind::Associated, 0});
    for (uint32_t i = 0; i < 100; ++i) h.manualAttempts.push(i);
    const History snapshot = h;
    h.events.push({4, Kind::GotIP, 0});
    JsonDocument doc;
    snapshot.appendTo(doc);
    auto events = doc["wifi_link"]["events"].as<JsonArray>();
    TEST_ASSERT_EQUAL_UINT(8, events.size());
    for (uint32_t i = 0; i < 8; ++i) {
        TEST_ASSERT_EQUAL_UINT32(UINT32_MAX - 3 + i, events[i]["ms"].as<uint32_t>());
    }
    auto attempts = doc["wifi_link"]["manual_reconnect_ms"].as<JsonArray>();
    TEST_ASSERT_EQUAL_UINT(4, attempts.size());
    for (uint32_t i = 0; i < 4; ++i) TEST_ASSERT_EQUAL_UINT32(96 + i, attempts[i].as<uint32_t>());
}

static void test_full_worst_width_fragment_is_small_and_reread_is_identical() {
    History h;
    for (int i = 0; i < 8; ++i) h.events.push({UINT32_MAX, Kind::Disconnected, UINT8_MAX});
    for (int i = 0; i < 4; ++i) h.manualAttempts.push(UINT32_MAX);
    JsonDocument doc;
    h.appendTo(doc);
    std::string before, after;
    serializeJson(doc, before);
    TEST_ASSERT_LESS_THAN_UINT(640, before.size());
    h.appendTo(doc);
    serializeJson(doc, after);
    TEST_ASSERT_EQUAL_STRING(before.c_str(), after.c_str());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_public_config_leaves_station_power_policy_alone);
    RUN_TEST(test_empty_observer_does_not_report_link_state);
    RUN_TEST(test_distinct_ip_and_station_events_with_raw_reason_only_on_disconnect);
    RUN_TEST(test_retries_do_not_evict_events_and_uptime_wrap_does_not_reorder);
    RUN_TEST(test_full_worst_width_fragment_is_small_and_reread_is_identical);
    return UNITY_END();
}
