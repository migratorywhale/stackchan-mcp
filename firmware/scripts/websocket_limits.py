"""Apply guarded frame-buffer, binary send, and heartbeat fixes to local WebSockets 2.7.2."""

import hashlib
import json
from pathlib import Path

Import("env")  # noqa: F821 - SCons injects Import and the requested environment.


_FRAME_LIMIT = "#define WEBSOCKETS_MAX_DATA_SIZE (15 * 1024)"
_RECEIVE_ALLOC = "payload = (uint8_t *)malloc(header->payloadLen + 1);"
_PACKED_WRITE = """    if(headerToPayload) {
        // header has be added to payload"""
_PONG = """                client->pongReceived = true;
                messageReceived(client, header->opCode, payload, header->payloadLen, header->fin);"""
_CONNECTED = """            headerDone(client);

            runCbEvent(WStype_CONNECTED, (uint8_t *)client->cUrl.c_str(), client->cUrl.length());"""
_SOCKET_TIMEOUT = """    // set Timeout for readBytesUntil and readStringUntil
    _client.tcp->setTimeout(WEBSOCKETS_TCP_TIMEOUT);"""
_LOOP = """        handleClientData();
        WEBSOCKETS_YIELD();
        if(_client.status == WSC_CONNECTED) {
            handleHBPing();
            handleHBTimeout(&_client);
        }"""

# The binary send patch as shipped before the send trace. An already patched
# libdeps copy is reverted to upstream first so the build does not need a clean.
_PREVIOUS_BINARY_SEND = """#if (WEBSOCKETS_NETWORK_TYPE == NETWORK_ESP32)
    // Stackchan bounded TLS binary send. Internally packed frames are already < 1400 + 14 bytes.
    if(client->cIsClient && client->isSSL && opcode == WSop_binary && !useInternBuffer) {
        if(write(client, headerPtr, headerSize) != headerSize) {
            return false;
        }
        if(headerToPayload) {
            payloadPtr += WEBSOCKETS_MAX_HEADER_SIZE;
        }
        for(size_t offset = 0; payloadPtr && offset < length;) {
            const size_t remaining = length - offset;
            const size_t chunk = remaining > 2048 ? 2048 : remaining;
            if(write(client, payloadPtr + offset, chunk) != chunk) {
                return false;
            }
            offset += chunk;
        }
        return true;
    }
#endif
""" + _PACKED_WRITE

_TCP_SAMPLE = "trace[6] = client->tcp ? (client->tcp->connected() ? 1 : 2) : 0;"
_SUCCESS_STAGE = "        trace[0] = 3; // Observed success; zero means unobserved.\n"
_TRACED_BINARY_SEND = """#if (WEBSOCKETS_NETWORK_TYPE == NETWORK_ESP32)
    // Stackchan bounded TLS binary send. Internally packed frames are already < 1400 + 14 bytes.
    if(client->cIsClient && client->isSSL && opcode == WSop_binary && !useInternBuffer) {
        // Defined by the firmware (outbound_service.cpp); indexes must match SendTrace there.
        extern uint32_t stackchanWsSendTrace[7];
        uint32_t * trace = stackchanWsSendTrace;
        for(uint8_t field = 0; field < 7; ++field) {
            trace[field] = 0;
        }
        unsigned long writeStarted = millis();
        size_t accepted = write(client, headerPtr, headerSize);
        if(accepted != headerSize) {
            trace[0] = 1;
            trace[3] = headerSize;
            trace[4] = millis() - writeStarted;
            """ + _TCP_SAMPLE + """
            return false;
        }
        if(headerToPayload) {
            payloadPtr += WEBSOCKETS_MAX_HEADER_SIZE;
        }
        for(size_t offset = 0; payloadPtr && offset < length;) {
            const size_t remaining = length - offset;
            const size_t chunk = remaining > 2048 ? 2048 : remaining;
            writeStarted = millis();
            accepted = write(client, payloadPtr + offset, chunk);
            const uint32_t elapsed = millis() - writeStarted;
            if(accepted != chunk) {
                trace[0] = 2;
                trace[1] = offset + accepted;
                trace[2] = offset;
                trace[3] = chunk;
                trace[4] = elapsed;
                """ + _TCP_SAMPLE + """
                return false;
            }
            if(elapsed > trace[5]) {
                trace[5] = elapsed;
            }
            offset += chunk;
        }
        trace[1] = length;
""" + _SUCCESS_STAGE + """        return true;
    }
#endif
""" + _PACKED_WRITE

# Recognize only the exact earlier generated trace, which conflated missing and zero.
_PREVIOUS_TRACED_SEND = _TRACED_BINARY_SEND.replace(_SUCCESS_STAGE, "").replace(
    _TCP_SAMPLE, "trace[6] = client->tcp && client->tcp->connected();")

# Each tuple is (upstream text, patched text, unique marker, occurrence count).
_PATCHES = {
    "WebSockets.h": [
        (_FRAME_LIMIT, "#ifndef WEBSOCKETS_MAX_DATA_SIZE\n" + _FRAME_LIMIT
         + "\n#endif // Stackchan bounded frame override", "Stackchan bounded frame override", 6),
    ],
    "WebSockets.cpp": [
        (_PACKED_WRITE, _TRACED_BINARY_SEND, "Stackchan bounded TLS binary send", 1),
        (_RECEIVE_ALLOC, "#if defined(ESP32)\n"
         "        payload = (uint8_t *)ps_malloc(header->payloadLen + 1);\n"
         "#else\n        " + _RECEIVE_ALLOC + "\n#endif // Stackchan PSRAM receive buffer",
         "Stackchan PSRAM receive buffer", 1),
        (_PONG, """                client->pongReceived = true;
                client->pongTimeoutCount = 0; // Stackchan heartbeat pong reset
                messageReceived(client, header->opCode, payload, header->payloadLen, header->fin);""",
         "Stackchan heartbeat pong reset", 1),
    ],
    "WebSocketsClient.cpp": [
        (_SOCKET_TIMEOUT, """#if (WEBSOCKETS_NETWORK_TYPE == NETWORK_ESP32)
    // Stackchan ESP32 socket timeout: this setter takes whole seconds, unlike connect().
    constexpr uint32_t timeoutMs = WEBSOCKETS_TCP_TIMEOUT;
    _client.tcp->setTimeout(timeoutMs / 1000U + (timeoutMs % 1000U != 0));
#else
""" + _SOCKET_TIMEOUT + """
#endif""", "Stackchan ESP32 socket timeout", 1),
        (_CONNECTED, """            headerDone(client);
            // Stackchan heartbeat reconnect reset
            client->lastPing = millis();
            client->pongReceived = true;
            client->pongTimeoutCount = 0;

            runCbEvent(WStype_CONNECTED, (uint8_t *)client->cUrl.c_str(), client->cUrl.length());""",
         "Stackchan heartbeat reconnect reset", 1),
        (_LOOP, """        handleClientData();
        WEBSOCKETS_YIELD();
        // Stackchan heartbeat bounded receive drain
        for(uint8_t extraFrames = 0; extraFrames < 8 &&
            _client.status == WSC_CONNECTED && _client.tcp &&
            _client.tcp->connected() && _client.tcp->available() > 0; ++extraFrames) {
            handleClientData();
            WEBSOCKETS_YIELD();
        }
        if(_client.status != WSC_CONNECTED || !_client.tcp || !_client.tcp->connected()) {
            return;
        }
        // A queued Pong must be processed before declaring its heartbeat lost.
        if(_client.tcp->available() > 0) {
            return;
        }
        handleHBPing();
        if(_client.status == WSC_CONNECTED && _client.tcp && _client.tcp->connected()) {
            handleHBTimeout(&_client);
        }""", "Stackchan heartbeat bounded receive drain", 1),
    ],
}

# LF-normalized upstream files, before any of our patches. Reject other local edits too.
_PINNED_SHA256 = {
    "WebSockets.h": "fad33ca86ea752b8cdc5f593b7fe4d05d6f5a2a936ae5838199952d6bcf5d4da",
    "WebSockets.cpp": "2f6cab57d93192bb15c0b3fbc708198ce71125f77c812b538d8b5143af928248",
    "WebSocketsClient.cpp": "2e7c2d760be9ae2161d56757b6b7b5f6d02261354ec7f41577280758c9946075",
}


def patch_text(name, text):
    if name == "WebSockets.cpp" and text.count("Stackchan bounded TLS binary send") == 1:
        text = text.replace(_PREVIOUS_BINARY_SEND, _PACKED_WRITE)
        text = text.replace(_PREVIOUS_TRACED_SEND, _PACKED_WRITE)
    for original, replacement, marker, count in _PATCHES[name]:
        if marker in text:
            remainder = text.replace(replacement, "")
            if (text.count(marker) != count or text.count(replacement) != count
                    or original in remainder):
                raise RuntimeError(f"WebSockets {name} source drift at {marker}")
        else:
            if text.count(original) != count:
                raise RuntimeError(f"WebSockets {name} source drift at {marker}")
            text = text.replace(original, replacement)
    upstream = text
    for original, replacement, _marker, _count in _PATCHES[name]:
        upstream = upstream.replace(replacement, original)
    if hashlib.sha256(upstream.encode()).hexdigest() != _PINNED_SHA256[name]:
        raise RuntimeError(f"WebSockets {name} source drift from pinned 2.7.2")
    return text


def patch_websocket_sources(env, node):
    source = Path(node.srcnode().get_abspath()).resolve()
    root = Path(env.subst("$PROJECT_LIBDEPS_DIR")).resolve()
    if (root not in source.parents or source.name not in {"WebSockets.cpp", "WebSocketsClient.cpp"}
            or source.parent.name != "src" or source.parent.parent.name != "WebSockets"):
        raise RuntimeError(f"Refusing to patch a non-local WebSockets dependency: {source}")
    manifest = source.parent.parent / "library.json"
    if json.loads(manifest.read_text())["version"] != "2.7.2":
        raise RuntimeError("Recheck the WebSockets build patches for this version")
    paths = [source]
    if source.name == "WebSockets.cpp":
        paths.append(source.with_name("WebSockets.h"))
    changes = []
    for path in paths:
        with path.open(newline="") as stream:
            original = stream.read()
        patched = patch_text(path.name, original.replace("\r\n", "\n"))
        if "\r\n" in original:
            patched = patched.replace("\n", "\r\n")
        changes.append((path, original, patched))
    # Validate every affected file before writing, and leave unchanged files alone.
    for path, original, patched in changes:
        if patched != original:
            with path.open("w", newline="") as stream:
                stream.write(patched)
    return node


env.AddBuildMiddleware(patch_websocket_sources, "*/WebSockets/src/WebSockets.cpp")  # noqa: F821 - SCons supplies env.
env.AddBuildMiddleware(patch_websocket_sources, "*/WebSockets/src/WebSocketsClient.cpp")  # noqa: F821 - SCons supplies env.
