"""Compile pinned C++ send and heartbeat methods offline; never patch installed dependencies."""

import hashlib
import json
import os
import runpy
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "firmware/scripts/websocket_limits.py"
LIBRARY = Path(os.environ.get("STACKCHAN_TEST_WEBSOCKETS_FIXTURE",
                              ROOT / "firmware/.pio/libdeps/m5stack-cores3/WebSockets"))
NAMES = ("WebSockets.h", "WebSockets.cpp", "WebSocketsClient.cpp")


class BuildEnv:
    def __init__(self, root):
        self.root = root
        self.middleware = []

    def AddBuildMiddleware(self, callback, pattern):
        self.middleware.append((callback, pattern))

    def subst(self, variable):
        assert variable == "$PROJECT_LIBDEPS_DIR"
        return str(self.root)


class BuildNode:
    def __init__(self, path):
        self.path = path

    def srcnode(self):
        return self

    def get_abspath(self):
        return str(self.path)


@pytest.fixture(scope="module")
def patch_module():
    env = BuildEnv(LIBRARY.parent.parent)
    return runpy.run_path(str(SCRIPT), init_globals={"Import": lambda _name: None, "env": env})


@pytest.fixture(scope="module")
def pinned_sources(patch_module):
    if not (LIBRARY / "library.json").is_file():
        pytest.skip("Local WebSockets 2.7.2 fixture absent; this test never downloads it")
    assert json.loads((LIBRARY / "library.json").read_text())["version"] == "2.7.2"
    originals = {}
    for name in NAMES:
        # Accept the existing build patches, but reconstruct unmodified upstream bodies.
        text = patch_module["patch_text"](name, (LIBRARY / "src" / name).read_text())
        for original, replacement, _marker, _count in patch_module["_PATCHES"][name]:
            text = text.replace(replacement, original)
        assert hashlib.sha256(text.encode()).hexdigest() == patch_module["_PINNED_SHA256"][name]
        originals[name] = text
    return originals


@pytest.fixture
def local_library(tmp_path, pinned_sources):
    library = tmp_path / "libdeps/test/WebSockets"
    (library / "src").mkdir(parents=True)
    (library / "library.json").write_text(json.dumps({"version": "2.7.2"}))
    for name, text in pinned_sources.items():
        (library / "src" / name).write_text(text)
    return library


def test_registers_both_source_middlewares(patch_module):
    registrations = patch_module["env"].middleware
    assert [pattern for _callback, pattern in registrations] == [
        "*/WebSockets/src/WebSockets.cpp", "*/WebSockets/src/WebSocketsClient.cpp",
    ]
    assert all(callback is patch_module["patch_websocket_sources"]
               for callback, _pattern in registrations)


@pytest.mark.parametrize("name", NAMES)
def test_patch_is_idempotent_and_preserves_prior_fixes(patch_module, pinned_sources, name):
    patch = patch_module["patch_text"]
    patched = patch(name, pinned_sources[name])
    assert patch(name, patched) == patched
    for _original, replacement, marker, count in patch_module["_PATCHES"][name]:
        assert patched.count(marker) == count
        assert patched.count(replacement) == count
    # This task deliberately leaves the independent 65535-byte framing edge unchanged.
    if name == "WebSockets.cpp":
        assert patched.count("length < 0xFFFF") == pinned_sources[name].count("length < 0xFFFF")


@pytest.mark.parametrize("name", NAMES)
@pytest.mark.parametrize("patched_first", [False, True])
def test_source_drift_is_rejected(patch_module, pinned_sources, name, patched_first):
    patch = patch_module["patch_text"]
    text = pinned_sources[name]
    if patched_first:
        text = patch(name, text)
    with pytest.raises(RuntimeError, match="source drift"):
        patch(name, text + "\n// unexpected local edit\n")
    original, replacement, _marker, _count = patch_module["_PATCHES"][name][-1]
    target = replacement if patched_first else original
    with pytest.raises(RuntimeError, match="source drift"):
        patch(name, text.replace(target, target + " // drift", 1))


@pytest.mark.parametrize("legacy", ["_PREVIOUS_BINARY_SEND", "_PREVIOUS_TRACED_SEND"])
def test_migrates_only_exact_previous_send_patch(patch_module, pinned_sources, legacy):
    name = "WebSockets.cpp"
    patch = patch_module["patch_text"]
    current = patch(name, pinned_sources[name])
    generated = patch_module["_TRACED_BINARY_SEND"]
    previous = current.replace(generated, patch_module[legacy])
    assert previous != current
    assert patch(name, previous) == current == patch(name, current)
    with pytest.raises(RuntimeError, match="source drift"):
        patch(name, previous.replace("const size_t chunk", "size_t chunk"))
    with pytest.raises(RuntimeError, match="source drift"):
        patch(name, previous.replace(patch_module["_PACKED_WRITE"], generated))


@pytest.mark.parametrize("name", NAMES)
def test_duplicate_or_damaged_markers_are_rejected(patch_module, pinned_sources, name):
    patch = patch_module["patch_text"]
    text = patch(name, pinned_sources[name])
    original, replacement, marker, _count = patch_module["_PATCHES"][name][-1]
    for damaged in (
        text + "\n" + replacement,
        text + "\n" + original,
        text.replace(marker, marker + " damaged", 1),
        text.replace(replacement, original, 1) + "\n// " + marker,
    ):
        with pytest.raises(RuntimeError, match="source drift"):
            patch(name, damaged)


@pytest.mark.parametrize("name", ["WebSockets.cpp", "WebSocketsClient.cpp"])
@pytest.mark.parametrize("version", ["2.7.1", "2.7.3", "2.7.2-local"])
def test_version_guard_does_not_write(patch_module, local_library, name, version):
    (local_library / "library.json").write_text(json.dumps({"version": version}))
    before = {path: path.read_bytes() for path in (local_library / "src").iterdir()}
    node = BuildNode(local_library / "src" / name)
    with pytest.raises(RuntimeError, match="version"):
        patch_module["patch_websocket_sources"](BuildEnv(local_library.parent.parent), node)
    assert all(path.read_bytes() == data for path, data in before.items())


def test_local_path_guard(patch_module, local_library, tmp_path):
    env = BuildEnv(tmp_path / "unrelated")
    node = BuildNode(local_library / "src/WebSocketsClient.cpp")
    with pytest.raises(RuntimeError, match="non-local"):
        patch_module["patch_websocket_sources"](env, node)
    env = BuildEnv(local_library.parent.parent)
    node = BuildNode(local_library / "src/WebSocketsServer.cpp")
    with pytest.raises(RuntimeError, match="non-local"):
        patch_module["patch_websocket_sources"](env, node)


def test_header_drift_cannot_partially_patch_common_source(patch_module, local_library):
    source = local_library / "src/WebSockets.cpp"
    header = source.with_name("WebSockets.h")
    header.write_text(header.read_text() + "\n// drift\n")
    original = source.read_bytes()
    with pytest.raises(RuntimeError, match="source drift"):
        patch_module["patch_websocket_sources"](
            BuildEnv(local_library.parent.parent), BuildNode(source))
    assert source.read_bytes() == original


@pytest.mark.parametrize("newline", ["\n", "\r\n"])
def test_middleware_only_changes_temp_copies_and_preserves_newlines(
    patch_module, local_library, pinned_sources, newline,
):
    installed = {name: (LIBRARY / "src" / name).read_bytes() for name in NAMES}
    env = BuildEnv(local_library.parent.parent)
    for name, text in pinned_sources.items():
        (local_library / "src" / name).write_bytes(text.replace("\n", newline).encode())
    for name in ("WebSockets.cpp", "WebSocketsClient.cpp"):
        node = BuildNode(local_library / "src" / name)
        assert patch_module["patch_websocket_sources"](env, node) is node
    after = {name: (local_library / "src" / name).read_bytes() for name in NAMES}
    for name in ("WebSocketsClient.cpp", "WebSockets.cpp"):
        patch_module["patch_websocket_sources"](env, BuildNode(local_library / "src" / name))
    for name in NAMES:
        assert (local_library / "src" / name).read_bytes() == after[name]
        assert (LIBRARY / "src" / name).read_bytes() == installed[name]
        assert after[name] == patch_module["patch_text"](
            name, pinned_sources[name]).replace("\n", newline).encode()


def extract_method(source, signature):
    """Extract C++ verbatim, through the closing brace at column zero."""
    assert source.count(signature) == 1
    start = source.index(signature)
    end = source.index("\n}", start) + len("\n}")
    return source[start:end]


CPP_SUPPORT = r"""
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <stdexcept>
#include <string>
#define NETWORK_ESP32 4
#ifndef WEBSOCKETS_NETWORK_TYPE
#define WEBSOCKETS_NETWORK_TYPE NETWORK_ESP32
#endif
#define NETWORK_ESP8266_ASYNC 0
#define NETWORK_WIFI_NINA 8
#define NETWORK_SAMD_SEED 9
#define NETWORK_UNOWIFIR4 7
#define WEBSOCKETS_NETWORK_CLASS FakeSocket
#define WEBSOCKETS_NETWORK_SSL_CLASS FakeSocket
#define ESP_ARDUINO_VERSION_VAL(a,b,c) (((a) << 16) | ((b) << 8) | (c))
#define ESP_ARDUINO_VERSION ESP_ARDUINO_VERSION_VAL(2,0,17)
#define SSL_FINGERPRINT_IS_SET false
#ifndef WEBSOCKETS_TCP_TIMEOUT
#define WEBSOCKETS_TCP_TIMEOUT 2000
#endif
#define NODEBUG_WEBSOCKETS
#define DEBUG_WEBSOCKETS(...)
#define WEBSOCKETS_YIELD()
using String = std::string;
static uint32_t nowMs = 100000;
uint32_t millis() { return nowMs; }
enum WSopcode_t { WSop_continuation, WSop_text, WSop_binary,
                  WSop_close = 8, WSop_ping = 9, WSop_pong = 10 };
enum { WSC_NOT_CONNECTED, WSC_HEADER, WSC_BODY, WSC_CONNECTED, WStype_CONNECTED };
struct FakeSocket {
    bool live = true;
    int reads = 0;
    std::deque<WSopcode_t> frames;
    bool connected() { return live; }
    int available() {
        if(!live) throw std::runtime_error("available after transport disconnect");
        return static_cast<int>(frames.size());
    }
    WSopcode_t take() {
        if(!live || frames.empty()) throw std::runtime_error("read after disconnect/empty");
        auto frame = frames.front(); frames.pop_front(); ++reads; return frame;
    }
    int connectMs = -1, setterArg = -1;
    bool caSet = false;
    bool connect(const char *, uint16_t) { return true; }
    bool connect(const char *, uint16_t, int32_t ms) { connectMs = ms; return true; }
    int setTimeout(uint32_t value) { setterArg = value; return 0; }
    void setNoDelay(bool) {}
    void setCACert(const char *) { caSet = true; }
    void setCertificate(const char *) {}
    void setPrivateKey(const char *) {}
    void setCACertBundle(const uint8_t *) {}
    void setInsecure() { throw std::runtime_error("unexpected insecure connection"); }
    bool verify(const char *, const char *) { return false; }
    String readStringUntil(char) { throw std::runtime_error("unexpected HTTP read"); }
    size_t readBytes(char *, size_t) { throw std::runtime_error("unexpected body read"); }
};
struct WSMessageHeader_t {
    WSopcode_t opCode = WSop_ping;
    size_t payloadLen = 0;
    bool fin = true, mask = false;
    uint8_t *maskKey = nullptr;
};
struct WSclient_t {
    FakeSocket *tcp = nullptr;
    FakeSocket *ssl = nullptr;
    bool isSSL = false;
    int status = WSC_CONNECTED;
    uint8_t cWsRXsize = 0;
    WSMessageHeader_t cWsHeaderDecode;
    String cUrl = "/test";
    uint32_t lastPing = 100000, pingInterval = 15000, pongTimeout = 5000;
    uint8_t disconnectTimeoutCount = 2, pongTimeoutCount = 1;
    bool pongReceived = false;
};
class WebSockets {
public:
    virtual ~WebSockets() = default;
    virtual void clientDisconnect(WSclient_t *) = 0;
    void clientDisconnect(WSclient_t *client, uint16_t) { clientDisconnect(client); }
    virtual void messageReceived(WSclient_t *, WSopcode_t, uint8_t *, size_t, bool) = 0;
    bool sendFrame(WSclient_t *, WSopcode_t, uint8_t *, size_t) { return true; }
    void headerDone(WSclient_t *);
    void handleWebsocketPayloadCb(WSclient_t *, bool, uint8_t *);
    void handleHBTimeout(WSclient_t *);
    void handleWebsocket(WSclient_t *client) {
        // Fake transport dispatch; the actual pinned payload callback handles Ping/Pong/Close.
        client->cWsHeaderDecode.opCode = client->tcp->take();
        handleWebsocketPayloadCb(client, true, nullptr);
    }
};
class WebSocketsClient : public WebSockets {
public:
    FakeSocket transport;
    WSclient_t _client;
    uint16_t _port = 80;
    uint32_t _lastConnectionFail = 0, _lastHeaderSent = 0, _reconnectInterval = 5000;
    String _host = "offline.invalid";
    String _fingerprint;
    const char *_CA_cert = "fixture", *_client_cert = nullptr, *_client_key = nullptr;
    const uint8_t *_CA_bundle = nullptr;
    int disconnects = 0, pings = 0, messages = 0, stopAtMessage = 0, stopKind = 0;
    int callbacks = 0;
    bool pingSucceeds = true, callbackSawReset = false;
    WebSocketsClient() { _client.tcp = &transport; }
    bool clientIsConnected(WSclient_t *client) {
        return client->tcp && client->tcp->connected() && client->status != WSC_NOT_CONNECTED;
    }
    void clientDisconnect(WSclient_t *client) override {
        ++disconnects; transport.live = false;
        client->status = WSC_NOT_CONNECTED; client->tcp = nullptr;
    }
    void clientDisconnect(WSclient_t *client, const char *) { clientDisconnect(client); }
    void messageReceived(WSclient_t *client, WSopcode_t, uint8_t *, size_t, bool) override {
        if(++messages != stopAtMessage) return;
        if(stopKind == 1) client->tcp = nullptr;
        if(stopKind == 2) client->status = WSC_NOT_CONNECTED;
        if(stopKind == 3) transport.live = false;
    }
    bool sendPing() {
        ++pings;
        if(pingSucceeds) _client.lastPing = millis();
        return pingSucceeds;
    }
    void runCbEvent(int, uint8_t *, size_t) {
        ++callbacks;
        callbackSawReset = _client.lastPing == millis() && _client.pongReceived &&
                           _client.pongTimeoutCount == 0 && _client.status == WSC_CONNECTED;
    }
    void connectedCb();
    void sendHeader(WSclient_t *) {}
    void connectFailedCb() {}
    void handleHeader(WSclient_t *, String *) { throw std::runtime_error("unexpected HTTP parser"); }
    void completeHandshake();
    void handleClientData();
    void handleHBPing();
    void loop();
};
"""

CPP_CASES = r"""
void require(bool condition, const char *message) {
    if(!condition) throw std::runtime_error(message);
}
void runCase(const std::string &name) {
    WebSocketsClient ws;
    nowMs = 106951; // Advance fake time across a blocked synchronous send; no wall-clock sleep.
    if(name == "timeout_args") {
        ws._client.tcp = nullptr;
        ws._client.isSSL = true;
        ws.loop(); // Fresh transport allocation, connect overload, then connectedCb().
        require(ws._client.status == WSC_HEADER && ws._client.tcp, "upgrade did not start");
#ifdef HAS_SSL
        require(ws._client.tcp == ws._client.ssl && ws._client.ssl->caSet, "expected CA/TLS path");
#endif
        std::cout << ws._client.tcp->connectMs << " " << ws._client.tcp->setterArg << "\n";
        delete ws._client.tcp;
    } else if(name == "lost_pong_reset") {
        nowMs = 116001;
        ws.transport.frames = {WSop_pong};
        ws.loop();
        require(ws._client.pongTimeoutCount == 0, "received Pong lost its strike reset");
        require(ws.pings == 1, "elapsed ping interval must still send Ping");
        nowMs = 121002; ws.loop();
        require(ws.disconnects == 0 && ws._client.pongTimeoutCount == 1,
                "fresh Ping's first timeout inherited a previous strike");
    } else if(name == "backlog_strike_one") {
        ws.transport.frames = {WSop_ping, WSop_pong}; ws.loop();
        require(ws.disconnects == 0, "closed before buffered Pong");
        require(ws.transport.reads == 2 && ws._client.pongTimeoutCount == 0,
                "did not drain/reset buffered Pong");
    } else if(name == "count_zero_control") {
        ws._client.pongTimeoutCount = 0;
        ws.transport.frames = {WSop_ping, WSop_pong}; ws.loop(); ws.loop();
        require(ws.disconnects == 0 && ws.transport.reads == 2, "zero-strike control closed");
    } else if(name == "pong_first_control") {
        ws.transport.frames = {WSop_pong}; ws.loop();
        require(ws.disconnects == 0 && ws._client.pongTimeoutCount == 0,
                "Pong-first control failed");
    } else if(name == "missing_pong") {
        ws._client.pongTimeoutCount = 0;
        nowMs = 105001; ws.loop();
        require(ws.disconnects == 0 && ws._client.pongTimeoutCount == 1, "first timeout");
        nowMs = 105011; ws.loop();
        require(ws.pings == 1, "retry Ping missing");
        nowMs = 110012; ws.loop();
        require(ws.disconnects == 1 && ws._client.pongTimeoutCount == 2, "missing Pong not closed");
    } else if(name == "bounded_drain") {
        ws.transport.frames.assign(10, WSop_ping); ws.transport.frames.push_back(WSop_pong);
        ws.loop();
        require(ws.transport.reads == 9 && ws.transport.frames.size() == 2, "unbounded/wrong drain");
        require(ws.disconnects == 0 && ws.pings == 0 && ws._client.pongTimeoutCount == 1 &&
                ws._client.lastPing == 100000, "heartbeat evaluated while backlog remained");
        ws.loop();
        require(ws.transport.reads == 11 && ws.disconnects == 0 && ws._client.pongTimeoutCount == 0,
                "next loop failed to reach Pong");
    } else if(name == "backlog_without_pong") {
        ws.transport.frames.assign(20, WSop_ping);
        ws.loop(); ws.loop();
        require(ws.transport.reads == 18 && ws.disconnects == 0, "did not bound/defer backlog");
        ws.loop();
        require(ws.transport.reads == 20 && ws.disconnects == 1, "empty backlog hid missing Pong");
    } else if(name == "reconnect_reset") {
        nowMs = 200000; ws._client.status = WSC_HEADER; ws._client.pongTimeoutCount = 2;
        ws.completeHandshake();
        require(ws.callbacks == 1 && ws.callbackSawReset, "connected callback saw stale heartbeat");
        nowMs = 205001; ws.loop();
        require(ws.disconnects == 0 && ws.pings == 0 && ws._client.pongTimeoutCount == 0,
                "timed out before first post-reconnect Ping");
        nowMs = 215001; ws.loop();
        require(ws.pings == 1 && !ws._client.pongReceived, "normal Ping cadence changed");
        nowMs = 220002; ws.loop();
        require(ws.disconnects == 0 && ws._client.pongTimeoutCount == 1,
                "reconnect retained previous strikes");
    } else if(name == "disconnect_guards") {
        for(int position : {1, 2}) {
            for(int kind : {1, 2, 3}) {
                WebSocketsClient guarded;
                guarded.stopAtMessage = position; guarded.stopKind = kind;
                guarded.transport.frames.assign(6, WSop_ping); guarded.loop();
                require(guarded.transport.reads == position && guarded.pings == 0 &&
                        guarded._client.pongTimeoutCount == 1, "read/HB after callback disconnect");
            }
            WebSocketsClient closed;
            if(position == 2) closed.transport.frames.push_back(WSop_ping);
            closed.transport.frames.push_back(WSop_close);
            closed.transport.frames.push_back(WSop_pong); closed.loop();
            require(closed.transport.reads == position && closed.disconnects == 1,
                    "read after Close callback");
        }
    } else if(name == "failed_ping_guard") {
        nowMs = 116001; ws.pingSucceeds = false; ws.loop();
        require(ws.disconnects == 1 && ws._client.pongTimeoutCount == 1,
                "heartbeat evaluated after failed Ping disconnected");
    } else {
        throw std::runtime_error("unknown fixture case");
    }
}
int main(int argc, char **argv) {
    try {
        if(argc != 2) throw std::runtime_error("expected one case");
        runCase(argv[1]); std::cout << argv[1] << " passed\n"; return 0;
    } catch(const std::exception &error) {
        std::cerr << error.what() << '\n'; return 1;
    }
}
"""


def cpp_fixture(sources):
    common = sources["WebSockets.cpp"]
    client = sources["WebSocketsClient.cpp"]
    methods = [
        extract_method(common, "void WebSockets::headerDone("),
        extract_method(common, "void WebSockets::handleWebsocketPayloadCb("),
        extract_method(common, "void WebSockets::handleHBTimeout("),
        extract_method(client, "void WebSocketsClient::loop("),
        extract_method(client, "void WebSocketsClient::connectedCb("),
        extract_method(client, "void WebSocketsClient::handleClientData("),
        extract_method(client, "void WebSocketsClient::handleHBPing("),
    ]
    # Only the success block is needed from the HTTP parser, verbatim including callback order.
    handshake = extract_method(client, "void WebSocketsClient::handleHeader(")
    start = handshake.index("            headerDone(client);")
    callback = "            runCbEvent(WStype_CONNECTED, (uint8_t *)client->cUrl.c_str(), client->cUrl.length());"
    end = handshake.index(callback, start) + len(callback)
    methods.append("void WebSocketsClient::completeHandshake() {\n"
                   "    WSclient_t *client = &_client;\n" + handshake[start:end] + "\n}")
    return CPP_SUPPORT + "\n\n".join(methods) + CPP_CASES


def compile_fixture(directory, name, code, *flags):
    compiler = shutil.which("c++")
    if compiler is None:
        pytest.skip("C++ compiler absent; compiled WebSockets fixture cannot run")
    source = directory / f"{name}.cpp"
    source.write_text(code)
    binary = directory / name
    result = subprocess.run(  # noqa: S603 - local compiler, generated fixture, no shell/network.
        [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", *flags, str(source), "-o", str(binary)],
        capture_output=True, text=True, timeout=30, check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    return binary


@pytest.fixture(scope="module")
def cpp_binaries(tmp_path_factory, patch_module, pinned_sources):
    directory = tmp_path_factory.mktemp("websocket-heartbeat-cpp")
    binaries = {}
    for variant in ("upstream", "patched"):
        sources = pinned_sources if variant == "upstream" else {
            name: patch_module["patch_text"](name, text) for name, text in pinned_sources.items()
        }
        binaries[variant] = compile_fixture(directory, variant, cpp_fixture(sources))
    return binaries


def run_case(binary, case):
    return subprocess.run(  # noqa: S603 - executable just compiled from the local pinned fixture.
        [str(binary), case], capture_output=True, text=True, timeout=5, check=False,
    )


@pytest.mark.parametrize("case", [
    "lost_pong_reset", "backlog_strike_one", "bounded_drain", "backlog_without_pong",
    "reconnect_reset", "disconnect_guards", "failed_ping_guard",
])
def test_compiled_regression_fails_upstream_and_passes_patched(cpp_binaries, case):
    before = run_case(cpp_binaries["upstream"], case)
    after = run_case(cpp_binaries["patched"], case)
    assert before.returncode == 1, before.stdout + before.stderr
    assert after.returncode == 0, after.stdout + after.stderr


@pytest.mark.parametrize("case", ["count_zero_control", "pong_first_control", "missing_pong"])
def test_compiled_controls_pass_before_and_after(cpp_binaries, case):
    for binary in cpp_binaries.values():
        result = run_case(binary, case)
        assert result.returncode == 0, result.stdout + result.stderr


@pytest.mark.parametrize(("patched", "esp32", "ms", "expected"), [
    (False, True, 2000, "2000 2000"),  # upstream passes milliseconds to the seconds setter
    (True, True, 2000, "2000 2"),
    (True, True, 1001, "1001 2"),  # positive fractional seconds must not round down
    (True, True, 1, "1 1"),
    (True, True, 0, "0 0"),
    (True, False, 2000, "-1 2000"),  # two-argument connect; native setter unchanged
])
def test_compiled_post_connect_timeout(patch_module, pinned_sources, tmp_path, patched, esp32, ms, expected):
    sources = dict(pinned_sources)
    if patched:
        sources["WebSocketsClient.cpp"] = patch_module["patch_text"](
            "WebSocketsClient.cpp", sources["WebSocketsClient.cpp"])
    flags = ["-DESP32", "-DHAS_SSL"] if esp32 else ["-DWEBSOCKETS_NETWORK_TYPE=2"]
    binary = compile_fixture(tmp_path, "timeout", cpp_fixture(sources), f"-DWEBSOCKETS_TCP_TIMEOUT={ms}", *flags)
    result = run_case(binary, "timeout_args")
    assert result.returncode == 0, result.stderr
    assert result.stdout.splitlines() == [expected, "timeout_args passed"]


SEND_SUPPORT = r"""
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
#define NETWORK_ESP32 4
#define WEBSOCKETS_MAX_HEADER_SIZE 14
#define WEBSOCKETS_TCP_TIMEOUT 2000
#define WEBSOCKETS_USE_BIG_MEM
#define GET_FREE_HEAP 8000
#define NODEBUG_WEBSOCKETS
#define DEBUG_WEBSOCKETS(...)
#define WEBSOCKETS_YIELD()
#define bit(n) (1U << (n))
long random(long) { return 42; }
unsigned long clockMs = 0;
unsigned long millis() { return clockMs; }
enum WSopcode_t { WSop_text = 1, WSop_binary = 2, WSop_ping = 9 };
enum { WSC_CONNECTED };
struct Transport {
    size_t stopAt = SIZE_MAX, maxReturn = SIZE_MAX, maxRequest = SIZE_MAX;
    bool live = true, disconnectOnStall = false;
    Transport **detachOnStall = nullptr;
    std::vector<size_t> requests;
    std::vector<uint8_t> wire;
    bool connected() const { return live; }
    size_t write(const uint8_t *p, size_t n) {
        requests.push_back(n);
        size_t accepted = n > maxRequest ? 0 : std::min({n, maxReturn, stopAt - wire.size()});
        if(!accepted && detachOnStall) *detachOnStall = nullptr;
        else if(!accepted && disconnectOnStall) live = false;
        else if(!accepted) clockMs += WEBSOCKETS_TCP_TIMEOUT + 1;
        wire.insert(wire.end(), p, p + accepted);
        return accepted;
    }
};
struct WSclient_t {
    Transport *tcp;
    int status = WSC_CONNECTED;
    bool cIsClient = true;
#if WEBSOCKETS_NETWORK_TYPE == NETWORK_ESP32
    bool isSSL = true;
#endif
};
struct WebSockets {
    uint8_t createHeader(uint8_t *, WSopcode_t, size_t, bool, uint8_t[4], bool);
    size_t write(WSclient_t *, uint8_t *, size_t);
    bool sendFrame(WSclient_t *, WSopcode_t, uint8_t *, size_t, bool, bool);
};
struct WebSocketsClient : WebSockets {
    WSclient_t _client;
    bool clientIsConnected(WSclient_t *c) { return c->tcp->connected(); }
    bool sendBIN(uint8_t *, size_t, bool = false);
};
"""

SEND_MAIN = r"""
int main(int argc, char **argv) {
    if(argc != 2) return 2;
    std::string mode(argv[1]);
    std::vector<uint8_t> data(std::istreambuf_iterator<char>(std::cin), {});
    Transport tcp;
    WebSocketsClient ws;
    ws._client.tcp = &tcp;
    ws._client.cIsClient = mode != "server";
#if WEBSOCKETS_NETWORK_TYPE == NETWORK_ESP32
    ws._client.isSSL = mode != "plain";
#endif
    if(mode == "bounded") tcp.maxRequest = 2048;
    if(mode == "short_success") tcp.maxReturn = 317;
    if(mode == "header_stall") tcp.stopAt = 3;
    if(mode == "payload_stall") tcp.stopAt = 8 + 2048 + 137;
    if(mode == "header_disconnect") { tcp.stopAt = 3; tcp.disconnectOnStall = true; }
    if(mode == "header_detached") { tcp.stopAt = 3; tcp.detachOnStall = &ws._client.tcp; }
    if(mode == "already_disconnected") tcp.live = false;
    size_t length = data.size();
    bool reserved = mode == "reserved";
    if(reserved) data.insert(data.begin(), WEBSOCKETS_MAX_HEADER_SIZE, 0xcc);
    bool ok = mode == "text" || mode == "ping"
        ? ws.sendFrame(&ws._client, mode == "text" ? WSop_text : WSop_ping, data.data(), length, true, false)
        : ws.sendBIN(data.data(), length, reserved);
    std::cout << ok << '\n';
    lastSnapshot.result = ok ? "written_to_socket" : "binary_write_failed";
    lastSnapshot.binaryAttempted = true;
    lastSnapshot.frameBytes = length;
    if(!ok && mode == "payload_stall") lastSnapshot.tlsFailure = {-1, MBEDTLS_ERR_SSL_WANT_WRITE, true};
    memcpy(lastSnapshot.trace, stackchanWsSendTrace, sizeof(lastSnapshot.trace));
    JsonDocument status;
    appendLastSnapshotTransfer(status);
    serializeJson(status, std::cout);
    std::cout << '\n';
    for(auto n : tcp.requests) std::cout << n << ' ';
    std::cout << '\n';
    if(!tcp.wire.empty()) std::cout.write(reinterpret_cast<const char *>(tcp.wire.data()), tcp.wire.size());
}
"""


@pytest.fixture(scope="module")
def send_binaries(tmp_path_factory, pinned_sources, patch_module):
    directory = tmp_path_factory.mktemp("websocket-send-cpp")
    # Use the firmware's actual trace symbol, layout and JSON writer, without ESP hardware.
    firmware = (ROOT / "firmware/src/outbound_service.cpp").read_text()
    trace_symbol = next(line for line in firmware.splitlines()
                        if line.startswith("uint32_t stackchanWsSendTrace["))
    diagnostics = "\n".join(["""
#include <ArduinoJson.h>
#include "snapshot_tls_trace.h"
constexpr int MBEDTLS_ERR_SSL_WANT_READ = -0x6900, MBEDTLS_ERR_SSL_WANT_WRITE = -0x6880;
using String = std::string;
namespace outbound { constexpr size_t ID_BYTES = 32; }
#define portENTER_CRITICAL(mux)
#define portEXIT_CRITICAL(mux)
""", trace_symbol, extract_method(firmware, "enum SendTrace :") + ";",
        extract_method(firmware, "struct SnapshotTransfer {") + ";",
        "static SnapshotTransfer lastSnapshot;", extract_method(firmware, "void appendLastSnapshotTransfer("),
    ])
    arduinojson = LIBRARY.parent / "ArduinoJson/src"
    if not (arduinojson / "ArduinoJson.h").is_file():
        arduinojson = ROOT / "firmware/.pio/libdeps/native/ArduinoJson/src"
    binaries = {}
    for variant, network in (("upstream", 4), ("patched", 4), ("other_network", 1)):
        common = pinned_sources["WebSockets.cpp"]
        if variant != "upstream":
            common = patch_module["patch_text"]("WebSockets.cpp", common)
        methods = [extract_method(common, signature) for signature in (
            "uint8_t WebSockets::createHeader(", "bool WebSockets::sendFrame(",
            "size_t WebSockets::write(WSclient_t * client, uint8_t *",
        )]
        methods.append(extract_method(pinned_sources["WebSocketsClient.cpp"],
                                      "bool WebSocketsClient::sendBIN(uint8_t *"))
        code = "\n".join([SEND_SUPPORT, diagnostics, *methods, SEND_MAIN])
        binaries[variant] = compile_fixture(directory, variant, code, "-isystem", str(arduinojson),
                                            "-I", str(ROOT / "firmware/src"),
                                            f"-DWEBSOCKETS_NETWORK_TYPE={network}")
    return binaries


@pytest.fixture(scope="module")
def photo_response():
    def segment(marker, data):
        return bytes((0xff, marker)) + (len(data) + 2).to_bytes(2, "big") + data

    # Baseline grayscale JPEG: 320x240, one zero DC and one EOB bit per 8x8 block.
    counts = bytes([1]) + bytes(15)
    image = (segment(0xdb, b"\x00" + bytes([1]) * 64)
             + segment(0xc0, bytes.fromhex("08 00f0 0140 01 01 11 00"))
             + segment(0xc4, b"\x00" + counts + b"\x00\x10" + counts + b"\x00")
             + segment(0xda, bytes.fromhex("01 01 00 00 3f 00")) + bytes(300) + b"\xff\xd9")
    # A legal JPEG comment gives an exact size with varied bytes across transport boundaries.
    padding = 12698 - 2 - 4 - len(image)
    jpeg = b"\xff\xd8" + segment(0xfe, bytes(i % 251 for i in range(padding))) + image
    assert len(jpeg) == 12698
    return b"SCB1" + b"0123456789abcdef" * 2 + jpeg


def send_case(binary, mode, data):
    result = subprocess.run(  # noqa: S603 - offline C++ fixture, stdin is synthetic.
        [str(binary), mode], input=data, capture_output=True, timeout=5, check=True,
    )
    ok, status, calls, wire = result.stdout.split(b"\n", 3)
    transfer = json.loads(status, parse_constant=pytest.fail)["last_snapshot_transfer"]
    return ok == b"1", list(map(int, calls.split())), wire, transfer


def assert_photo_wire(wire, payload, body_size):
    assert wire[:4] == b"\x82\xfe" + len(payload).to_bytes(2, "big")  # FIN, BIN, masked
    assert len(wire) == 8 + body_size
    key = wire[4:8]
    assert bytes(byte ^ key[i % 4] for i, byte in enumerate(wire[8:])) == payload[:body_size]


@pytest.mark.parametrize("mode", ["bounded", "reserved", "short_success"])
def test_photo_is_one_frame_with_bounded_tls_writes(send_binaries, photo_response, mode):
    if mode == "bounded":
        ok, calls, _, _ = send_case(send_binaries["upstream"], mode, photo_response)
        assert not ok and max(calls) == len(photo_response)
    ok, calls, wire, status = send_case(send_binaries["patched"], mode, photo_response)
    assert ok and max(calls) <= 2048
    if mode != "short_success":
        assert calls == [8] + [2048] * 6 + [446]
    assert_photo_wire(wire, photo_response, len(photo_response))
    assert status["write_failed_stage"] == "none"
    assert "tls_sender_code" not in status and "tls_write_code" not in status
    assert status["accepted_frame_bytes"] == len(photo_response)
    assert type(status["max_ok_write_ms"]) is int and status["max_ok_write_ms"] == 0
    for key in ("failed_offset", "failed_chunk_bytes", "failed_write_ms", "tcp_connected_after_failure"):
        assert status[key] is None


def test_short_photo_header_stops_before_payload(send_binaries, photo_response):
    ok, calls, _, _ = send_case(send_binaries["upstream"], "header_stall", photo_response)
    assert not ok and len(photo_response) in calls
    ok, calls, wire, status = send_case(send_binaries["patched"], "header_stall", photo_response)
    assert not ok and calls == [8, 5] and len(wire) == 3
    assert status["write_failed_stage"] == "frame_header"
    assert status["accepted_frame_bytes"] == status["failed_offset"] == 0
    assert status["failed_chunk_bytes"] == 8 and status["failed_write_ms"] == 2001
    assert status["max_ok_write_ms"] is None
    assert status["tcp_connected_after_failure"] is True


def test_partial_photo_payload_stops_without_replay(send_binaries, photo_response):
    ok, calls, wire, status = send_case(send_binaries["patched"], "payload_stall", photo_response)
    assert not ok and calls == [8, 2048, 2048, 2048 - 137]
    assert_photo_wire(wire, photo_response, 2048 + 137)
    assert status["write_failed_stage"] == "payload"
    assert (status["tls_sender_code"], status["tls_write_code"], status["tls_write_kind"]) == (-1, -0x6880, "want_write")
    assert status["accepted_frame_bytes"] == 2048 + 137
    assert status["failed_offset"] == status["failed_chunk_bytes"] == 2048
    assert status["failed_write_ms"] == 2001 and status["max_ok_write_ms"] == 0
    assert status["tcp_connected_after_failure"] is True


@pytest.mark.parametrize(("mode", "expected"), [("header_disconnect", False), ("header_detached", None)])
def test_connection_after_failure_requires_a_socket_sample(send_binaries, photo_response, mode, expected):
    ok, _, _, status = send_case(send_binaries["patched"], mode, photo_response)
    assert not ok and status["write_failed_stage"] == "frame_header"
    assert status["tcp_connected_after_failure"] is expected and status["failed_write_ms"] == 0


@pytest.mark.parametrize(("mode", "expected_ok"), [("packed", True), ("already_disconnected", False)])
def test_bypassed_trace_is_null(send_binaries, mode, expected_ok):
    payload = b"s" * 800
    ok, calls, wire, status = send_case(send_binaries["patched"], mode, payload)
    assert ok is expected_ok and status["frame_bytes"] == 800
    assert calls == ([808] if ok else [])
    if ok:
        assert_photo_wire(wire, payload, len(payload))
    for key in ("write_failed_stage", "accepted_frame_bytes", "failed_offset", "failed_chunk_bytes",
                "failed_write_ms", "max_ok_write_ms", "tcp_connected_after_failure"):
        assert status[key] is None


@pytest.mark.parametrize("mode", ["plain", "server", "text", "ping", "small_binary", "other_network"])
def test_unaffected_send_paths_match_upstream(send_binaries, photo_response, mode):
    data = {"text": b"t" * 12698, "ping": b"ping", "small_binary": b"small"}.get(mode, photo_response)
    variant = "other_network" if mode == "other_network" else "patched"
    before = send_case(send_binaries["upstream"], mode, data)
    assert before[0] and send_case(send_binaries[variant], mode, data) == before
