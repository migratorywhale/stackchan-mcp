"""Run the firmware's two write observers with a fake TLS driver and scheduler."""

import shutil
import subprocess
from pathlib import Path

import pytest


def test_only_active_photo_task_records_and_returns_are_unchanged(tmp_path):
    compiler = shutil.which("c++")
    if not compiler:
        pytest.skip("C++ compiler unavailable")
    src = Path(__file__).resolve().parents[1] / "firmware/src"
    (tmp_path / "Arduino.h").write_text("""
#include <cstddef>
#include <cstdint>
using TaskHandle_t = void*;
TaskHandle_t xTaskGetCurrentTaskHandle();
""")
    (tmp_path / "mbedtls").mkdir()
    (tmp_path / "mbedtls/ssl.h").write_text("struct mbedtls_ssl_context {};\n")
    fixture = tmp_path / "driver.cpp"
    fixture.write_text("""
#include "snapshot_tls_trace.h"
#include <Arduino.h>
#include <mbedtls/ssl.h>
#include <cassert>
struct sslclient_context {};
int tasks[2], task = 0, tls = -0x6880, sender = -1, calls = 0;
void* xTaskGetCurrentTaskHandle() { return &tasks[task]; }
extern "C" int __wrap_mbedtls_ssl_write(mbedtls_ssl_context*, const unsigned char*, size_t);
extern "C" int __wrap__Z13send_ssl_dataP17sslclient_contextPKhj(sslclient_context*, const uint8_t*, size_t);
extern "C" int __real_mbedtls_ssl_write(mbedtls_ssl_context*, const unsigned char*, size_t) {
    ++calls;
    return tls;
}
extern "C" int __real__Z13send_ssl_dataP17sslclient_contextPKhj(sslclient_context*, const uint8_t*, size_t) {
    assert(__wrap_mbedtls_ssl_write(nullptr, nullptr, 0) == tls);
    return sender;
}
int main() {
    const auto send = [] { return __wrap__Z13send_ssl_dataP17sslclient_contextPKhj(nullptr, nullptr, 0); };
    snapshot_tls::begin();
    assert(send() == -1);
    task = 1; tls = -14; sender = -14;
    assert(send() == -14);
    task = 0;
    auto f = snapshot_tls::finish();
    assert(f.sawTls && f.tlsCode == -0x6880 && f.senderCode == -1);
    assert(send() == -14);  // Unarmed: forwarded but not observed.
    snapshot_tls::begin();
    auto empty = snapshot_tls::finish();
    assert(!empty.sawTls && empty.senderCode == 0);
    snapshot_tls::begin();
    tls = sender = 32;
    assert(send() == 32);
    assert(!snapshot_tls::finish().sawTls);
    assert(calls == 4);
}
""")
    binary = tmp_path / "driver"
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(tmp_path),  # noqa: S603 - fixed local fixture
                    "-I", str(src), str(src / "snapshot_tls_trace.cpp"), str(fixture), "-o", str(binary)],
                   check=True, timeout=30)
    subprocess.run([str(binary)], check=True, timeout=5)  # noqa: S603 - freshly built offline fixture
