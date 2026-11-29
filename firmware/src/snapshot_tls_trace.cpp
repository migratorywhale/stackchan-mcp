#include "snapshot_tls_trace.h"

#include <Arduino.h>
#include <atomic>
#include <mbedtls/ssl.h>

struct sslclient_context;
namespace {
std::atomic<TaskHandle_t> owner{nullptr};
snapshot_tls::Observer observer;
bool watching() {
    const auto task = owner.load();
    return task && task == xTaskGetCurrentTaskHandle();
}
}

void snapshot_tls::begin() {
    observer = {};
    owner.store(xTaskGetCurrentTaskHandle());
}

snapshot_tls::Failure snapshot_tls::finish() {
    owner.store(nullptr);
    return observer.failure;
}

// Wrap the pinned Arduino-ESP32 2.0.17 C++ symbol at link time. The framework
// remains untouched; both calls run normally, with exactly their original result.
extern "C" int __real__Z13send_ssl_dataP17sslclient_contextPKhj(sslclient_context*, const uint8_t*, size_t);
extern "C" int __wrap__Z13send_ssl_dataP17sslclient_contextPKhj(sslclient_context* ctx, const uint8_t* data, size_t n) {
    const bool observe = watching();
    if (observe) observer.beginSend();
    const int rc = __real__Z13send_ssl_dataP17sslclient_contextPKhj(ctx, data, n);
    if (observe) observer.endSend(rc);
    return rc;
}

extern "C" int __real_mbedtls_ssl_write(mbedtls_ssl_context*, const unsigned char*, size_t);
extern "C" int __wrap_mbedtls_ssl_write(mbedtls_ssl_context* ctx, const unsigned char* data, size_t n) {
    const int rc = __real_mbedtls_ssl_write(ctx, data, n);
    if (watching()) observer.onTlsReturn(rc);
    return rc;
}
