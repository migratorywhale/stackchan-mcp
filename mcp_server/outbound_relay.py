"""Single-body outbound channel. Run with ``python -m mcp_server.outbound_relay``."""

import asyncio
import contextlib
import hmac
import json
import os
import time
import uuid
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from starlette.applications import Starlette
from starlette.requests import Request
from starlette.responses import JSONResponse, Response
from starlette.routing import Route, WebSocketRoute
from starlette.websockets import WebSocket, WebSocketDisconnect

MAX_BINARY = 128 * 1024
MAX_AUDIO_REPLY = 1024 * 1024
MAX_TEXT = 8192
MAGIC = b"SCB1"
HEADER_SIZE = 36
DIAGNOSTIC_EVENT_LIMIT = 128
SNAPSHOT_FAILURE_LIMIT = 8
SNAPSHOT_WAIT_HEADER = "x-stackchan-wait-for-idle"
SNAPSHOT_WAIT_PATHS = frozenset({
    "/audio/status", "/audio", "/status", "/playback/status", "/env", "/playback/diagnostics",
})
ALLOWED = {
    ("GET", "/status"), ("GET", "/env"), ("GET", "/face"),
    ("GET", "/snapshot"), ("GET", "/audio/status"),
    ("GET", "/playback/status"), ("GET", "/audio"),
    ("GET", "/playback/diagnostics"),
    ("GET", "/booth"), ("POST", "/booth"),
    ("POST", "/mode"), ("POST", "/face"), ("POST", "/move"),
    ("POST", "/home"), ("POST", "/nod"), ("POST", "/shake"),
    ("POST", "/play/pcm"),
}


@dataclass(frozen=True)
class RelaySettings:
    device_token: str = field(repr=False)
    control_token: str = field(repr=False)
    command_timeout: float = 20.0
    heartbeat_timeout: float = 35.0
    hello_timeout: float = 5.0
    upload_timeout: float = 5.0

    def __post_init__(self) -> None:
        for token in (self.device_token, self.control_token):
            if len(token) < 24 or not token.isascii() or any(c.isspace() for c in token):
                raise ValueError("Relay tokens must be at least 24 non-whitespace ASCII characters")
        if hmac.compare_digest(self.device_token, self.control_token):
            raise ValueError("Device and control tokens must be distinct")
        if min(self.command_timeout, self.heartbeat_timeout,
               self.hello_timeout, self.upload_timeout) <= 0:
            raise ValueError("Relay timeouts must be positive")

    @classmethod
    def from_env(cls) -> "RelaySettings":
        def secret(name: str) -> str:
            file = os.environ.get(name + "_FILE")
            return Path(file).read_text().strip() if file else os.environ.get(name, "")

        return cls(
            secret("STACKCHAN_RELAY_DEVICE_TOKEN"),
            secret("STACKCHAN_RELAY_TOKEN"),
        )


class ChannelError(Exception):
    def __init__(self, status: int, message: str):
        self.status = status
        self.message = message
        super().__init__(message)


@dataclass
class Pending:
    id: str
    future: asyncio.Future[Response]
    path: str = ""
    binary_size: int | None = None
    status: int = 200
    content_type: str = "application/octet-stream"
    started_at: float = field(default_factory=time.monotonic)
    stage: str = "dispatching"
    header_elapsed_ms: float | None = None
    disconnect_reason: str | None = None
    close_code: int | None = None
    header_rx_messages: int | None = None
    header_rx_bytes: int | None = None


@dataclass
class Peer:
    socket: WebSocket
    last_seen: float = field(default_factory=time.monotonic)
    ready: bool = False
    pending: Pending | None = None
    connection_id: str = field(default_factory=lambda: uuid.uuid4().hex)
    disconnected: bool = False
    connected_at: float = field(default_factory=time.monotonic)
    rx_messages: int = 0
    rx_bytes: int = 0
    last_rx_at: float | None = None

    def rx_age_ms(self) -> float | None:
        return None if self.last_rx_at is None else ms_since(self.last_rx_at)


def authorized(headers: Any, token: str) -> bool:
    value = headers.get("authorization", "")
    return hmac.compare_digest(value.encode(), ("Bearer " + token).encode())


def ms_since(start: float) -> float:
    return round(max(0, time.monotonic() - start) * 1000, 1)


def normalize_close_code(code: object) -> int | None:
    if isinstance(code, bool) or not isinstance(code, int):
        return None
    value = int(code)
    return value if 1000 <= value <= 4999 else None


class Relay:
    def __init__(self, settings: RelaySettings):
        self.settings = settings
        self.peer: Peer | None = None
        self.admitted: Peer | None = None
        self.booth_reservation: object | None = None
        self.snapshot_reservation: object | None = None
        self.admission_path: str | None = None
        self.admission_started_at: float | None = None
        self.events: deque[dict[str, Any]] = deque(maxlen=DIAGNOSTIC_EVENT_LIMIT)
        self.snapshot_failures: deque[dict[str, Any]] = deque(maxlen=SNAPSHOT_FAILURE_LIMIT)
        self.last_disconnect: dict[str, Any] | None = None
        self.last_disconnect_at: float | None = None

    @staticmethod
    def pending_metadata(peer: Peer | None) -> dict[str, Any] | None:
        if peer is None or peer.pending is None:
            return None
        pending = peer.pending
        return {
            "connection_id": peer.connection_id,
            "request_id": pending.id,
            "path": pending.path,
            "stage": pending.stage,
            "age_ms": round(max(0, time.monotonic() - pending.started_at) * 1000, 1),
            "expected_bytes": pending.binary_size,
        }

    def admission_metadata(self) -> dict[str, Any] | None:
        if self.admitted is None or self.admission_started_at is None:
            return None
        return {
            "connection_id": self.admitted.connection_id,
            "path": self.admission_path,
            "stage": self.admitted.pending.stage if self.admitted.pending else "uploading",
            "age_ms": round(max(0, time.monotonic() - self.admission_started_at) * 1000, 1),
        }

    def record(self, event: str, peer: Peer | None = None, **fields: Any) -> dict[str, Any]:
        # Call sites pass only fixed labels, allowlisted paths and numeric metadata.
        # Never retain device bodies, query values, binary payloads or exceptions.
        item: dict[str, Any] = {
            "event": event,
            "at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        }
        if peer is not None:
            item["connection_id"] = peer.connection_id
            pending = self.pending_metadata(peer)
            if pending is None and self.admitted is peer:
                pending = self.admission_metadata()
            if pending is not None:
                item.update(pending)
                item["elapsed_ms"] = item.pop("age_ms")
        item.update(fields)
        self.events.append(item)
        if event == "disconnected":
            self.last_disconnect = item
        return item

    def reject_busy(self, path: str) -> None:
        owner = self.admitted or self.peer
        connection: dict[str, Any] = {"connection_id": owner.connection_id} if owner else {}
        self.record("busy_rejected", path=path,
                    owner=self.pending_metadata(owner) or self.admission_metadata(),
                    booth_priority_reserved=self.booth_reservation is not None,
                    **connection)

    def admit(self, peer: Peer, path: str) -> None:
        self.admitted = peer
        self.admission_path = path
        self.admission_started_at = time.monotonic()

    def online(self) -> bool:
        return bool(self.peer and self.peer.ready
                    and time.monotonic() - self.peer.last_seen < self.settings.heartbeat_timeout)

    async def disconnect(self, peer: Peer, message: str, *, reason: str = "peer_closed",
                         close_code: int | None = None) -> None:
        if not peer.disconnected:
            self.last_disconnect_at = time.monotonic()
            self.record("disconnected", peer, reason=reason, close_code=close_code,
                        connection_age_ms=ms_since(peer.connected_at),
                        rx_messages=peer.rx_messages, rx_bytes=peer.rx_bytes,
                        last_rx_age_ms=peer.rx_age_ms())
            if peer.pending and peer.pending.path == "/snapshot" and peer.pending.stage != "response_received":
                peer.pending.disconnect_reason = reason
                peer.pending.close_code = close_code
            peer.disconnected = True
        peer.ready = False
        if self.peer is peer:
            self.peer = None
        if peer.pending and not peer.pending.future.done():
            peer.pending.future.set_exception(ChannelError(503, message))
        with contextlib.suppress(RuntimeError, WebSocketDisconnect, OSError, TimeoutError):
            await asyncio.wait_for(peer.socket.close(code=1012), 1.0)

    async def device(self, socket: WebSocket) -> None:
        if not authorized(socket.headers, self.settings.device_token):
            await socket.close(code=1008)
            return
        await socket.accept()
        peer = Peer(socket)
        old = self.peer
        # Null while replacing a live peer: its "replaced" event carries the silent time instead.
        since = None if old or self.last_disconnect_at is None else ms_since(self.last_disconnect_at)
        self.record("connected", peer, since_last_disconnect_ms=since)
        self.peer = peer
        if old:
            await self.disconnect(old, "Device reconnected; command was not retried", reason="replaced")
        close_reason = "peer_closed"
        close_code = None
        try:
            while True:
                timeout = self.settings.heartbeat_timeout if peer.ready else self.settings.hello_timeout
                event = await asyncio.wait_for(socket.receive(), timeout)
                if event["type"] == "websocket.disconnect":
                    close_code = normalize_close_code(event.get("code"))
                    break
                peer.last_seen = peer.last_rx_at = time.monotonic()
                raw = event.get("bytes")
                text = "" if raw is not None else event.get("text", "")
                size = len(raw) if raw is not None else len(text.encode())
                peer.rx_messages += 1
                peer.rx_bytes += size
                if raw is not None:
                    self.binary_reply(peer, raw)
                    continue
                if size > MAX_TEXT:
                    raise ValueError("Oversized device message")
                data = json.loads(text)
                if not isinstance(data, dict):
                    raise ValueError("Invalid device message")
                if not peer.ready:
                    if data != {"type": "hello", "v": 1}:
                        raise ValueError("Expected protocol hello")
                    peer.ready = True
                    self.record("ready", peer)
                elif data.get("type") == "heartbeat":
                    continue
                else:
                    self.text_reply(peer, data)
        except WebSocketDisconnect as exc:
            close_reason = "peer_closed"
            close_code = normalize_close_code(exc.code)
        except TimeoutError:
            close_reason = "receive_timeout"
        except ValueError:
            close_reason = "invalid_message"
        except OSError:
            close_reason = "socket_error"
        except RuntimeError:
            close_reason = "runtime_error"
        except asyncio.CancelledError:
            close_reason = "receiver_cancelled"
            raise
        finally:
            await self.disconnect(peer, "Device disconnected; command was not retried",
                                  reason=close_reason, close_code=close_code)

    def text_reply(self, peer: Peer, data: dict[str, Any]) -> None:
        pending = peer.pending
        if not pending or pending.future.done() or data.get("id") != pending.id:
            return
        status = data.get("status")
        if type(status) is not int or not 200 <= status <= 599:
            raise ValueError("Invalid response status")
        if "binary_size" in data:
            size = data["binary_size"]
            expected_type, limit = {
                "/snapshot": ("image/jpeg", MAX_BINARY),
                "/audio": ("audio/wav", MAX_AUDIO_REPLY),
            }.get(pending.path, (None, 0))
            if type(size) is not int or not 0 < size <= limit:
                raise ValueError("Invalid binary size")
            if data.get("content_type") != expected_type:
                raise ValueError("Unsupported binary response")
            pending.binary_size, pending.status = size, status
            pending.content_type = str(expected_type)
            pending.stage = "awaiting_binary"
            pending.header_rx_messages, pending.header_rx_bytes = peer.rx_messages, peer.rx_bytes
            header = self.record("response_header", peer, status=status, expected_bytes=size)
            pending.header_elapsed_ms = header["elapsed_ms"]
        else:
            body = data.get("body")
            if not isinstance(body, dict):
                raise ValueError("Expected object response")
            pending.stage = "response_received"
            pending.future.set_result(JSONResponse(body, status_code=status))

    def binary_reply(self, peer: Peer, raw: bytes) -> None:
        if (not peer.ready or not HEADER_SIZE <= len(raw) <= MAX_AUDIO_REPLY + HEADER_SIZE
                or not raw.startswith(MAGIC)):
            raise ValueError("Invalid binary frame")
        pending = peer.pending
        if not pending or pending.future.done() or raw[4:36] != pending.id.encode():
            return
        if pending.binary_size is None or len(raw) != HEADER_SIZE + pending.binary_size:
            raise ValueError("Binary response length mismatch")
        pending.stage = "response_received"
        self.record("binary_received", peer, received_bytes=len(raw) - HEADER_SIZE)
        pending.future.set_result(Response(raw[HEADER_SIZE:], status_code=pending.status,
                                           media_type=pending.content_type))

    async def status(self, request: Request) -> Response:
        if not authorized(request.headers, self.settings.control_token):
            return JSONResponse({"error": "Unauthorized"}, status_code=401)
        peer = self.peer
        return JSONResponse({
            "online": self.online(),
            "busy": bool(self.admitted or (peer and peer.pending) or self.booth_reservation
                         or self.snapshot_reservation),
            "pending_path": peer.pending.path if peer and peer.pending else None,
            "booth_priority_reserved": self.booth_reservation is not None,
            "snapshot_waiting": self.snapshot_reservation is not None,
            "last_seen_age": round(time.monotonic() - peer.last_seen, 3) if peer else None,
            "diagnostics": {
                "pending": self.pending_metadata(self.admitted or peer),
                "admission": self.admission_metadata(),
                "events": list(self.events),
                "last_disconnect": self.last_disconnect,
                "connection": None if peer is None else {
                    "connection_id": peer.connection_id,
                    "connection_age_ms": ms_since(peer.connected_at),
                    "rx_messages": peer.rx_messages, "rx_bytes": peer.rx_bytes,
                    "last_rx_age_ms": peer.rx_age_ms(),
                },
                "snapshot_failures": list(self.snapshot_failures),
            },
        })

    async def command(self, request: Request) -> Response:
        if not authorized(request.headers, self.settings.control_token):
            return JSONResponse({"error": "Unauthorized"}, status_code=401)
        path = "/" + request.path_params["path"]
        if (request.method, path) not in ALLOWED:
            return JSONResponse({"error": "Command not supported by outbound channel"}, status_code=404)
        peer = self.peer
        if not peer or not self.online():
            self.record("offline_rejected", path=path)
            return JSONResponse({"error": "Device outbound channel is offline"}, status_code=503)
        booth_write = request.method == "POST" and path == "/booth"
        busy_at_arrival = bool(self.admitted or peer.pending)
        owner_path = peer.pending.path if peer.pending else self.admission_path
        snapshot_wait = (
            request.method == "GET" and path == "/snapshot"
            and request.headers.get(SNAPSHOT_WAIT_HEADER) == "1"
            and busy_at_arrival and owner_path in SNAPSHOT_WAIT_PATHS
            and self.snapshot_reservation is None
        )
        waiting_blocks_poll = (self.snapshot_reservation is not None
                               and request.method == "GET" and path in SNAPSHOT_WAIT_PATHS)
        if (self.booth_reservation or waiting_blocks_poll
                or (path == "/snapshot" and self.snapshot_reservation is not None)
                or (not booth_write and busy_at_arrival and not snapshot_wait)):
            self.reject_busy(path)
            return JSONResponse({"error": "Device channel busy; command was not queued"}, status_code=409)
        reservation = object() if booth_write else None
        photo_reservation = object() if snapshot_wait else None
        owns_admission = not booth_write and not snapshot_wait
        if booth_write:
            self.booth_reservation = reservation
        elif snapshot_wait:
            self.snapshot_reservation = photo_reservation
            self.record("snapshot_waiting", path=path, connection_id=peer.connection_id,
                        owner=self.pending_metadata(peer) or self.admission_metadata())
        else:
            self.admit(peer, path)
        deadline = time.monotonic() + self.settings.command_timeout
        try:
            raw = bytearray()
            binary = path == "/play/pcm"
            limit = MAX_BINARY if binary else MAX_TEXT
            try:
                async with asyncio.timeout(min(self.settings.upload_timeout, self.settings.command_timeout)):
                    async for chunk in request.stream():
                        if len(raw) + len(chunk) > limit:
                            raise ChannelError(413, "Request body too large")
                        raw.extend(chunk)
            except TimeoutError as exc:
                raise ChannelError(408, "Upload timed out; command was not sent") from exc
            body: dict[str, Any] = {}
            if binary:
                if not raw or len(raw) % 2:
                    raise ChannelError(400, "Expected nonempty s16le PCM")
                if not request.headers.get("content-type", "").startswith("audio/x-raw"):
                    raise ChannelError(415, "Expected audio/x-raw PCM")
            elif raw:
                body = json.loads(raw)
                if not isinstance(body, dict):
                    raise ChannelError(400, "Expected JSON object")
            query = dict(request.query_params)
            if len(str(query)) > 1024:
                raise ChannelError(400, "Query too large")
            if snapshot_wait:
                # Leave capture time inside the existing overall deadline. This
                # reservation only holds off read polls, never active actions.
                wait_deadline = deadline - min(3.0, self.settings.command_timeout / 2)
                await self.wait_for_snapshot_slot(request, peer, wait_deadline)
                self.admit(peer, path)
                owns_admission = True
                self.record("snapshot_admitted", peer, path=path)
            if booth_write:
                # One explicit capture-stop may wait ahead of polling, but never
                # interrupt or replay the request already on the device channel.
                if ((set(body) == {"enabled"} and body["enabled"] is True)
                        or (set(body) == {"mode"} and body["mode"] == "muted")):
                    await self.wait_for_booth_slot(request, peer, deadline)
                elif busy_at_arrival or self.admitted or peer.pending:
                    self.reject_busy(path)
                    raise ChannelError(409, "Device channel busy; command was not queued")
                self.admit(peer, path)
                owns_admission = True
            return await self.dispatch(peer, deadline, request.method, path, query, body,
                                       bytes(raw) if binary else b"")
        except (ValueError, UnicodeError):
            return JSONResponse({"error": "Invalid request body"}, status_code=400)
        except ChannelError as exc:
            return JSONResponse({"error": exc.message}, status_code=exc.status)
        finally:
            if owns_admission:
                self.admitted = None
                self.admission_path = None
                self.admission_started_at = None
            if reservation is not None and self.booth_reservation is reservation:
                self.booth_reservation = None
            if photo_reservation is not None and self.snapshot_reservation is photo_reservation:
                self.snapshot_reservation = None

    async def wait_for_snapshot_slot(self, request: Request, peer: Peer, deadline: float) -> None:
        while True:
            if self.peer is not peer or not self.online():
                raise ChannelError(503, "Device changed while waiting; snapshot command was not sent")
            if time.monotonic() >= deadline:
                raise ChannelError(408, "Snapshot admission deadline elapsed; command was not sent")
            if await request.is_disconnected():
                raise ChannelError(499, "Snapshot caller disconnected; command was not sent")
            if self.booth_reservation:
                raise ChannelError(409, "Snapshot yielded to capture-stop; command was not sent")
            owner_path = peer.pending.path if peer.pending else self.admission_path
            if (self.admitted or peer.pending) and owner_path not in SNAPSHOT_WAIT_PATHS:
                raise ChannelError(409, "Snapshot yielded to an action; command was not sent")
            if not self.admitted and not peer.pending:
                return
            await asyncio.sleep(min(0.025, max(0, deadline - time.monotonic())))

    async def wait_for_booth_slot(self, request: Request, peer: Peer, deadline: float) -> None:
        while True:
            if self.peer is not peer or not self.online():
                raise ChannelError(503, "Device changed while waiting; booth command was not sent")
            if time.monotonic() >= deadline:
                raise ChannelError(408, "Booth admission deadline elapsed; command was not sent")
            if await request.is_disconnected():
                raise ChannelError(499, "Booth caller disconnected; command was not sent")
            if not self.admitted and not peer.pending:
                return
            await asyncio.sleep(min(0.05, max(0, deadline - time.monotonic())))

    async def dispatch(self, peer: Peer, deadline: float, method: str, path: str, query: dict[str, str],
                       body: dict[str, Any], binary: bytes) -> Response:
        if self.peer is not peer or not self.online():
            raise ChannelError(503, "Device changed during upload; command was not sent")
        if time.monotonic() >= deadline:
            raise ChannelError(408, "Request deadline elapsed; command was not sent")
        if peer.pending:
            self.reject_busy(path)
            raise ChannelError(409, "Device channel busy; command was not queued")
        pending = Pending(uuid.uuid4().hex, asyncio.get_running_loop().create_future(), path=path)
        peer.pending = pending
        message: dict[str, Any] = {
            "v": 1, "id": pending.id, "method": method, "path": path,
            "query": query, "body": body,
            "expires_at_ms": int((time.time() + deadline - time.monotonic()) * 1000),
        }
        if binary:
            message["binary_size"] = len(binary)
        result_status: int | None = None
        sent = False
        try:
            if len(json.dumps(message).encode()) > MAX_TEXT:
                raise ChannelError(413, "Command envelope too large")
            # No queue or automatic resend: a timed-out actuation has unknown completion.
            async with asyncio.timeout(max(0, deadline - time.monotonic())):
                await peer.socket.send_json(message)
                if binary:
                    await peer.socket.send_bytes(MAGIC + pending.id.encode() + binary)
                if pending.stage == "dispatching":
                    pending.stage = "awaiting_response"
                self.record("command_sent", peer)
                sent = True
                response = await pending.future
                result_status = response.status_code
                return response
        except TimeoutError as exc:
            result_status = 504
            await self.disconnect(peer, "Command timed out", reason="command_timeout")
            raise ChannelError(504, "Command timed out; completion unknown, not retried") from exc
        except (OSError, WebSocketDisconnect, RuntimeError) as exc:
            result_status = 503
            await self.disconnect(peer, "Channel write failed", reason="write_failed")
            raise ChannelError(503, "Channel write failed; completion unknown, not retried") from exc
        except asyncio.CancelledError:
            result_status = 499
            await self.disconnect(peer, "Command caller cancelled", reason="caller_cancelled")
            raise
        except ChannelError as exc:
            result_status = exc.status
            raise
        finally:
            finished = self.record("command_finished", peer, status=result_status)
            if path == "/snapshot" and sent and result_status is not None and result_status >= 400:
                # Finish once per request; never reconstruct from the noisy shared event ring.
                self.snapshot_failures.append({
                    **finished,
                    "header_elapsed_ms": pending.header_elapsed_ms,
                    "reason": pending.disconnect_reason or "device_response",
                    "close_code": pending.close_code,
                    # Sampled with elapsed_ms above, so the two can be compared directly.
                    "last_rx_age_ms": peer.rx_age_ms(),
                    "connection_age_ms": ms_since(peer.connected_at),
                    # Whole messages only: the websocket library never exposes partial frames.
                    "rx_messages_since_header": None if pending.header_rx_messages is None
                    else peer.rx_messages - pending.header_rx_messages,
                    "rx_bytes_since_header": None if pending.header_rx_bytes is None
                    else peer.rx_bytes - pending.header_rx_bytes,
                })
            if not pending.future.done():
                pending.future.cancel()
            elif not pending.future.cancelled():
                pending.future.exception()
            if peer.pending is pending:
                peer.pending = None


def create_app(settings: RelaySettings) -> Starlette:
    relay = Relay(settings)
    app = Starlette(routes=[
        WebSocketRoute("/stackchan/ws", relay.device),
        Route("/relay/status", relay.status),
        Route("/device/{path:path}", relay.command, methods=["GET", "POST"]),
    ])
    app.state.relay = relay
    return app


def main() -> None:
    import uvicorn

    uvicorn.run(create_app(RelaySettings.from_env()), host="127.0.0.1", port=8766,
                workers=1, ws="websockets", ws_max_size=MAX_AUDIO_REPLY + HEADER_SIZE,
                ws_max_queue=2, ws_per_message_deflate=False, access_log=False,
                proxy_headers=False)


if __name__ == "__main__":
    main()
