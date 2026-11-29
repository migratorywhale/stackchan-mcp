"""Bounded, opt-in camera admission using simulated peers only."""

import time
from concurrent.futures import ThreadPoolExecutor

import pytest
from starlette.requests import Request
from starlette.testclient import TestClient

from mcp_server.outbound_relay import RelaySettings, create_app

DEVICE = "snapshot-test-device-0123456789"
CONTROL = "snapshot-test-control-0123456789"
DEVICE_HEADERS = {"Authorization": f"Bearer {DEVICE}"}
HEADERS = {"Authorization": f"Bearer {CONTROL}"}
PHOTO_HEADERS = {**HEADERS, "X-Stackchan-Wait-For-Idle": "1"}


@pytest.fixture
def client():
    with TestClient(create_app(RelaySettings(DEVICE, CONTROL, command_timeout=2))) as http:
        yield http


def wait_status(client, predicate):
    deadline = time.monotonic() + 1
    while time.monotonic() < deadline:
        status = client.get("/relay/status", headers=HEADERS).json()
        if predicate(status):
            return status
        time.sleep(0.001)
    pytest.fail("Expected relay state was not reached")


def ready(client, ws):
    ws.send_json({"type": "hello", "v": 1})
    wait_status(client, lambda s: s["online"])


def reply(ws, command):
    ws.send_json({"id": command["id"], "status": 200, "body": {"ok": True}})


def test_waiting_photo_follows_read_once_and_prevents_poll_starvation(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=2) as pool:
            original = pool.submit(client.get, "/device/audio", headers=HEADERS)
            read = ws.receive_json()
            photo_started = time.time()
            photo = pool.submit(client.get, "/device/snapshot?preview=1", headers=PHOTO_HEADERS)
            status = wait_status(client, lambda s: s["snapshot_waiting"])
            assert status["pending_path"] == "/audio"
            assert status["busy"]
            assert client.get("/device/audio/status", headers=HEADERS).status_code == 409
            assert client.get("/device/snapshot", headers=PHOTO_HEADERS).status_code == 409
            wav = b"RIFFsynthetic-recording"
            ws.send_json({"id": read["id"], "status": 200, "binary_size": len(wav),
                          "content_type": "audio/wav"})
            wait_status(client, lambda s: s["diagnostics"]["pending"]["stage"] == "awaiting_binary")
            assert not photo.done()
            time.sleep(0.05)
            ws.send_bytes(b"SCB1" + read["id"].encode() + wav)
            assert original.result(timeout=1).status_code == 200
            capture = ws.receive_json()
            assert capture["path"] == "/snapshot"
            assert capture["query"] == {"preview": "1"}
            assert capture["expires_at_ms"] <= (photo_started + 2.05) * 1000
            jpeg = b"\xff\xd8synthetic-camera\xff\xd9"
            ws.send_json({"id": capture["id"], "status": 200, "binary_size": len(jpeg),
                          "content_type": "image/jpeg"})
            ws.send_bytes(b"SCB1" + capture["id"].encode() + jpeg)
            assert photo.result(timeout=1).content == jpeg
        status = wait_status(client, lambda s: not s["busy"])
        assert not status["snapshot_waiting"]
        sends = [e for e in status["diagnostics"]["events"] if e["event"] == "command_sent"]
        assert [e["path"] for e in sends] == ["/audio", "/snapshot"]


@pytest.mark.parametrize("path,method", [("/play/pcm", "POST"), ("/face", "POST"),
                                         ("/snapshot", "GET")])
def test_camera_does_not_wait_behind_actions_or_another_photo(client, path, method):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            options = {"headers": HEADERS}
            if path == "/play/pcm":
                options = {"headers": {**HEADERS, "Content-Type": "audio/x-raw"},
                           "content": b"\x00\x00"}
            original = pool.submit(client.request, method, "/device" + path, **options)
            command = ws.receive_json()
            if path == "/play/pcm":
                assert ws.receive_bytes().endswith(b"\x00\x00")
            assert client.get("/device/snapshot", headers=PHOTO_HEADERS).status_code == 409
            assert not client.get("/relay/status", headers=HEADERS).json()["snapshot_waiting"]
            reply(ws, command)
            assert original.result(timeout=1).status_code == 200


def test_waiter_deadline_does_not_dispatch_or_cancel_active_read():
    with (
        TestClient(create_app(RelaySettings(DEVICE, CONTROL, command_timeout=1))) as client,
        client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws,
    ):
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            original = pool.submit(client.get, "/device/audio", headers=HEADERS)
            read = ws.receive_json()
            photo = client.get("/device/snapshot", headers=PHOTO_HEADERS)
            assert photo.status_code == 408
            assert "command was not sent" in photo.json()["error"]
            status = client.get("/relay/status", headers=HEADERS).json()
            assert not status["snapshot_waiting"]
            assert status["online"] and status["pending_path"] == "/audio"
            reply(ws, read)
            assert original.result(timeout=1).status_code == 200
            sends = [e for e in client.get("/relay/status", headers=HEADERS).json()
                     ["diagnostics"]["events"] if e["event"] == "command_sent"]
            assert len(sends) == 1


def test_waiter_is_not_sent_to_replacement_connection(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as old:
        ready(client, old)
        with ThreadPoolExecutor(max_workers=2) as pool:
            original = pool.submit(client.get, "/device/audio", headers=HEADERS)
            old.receive_json()
            photo = pool.submit(client.get, "/device/snapshot", headers=PHOTO_HEADERS)
            wait_status(client, lambda s: s["snapshot_waiting"])
            with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as new:
                ready(client, new)
                assert original.result(timeout=1).status_code == 503
                result = photo.result(timeout=1)
                assert result.status_code == 503 and "not sent" in result.json()["error"]
                wait_status(client, lambda s: not s["busy"])
                check = pool.submit(client.get, "/device/face", headers=HEADERS)
                command = new.receive_json()
                assert command["path"] == "/face"
                reply(new, command)
                assert check.result(timeout=1).status_code == 200


def test_waiter_caller_disconnect_releases_only_its_reservation(client, monkeypatch):
    original_check = Request.is_disconnected

    async def disconnected(request):
        if request.path_params.get("path") == "snapshot":
            return True
        return await original_check(request)

    monkeypatch.setattr(Request, "is_disconnected", disconnected)
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=1) as pool:
            original = pool.submit(client.get, "/device/audio", headers=HEADERS)
            read = ws.receive_json()
            assert client.get("/device/snapshot", headers=PHOTO_HEADERS).status_code == 499
            status = client.get("/relay/status", headers=HEADERS).json()
            assert not status["snapshot_waiting"] and status["pending_path"] == "/audio"
            reply(ws, read)
            assert original.result(timeout=1).status_code == 200


def test_capture_stop_keeps_priority_over_waiting_photo(client):
    with client.websocket_connect("/stackchan/ws", headers=DEVICE_HEADERS) as ws:
        ready(client, ws)
        with ThreadPoolExecutor(max_workers=3) as pool:
            original = pool.submit(client.get, "/device/audio", headers=HEADERS)
            read = ws.receive_json()
            photo = pool.submit(client.get, "/device/snapshot", headers=PHOTO_HEADERS)
            wait_status(client, lambda s: s["snapshot_waiting"])
            stop = pool.submit(client.post, "/device/booth", headers=HEADERS, json={"enabled": True})
            result = photo.result(timeout=1)
            assert result.status_code == 409 and "capture-stop" in result.json()["error"]
            reply(ws, read)
            assert original.result(timeout=1).status_code == 200
            command = ws.receive_json()
            assert command["path"] == "/booth"
            reply(ws, command)
            assert stop.result(timeout=1).status_code == 200
        assert not wait_status(client, lambda s: not s["busy"])["snapshot_waiting"]
