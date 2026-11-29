"""Bounded, host-only playback evidence. Never stores text, audio or response bodies.

CRC32 is zlib/IEEE, lowercase 8-hex, over concatenated mono s16le payloads.
``pcm`` covers bytes submitted to the transport, including an uncertain last
send. An explicitly unadmitted retry counts its logical segment only once;
``admission_retries`` counts those resubmissions separately.
``host_completed_pcm`` covers only sends whose I/O returned. Neither is
proof of device receipt/playback. WAV ``pcm`` instead covers the final local
file's data chunk, not its RIFF header or a verified device download.

The ring is process-local (20 utterances, at most 4 attempts each). An opt-in
private, atomic JSON snapshot survives exit, but is replaced by the next process's ring;
multiple server processes do not merge their histories. No file is read on
startup and no diagnostic network requests are made.
"""

import hashlib
import json
import os
import re
import tempfile
import threading
import time
import uuid
import wave
import zlib
from collections import deque
from collections.abc import Callable, Iterator
from contextlib import contextmanager, suppress
from contextvars import ContextVar
from functools import wraps
from pathlib import Path
from typing import Any, Literal, ParamSpec, TypeVar
from urllib.parse import urlsplit

from .stackchan_config import PCM_SAMPLE_RATE

Route = Literal["staged", "relay", "tcp", "udp", "wav"]
Result = Literal["accepted", "sent_unverified", "uncertain", "failed_before_send"]
P = ParamSpec("P")
T = TypeVar("T")
MAX_UTTERANCES = 20
MAX_ATTEMPTS = 4


class DiagnosticRing:
    def __init__(self, path: Path | None = None):
        self.path = path
        self._records: deque[dict[str, Any]] = deque(maxlen=MAX_UTTERANCES)
        self._lock = threading.Lock()
        self.persistence_ok: bool | None = None

    def snapshot(self) -> list[dict[str, Any]]:
        with self._lock:
            return json.loads(json.dumps(list(self._records)))

    def append(self, record: dict[str, Any]) -> None:
        with self._lock:
            self._records.append(record)
            if self.path is None:
                return
            temporary = None
            try:
                # Sibling of AUDIO_DIR, never inside its HTTP-served tree. mkstemp
                # creates a private 0600 file; replace never follows a target link.
                with tempfile.NamedTemporaryFile(
                    mode="w", encoding="utf-8", dir=self.path.parent,
                    prefix=f".{self.path.name}.", delete=False,
                ) as output:
                    temporary = Path(output.name)
                    json.dump({"schema_version": 1, "utterances": list(self._records)}, output)
                os.replace(temporary, self.path)
                self.persistence_ok = True
            except OSError:
                self.persistence_ok = False
            finally:
                if temporary is not None:
                    with suppress(OSError):
                        temporary.unlink(missing_ok=True)


def snapshot_path(audio_dir: Path) -> Path | None:
    if os.environ.get("STACKCHAN_SAVE_PLAYBACK_DIAGNOSTICS") != "1":
        return None
    audio_dir = audio_dir.resolve()
    if not audio_dir.name:  # No sibling exists outside a served filesystem root.
        return None
    return audio_dir.with_name(f"{audio_dir.name}.playback-diagnostics.json")


ring = DiagnosticRing()
_utterance: ContextVar[dict[str, Any] | None] = ContextVar("playback_utterance", default=None)
_attempt: ContextVar["PlaybackAttempt | None"] = ContextVar("playback_attempt", default=None)


def _elapsed(started: float) -> float:
    return round((time.perf_counter() - started) * 1000, 3)


class PcmDigest:
    def __init__(self):
        self.crc = 0
        self.byte_length = 0
        self.segment_count = 0

    def add(self, payload: bytes | bytearray) -> None:
        self.crc = zlib.crc32(payload, self.crc)
        self.byte_length += len(payload)
        self.segment_count += 1

    def snapshot(self) -> dict[str, Any]:
        return {
            "crc32": f"{self.crc:08x}", "byte_length": self.byte_length,
            "segment_count": self.segment_count,
        }


class PlaybackAttempt:
    def __init__(self, route: Route):
        self.route = route
        self.session_id: str | None = None
        self.voice_basename_sha256: str | None = None
        self.started = time.perf_counter()
        self.started_unix_ms = time.time_ns() // 1_000_000
        self.pcm = PcmDigest()
        self.completed = PcmDigest()
        self.sample_rate = PCM_SAMPLE_RATE
        self.pcm_available = route != "wav"
        self.submitted = False
        self.first_submit_ms: float | None = None
        self.fingerprint_ms = 0.0
        self.admission_retries = 0
        self.result: Result = "failed_before_send"

    def set_session(self, session_id: str) -> None:
        # Only host-generated UUIDs; firmware UDP session labels can embed the token.
        if re.fullmatch(r"[0-9a-f]{32}", session_id):
            self.session_id = session_id

    def inspect_wav(self, path: Path, voice_url: str) -> None:
        started = time.perf_counter()
        try:
            basename = urlsplit(voice_url).path.rsplit("/", 1)[-1]
            # A generated filename can retrieve the audio. Keep only its fingerprint.
            if re.fullmatch(r"tts_[0-9]{1,20}_[0-9a-f]{32}\.wav", basename):
                self.voice_basename_sha256 = hashlib.sha256(basename.encode("ascii")).hexdigest()
            digest = PcmDigest()
            with wave.open(str(path), "rb") as wav:
                if wav.getnchannels() != 1 or wav.getsampwidth() != 2 or wav.getcomptype() != "NONE":
                    return
                expected = wav.getnframes() * 2
                while payload := wav.readframes(32768):
                    digest.add(payload)
                if digest.byte_length != expected:
                    return
                self.sample_rate = wav.getframerate()
            digest.segment_count = 1
            self.pcm = digest
            self.pcm_available = True
        except (OSError, ValueError, EOFError, wave.Error):
            # Evidence collection cannot change the playback path.
            pass
        finally:
            self.fingerprint_ms += _elapsed(started)

    def submitting(self, payload: bytes | bytearray | None = None) -> None:
        self.submitted = True
        self.result = "uncertain"
        if self.first_submit_ms is None:
            self.first_submit_ms = _elapsed(self.started)
        if payload is not None:
            started = time.perf_counter()
            self.pcm.add(payload)
            self.fingerprint_ms += _elapsed(started)

    def send_completed(self, payload: bytes | bytearray) -> None:
        started = time.perf_counter()
        self.completed.add(payload)
        self.fingerprint_ms += _elapsed(started)

    def snapshot(self) -> dict[str, Any]:
        return {
            "route": self.route,
            "session_id": self.session_id,
            "voice_basename_sha256": self.voice_basename_sha256,
            "format": "s16le", "channels": 1, "sample_rate": self.sample_rate,
            "pcm_scope": "wav_file" if self.route == "wav" else "transport_submitted",
            "pcm": self.pcm.snapshot() if self.pcm_available else None,
            "host_completed_pcm": None if self.route == "wav" else self.completed.snapshot(),
            "started_unix_ms": self.started_unix_ms,
            "elapsed_ms": _elapsed(self.started),
            "first_submit_ms": self.first_submit_ms,
            "fingerprint_ms": round(self.fingerprint_ms, 3),
            "admission_retries": self.admission_retries,
            "result": self.result,
            "playback_confirmed": False,
        }


@contextmanager
def utterance() -> Iterator[None]:
    if _utterance.get() is not None:
        yield
        return
    started = time.perf_counter()
    record: dict[str, Any] = {
        "utterance_id": uuid.uuid4().hex,
        "started_unix_ms": time.time_ns() // 1_000_000,
        "attempts": [], "attempts_dropped": 0,
    }
    token = _utterance.set(record)
    try:
        yield
    finally:
        _utterance.reset(token)
        if record["attempts"]:
            record["elapsed_ms"] = _elapsed(started)
            ring.append(record)


def diagnose_utterance(function: Callable[P, T]) -> Callable[P, T]:
    @wraps(function)
    def wrapped(*args: P.args, **kwargs: P.kwargs) -> T:
        with utterance():
            return function(*args, **kwargs)
    return wrapped


@contextmanager
def playback_attempt(route: Route) -> Iterator[PlaybackAttempt]:
    with utterance():
        diagnostic = PlaybackAttempt(route)
        token = _attempt.set(diagnostic)
        try:
            yield diagnostic
        except BaseException:
            diagnostic.result = "uncertain" if diagnostic.submitted else "failed_before_send"
            raise
        finally:
            _attempt.reset(token)
            record = _utterance.get()
            if record is not None:
                if len(record["attempts"]) < MAX_ATTEMPTS:
                    record["attempts"].append(diagnostic.snapshot())
                else:
                    record["attempts_dropped"] += 1


def current_attempt() -> PlaybackAttempt:
    diagnostic = _attempt.get()
    assert diagnostic is not None  # noqa: S101 - internal decorator invariant
    return diagnostic


def diagnose_pcm(route: Literal["staged", "tcp", "udp"]):
    def decorate(function):
        @wraps(function)
        def wrapped(client, *args, **kwargs):
            actual_route = "relay" if route == "staged" and client.config.transport == "relay" else route
            with playback_attempt(actual_route) as diagnostic:
                result = function(client, *args, **kwargs)
                if result.get("success"):
                    diagnostic.result = "accepted" if route == "staged" else "sent_unverified"
                return result
        return wrapped
    return decorate
