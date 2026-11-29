#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace playback_diagnostics {

constexpr size_t kRecordCapacity = 16;
constexpr size_t kSampleCapacity = 8;
constexpr size_t kCorrelationIdCapacity = 64;  // Includes the terminating NUL.

template <typename T>
struct Reading {
    bool valid = false;
    T value = {};
};

enum class Kind : uint8_t { Pcm, Wav };

// Only retain the host's generated UUIDv4 hex or tts_<decimal>_<UUIDv4>.wav.
// Reject the whole input on mismatch; a truncated prefix can still be sensitive.
inline bool validCorrelation(Kind kind, const char* text, size_t length) {
    constexpr size_t uuidSize = 32;
    if (!text) return false;
    if (kind == Kind::Wav) {
        constexpr size_t fixed = 4 + 1 + uuidSize + 4;
        if (length <= fixed || length > fixed + 20 || memcmp(text, "tts_", 4) != 0 ||
            memcmp(text + length - 4, ".wav", 4) != 0) return false;
        const size_t separator = 4 + length - fixed;
        for (size_t i = 4; i < separator; ++i)
            if (text[i] < '0' || text[i] > '9') return false;
        if (text[separator] != '_') return false;
        text += separator + 1;
    } else if (kind != Kind::Pcm || length != uuidSize) return false;
    for (size_t i = 0; i < uuidSize; ++i)
        if (!(text[i] >= '0' && text[i] <= '9') && !(text[i] >= 'a' && text[i] <= 'f')) return false;
    return text[12] == '4' && (text[16] == '8' || text[16] == '9' || text[16] == 'a' || text[16] == 'b');
}

inline void copyCorrelation(char (&out)[kCorrelationIdCapacity], Kind kind, const char* text, size_t length) {
    if (length >= sizeof(out) || !validCorrelation(kind, text, length)) {
        out[0] = '\0';
        return;
    }
    memcpy(out, text, length);
    out[length] = '\0';
}
enum class Phase : uint8_t { AfterBegin, PrePlay, At30Ms, At200Ms, Periodic, BeforeEnd };
enum class CompletionReason : uint8_t {
    InProgress, Completed, Timeout, Cancelled, SpeakerBeginFailed,
    SpeakerCheckFailed, PlayRejected, Error,
};

inline const char* kindName(Kind kind) {
    switch (kind) {
        case Kind::Pcm: return "pcm";
        case Kind::Wav: return "wav";
    }
    return "unknown";
}

inline const char* phaseName(Phase phase) {
    switch (phase) {
        case Phase::AfterBegin: return "after_begin";
        case Phase::PrePlay: return "pre_play";
        case Phase::At30Ms: return "30ms";
        case Phase::At200Ms: return "200ms";
        case Phase::Periodic: return "periodic";
        case Phase::BeforeEnd: return "before_end";
    }
    return "unknown";
}

inline const char* completionReasonName(CompletionReason reason) {
    switch (reason) {
        case CompletionReason::InProgress: return "in_progress";
        case CompletionReason::Completed: return "completed";
        case CompletionReason::Timeout: return "timeout";
        case CompletionReason::Cancelled: return "cancelled";
        case CompletionReason::SpeakerBeginFailed: return "speaker_begin_failed";
        case CompletionReason::SpeakerCheckFailed: return "speaker_check_failed";
        case CompletionReason::PlayRejected: return "play_rejected";
        case CompletionReason::Error: return "error";
    }
    return "unknown";
}

// Raw register values, not decoded bit fields. Unavailable registers stay invalid.
struct TxRegisters {
    Reading<uint32_t> txConf;
    Reading<uint32_t> txConf1;
    Reading<uint32_t> txClkmConf;
    Reading<uint32_t> txClkmDivConf;
    Reading<uint32_t> txTdmCtrl;
    Reading<uint32_t> txTiming;
    Reading<uint32_t> rxClkmConf;
    Reading<uint32_t> state;
    Reading<uint32_t> confSingleData;
};

struct Readings {
    Reading<uint16_t> sysst;
    Reading<uint16_t> sysint;
    // Optional AW raw register readings; conversion to physical units is external.
    Reading<uint16_t> vdd;
    Reading<uint16_t> pvdd;
    Reading<uint16_t> temperature;
    TxRegisters tx;
};

struct Sample {
    Phase phase = Phase::AfterBegin;
    uint32_t elapsedMs = 0;  // From Record::startedMs, including speaker setup.
    uint32_t readDurationUs = 0;
    Readings readings;
};

struct StartInfo {
    Kind kind = Kind::Pcm;
    // Untrusted input, borrowed only during begin().
    const char* correlationId = nullptr;
    uint32_t expectedPcmBytes = 0;
    uint32_t sampleRate = 0;
    uint32_t expectedDurationMs = 0;
    Reading<uint32_t> crcBefore;
    Reading<uint32_t> crcBeforeCostUs;
};

struct Record {
    uint64_t sequence = 0;  // Monotonic within this Ring's lifetime; starts at 1.
    Reading<uint64_t> bootMarker;
    char correlationId[kCorrelationIdCapacity] = {};
    Kind kind = Kind::Pcm;
    uint32_t expectedPcmBytes = 0;
    uint32_t sampleRate = 0;
    uint32_t expectedDurationMs = 0;
    Reading<uint32_t> crcBefore;
    Reading<uint32_t> crcAfter;
    Reading<uint32_t> crcBeforeCostUs;
    Reading<uint32_t> crcAfterCostUs;
    uint32_t startedMs = 0;
    // First observed !isPlaying(), independent of delayed teardown/completion.
    Reading<uint32_t> speakerReportedDoneMs;
    uint32_t finishedMs = 0;  // Valid only when completionReason != InProgress.
    uint32_t durationMs = 0;
    CompletionReason completionReason = CompletionReason::InProgress;
    uint8_t sampleCount = 0;
    Sample samples[kSampleCapacity] = {};
};

struct Snapshot {
    bool found = false;
    Reading<uint64_t> bootMarker;
    size_t count = 0;
    uint64_t oldestSequence = 0;
    uint64_t latestSequence = 0;
    Record record;
};

// Allocation-free, main-loop-only state: capture and HTTP snapshot reads run on
// the SAME thread, so no mutex is needed. The parent captures hardware under its
// audio gate; snapshot() only copies cached data, never reading hardware (SYSINT
// is read-clear). If moved to multiple threads, ALL accesses need parent locking.
// Prefer persistent storage for Ring rather than small task stacks.
class Ring {
public:
    explicit Ring(Reading<uint64_t> bootMarker = {}) : bootMarker_(bootMarker) {}

    // Boot setup without a full Ring temporary on the small MCU task stack.
    bool setBootMarker(Reading<uint64_t> bootMarker) {
        if (count_ != 0 || active_) return false;
        bootMarker_ = bootMarker;
        return true;
    }

    // Returns 0 without mutation if another attempt is active or sequence is
    // exhausted. Complete the active attempt explicitly; never silently lose it.
    uint64_t begin(const StartInfo& info, uint32_t nowMs) {
        if (active_ || lastSequence_ == UINT64_MAX) return 0;
        current_ = next_;
        next_ = (next_ + 1) % kRecordCapacity;
        if (count_ < kRecordCapacity) ++count_;
        Record& record = records_[current_];
        record = {};
        record.sequence = ++lastSequence_;
        record.bootMarker = bootMarker_;
        if (info.correlationId)
            copyCorrelation(record.correlationId, info.kind, info.correlationId,
                            strnlen(info.correlationId, kCorrelationIdCapacity));
        record.kind = info.kind;
        record.expectedPcmBytes = info.expectedPcmBytes;
        record.sampleRate = info.sampleRate;
        record.expectedDurationMs = info.expectedDurationMs;
        record.crcBefore = info.crcBefore;
        record.crcBeforeCostUs = info.crcBeforeCostUs;
        record.startedMs = nowMs;
        active_ = true;
        afterBegin_ = prePlay_ = at30Ms_ = at200Ms_ = finalSample_ = false;
        prePlayMs_ = lastTimedMs_ = 0;
        return record.sequence;
    }

    bool active() const { return active_; }
    size_t size() const { return count_; }

    bool markSpeakerReportedDone(uint32_t nowMs) {
        if (!active_ || records_[current_].speakerReportedDoneMs.valid) return false;
        records_[current_].speakerReportedDoneMs = {true, nowMs};
        return true;
    }

    // Query BEFORE hardware reads. This does not consume a slot or a deadline.
    // Pass the same observation-start nowMs to addSample(), even if reads take time.
    // Timed sampling starts at the accepted PrePlay sample: 30ms, 200ms, then
    // 1000ms after each actual sample. A first poll >=200ms skips 30ms; missed
    // periodic intervals never create catch-up reads. elapsedMs records reality.
    // All times use uint32_t subtraction; each attempt must last <2^32 ms.
    bool nextSamplePhase(uint32_t nowMs, Phase& phase) const {
        if (!active_ || !prePlay_ || finalSample_ ||
            records_[current_].sampleCount >= kSampleCapacity - 1) return false;
        const uint32_t elapsed = nowMs - prePlayMs_;
        if (!at200Ms_) {
            if (elapsed >= 200) {
                phase = Phase::At200Ms;
                return true;
            }
            if (!at30Ms_ && elapsed >= 30) {
                phase = Phase::At30Ms;
                return true;
            }
        } else if (static_cast<uint32_t>(nowMs - lastTimedMs_) >= 1000) {
            phase = Phase::Periodic;
            return true;
        }
        return false;
    }

    // Append one independent observation. Failed/unattempted reads are invalid,
    // not successful zeroes; values are copied verbatim, never ORed or merged.
    // Baselines are optional, unique, and ordered. PrePlay is required for timed
    // samples. BeforeEnd may follow any phase, consumes the reserved eighth slot
    // if needed, and prevents further reads. finish() does not fabricate it.
    bool addSample(Phase phase, uint32_t nowMs, const Readings& readings,
                   uint32_t readDurationUs = 0) {
        if (!active_ || finalSample_) return false;
        Record& record = records_[current_];
        const size_t limit = phase == Phase::BeforeEnd ? kSampleCapacity : kSampleCapacity - 1;
        if (record.sampleCount >= limit) return false;
        switch (phase) {
            case Phase::AfterBegin:
                if (afterBegin_ || prePlay_) return false;
                afterBegin_ = true;
                break;
            case Phase::PrePlay:
                if (prePlay_) return false;
                prePlay_ = true;
                prePlayMs_ = nowMs;
                break;
            case Phase::At30Ms:
            case Phase::At200Ms:
            case Phase::Periodic: {
                Phase due;
                if (!nextSamplePhase(nowMs, due) || due != phase) return false;
                if (phase == Phase::At30Ms) at30Ms_ = true;
                if (phase == Phase::At200Ms) at200Ms_ = true;
                lastTimedMs_ = nowMs;
                break;
            }
            case Phase::BeforeEnd:
                finalSample_ = true;
                break;
            default: return false;
        }
        Sample& sample = record.samples[record.sampleCount++];
        sample.phase = phase;
        sample.elapsedMs = nowMs - record.startedMs;
        sample.readDurationUs = readDurationUs;
        sample.readings = readings;
        return true;
    }

    // Capture BeforeEnd before hardware teardown, then supply the post-play CRC
    // while the source buffer is still owned. Failed starts may have no samples.
    bool finish(CompletionReason reason, uint32_t nowMs, Reading<uint32_t> crcAfter = {},
                Reading<uint32_t> crcAfterCostUs = {}) {
        if (!active_ || reason == CompletionReason::InProgress) return false;
        Record& record = records_[current_];
        record.finishedMs = nowMs;
        record.durationMs = nowMs - record.startedMs;
        record.completionReason = reason;
        record.crcAfter = crcAfter;
        record.crcAfterCostUs = crcAfterCostUs;
        active_ = false;
        return true;
    }

    // Sequence 0 means latest (including an active attempt). Exact lookup never
    // substitutes another record. Empty/missing/evicted requests return false,
    // clear record, and still return boot identity and current inclusive bounds.
    // The one-record copy owns every byte and survives subsequent ring rollover.
    bool snapshot(Snapshot& output, uint64_t sequence = 0) const {
        output.found = false;
        output.record = {};
        output.bootMarker = bootMarker_;
        output.count = count_;
        output.oldestSequence = output.latestSequence = 0;
        if (count_ == 0) return false;
        const size_t oldest = (next_ + kRecordCapacity - count_) % kRecordCapacity;
        output.oldestSequence = records_[oldest].sequence;
        output.latestSequence = lastSequence_;
        if (sequence == 0) sequence = lastSequence_;
        for (size_t i = 0; i < count_; ++i) {
            const Record& record = records_[(oldest + i) % kRecordCapacity];
            if (record.sequence == sequence) {
                output.record = record;
                output.found = true;
                return true;
            }
        }
        return false;
    }

private:
    Record records_[kRecordCapacity] = {};
    Reading<uint64_t> bootMarker_;
    uint64_t lastSequence_ = 0;
    size_t count_ = 0;
    size_t next_ = 0;
    size_t current_ = 0;
    uint32_t prePlayMs_ = 0;
    uint32_t lastTimedMs_ = 0;
    bool active_ = false;
    bool afterBegin_ = false;
    bool prePlay_ = false;
    bool at30Ms_ = false;
    bool at200Ms_ = false;
    bool finalSample_ = false;
};

}  // namespace playback_diagnostics
