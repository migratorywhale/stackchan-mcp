"""Offline relay diagnostics contract tests; all auth and payloads are synthetic."""

import asyncio
import base64
import json
import re
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta

import pytest
from starlette.requests import Request
from starlette.testclient import TestClient
from starlette.websockets import WebSocket, WebSocketDisconnect

from mcp_server.outbound_relay import RelaySettings, create_app

DEVICE = "diagnostics-fake-device-0123456789"
CONTROL = "diagnostics-fake-control-9876543210"
DEVICE_HEADERS = {"Authorization": f"Bearer {DEVICE}"}
HEADERS = {"Authorization": f"Bearer {CONTROL}"}
QUERY = "PRIVATE_QUERY_SENTINEL"
BODY = "PRIVATE_BODY_SENTINEL"
REPLY = "PRIVATE_REPLY_SENTINEL"
ERROR = "PRIVATE_ERROR_SENTINEL"
PCM = b"PRIVATE_PCM_SENTINEL!!"
JPEG = b"\xff\xd8PRIVATE_JPEG_SENTINEL\xff\xd9"
WAV = b"RIFFPRIVATE_WAV_SENTINEL"
STAGES = {"dispatching", "awaiting_response", "awaiting_binary", "response_received"}


@pytest.fixture
def client():
    with TestClient(create_app(RelaySettings(DEVICE, CONTROL, command_timeout=3))) as instance:
        yield instance


@pytest.fixture
def sent_commands(monkeypatch):
    sent = []
    original = WebSocket.send_json

    async def tracked(socket, data, *args, **kwargs):
        if isinstance(data, dict) and "id" in data and "path" in data:
            sent.append(data["id"])
        return await original(socket, data, *args, **kwargs)

    monkeypatch.setattr(WebSocket, "send_json", tracked)
    return sent


def nonnegative_number(value):
    assert type(value) in (int, float)
    assert value >= 0


def safe_connection_id(value):
    assert isinstance(value, str)
    assert re.fullmatch(r"[A-Za-z0-9_-]{8,128}", value)


def assert_redacted(diagnostics):
    serialized = json.dumps(diagnostics)
    for secret in (DEVICE, CONTROL, QUERY, BODY, REPLY, ERROR):
        assert secret not in serialized
    for payload in (PCM, JPEG, WAV):
        assert payload.decode("ascii", errors="ignore") not in serialized
        assert base64.b64encode(payload).decode() not in serialized
        assert payload.hex() not in serialized

    def check_keys(value):
        if isinstance(value, dict):
            assert not value.keys() & {
                "query", "body", "headers", "authorization", "token", "raw", "payload",
                "binary", "audio", "image", "error", "message", "error_message",
            }
            for child in value.values():
                check_keys(child)
        elif isinstance(value, list):
            for child in value:
                check_keys(child)

    check_keys(diagnostics)


def status(client):
    response = client.get("/relay/status", headers=HEADERS)
    assert response.status_code == 200
    result = response.json()
    assert {
        "online", "busy", "pending_path", "booth_priority_reserved", "last_seen_age",
    } <= result.keys()
    diagnostics = result["diagnostics"]
    assert {"events", "pending", "admission"} <= diagnostics.keys()
    assert isinstance(diagnostics["events"], list)
    assert len(diagnostics["events"]) <= 128
    for event in diagnostics["events"]:
        assert re.fullmatch(r"[a-z_]+", event["event"])
        assert datetime.fromisoformat(event["at"].replace("Z", "+00:00")).utcoffset() == timedelta(0)
        if "connection_id" in event:
            safe_connection_id(event["connection_id"])
        if "request_id" in event:
            assert event["stage"] in STAGES
            assert event["path"].startswith("/") and "?" not in event["path"]
            nonnegative_number(event["elapsed_ms"])
        assert "age_ms" not in event
    for name in ("pending", "admission"):
        snapshot = diagnostics[name]
        assert snapshot is None or isinstance(snapshot, dict)
        if snapshot is not None:
            safe_connection_id(snapshot["connection_id"])
            nonnegative_number(snapshot["age_ms"])
            assert "elapsed_ms" not in snapshot
    if diagnostics["pending"] is not None:
        assert diagnostics["pending"]["stage"] in STAGES
    assert_redacted(diagnostics)
    return result


def wait_status(client, predicate):
    deadline = time.monotonic() + 1
    while time.monotonic() < deadline:
        result = status(client)
        if predicate(result):
            return result
        time.sleep(0.001)
    pytest.fail("Relay diagnostics did not reach the expected state")


def ready(client, ws):
    ws.send_json({"type": "hello", "v": 1})
    return wait_status(client, lambda result: result["online"])


def request_events(result, request_id):
    return [event for event in result["diagnostics"]["events"]
            if event.get("request_id") == request_id]


def test_offline_status_preserves_fields_and_empty_diagnostics(client):
    result = status(client)
    assert result["online"] is False
    assert result["busy"] is False
    assert result["pending_path"] is None
    assert result["booth_priority_reserved"] is False
    assert result["last_seen_age"] is None
    assert result["diagnostics"]["events"] == []
    assert result["diagnostics"]["pending"] is None
    assert result["diagnostics"]["admission"] is None


def test_busy_snapshot_is_attributed_to_occupying_audio(client, sent_commands):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.get, "/device/audio", headers=HEADERS)
            command = ws.receive_json()
            result = wait_status(client, lambda result: result["diagnostics"]["pending"] is not None
                                 and result["diagnostics"]["pending"]["stage"] == "awaiting_response")
            pending = result["diagnostics"]["pending"]
            assert pending["path"] == result["pending_path"] == "/audio"
            assert pending["request_id"] == command["id"]
            assert client.get(f"/device/snapshot?private={QUERY}", headers=HEADERS).status_code == 409
            event = status(client)["diagnostics"]["events"][-1]
            assert event["event"] == "busy_rejected"
            assert event["path"] == "/snapshot"
            owner = event["owner"]
            assert owner["path"] == "/audio"
            assert owner["request_id"] == command["id"]
            assert owner["stage"] == "awaiting_response"
            assert owner["age_ms"] >= pending["age_ms"]
            assert event["connection_id"] == pending["connection_id"]
            ws.send_json({"id": command["id"], "status": 200, "binary_size": len(WAV),
                          "content_type": "audio/wav"})
            ws.send_bytes(b"SCB1" + command["id"].encode() + WAV)
            assert future.result(timeout=2).content == WAV
        assert sent_commands == [command["id"]]


def test_header_without_binary_preserves_disconnect_stage_and_expected_bytes(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.get, "/device/audio", headers=HEADERS)
            command = ws.receive_json()
            ws.send_json({"id": command["id"], "status": 200, "binary_size": len(WAV),
                          "content_type": "audio/wav"})
            result = wait_status(client, lambda result: result["diagnostics"]["pending"] is not None
                                 and result["diagnostics"]["pending"]["stage"] == "awaiting_binary")
            assert result["diagnostics"]["pending"]["expected_bytes"] == len(WAV)
            header = next(event for event in request_events(result, command["id"])
                          if event["event"] == "response_header")
            assert type(header["expected_bytes"]) is int
            assert header["expected_bytes"] == len(WAV)
            ws.close(code=1001)
            assert future.result(timeout=2).status_code == 503
        result = wait_status(client, lambda result: not result["online"] and not result["busy"])
        events = request_events(result, command["id"])
        disconnected = [event for event in events if event["event"] == "disconnected"]
        assert len(disconnected) == 1
        assert disconnected[0]["reason"] == "peer_closed"
        assert disconnected[0]["close_code"] == 1001
        assert disconnected[0]["stage"] == "awaiting_binary"
        assert disconnected[0]["expected_bytes"] == len(WAV)
        assert disconnected[0]["path"] == "/audio"
        assert not any(event["event"] == "binary_received" for event in events)
        assert result["diagnostics"]["pending"] is None
        assert result["diagnostics"]["admission"] is None


@pytest.mark.parametrize("reason,http_status", [
    ("peer_closed", 503), ("command_timeout", 504), ("receive_timeout", 503),
])
def test_timeout_and_peer_close_keep_distinct_single_disconnect_reasons(reason, http_status,
                                                                       sent_commands):
    settings = RelaySettings(DEVICE, CONTROL,
                             command_timeout=0.2 if reason == "command_timeout" else 3,
                             heartbeat_timeout=0.2 if reason == "receive_timeout" else 10)
    with (
        TestClient(create_app(settings)) as client,
        client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws,
    ):
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.post, "/device/nod", headers=HEADERS)
            command = ws.receive_json()
            if reason == "peer_closed":
                ws.close()
            assert future.result(timeout=2).status_code == http_status
        result = wait_status(client, lambda result: not result["online"] and not result["busy"])
        events = request_events(result, command["id"])
        disconnected = [event for event in events if event["event"] == "disconnected"]
        assert len(disconnected) == 1
        assert disconnected[0]["reason"] == reason
        assert disconnected[0]["stage"] == "awaiting_response"
        assert [event["status"] for event in events if event["event"] == "command_finished"] == [http_status]
        assert sent_commands == [command["id"]]


@pytest.mark.parametrize("path,method,reply_status,media", [
    ("/face", "POST", 207, None),
    ("/play/pcm", "POST", 202, None),
    ("/snapshot", "GET", 206, "image/jpeg"),
    ("/audio", "GET", 200, "audio/wav"),
])
def test_success_is_tracked_once_and_payloads_are_redacted(client, sent_commands, path, method,
                                                         reply_status, media):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        kwargs = {"headers": HEADERS}
        if path == "/play/pcm":
            kwargs = {"headers": {**HEADERS, "Content-Type": "audio/x-raw"}, "content": PCM}
        elif method == "POST":
            kwargs["json"] = {"name": BODY, "token": CONTROL}
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.request, method, f"/device{path}?private={QUERY}", **kwargs)
            command = ws.receive_json()
            assert command["query"] == {"private": QUERY}
            if path == "/play/pcm":
                assert ws.receive_bytes() == b"SCB1" + command["id"].encode() + PCM
            elif method == "POST":
                assert command["body"]["name"] == BODY
            pending = status(client)["diagnostics"]["pending"]
            assert pending["request_id"] == command["id"]
            if media:
                payload = JPEG if media == "image/jpeg" else WAV
                ws.send_json({"id": command["id"], "status": reply_status,
                              "binary_size": len(payload), "content_type": media})
                result = wait_status(client, lambda result: result["diagnostics"]["pending"] is not None
                                     and result["diagnostics"]["pending"]["stage"] == "awaiting_binary")
                assert result["diagnostics"]["pending"]["expected_bytes"] == len(payload)
                ws.send_bytes(b"SCB1" + command["id"].encode() + payload)
            else:
                ws.send_json({"id": command["id"], "status": reply_status,
                              "body": {"ok": True, "private": REPLY, "error": ERROR}})
            response = future.result(timeout=2)
            assert response.status_code == reply_status
            if media:
                assert response.content == payload
                assert response.headers["content-type"] == media
            else:
                assert response.json() == {"ok": True, "private": REPLY, "error": ERROR}
        result = status(client)
        assert result["online"] is True and result["busy"] is False
        assert result["diagnostics"]["pending"] is None
        assert result["diagnostics"]["admission"] is None
        events = request_events(result, command["id"])
        assert [event["event"] for event in events if event["event"] == "command_sent"] == ["command_sent"]
        finished = [event for event in events if event["event"] == "command_finished"]
        assert len(finished) == 1
        assert type(finished[0]["status"]) is int
        assert finished[0]["status"] == reply_status
        assert finished[0]["stage"] == "response_received"
        assert all(event["path"] == path for event in events)
        assert {event["connection_id"] for event in events} == {pending["connection_id"]}
        if media:
            assert [event["event"] for event in events] == [
                "command_sent", "response_header", "binary_received", "command_finished",
            ]
            assert next(event for event in events if event["event"] == "response_header")["expected_bytes"] == len(payload)
        assert sent_commands == [command["id"]]


def test_invalid_device_message_records_only_fixed_reason(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.get, "/device/status", headers=HEADERS)
            command = ws.receive_json()
            ws.send_text(f"{ERROR}: {DEVICE} {CONTROL}")
            assert future.result(timeout=2).status_code == 503
        events = request_events(status(client), command["id"])
        assert [event["reason"] for event in events if event["event"] == "disconnected"] == ["invalid_message"]


def test_auth_and_unsupported_paths_do_not_enter_diagnostics(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.get, "/device/audio", headers=HEADERS)
            command = ws.receive_json()
            before = status(client)["diagnostics"]["events"]
            for headers in ({}, DEVICE_HEADERS):
                response = client.get("/relay/status", headers=headers)
                assert response.status_code == 401
                assert "diagnostics" not in response.json()
                assert client.get("/device/snapshot", headers=headers).status_code == 401
            with pytest.raises(WebSocketDisconnect), client.websocket_connect(
                "/stackchan/ws", headers=HEADERS,
            ):
                pass
            assert client.get("/device/not-allowlisted", headers=HEADERS).status_code == 404
            assert client.post("/device/snapshot", headers=HEADERS).status_code == 404
            assert status(client)["diagnostics"]["events"] == before
            ws.send_json({"id": command["id"], "status": 404, "body": {"error": ERROR}})
            assert future.result(timeout=2).status_code == 404


def test_event_ring_evicts_old_records_at_most_128(client, sent_commands):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(client.get, "/device/audio", headers=HEADERS)
            command = ws.receive_json()
            for _ in range(140):
                assert client.get("/device/snapshot", headers=HEADERS).status_code == 409
            events = status(client)["diagnostics"]["events"]
            assert 0 < len(events) <= 128
            assert all(event["event"] == "busy_rejected" for event in events)
            assert all(event["path"] == "/snapshot" for event in events)
            assert all(event["owner"]["request_id"] == command["id"] for event in events)
            ws.send_json({"id": command["id"], "status": 200, "body": {"ok": True}})
            assert future.result(timeout=2).status_code == 200
        assert len(status(client)["diagnostics"]["events"]) <= 128
        assert sent_commands == [command["id"]]


def test_connection_ids_are_local_and_change_for_new_peer(client):
    connection_ids = []
    for _ in range(2):
        with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
            result = ready(client, ws)
            connection_id = result["diagnostics"]["events"][-1]["connection_id"]
            safe_connection_id(connection_id)
            assert "testclient" not in connection_id
            connection_ids.append(connection_id)
        wait_status(client, lambda result: not result["online"])
    assert connection_ids[0] != connection_ids[1]


def test_busy_upload_reports_admission_owner_not_attempted_path(client, sent_commands):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        entered = threading.Event()
        release = asyncio.Event()

        async def upload():
            async def receive():
                entered.set()
                await release.wait()
                return {"type": "http.request", "body": PCM, "more_body": False}

            scope = {"type": "http", "method": "POST", "path_params": {"path": "play/pcm"},
                     "query_string": f"private={QUERY}".encode(),
                     "headers": [(b"authorization", f"Bearer {CONTROL}".encode()),
                                 (b"content-type", b"audio/x-raw")]}
            return await client.app.state.relay.command(Request(scope, receive=receive))

        # TestClient streams synchronously; park a synthetic ASGI upload on its portal.
        future = client.portal.start_task_soon(upload)
        try:
            assert entered.wait(timeout=1)
            result = status(client)
            assert result["busy"] is True
            assert result["diagnostics"]["pending"] is None
            admission = result["diagnostics"]["admission"]
            assert admission["path"] == "/play/pcm"
            assert sent_commands == []
            assert client.get("/device/snapshot", headers=HEADERS).status_code == 409
            event = status(client)["diagnostics"]["events"][-1]
            assert event["event"] == "busy_rejected"
            assert event["path"] == "/snapshot"
            assert event["owner"]["path"] == "/play/pcm"
            assert event["owner"]["connection_id"] == admission["connection_id"]
            assert event["owner"]["age_ms"] >= admission["age_ms"]
        finally:
            client.portal.call(release.set)
        command = ws.receive_json()
        assert ws.receive_bytes() == b"SCB1" + command["id"].encode() + PCM
        ws.send_json({"id": command["id"], "status": 200, "body": {"ok": True}})
        assert future.result(timeout=2).status_code == 200
        assert status(client)["diagnostics"]["admission"] is None
        assert sent_commands == [command["id"]]
