#include "outbound_service.h"

#include <M5Unified.h>
#include <WebSocketsClient.h>
#include <WiFi.h>
#include <atomic>
#include <esp_heap_caps.h>
#include <mbedtls/x509_crt.h>
#include <sys/time.h>
#include <time.h>

#include "config_loader.h"
#include "firmware_command.h"
#include "playback_service.h"
#include "snapshot_tls_trace.h"
#include <mbedtls/ssl.h>

// Written by the patched WebSockets TLS binary send (scripts/websocket_limits.py)
// on the network task, and read there right after sendBIN returns.
uint32_t stackchanWsSendTrace[7] = {};

namespace {

// Indexes into stackchanWsSendTrace; keep in step with the build patch.
enum SendTrace : uint8_t {
    TRACE_STAGE, TRACE_ACCEPTED_BYTES, TRACE_FAILED_OFFSET, TRACE_FAILED_CHUNK,
    TRACE_FAILED_WRITE_MS, TRACE_MAX_OK_WRITE_MS, TRACE_TCP_CONNECTED, TRACE_FIELDS
};
static_assert(TRACE_FIELDS == sizeof(stackchanWsSendTrace) / sizeof(stackchanWsSendTrace[0]),
              "The send trace layout must match the WebSockets build patch");

static_assert(WEBSOCKETS_MAX_DATA_SIZE == outbound::MAX_FRAME_BYTES,
              "The pinned WebSockets bounded-frame build patch must be applied");

enum class Phase : uint8_t { IDLE, RECEIVING, QUEUED, RUNNING, READY };

static std::atomic<Phase> phase{Phase::IDLE};
static std::atomic<uint32_t> generation{1};
static std::atomic<bool> connected{false};
static FirmwareCommand command;
static TaskHandle_t networkTask = nullptr;
static WebSocketsClient socket;
static outbound::MessageBuffer fragments(ps_malloc);
static uint32_t fragmentStartedMs = 0;
static uint32_t lastHeartbeatMs = 0;
static uint32_t lastLoopReturnMs = 0;

struct SnapshotTransfer {
    char id[outbound::ID_BYTES + 1] = {};
    const char* result = nullptr;
    size_t jpegBytes = 0;
    uint32_t binaryWriteMs = 0;
    uint32_t commandMs = 0;
    uint32_t finishedUptimeMs = 0;
    // Metadata about the local write only; never the image or how much the relay received.
    size_t frameBytes = 0;
    uint32_t headerWriteMs = 0;
    uint32_t loopGapMs = 0;
    uint32_t trace[TRACE_FIELDS] = {};
    uint32_t largestInternalBlock = 0;
    int8_t rssiBefore = 0;
    int8_t rssiAfter = 0;
    uint8_t wifiStatusAfter = 0;
    bool binaryAttempted = false;
    snapshot_tls::Failure tlsFailure{};
};
static SnapshotTransfer lastSnapshot;
static portMUX_TYPE snapshotMux = portMUX_INITIALIZER_UNLOCKED;

static int64_t utcNowMs() {
    timeval now;
    if (gettimeofday(&now, nullptr) != 0) return 0;
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
}

static bool currentCommand() {
    return connected.load() && outbound::commandIsCurrent(
        command.generation, generation.load(), millis(), command.startedMs, utcNowMs(), command.info.expiresAtMs);
}

static void invalidateConnection() {
    if (connected.exchange(false)) generation.fetch_add(1);
    fragments.clear();
}

static void closeConnection() {
    invalidateConnection();
    socket.disconnect();
}

// Only the network task releases the slot. The main loop publishes READY after
// its last access, so disconnect can cancel queued work without freeing a live
// camera/audio command out from under the main loop.
static void releaseSlot() {
    command.clear();
    phase.store(Phase::IDLE);
}

static void receiveText(const uint8_t* data, size_t size) {
    if (phase.load() != Phase::IDLE) {
        closeConnection();
        return;
    }
    command.clear();
    if (!outbound::parseRequest(data, size, command.request, command.info)) {
        closeConnection();
        return;
    }
    command.generation = generation.load();
    command.startedMs = millis();
    phase.store(command.info.binarySize ? Phase::RECEIVING : Phase::QUEUED);
}

static void receiveBinary(const uint8_t* data, size_t size) {
    if (phase.load() != Phase::RECEIVING || !currentCommand() ||
        !outbound::validBinary(data, size, command.info)) {
        closeConnection();
        return;
    }
    command.pcmData = static_cast<uint8_t*>(ps_malloc(command.info.binarySize));
    if (!command.pcmData) {
        closeConnection();
        return;
    }
    memcpy(command.pcmData, data + outbound::BINARY_HEADER_BYTES, command.info.binarySize);
    phase.store(Phase::QUEUED);
}

static void receiveMessage(bool binary, const uint8_t* data, size_t size) {
    if (binary) receiveBinary(data, size);
    else receiveText(data, size);
}

static void onSocketEvent(WStype_t type, uint8_t* data, size_t size) {
    switch (type) {
        case WStype_CONNECTED:
            generation.fetch_add(1);
            connected.store(true);
            lastHeartbeatMs = millis();
            if (!socket.sendTXT("{\"type\":\"hello\",\"v\":1}")) closeConnection();
            break;
        case WStype_DISCONNECTED:
            invalidateConnection();
            break;
        case WStype_TEXT:
        case WStype_BIN:
            if (fragments.active()) closeConnection();
            else receiveMessage(type == WStype_BIN, data, size);
            break;
        case WStype_FRAGMENT_TEXT_START:
        case WStype_FRAGMENT_BIN_START:
            fragmentStartedMs = millis();
            if (!fragments.begin(type == WStype_FRAGMENT_BIN_START) || !fragments.append(data, size)) {
                closeConnection();
            }
            break;
        case WStype_FRAGMENT:
        case WStype_FRAGMENT_FIN:
            if (!fragments.append(data, size)) {
                closeConnection();
            } else if (type == WStype_FRAGMENT_FIN) {
                receiveMessage(fragments.binary(), fragments.data(), fragments.size());
                fragments.clear();
            }
            break;
        case WStype_ERROR:
            closeConnection();
            break;
        default:
            break;
    }
}

// A null result means the local socket accepted the reply, not that the relay received it.
static const char* sendResponse(SnapshotTransfer& transfer) {
    if (!currentCommand()) return "stale_before_header";
    JsonDocument response;
    response["id"] = command.info.id;
    response["status"] = command.status;
    if (command.binaryFrame) {
        response["binary_size"] = command.binarySize;
        response["content_type"] = command.contentType;
    } else {
        JsonDocument body;
        if (deserializeJson(body, command.body)) {
            response["status"] = 500;
            response["body"]["success"] = false;
            response["body"]["error"] = "invalid command response";
        } else {
            response["body"] = body;
        }
    }
    if (response.overflowed() || measureJson(response) > outbound::MAX_TEXT_BYTES) return "invalid_header";
    String text;
    serializeJson(response, text);
    if (!currentCommand()) return "stale_before_header";
    const uint32_t headerStart = millis();
    transfer.loopGapMs = headerStart - lastLoopReturnMs;
    const bool jpeg = command.binaryFrame && command.contentType == "image/jpeg";
    if (jpeg) snapshot_tls::begin();
    const bool headerSent = socket.sendTXT(text);
    if (jpeg) transfer.tlsFailure = snapshot_tls::finish();
    transfer.headerWriteMs = millis() - headerStart;
    if (!headerSent) return "header_write_failed";
    if (!currentCommand()) return "stale_after_header";
    if (!command.binaryFrame) return nullptr;
    transfer.binaryAttempted = true;
    transfer.frameBytes = command.binarySize + outbound::BINARY_HEADER_BYTES;
    transfer.rssiBefore = WiFi.RSSI();
    memset(stackchanWsSendTrace, 0, sizeof(stackchanWsSendTrace));
    const uint32_t start = millis();
    if (jpeg) snapshot_tls::begin();
    const bool sent = socket.sendBIN(command.binaryFrame, transfer.frameBytes);
    if (jpeg) transfer.tlsFailure = snapshot_tls::finish();
    transfer.binaryWriteMs = millis() - start;
    memcpy(transfer.trace, stackchanWsSendTrace, sizeof(transfer.trace));
    transfer.rssiAfter = WiFi.RSSI();
    transfer.wifiStatusAfter = WiFi.status();
    transfer.largestInternalBlock = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    return sent ? nullptr : "binary_write_failed";
}

static void outboundNetworkTask(void*) {
    // begin() clears authorization. Configure it afterwards and never log it.
    socket.beginSslWithCA(STACKCHAN_OUTBOUND_HOST, STACKCHAN_OUTBOUND_PORT,
                          "/stackchan/ws", STACKCHAN_OUTBOUND_CA_PEM, "");
    String authorization = String("Bearer ") + STACKCHAN_OUTBOUND_DEVICE_TOKEN;
    socket.setAuthorization(authorization.c_str());
    socket.setExtraHeaders("");
    socket.setReconnectInterval(5000);
    socket.enableHeartbeat(15000, 5000, 2);
    socket.onEvent(onSocketEvent);
    bool timeRequested = false;

    for (;;) {
        // READY is an acquire/release handoff; no request fields are read while
        // the main loop owns RUNNING, including during a connection timeout.
        Phase state = phase.load();
        if (state == Phase::READY) {
            const bool sameConnection = connected.load() && command.generation == generation.load();
            SnapshotTransfer done;
            const char* error = sameConnection ? sendResponse(done) : "connection_changed";
            if (command.binaryFrame && command.contentType == "image/jpeg") {
                memcpy(done.id, command.info.id, sizeof(done.id));
                done.result = error ? error : "written_to_socket";
                done.jpegBytes = command.binarySize;
                done.finishedUptimeMs = millis();
                done.commandMs = done.finishedUptimeMs - command.startedMs;
                portENTER_CRITICAL(&snapshotMux);
                lastSnapshot = done;
                portEXIT_CRITICAL(&snapshotMux);
            }
            if (sameConnection && error) closeConnection();
            releaseSlot();
        } else if (state == Phase::RECEIVING && !connected.load()) {
            releaseSlot();
        }

        const bool wifiReady = WiFi.status() == WL_CONNECTED;
        if (!wifiReady) {
            if (connected.load()) closeConnection();
        } else {
            if (!timeRequested) {
                configTime(0, 0, STACKCHAN_OUTBOUND_NTP_SERVER);
                timeRequested = true;
            }
            // Certificate validity needs a plausible clock. Never bypass TLS
            // verification when time sync or provisioning is unavailable.
            if (time(nullptr) >= 1704067200) socket.loop();
            lastLoopReturnMs = millis();
        }

        state = phase.load();
        if (connected.load()) {
            const uint32_t now = millis();
            if (state != Phase::IDLE && !currentCommand()) {
                closeConnection();
            } else if (state == Phase::RECEIVING && outbound::deadlineExpired(
                           now, command.startedMs, outbound::BINARY_TIMEOUT_MS)) {
                closeConnection();
            } else if (fragments.active() && outbound::deadlineExpired(
                           now, fragmentStartedMs, outbound::BINARY_TIMEOUT_MS)) {
                closeConnection();
            } else if (outbound::deadlineExpired(now, lastHeartbeatMs, outbound::HEARTBEAT_MS)) {
                lastHeartbeatMs = now;
                if (!socket.sendTXT("{\"type\":\"heartbeat\"}")) closeConnection();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

}  // namespace

void initOutboundService() {
    if (networkTask) return;
    if (!outbound::validConfiguration(STACKCHAN_OUTBOUND_ENABLED,
            STACKCHAN_OUTBOUND_HOST, STACKCHAN_OUTBOUND_PORT,
            STACKCHAN_OUTBOUND_DEVICE_TOKEN, STACKCHAN_OUTBOUND_CA_PEM)) {
        Serial.println("[OUTBOUND] Disabled (opt-in or TLS configuration missing/invalid)");
        return;
    }
    mbedtls_x509_crt ca;
    mbedtls_x509_crt_init(&ca);
    int parsed = mbedtls_x509_crt_parse(&ca,
        reinterpret_cast<const unsigned char*>(STACKCHAN_OUTBOUND_CA_PEM),
        strlen(STACKCHAN_OUTBOUND_CA_PEM) + 1);
    mbedtls_x509_crt_free(&ca);
    if (parsed != 0) {
        Serial.println("[OUTBOUND] Disabled (invalid CA certificate)");
        return;
    }
    if (xTaskCreatePinnedToCore(outboundNetworkTask, "outboundWss", 12288,
            nullptr, 1, &networkTask, 0) != pdPASS) {
        networkTask = nullptr;
        Serial.println("[OUTBOUND] Disabled (network task allocation failed)");
    }
}

void serviceOutboundCommands() {
    clearStaleOutboundPcm();
    Phase expected = Phase::QUEUED;
    if (!phase.compare_exchange_strong(expected, Phase::RUNNING)) return;
    if (currentCommand()) {
        executeFirmwareCommand(command);
    }
    phase.store(Phase::READY);
}

bool isOutboundGenerationCurrent(uint32_t commandGeneration) {
    return connected.load() && generation.load() == commandGeneration;
}

void appendLastSnapshotTransfer(JsonDocument& status) {
    portENTER_CRITICAL(&snapshotMux);
    const SnapshotTransfer copy = lastSnapshot;
    portEXIT_CRITICAL(&snapshotMux);
    if (!copy.result) return;
    JsonObject item = status["last_snapshot_transfer"].to<JsonObject>();
    item["request_id"] = String(copy.id);
    item["result"] = copy.result;
    item["jpeg_bytes"] = copy.jpegBytes;
    item["binary_write_ms"] = copy.binaryWriteMs;
    item["command_ms"] = copy.commandMs;
    item["finished_uptime_ms"] = copy.finishedUptimeMs;
    item["header_write_ms"] = copy.headerWriteMs;
    if (copy.tlsFailure.senderCode < 0) {
        item["tls_sender_code"] = copy.tlsFailure.senderCode;
        if (copy.tlsFailure.sawTls) item["tls_write_code"] = copy.tlsFailure.tlsCode;
        item["tls_write_kind"] = snapshot_tls::kind(copy.tlsFailure, MBEDTLS_ERR_SSL_WANT_READ,
                                                     MBEDTLS_ERR_SSL_WANT_WRITE);
    }
    item["loop_gap_ms"] = copy.loopGapMs;
    // Bytes the local TLS socket accepted; the relay may have received fewer.
    // The patch sets stage 3 only on traced success; packed sends leave stage 0.
    static const char* const stages[] = {nullptr, "frame_header", "payload", "none"};
    const uint32_t stage = copy.trace[TRACE_STAGE];
    const bool failed = stage == 1 || stage == 2;
    const bool completedChunk = (stage == 3 && copy.frameBytes > 0) ||
                                (stage == 2 && copy.trace[TRACE_FAILED_OFFSET] > 0);
    const auto setCounter = [&](const char* key, bool valid, SendTrace field) {
        if (valid) item[key] = copy.trace[field];
        else item[key] = nullptr;
    };
    item["write_failed_stage"] = stage < 4 ? stages[stage] : nullptr;
    setCounter("accepted_frame_bytes", failed || stage == 3, TRACE_ACCEPTED_BYTES);
    setCounter("failed_offset", failed, TRACE_FAILED_OFFSET);
    setCounter("failed_chunk_bytes", failed, TRACE_FAILED_CHUNK);
    setCounter("failed_write_ms", failed, TRACE_FAILED_WRITE_MS);
    setCounter("max_ok_write_ms", completedChunk, TRACE_MAX_OK_WRITE_MS);
    const uint32_t tcpSample = copy.trace[TRACE_TCP_CONNECTED];
    if (failed && (tcpSample == 1 || tcpSample == 2)) {
        item["tcp_connected_after_failure"] = tcpSample == 1;
    } else {
        item["tcp_connected_after_failure"] = nullptr;
    }
    if (!copy.binaryAttempted) return;
    item["frame_bytes"] = copy.frameBytes;
    item["rssi_before"] = copy.rssiBefore;
    item["rssi_after"] = copy.rssiAfter;
    item["wifi_status_after"] = copy.wifiStatusAfter;
    item["largest_internal_block"] = copy.largestInternalBlock;
}
