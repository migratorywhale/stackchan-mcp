#include <unity.h>
#include <string>
#include "playback_diagnostics_json.h"

using namespace playback_diagnostics;
void setUp() {}
void tearDown() {}

static void test_sequence_validation() {
    uint64_t sequence = 0;
    TEST_ASSERT_TRUE(parseSequence("18446744073709551615", sequence));
    TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, sequence);
    for (const char* invalid : {"", "0", "-1", "+1", " 1", "1x", "18446744073709551616"})
        TEST_ASSERT_FALSE(parseSequence(invalid, sequence));
}

static void test_json_bounds_and_raw_validity() {
    Snapshot snapshot;
    snapshot.found = true;
    snapshot.bootMarker = {true, UINT64_MAX};
    snapshot.count = kRecordCapacity;
    snapshot.latestSequence = UINT64_MAX;
    snapshot.oldestSequence = UINT64_MAX - kRecordCapacity + 1;
    auto& r = snapshot.record;
    r.sequence = UINT64_MAX;
    r.kind = Kind::Wav;
    strcpy(r.correlationId, "tts_12345678901234567890_0123456789ab4def8123456789abcdef.wav");
    r.expectedPcmBytes = r.sampleRate = r.expectedDurationMs = UINT32_MAX;
    r.crcBefore = {true, 0xcbf43926};
    r.sampleCount = kSampleCapacity;
    for (auto& sample : r.samples) {
        sample.elapsedMs = sample.readDurationUs = UINT32_MAX;
        auto& values = sample.readings;
        values.sysst = values.sysint = values.vdd = values.pvdd = values.temperature = {true, UINT16_MAX};
        values.tx.txConf = values.tx.txConf1 = values.tx.txClkmConf =
            values.tx.txClkmDivConf = values.tx.txTdmCtrl = {true, UINT32_MAX};
    }
    JsonDocument doc;
    writeDiagnostics(doc, snapshot);
    TEST_ASSERT_FALSE(doc.overflowed());
    TEST_ASSERT_EQUAL_STRING(r.correlationId, doc["record"]["correlation_id"]);
    std::string body;
    serializeJson(doc, body);
    TEST_ASSERT_LESS_THAN_UINT(8192 - 256, body.size());  // Leave room for relay envelope.
    TEST_ASSERT_EQUAL_STRING("cbf43926", doc["record"]["crc_before"]["value"]);
    TEST_ASSERT_TRUE(doc["record"]["crc_after"]["value"].isNull());
    TEST_ASSERT_FALSE(doc["record"]["crc_after"]["valid"].as<bool>());
    TEST_ASSERT_TRUE(doc["record"]["finished_ms"].isNull());
}

static void test_empty_snapshot_is_explicit() {
    Snapshot snapshot;
    JsonDocument doc;
    writeDiagnostics(doc, snapshot);
    TEST_ASSERT_FALSE(doc["found"].as<bool>());
    TEST_ASSERT_TRUE(doc["record"].isNull());
    TEST_ASSERT_TRUE(doc["boot_id"].isNull());
}

static void test_non_generated_correlation_never_reaches_json() {
    for (Kind kind : {Kind::Pcm, Kind::Wav}) {
        for (const char* text : {"custom-session", "secret.wav", "0123456789abcdef0123456789abcdef",
                  "0123456789ab4defc123456789abcdef", "0123456789ab4def8123456789abcdeF",
                  "0123456789ab4def8123456789abcdef-extra",
                  "tts__0123456789ab4def8123456789abcdef.wav",
                  "tts_123456789012345678901_0123456789ab4def8123456789abcdef.wav",
                  "tts_1_0123456789ab4def8123456789abcdef.wav.extra"}) {
            Ring ring;
            StartInfo info;
            info.kind = kind;
            info.correlationId = text;
            ring.begin(info, 0);
            Snapshot snapshot;
            ring.snapshot(snapshot);
            TEST_ASSERT_EQUAL_STRING("", snapshot.record.correlationId);
            JsonDocument doc;
            writeDiagnostics(doc, snapshot);
            TEST_ASSERT_TRUE(doc["record"]["correlation_id"].isNull());
            TEST_ASSERT_FALSE(doc["record"]["correlation_truncated"].as<bool>());
        }
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_sequence_validation);
    RUN_TEST(test_json_bounds_and_raw_validity);
    RUN_TEST(test_empty_snapshot_is_explicit);
    RUN_TEST(test_non_generated_correlation_never_reaches_json);
    return UNITY_END();
}
