"""Request-scoped snapshot history on an in-process relay with synthetic peers."""

import asyncio
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from unittest.mock import AsyncMock

import pytest
from starlette.testclient import TestClient
from starlette.websockets import WebSocket, WebSocketDisconnect
from websockets.frames import CloseCode

from mcp_server.outbound_relay import (
    DIAGNOSTIC_EVENT_LIMIT,
    MAX_TEXT,
    SNAPSHOT_FAILURE_LIMIT,
    Relay,
    RelaySettings,
    create_app,
)

DEVICE = "history-fixture-device-0123456789"
CONTROL = "history-fixture-control-9876543210"
DEVICE_HEADERS = {"Authorization": f"Bearer {DEVICE}"}
HEADERS = {"Authorization": f"Bearer {CONTROL}"}


@pytest.fixture
def client():
    with TestClient(create_app(RelaySettings(DEVICE, CONTROL, command_timeout=10))) as http:
        yield http


def diagnostics(client):
    return client.get("/relay/status", headers=HEADERS).json()["diagnostics"]


@pytest.mark.parametrize("raised", [False, True], ids=["disconnect_event", "disconnect_exception"])
@pytest.mark.parametrize("code,expected", [
    (CloseCode.ABNORMAL_CLOSURE, 1006), (1000, 1000), (4999, 4999),
    (True, None), (999, None), (5000, None), ("1006", None),
])
def test_close_handlers_normalize_only_in_range_integers(raised, code, expected):
    relay = Relay(RelaySettings(DEVICE, CONTROL))
    end = WebSocketDisconnect(code) if raised else {"type": "websocket.disconnect", "code": code}
    socket = WebSocket(
        {"type": "websocket", "headers": [(b"authorization", f"Bearer {DEVICE}".encode())]},
        receive=AsyncMock(side_effect=[{"type": "websocket.connect"}, end]), send=AsyncMock(),
    )
    asyncio.run(relay.device(socket))
    actual = relay.last_disconnect["close_code"]
    assert actual == expected
    assert actual is None or type(actual) is int


@contextmanager
def connected(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ws.send_json({"type": "hello", "v": 1})
        deadline = time.monotonic() + 2
        while not client.get("/relay/status", headers=HEADERS).json()["online"]:
            assert time.monotonic() < deadline, "fixture peer not ready"
        yield ws


def test_disconnect_history_survives_poll_traffic_and_reconnect(client):
    records = []
    with ThreadPoolExecutor(max_workers=1) as pool:
        for size in (731, None):
            with connected(client) as ws:
                future = pool.submit(client.request, "GET", "/device/snapshot?key=PRIVATE_QUERY",
                                     headers=HEADERS, json={"key": "PRIVATE_BODY"})
                request_id = ws.receive_json()["id"]
                pending = diagnostics(client)["pending"]
                assert pending["request_id"] == request_id
                header_ms = None
                if size is not None:
                    ws.send_json({"id": request_id, "status": 200, "binary_size": size,
                                  "content_type": "image/jpeg"})
                    deadline = time.monotonic() + 2
                    while (header := diagnostics(client)["events"][-1])["event"] != "response_header":
                        assert time.monotonic() < deadline, "fixture header not processed"
                    header_ms = header["elapsed_ms"]
                    # Even the header itself can roll out before the transfer ends.
                    for _ in range(DIAGNOSTIC_EVENT_LIMIT):
                        assert client.get("/device/status", headers=HEADERS).status_code == 409
                    assert all(e["event"] == "busy_rejected" for e in diagnostics(client)["events"])
                else:
                    # A delayed header for the previous request is not ours.
                    ws.send_json({"id": records[0]["request_id"], "status": 200,
                                  "binary_size": 99, "content_type": "image/jpeg"})
                ws.close(code=1001, reason="PRIVATE_CLOSE")
                assert future.result(timeout=2).status_code == 503
            history = diagnostics(client)["snapshot_failures"]
            assert history[:-1] == records
            record = history[-1]
            assert record == {
                "at": record["at"], "event": "command_finished", "path": "/snapshot",
                "connection_id": pending["connection_id"], "request_id": request_id,
                "stage": "awaiting_binary" if size is not None else "awaiting_response",
                "status": 503, "elapsed_ms": record["elapsed_ms"], "expected_bytes": size,
                "header_elapsed_ms": header_ms, "reason": "peer_closed", "close_code": 1001,
                "last_rx_age_ms": record["last_rx_age_ms"],
                "connection_age_ms": record["connection_age_ms"],
                "rx_messages_since_header": None if size is None else 0,
                "rx_bytes_since_header": None if size is None else 0,
            }
            assert record["elapsed_ms"] >= (header_ms or 0) >= 0
            records.append(record)

    # Replace last_disconnect, then evict both command completions from the global ring.
    with connected(client) as ws:
        ws.close(code=1000)
    assert client.get("/device/snapshot", headers=HEADERS).status_code == 503
    for _ in range(DIAGNOSTIC_EVENT_LIMIT):
        assert client.get("/device/status", headers=HEADERS).status_code == 503
    result = diagnostics(client)
    assert all(e["event"] == "offline_rejected" for e in result["events"])
    assert "request_id" not in result["last_disconnect"]
    assert result["snapshot_failures"] == records
    for headers in ({}, DEVICE_HEADERS):
        denied = client.get("/relay/status", headers=headers)
        assert denied.status_code == 401 and "diagnostics" not in denied.json()
    assert diagnostics(client) == result


def test_fifo_only_counts_failed_dispatched_snapshots(client):
    ids = []
    with connected(client) as ws, ThreadPoolExecutor(max_workers=1) as pool:
        # This passes upload validation but the serialized command is too large to send.
        assert client.request("GET", "/device/snapshot", headers=HEADERS,
                              json={"x": "a" * (MAX_TEXT - 32)}).status_code == 413
        assert diagnostics(client)["snapshot_failures"] == []
        for _ in range(SNAPSHOT_FAILURE_LIMIT + 2):
            future = pool.submit(client.get, "/device/snapshot", headers=HEADERS)
            request_id = ws.receive_json()["id"]
            ids.append(request_id)
            assert client.get("/device/snapshot", headers=HEADERS).status_code == 409
            ws.send_json({"id": request_id, "status": 422, "body": {"error": "PRIVATE_REPLY"}})
            assert future.result(timeout=2).status_code == 422

        future = pool.submit(client.get, "/device/snapshot", headers=HEADERS)
        request_id = ws.receive_json()["id"]
        jpeg = b"fixture-jpeg"
        ws.send_json({"id": request_id, "status": 200, "binary_size": len(jpeg),
                      "content_type": "image/jpeg"})
        ws.send_bytes(b"SCB1" + request_id.encode() + jpeg)
        assert future.result(timeout=2).content == jpeg

        future = pool.submit(client.get, "/device/audio", headers=HEADERS)
        ws.receive_json()
        ws.close()
        assert future.result(timeout=2).status_code == 503
    history = diagnostics(client)["snapshot_failures"]
    assert [r["request_id"] for r in history] == ids[-SNAPSHOT_FAILURE_LIMIT:]
    assert all(r["status"] == 422 and r["reason"] == "device_response" and
               r["header_elapsed_ms"] is None and r["close_code"] is None for r in history)
    assert "PRIVATE_REPLY" not in str(history)


def wait_for_event(client, name, count=1):
    deadline = time.monotonic() + 2
    while sum(e["event"] == name for e in diagnostics(client)["events"]) < count:
        assert time.monotonic() < deadline, f"fixture never saw {name}"


def failed_snapshot(client, *, after_header=()):
    with ThreadPoolExecutor(max_workers=1) as pool, connected(client) as ws:
        future = pool.submit(client.get, "/device/snapshot", headers=HEADERS)
        request_id = ws.receive_json()["id"]
        ws.send_json({"id": request_id, "status": 200, "binary_size": 64,
                      "content_type": "image/jpeg"})
        wait_for_event(client, "response_header")
        for text in after_header:
            ws.send_text(text)
        # Heartbeats are ignored by the relay but still counted; sync on the last_rx update.
        deadline = time.monotonic() + 2
        while diagnostics(client)["connection"]["rx_messages"] < 2 + len(after_header):
            assert time.monotonic() < deadline, "fixture messages not received"
        ws.close(code=1001, reason="PRIVATE_CLOSE")
        assert future.result(timeout=2).status_code == 503
    return diagnostics(client)["snapshot_failures"][-1]


def test_rx_accounting_since_header_counts_whole_messages_only(client):
    heartbeat = '{"type":"heartbeat"}'
    record = failed_snapshot(client, after_header=[heartbeat, heartbeat])
    assert record["stage"] == "awaiting_binary"
    assert record["rx_messages_since_header"] == 2
    assert record["rx_bytes_since_header"] == 2 * len(heartbeat)
    # Only counters, never payloads.
    assert "heartbeat" not in str(record)


def test_failure_record_ages_without_peer_close_text(client):
    record = failed_snapshot(client)
    for key in ("last_rx_age_ms", "connection_age_ms"):
        assert type(record[key]) is float and 0 <= record[key] < 10_000
    assert record["connection_age_ms"] >= record["last_rx_age_ms"]
    assert record["elapsed_ms"] >= record["last_rx_age_ms"]
    result = diagnostics(client)
    last = result["last_disconnect"]
    assert last["close_code"] == 1001 and last["rx_messages"] == 2
    assert type(last["connection_age_ms"]) is float and type(last["last_rx_age_ms"]) is float
    # The peer's close text is never retained, only its numeric code.
    assert "PRIVATE_CLOSE" not in str(result)


def test_status_connection_block_is_bounded_metadata(client):
    assert diagnostics(client)["connection"] is None
    with connected(client):
        block = diagnostics(client)["connection"]
        assert set(block) == {"connection_id", "connection_age_ms", "rx_messages", "rx_bytes", "last_rx_age_ms"}
        assert block["rx_messages"] == 1 and block["rx_bytes"] == len('{"type":"hello","v":1}')
        assert type(block["last_rx_age_ms"]) is float


def test_connected_event_reports_since_last_disconnect(client):
    def connected_events():
        return [e for e in diagnostics(client)["events"] if e["event"] == "connected"]

    with connected(client) as ws:
        ws.close(code=1000)
    wait_for_event(client, "disconnected")
    assert connected_events()[0]["since_last_disconnect_ms"] is None
    with connected(client):
        pass
    again = connected_events()[-1]["since_last_disconnect_ms"]
    assert type(again) is float and 0 <= again < 10_000


def test_replacing_a_live_peer_reports_its_silent_time_instead(client):
    with connected(client), connected(client):
        wait_for_event(client, "disconnected")
        events = diagnostics(client)["events"]
        replaced = next(e for e in events if e["event"] == "disconnected")
        assert replaced["reason"] == "replaced" and type(replaced["last_rx_age_ms"]) is float
        newest = [e for e in events if e["event"] == "connected"][-1]
        assert newest["since_last_disconnect_ms"] is None
        assert newest["connection_id"] != replaced["connection_id"]
