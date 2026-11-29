#include <unity.h>

#include <string.h>
#include <type_traits>

#include "playback_diagnostics.h"

namespace diag = playback_diagnostics;

static_assert(diag::kRecordCapacity == 16, "Keep the history bounded");
static_assert(diag::kSampleCapacity == 8, "Keep the hardware read budget bounded");
static_assert(std::is_trivially_copyable<diag::Snapshot>::value, "Snapshots must own plain data");
static_assert(std::is_trivially_copyable<diag::Ring>::value, "No heap-owning ring state");
static_assert(sizeof(diag::Snapshot) < 2048, "Only copy one bounded record");
static_assert(sizeof(diag::Ring) < 16 * 1024, "Keep the history bounded in bytes");

void setUp() {}
void tearDown() {}

static void assertNext(diag::Ring& ring, uint32_t now, diag::Phase expected) {
    diag::Phase phase = diag::Phase::BeforeEnd;
    TEST_ASSERT_TRUE(ring.nextSamplePhase(now, phase));
    TEST_ASSERT_TRUE(phase == expected);
}

static void test_empty_ring_and_inactive_operations() {
    diag::Ring ring({true, 42});
    diag::Snapshot snapshot;
    snapshot.count = 99;
    snapshot.record.sequence = 99;
    snapshot.found = true;
    TEST_ASSERT_FALSE(ring.snapshot(snapshot));
    TEST_ASSERT_EQUAL_UINT(0, snapshot.count);
    TEST_ASSERT_EQUAL_UINT(0, ring.size());
    TEST_ASSERT_EQUAL_UINT64(0, snapshot.record.sequence);
    TEST_ASSERT_EQUAL_UINT64(0, snapshot.oldestSequence);
    TEST_ASSERT_EQUAL_UINT64(0, snapshot.latestSequence);
    TEST_ASSERT_TRUE(snapshot.bootMarker.valid);
    TEST_ASSERT_EQUAL_UINT64(42, snapshot.bootMarker.value);
    TEST_ASSERT_FALSE(snapshot.found);
    TEST_ASSERT_FALSE(ring.active());
    diag::Phase phase = diag::Phase::BeforeEnd;
    TEST_ASSERT_FALSE(ring.nextSamplePhase(1000, phase));
    TEST_ASSERT_TRUE(phase == diag::Phase::BeforeEnd);
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::BeforeEnd, 1000, {}));
    TEST_ASSERT_FALSE(ring.finish(diag::CompletionReason::Completed, 1000));
    TEST_ASSERT_FALSE(ring.markSpeakerReportedDone(1000));
}

static void test_metadata_crc_and_lifecycle_are_copied() {
    const uint64_t bootId = UINT64_C(0x123456789abcdef0);
    diag::Ring ring({true, bootId});
    char id[] = "tts_123_0123456789ab4def8123456789abcdef.wav";
    diag::StartInfo info;
    info.kind = diag::Kind::Wav;
    info.correlationId = id;
    info.expectedPcmBytes = 432000;
    info.sampleRate = 24000;
    info.expectedDurationMs = 9000;
    info.crcBefore = {true, 0};
    info.crcBeforeCostUs = {true, 321};
    TEST_ASSERT_EQUAL_UINT64(1, ring.begin(info, 500));
    id[0] = 'X';
    TEST_ASSERT_TRUE(ring.active());
    TEST_ASSERT_EQUAL_UINT64(0, ring.begin({}, 501));
    TEST_ASSERT_FALSE(ring.finish(diag::CompletionReason::InProgress, 502));
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT(1, snapshot.count);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == diag::CompletionReason::InProgress);
    TEST_ASSERT_FALSE(snapshot.record.crcAfter.valid);
    TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::Completed, 9500, {true, 0x87654321}, {true, 123}));
    TEST_ASSERT_FALSE(ring.finish(diag::CompletionReason::Timeout, 10000));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::BeforeEnd, 10000, {}));
    TEST_ASSERT_FALSE(ring.active());
    ring.snapshot(snapshot);
    const auto& record = snapshot.record;
    TEST_ASSERT_EQUAL_UINT64(1, record.sequence);
    TEST_ASSERT_TRUE(record.bootMarker.valid);
    TEST_ASSERT_EQUAL_UINT64(bootId, record.bootMarker.value);
    TEST_ASSERT_EQUAL_UINT64(bootId, snapshot.bootMarker.value);
    TEST_ASSERT_EQUAL_STRING("tts_123_0123456789ab4def8123456789abcdef.wav", record.correlationId);
    TEST_ASSERT_TRUE(record.kind == diag::Kind::Wav);
    TEST_ASSERT_EQUAL_UINT32(432000, record.expectedPcmBytes);
    TEST_ASSERT_EQUAL_UINT32(24000, record.sampleRate);
    TEST_ASSERT_EQUAL_UINT32(9000, record.expectedDurationMs);
    TEST_ASSERT_TRUE(record.crcBefore.valid);
    TEST_ASSERT_EQUAL_HEX32(0, record.crcBefore.value);
    TEST_ASSERT_TRUE(record.crcAfter.valid);
    TEST_ASSERT_EQUAL_HEX32(0x87654321, record.crcAfter.value);
    TEST_ASSERT_TRUE(record.crcBeforeCostUs.valid);
    TEST_ASSERT_EQUAL_UINT32(321, record.crcBeforeCostUs.value);
    TEST_ASSERT_TRUE(record.crcAfterCostUs.valid);
    TEST_ASSERT_EQUAL_UINT32(123, record.crcAfterCostUs.value);
    TEST_ASSERT_EQUAL_UINT32(500, record.startedMs);
    TEST_ASSERT_EQUAL_UINT32(9500, record.finishedMs);
    TEST_ASSERT_EQUAL_UINT32(9000, record.durationMs);
    TEST_ASSERT_TRUE(record.completionReason == diag::CompletionReason::Completed);
}

static void test_last_16_roll_over_with_monotonic_sequence() {
    diag::Ring ring;
    diag::Snapshot saved;
    diag::Snapshot current;
    for (uint64_t sequence = 1; sequence <= 50; ++sequence) {
        TEST_ASSERT_EQUAL_UINT64(sequence, ring.begin({}, static_cast<uint32_t>(sequence)));
        TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::Completed, static_cast<uint32_t>(sequence + 1)));
        TEST_ASSERT_TRUE(ring.snapshot(current));
        const size_t count = sequence < diag::kRecordCapacity ? sequence : diag::kRecordCapacity;
        TEST_ASSERT_EQUAL_UINT(count, ring.size());
        TEST_ASSERT_EQUAL_UINT(count, current.count);
        TEST_ASSERT_EQUAL_UINT64(sequence - count + 1, current.oldestSequence);
        TEST_ASSERT_EQUAL_UINT64(sequence, current.latestSequence);
        TEST_ASSERT_EQUAL_UINT64(sequence, current.record.sequence);
        for (uint64_t lookup = current.oldestSequence; lookup <= sequence; ++lookup) {
            TEST_ASSERT_TRUE(ring.snapshot(current, lookup));
            TEST_ASSERT_TRUE(current.found);
            TEST_ASSERT_EQUAL_UINT64(lookup, current.record.sequence);
        }
        if (sequence == 16) saved = current;
    }
    TEST_ASSERT_EQUAL_UINT64(1, saved.oldestSequence);
    TEST_ASSERT_EQUAL_UINT64(16, saved.latestSequence);
    TEST_ASSERT_EQUAL_UINT64(16, saved.record.sequence);
    TEST_ASSERT_EQUAL_UINT64(51, ring.begin({}, 51));
    TEST_ASSERT_TRUE(ring.snapshot(current));
    TEST_ASSERT_EQUAL_UINT(16, current.count);
    TEST_ASSERT_EQUAL_UINT64(36, current.oldestSequence);
    TEST_ASSERT_EQUAL_UINT64(51, current.latestSequence);
    TEST_ASSERT_EQUAL_UINT64(51, current.record.sequence);
    TEST_ASSERT_TRUE(current.record.completionReason == diag::CompletionReason::InProgress);
    TEST_ASSERT_FALSE(ring.snapshot(current, 35));
    TEST_ASSERT_FALSE(current.found);
    TEST_ASSERT_EQUAL_UINT64(0, current.record.sequence);
    TEST_ASSERT_EQUAL_UINT64(36, current.oldestSequence);
    TEST_ASSERT_EQUAL_UINT64(51, current.latestSequence);
    TEST_ASSERT_EQUAL_UINT(16, current.count);
    TEST_ASSERT_FALSE(ring.snapshot(current, 52));
    TEST_ASSERT_FALSE(ring.snapshot(current, UINT64_MAX));
}

static void test_correlation_is_bounded_and_reused_slots_are_clean() {
    diag::Ring ring({true, 0});
    // No NUL: begin must not read beyond its bounded copy window.
    char id[diag::kCorrelationIdCapacity];
    memset(id, 'a', sizeof(id));
    diag::StartInfo info;
    info.correlationId = id;
    info.crcBefore = {true, 123};
    ring.begin(info, 0);
    ring.addSample(diag::Phase::AfterBegin, 1, {});
    ring.finish(diag::CompletionReason::Error, 2, {true, 456});
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_STRING("", snapshot.record.correlationId);
    TEST_ASSERT_TRUE(snapshot.record.bootMarker.valid);
    TEST_ASSERT_EQUAL_UINT64(0, snapshot.record.bootMarker.value);
    strcpy(id, "0123456789ab4def8123456789abcdef");
    ring.begin(info, 3);
    ring.finish(diag::CompletionReason::Completed, 4);
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_STRING(id, snapshot.record.correlationId);
    for (size_t i = 1; i < diag::kRecordCapacity; ++i) {
        ring.begin({}, 10);
        ring.finish(diag::CompletionReason::Cancelled, 20);
    }
    ring.snapshot(snapshot);
    const auto& reused = snapshot.record;
    TEST_ASSERT_EQUAL_STRING("", reused.correlationId);
    TEST_ASSERT_TRUE(reused.bootMarker.valid);
    TEST_ASSERT_FALSE(reused.crcBefore.valid);
    TEST_ASSERT_FALSE(reused.crcAfter.valid);
    TEST_ASSERT_EQUAL_UINT(0, reused.sampleCount);
    TEST_ASSERT_EQUAL_UINT32(0, reused.samples[0].elapsedMs);
}

static void test_independent_read_validity_and_read_clear_baselines() {
    diag::Ring ring;
    ring.begin({}, 100);
    diag::Readings baseline;
    baseline.sysst = {true, 0x0010};
    baseline.sysint = {true, 0x0080};
    baseline.vdd = {false, 0xaaaa};
    baseline.pvdd = {true, 0};
    baseline.temperature = {true, 0x1234};
    baseline.tx.txConf = {true, 0};
    baseline.tx.txConf1 = {false, 0xdeadbeef};
    baseline.tx.txClkmConf = {true, 0x12345678};
    baseline.tx.txClkmDivConf = {true, 4};
    baseline.tx.txTdmCtrl = {true, 5};
    baseline.tx.txTiming = {true, 6};
    baseline.tx.rxClkmConf = {true, 7};
    baseline.tx.state = {true, 8};
    baseline.tx.confSingleData = {true, 9};
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::AfterBegin, 101, baseline, 1712));
    diag::Readings prePlay;
    prePlay.sysst = {false, 0xbeef};
    prePlay.sysint = {true, 0};
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::PrePlay, 102, prePlay));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At30Ms, 132, {}));
    ring.finish(diag::CompletionReason::Error, 200, {false, 0xdeadbeef});
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    const auto& record = snapshot.record;
    const auto& a = record.samples[0].readings;
    const auto& b = record.samples[1].readings;
    const auto& c = record.samples[2].readings;
    TEST_ASSERT_EQUAL_UINT(3, record.sampleCount);
    TEST_ASSERT_EQUAL_UINT32(1712, record.samples[0].readDurationUs);
    TEST_ASSERT_EQUAL_UINT32(0, record.samples[1].readDurationUs);
    TEST_ASSERT_FALSE(record.bootMarker.valid);
    TEST_ASSERT_FALSE(record.crcBeforeCostUs.valid);
    TEST_ASSERT_FALSE(record.crcAfterCostUs.valid);
    TEST_ASSERT_TRUE(record.samples[0].phase == diag::Phase::AfterBegin);
    TEST_ASSERT_TRUE(record.samples[1].phase == diag::Phase::PrePlay);
    TEST_ASSERT_EQUAL_UINT32(32, record.samples[2].elapsedMs);
    TEST_ASSERT_TRUE(a.sysst.valid);
    TEST_ASSERT_EQUAL_HEX16(0x0010, a.sysst.value);
    TEST_ASSERT_TRUE(a.sysint.valid);
    TEST_ASSERT_EQUAL_HEX16(0x0080, a.sysint.value);
    TEST_ASSERT_FALSE(b.sysst.valid);
    TEST_ASSERT_EQUAL_HEX16(0xbeef, b.sysst.value);
    TEST_ASSERT_TRUE(b.sysint.valid);
    TEST_ASSERT_EQUAL_HEX16(0, b.sysint.value);
    TEST_ASSERT_FALSE(c.sysint.valid);
    TEST_ASSERT_EQUAL_HEX16(0, c.sysint.value);
    TEST_ASSERT_FALSE(a.vdd.valid);
    TEST_ASSERT_EQUAL_HEX16(0xaaaa, a.vdd.value);
    TEST_ASSERT_TRUE(a.pvdd.valid);
    TEST_ASSERT_EQUAL_HEX16(0, a.pvdd.value);
    TEST_ASSERT_TRUE(a.temperature.valid);
    TEST_ASSERT_EQUAL_HEX16(0x1234, a.temperature.value);
    TEST_ASSERT_TRUE(a.tx.txConf.valid);
    TEST_ASSERT_EQUAL_HEX32(0, a.tx.txConf.value);
    TEST_ASSERT_FALSE(a.tx.txConf1.valid);
    TEST_ASSERT_EQUAL_HEX32(0xdeadbeef, a.tx.txConf1.value);
    TEST_ASSERT_EQUAL_HEX32(0x12345678, a.tx.txClkmConf.value);
    TEST_ASSERT_EQUAL_UINT32(4, a.tx.txClkmDivConf.value);
    TEST_ASSERT_EQUAL_UINT32(5, a.tx.txTdmCtrl.value);
    TEST_ASSERT_EQUAL_UINT32(6, a.tx.txTiming.value);
    TEST_ASSERT_EQUAL_UINT32(7, a.tx.rxClkmConf.value);
    TEST_ASSERT_EQUAL_UINT32(8, a.tx.state.value);
    TEST_ASSERT_EQUAL_UINT32(9, a.tx.confSingleData.value);
    TEST_ASSERT_FALSE(b.tx.txConf.valid);
    TEST_ASSERT_FALSE(record.crcBefore.valid);
    TEST_ASSERT_FALSE(record.crcAfter.valid);
    TEST_ASSERT_EQUAL_HEX32(0xdeadbeef, record.crcAfter.value);
}

static void test_cadence_is_anchored_to_pre_play_and_queries_do_not_consume() {
    diag::Ring ring;
    ring.begin({}, 10);
    diag::Phase phase;
    TEST_ASSERT_FALSE(ring.nextSamplePhase(500, phase));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::At30Ms, 500, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::AfterBegin, 500, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::AfterBegin, 501, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::PrePlay, 600, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::PrePlay, 601, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::AfterBegin, 601, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(629, phase));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::At30Ms, 629, {}));
    assertNext(ring, 630, diag::Phase::At30Ms);
    assertNext(ring, 630, diag::Phase::At30Ms);
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::At200Ms, 630, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At30Ms, 630, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::At30Ms, 630, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(799, phase));
    assertNext(ring, 800, diag::Phase::At200Ms);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At200Ms, 800, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(1799, phase));
    assertNext(ring, 1800, diag::Phase::Periodic);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::Periodic, 1800, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(1800, phase));
}

static void test_late_poll_skips_stale_thresholds_without_catch_up() {
    diag::Ring ring;
    ring.begin({}, 0);
    ring.addSample(diag::Phase::PrePlay, 0, {});
    assertNext(ring, 500, diag::Phase::At200Ms);
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::At30Ms, 500, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At200Ms, 500, {}));
    diag::Phase phase;
    TEST_ASSERT_FALSE(ring.nextSamplePhase(500, phase));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(1499, phase));
    assertNext(ring, 1500, diag::Phase::Periodic);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::Periodic, 9000, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(9000, phase));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(9999, phase));
    assertNext(ring, 10000, diag::Phase::Periodic);
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT(3, snapshot.record.sampleCount);
    TEST_ASSERT_EQUAL_UINT32(500, snapshot.record.samples[1].elapsedMs);
    TEST_ASSERT_EQUAL_UINT32(9000, snapshot.record.samples[2].elapsedMs);
}

static void test_50ms_loop_preserves_actual_sample_time_and_read_cost() {
    diag::Ring ring;
    ring.begin({}, 100);
    ring.addSample(diag::Phase::PrePlay, 100, {});
    assertNext(ring, 150, diag::Phase::At30Ms);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At30Ms, 150, {}, 4321));
    diag::Snapshot snapshot;
    TEST_ASSERT_TRUE(ring.snapshot(snapshot));
    TEST_ASSERT_EQUAL_UINT32(50, snapshot.record.samples[1].elapsedMs);
    TEST_ASSERT_EQUAL_UINT32(4321, snapshot.record.samples[1].readDurationUs);
    TEST_ASSERT_TRUE(snapshot.record.samples[1].phase == diag::Phase::At30Ms);
}

static void test_first_speaker_done_observation_is_separate_from_finish() {
    diag::Ring ring;
    ring.begin({}, UINT32_MAX - 50);
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_FALSE(snapshot.record.speakerReportedDoneMs.valid);
    TEST_ASSERT_TRUE(ring.markSpeakerReportedDone(0));
    TEST_ASSERT_FALSE(ring.markSpeakerReportedDone(50));
    TEST_ASSERT_TRUE(ring.active());
    ring.snapshot(snapshot);
    TEST_ASSERT_TRUE(snapshot.record.speakerReportedDoneMs.valid);
    TEST_ASSERT_EQUAL_UINT32(0, snapshot.record.speakerReportedDoneMs.value);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == diag::CompletionReason::InProgress);
    TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::Completed, 1100));
    TEST_ASSERT_FALSE(ring.markSpeakerReportedDone(1200));
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT32(0, snapshot.record.speakerReportedDoneMs.value);
    TEST_ASSERT_EQUAL_UINT32(1100, snapshot.record.finishedMs);
    TEST_ASSERT_EQUAL_UINT32(1151, snapshot.record.durationMs);
    ring.begin({}, 1200);
    ring.snapshot(snapshot);
    TEST_ASSERT_FALSE(snapshot.record.speakerReportedDoneMs.valid);
}

static void test_eighth_slot_is_reserved_and_final_is_terminal() {
    diag::Ring ring;
    ring.begin({}, 0);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::AfterBegin, 0, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::PrePlay, 0, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At30Ms, 30, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At200Ms, 200, {}));
    const uint32_t periodicTimes[] = {1200, 2200, 3200};
    for (uint32_t now : periodicTimes) {
        assertNext(ring, now, diag::Phase::Periodic);
        TEST_ASSERT_TRUE(ring.addSample(diag::Phase::Periodic, now, {}));
    }
    diag::Phase phase;
    for (uint32_t now = 4200; now < 20000; now += 1000) {
        TEST_ASSERT_FALSE(ring.nextSamplePhase(now, phase));
        TEST_ASSERT_FALSE(ring.addSample(diag::Phase::Periodic, now, {}));
    }
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::BeforeEnd, 20000, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::BeforeEnd, 20001, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::Periodic, 21000, {}));
    TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::Timeout, 20001));
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT(8, snapshot.record.sampleCount);
    TEST_ASSERT_TRUE(snapshot.record.samples[7].phase == diag::Phase::BeforeEnd);
    TEST_ASSERT_EQUAL_UINT32(20000, snapshot.record.samples[7].elapsedMs);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == diag::CompletionReason::Timeout);
}

static void test_short_failure_and_new_record_reset_cadence() {
    diag::Ring ring;
    ring.begin({}, 0);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::BeforeEnd, 0, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::AfterBegin, 0, {}));
    TEST_ASSERT_FALSE(ring.addSample(diag::Phase::PrePlay, 0, {}));
    TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::SpeakerBeginFailed, 0));
    TEST_ASSERT_EQUAL_UINT64(2, ring.begin({}, 1000));
    TEST_ASSERT_FALSE(ring.addSample(static_cast<diag::Phase>(255), 1000, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::PrePlay, 1000, {}));
    assertNext(ring, 1030, diag::Phase::At30Ms);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At30Ms, 1030, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::BeforeEnd, 1050, {}));
    diag::Phase phase;
    TEST_ASSERT_FALSE(ring.nextSamplePhase(1200, phase));
    TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::PlayRejected, 1051));
    diag::Snapshot snapshot;
    ring.snapshot(snapshot, 1);
    TEST_ASSERT_EQUAL_UINT(1, snapshot.record.sampleCount);
    TEST_ASSERT_EQUAL_UINT32(0, snapshot.record.finishedMs);
    TEST_ASSERT_TRUE(snapshot.record.completionReason == diag::CompletionReason::SpeakerBeginFailed);
    ring.snapshot(snapshot, 2);
    TEST_ASSERT_EQUAL_UINT(3, snapshot.record.sampleCount);
}

static void test_millis_wrap_in_cadence_elapsed_and_duration() {
    diag::Ring ring;
    const uint32_t started = UINT32_MAX - 100;
    const uint32_t prePlay = UINT32_MAX - 20;
    ring.begin({}, started);
    ring.addSample(diag::Phase::AfterBegin, started, {});
    ring.addSample(diag::Phase::PrePlay, prePlay, {});
    diag::Phase phase;
    TEST_ASSERT_FALSE(ring.nextSamplePhase(8, phase));
    assertNext(ring, 9, diag::Phase::At30Ms);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At30Ms, 9, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(178, phase));
    assertNext(ring, 179, diag::Phase::At200Ms);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::At200Ms, 179, {}));
    TEST_ASSERT_FALSE(ring.nextSamplePhase(1178, phase));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::Periodic, 1179, {}));
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::BeforeEnd, 1200, {}));
    TEST_ASSERT_TRUE(ring.finish(diag::CompletionReason::Completed, 1201));
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    const auto& record = snapshot.record;
    TEST_ASSERT_EQUAL_UINT32(started, record.startedMs);
    TEST_ASSERT_EQUAL_UINT32(1201, record.finishedMs);
    TEST_ASSERT_EQUAL_UINT32(1302, record.durationMs);
    TEST_ASSERT_EQUAL_UINT32(110, record.samples[2].elapsedMs);
    TEST_ASSERT_EQUAL_UINT32(1280, record.samples[4].elapsedMs);
    TEST_ASSERT_EQUAL_UINT32(1301, record.samples[5].elapsedMs);
}

static void test_periodic_interval_crosses_millis_wrap() {
    diag::Ring ring;
    const uint32_t started = UINT32_MAX - 1500;
    ring.begin({}, started);
    ring.addSample(diag::Phase::PrePlay, started, {});
    ring.addSample(diag::Phase::At200Ms, started + 200, {});
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::Periodic, UINT32_MAX - 300, {}));
    diag::Phase phase;
    TEST_ASSERT_FALSE(ring.nextSamplePhase(698, phase));
    assertNext(ring, 699, diag::Phase::Periodic);
    TEST_ASSERT_TRUE(ring.addSample(diag::Phase::Periodic, 699, {}));
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT32(2200, snapshot.record.samples[3].elapsedMs);
}

static void test_enum_names_are_stable_without_heap_strings() {
    TEST_ASSERT_EQUAL_STRING("pcm", diag::kindName(diag::Kind::Pcm));
    TEST_ASSERT_EQUAL_STRING("wav", diag::kindName(diag::Kind::Wav));
    TEST_ASSERT_EQUAL_STRING("after_begin", diag::phaseName(diag::Phase::AfterBegin));
    TEST_ASSERT_EQUAL_STRING("pre_play", diag::phaseName(diag::Phase::PrePlay));
    TEST_ASSERT_EQUAL_STRING("30ms", diag::phaseName(diag::Phase::At30Ms));
    TEST_ASSERT_EQUAL_STRING("200ms", diag::phaseName(diag::Phase::At200Ms));
    TEST_ASSERT_EQUAL_STRING("periodic", diag::phaseName(diag::Phase::Periodic));
    TEST_ASSERT_EQUAL_STRING("before_end", diag::phaseName(diag::Phase::BeforeEnd));
    TEST_ASSERT_EQUAL_STRING("in_progress", diag::completionReasonName(diag::CompletionReason::InProgress));
    TEST_ASSERT_EQUAL_STRING("completed", diag::completionReasonName(diag::CompletionReason::Completed));
    TEST_ASSERT_EQUAL_STRING("timeout", diag::completionReasonName(diag::CompletionReason::Timeout));
    TEST_ASSERT_EQUAL_STRING("cancelled", diag::completionReasonName(diag::CompletionReason::Cancelled));
    TEST_ASSERT_EQUAL_STRING("speaker_begin_failed", diag::completionReasonName(diag::CompletionReason::SpeakerBeginFailed));
    TEST_ASSERT_EQUAL_STRING("speaker_check_failed", diag::completionReasonName(diag::CompletionReason::SpeakerCheckFailed));
    TEST_ASSERT_EQUAL_STRING("play_rejected", diag::completionReasonName(diag::CompletionReason::PlayRejected));
    TEST_ASSERT_EQUAL_STRING("error", diag::completionReasonName(diag::CompletionReason::Error));
}

static void test_boot_marker_set_in_place_only_before_first_record() {
    diag::Ring ring;
    TEST_ASSERT_TRUE(ring.setBootMarker({true, 1234}));
    ring.begin({}, 10);
    TEST_ASSERT_FALSE(ring.setBootMarker({true, 5678}));
    ring.finish(diag::CompletionReason::Completed, 20);
    TEST_ASSERT_FALSE(ring.setBootMarker({true, 5678}));
    diag::Snapshot snapshot;
    ring.snapshot(snapshot);
    TEST_ASSERT_EQUAL_UINT64(1234, snapshot.bootMarker.value);
    TEST_ASSERT_EQUAL_UINT64(1234, snapshot.record.bootMarker.value);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_empty_ring_and_inactive_operations);
    RUN_TEST(test_metadata_crc_and_lifecycle_are_copied);
    RUN_TEST(test_last_16_roll_over_with_monotonic_sequence);
    RUN_TEST(test_correlation_is_bounded_and_reused_slots_are_clean);
    RUN_TEST(test_independent_read_validity_and_read_clear_baselines);
    RUN_TEST(test_cadence_is_anchored_to_pre_play_and_queries_do_not_consume);
    RUN_TEST(test_late_poll_skips_stale_thresholds_without_catch_up);
    RUN_TEST(test_50ms_loop_preserves_actual_sample_time_and_read_cost);
    RUN_TEST(test_first_speaker_done_observation_is_separate_from_finish);
    RUN_TEST(test_eighth_slot_is_reserved_and_final_is_terminal);
    RUN_TEST(test_short_failure_and_new_record_reset_cadence);
    RUN_TEST(test_millis_wrap_in_cadence_elapsed_and_duration);
    RUN_TEST(test_periodic_interval_crosses_millis_wrap);
    RUN_TEST(test_enum_names_are_stable_without_heap_strings);
    RUN_TEST(test_boot_marker_set_in_place_only_before_first_record);
    return UNITY_END();
}
