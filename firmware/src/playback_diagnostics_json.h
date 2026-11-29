#pragma once

#include <ArduinoJson.h>
#include <stdio.h>
#include "playback_diagnostics.h"

namespace playback_diagnostics {

inline bool parseSequence(const char* text, uint64_t& value) {
    if (!text || !*text) return false;
    value = 0;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        const unsigned digit = *p - '0';
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return value != 0;
}

template <typename T>
inline void writeReading(JsonObject target, const char* name, const Reading<T>& reading) {
    JsonObject object = target[name].to<JsonObject>();
    object["valid"] = reading.valid;
    if (reading.valid) object["value"] = reading.value;
    else object["value"] = nullptr;
}

inline void writeCrc(JsonObject target, const char* name, const Reading<uint32_t>& reading) {
    JsonObject object = target[name].to<JsonObject>();
    object["valid"] = reading.valid;
    if (reading.valid) {
        char hex[9];
        snprintf(hex, sizeof(hex), "%08lx", static_cast<unsigned long>(reading.value));
        object["value"] = hex;
    } else object["value"] = nullptr;
}

inline void writeDiagnostics(JsonDocument& doc, const Snapshot& snapshot) {
    doc.clear();
    doc["schema_version"] = 1;
    doc["found"] = snapshot.found;
    if (snapshot.bootMarker.valid) {
        char boot[17];
        snprintf(boot, sizeof(boot), "%016llx", static_cast<unsigned long long>(snapshot.bootMarker.value));
        doc["boot_id"] = boot;
    } else doc["boot_id"] = nullptr;
    doc["count"] = snapshot.count;
    doc["capacity"] = kRecordCapacity;
    doc["oldest_sequence"] = snapshot.oldestSequence;
    doc["latest_sequence"] = snapshot.latestSequence;
    if (!snapshot.found) {
        doc["record"] = nullptr;
        return;
    }
    const Record& r = snapshot.record;
    JsonObject record = doc["record"].to<JsonObject>();
    record["sequence"] = r.sequence;
    record["kind"] = kindName(r.kind);
    record["correlation_id"] = validCorrelation(r.kind, r.correlationId,
        strnlen(r.correlationId, sizeof(r.correlationId))) ? r.correlationId : nullptr;
    record["correlation_truncated"] = false;
    record["pcm_bytes"] = r.expectedPcmBytes;
    record["sample_rate"] = r.sampleRate;
    record["expected_duration_ms"] = r.expectedDurationMs;
    writeCrc(record, "crc_before", r.crcBefore);
    writeCrc(record, "crc_after", r.crcAfter);
    writeReading(record, "crc_before_cost_us", r.crcBeforeCostUs);
    writeReading(record, "crc_after_cost_us", r.crcAfterCostUs);
    record["started_ms"] = r.startedMs;
    writeReading(record, "speaker_reported_done_ms", r.speakerReportedDoneMs);
    if (r.completionReason != CompletionReason::InProgress) {
        record["finished_ms"] = r.finishedMs;
        record["duration_ms"] = r.durationMs;
    } else {
        record["finished_ms"] = nullptr;
        record["duration_ms"] = nullptr;
    }
    record["result"] = completionReasonName(r.completionReason);
    JsonArray samples = record["samples"].to<JsonArray>();
    for (size_t i = 0; i < r.sampleCount; ++i) {
        const Sample& sample = r.samples[i];
        JsonObject object = samples.add<JsonObject>();
        object["phase"] = phaseName(sample.phase);
        object["elapsed_ms"] = sample.elapsedMs;
        object["read_duration_us"] = sample.readDurationUs;
        writeReading(object, "sysst", sample.readings.sysst);
        writeReading(object, "sysint", sample.readings.sysint);
        writeReading(object, "vdd_raw", sample.readings.vdd);
        writeReading(object, "pvdd_raw", sample.readings.pvdd);
        writeReading(object, "temperature_raw", sample.readings.temperature);
        JsonObject tx = object["tx"].to<JsonObject>();
        writeReading(tx, "conf", sample.readings.tx.txConf);
        writeReading(tx, "conf1", sample.readings.tx.txConf1);
        writeReading(tx, "clkm_conf", sample.readings.tx.txClkmConf);
        writeReading(tx, "clkm_div_conf", sample.readings.tx.txClkmDivConf);
        writeReading(tx, "tdm_ctrl", sample.readings.tx.txTdmCtrl);
    }
}

}  // namespace playback_diagnostics
