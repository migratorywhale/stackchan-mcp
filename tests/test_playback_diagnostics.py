import hashlib
import json
import socket
import struct
import subprocess
import wave
import zlib
from concurrent.futures import ThreadPoolExecutor
from types import SimpleNamespace
from unittest.mock import Mock
from urllib.parse import parse_qs, urlsplit

import pytest
import requests

from mcp_server import audio_processing, mcp_tools, stackchan_config
from mcp_server import playback_diagnostics as diagnostics
from mcp_server.stackchan_client import (
    PcmPlaybackError,
    StackchanClient,
    post_pcm_stream,
    post_pcm_tcp_stream,
    post_pcm_udp_stream,
)
from mcp_server.stackchan_config import PCM_UDP_FRAME_BYTES


def config(**changes):
    values = dict(
        stackchan_ip="192.0.2.20", stackchan_port=80, mac_ip="192.0.2.10",
        audio_serve_port=5099, transport="direct", tts_engine="fish-audio",
        audio_mode="pcm", pcm_transport="staged", save_pcm=False,
        pcm_gain=0.5, pcm_limit=0.9, pcm_segment_bytes=8,
        pcm_stream_port=9090, pcm_stream_initial_buffer_bytes=4,
        pcm_stream_connect_timeout=3.0, pcm_stream_io_timeout=3.0,
        max_pcm_payload_bytes=2 * 1024 * 1024, pcm_declick_samples=2,
        pcm_zero_cross_window=0, pcm_first_segment_timeout=0,
        pcm_segment_post_timeout=30.0, udp_pace_factor=1.0,
        playback_start_timeout=0.01, playback_poll_interval=0.001,
        fish_audio_key="fixture-key-not-real", http_play_timeout=1.0,
        audio_publish_target="",
    )
    values.update(changes)
    return SimpleNamespace(**values)


@pytest.fixture(autouse=True)
def offline(monkeypatch, tmp_path):
    def forbidden(*_args, **_kwargs):
        pytest.fail("Live I/O, TTS, subprocesses and .env loading are forbidden")

    monkeypatch.setattr(requests.sessions.Session, "request", forbidden)
    monkeypatch.setattr(socket, "socket", forbidden)
    monkeypatch.setattr(socket, "create_connection", forbidden)
    monkeypatch.setattr(subprocess, "run", forbidden)
    monkeypatch.setattr(stackchan_config, "load_dotenv", forbidden)
    monkeypatch.setattr(audio_processing, "generate_tts", forbidden)
    monkeypatch.setattr(audio_processing, "iter_fish_pcm_stream", forbidden)
    monkeypatch.setattr(audio_processing, "prepare_elevenlabs_pcm", forbidden)
    monkeypatch.setattr(mcp_tools, "start_audio_server", forbidden)
    monkeypatch.setattr(mcp_tools, "signal_face_tracking", lambda *_a, **_k: None)
    monkeypatch.setattr(mcp_tools, "emit_event", lambda *_a, **_k: None)
    monkeypatch.setattr(diagnostics, "ring", diagnostics.DiagnosticRing(tmp_path / "diagnostics.json"))


def last_attempt():
    return diagnostics.ring.snapshot()[-1]["attempts"][-1]


def digest(payload, segments):
    return {
        "crc32": f"{zlib.crc32(payload):08x}",
        "byte_length": len(payload), "segment_count": segments,
    }


@pytest.mark.parametrize("transport", ["direct", "relay"])
def test_staged_crc_is_exact_conditioned_declicked_wire_pcm(tmp_path, transport):
    sent = []

    def request(method, url, **kwargs):
        sent.append((url, kwargs))
        assert method == "post"
        return Mock(json=lambda: {"success": True, "staged": True})

    client = SimpleNamespace(config=config(transport=transport), base_url="http://device.invalid", request=request)
    raw = struct.pack("<12h", *([20000, -16000, 12000, -8000] * 3))
    result = post_pcm_stream(client, iter([raw[:3], raw[3:11], raw[11:]]), tmp_path, audio_processing)
    payload = b"".join(kwargs["data"] for _, kwargs in sent)
    row = last_attempt()
    assert payload != raw
    assert row["pcm"] == row["host_completed_pcm"] == digest(payload, len(sent))
    assert row["session_id"] == result["session"]
    assert row["voice_basename_sha256"] is None
    assert row["route"] == ("relay" if transport == "relay" else "staged")
    assert (row["format"], row["sample_rate"], row["channels"]) == ("s16le", 24000, 1)
    assert row["result"] == "accepted"
    assert row["playback_confirmed"] is False
    for index, (url, kwargs) in enumerate(sent):
        assert parse_qs(urlsplit(url).query) == {
            "session": [row["session_id"]], "seq": [str(index)],
            "final": [str(int(index == len(sent) - 1))], "mode": ["staged"],
        }
        assert set(kwargs["headers"]) == {
            "Content-Type", "X-Stackchan-Pcm-Session", "X-Stackchan-Pcm-Seq",
            "X-Stackchan-Pcm-Final", "X-Stackchan-Pcm-Mode",
        }
    assert row["first_submit_ms"] is not None
    assert row["elapsed_ms"] >= row["first_submit_ms"] >= 0
    assert row["fingerprint_ms"] >= 0


@pytest.mark.parametrize("failure_index", [0, 1])
def test_timeout_retains_uncertain_payload_and_completed_prefix_without_retry(tmp_path, failure_index):
    sent = []

    def request(*_args, **kwargs):
        sent.append(kwargs["data"])
        if len(sent) - 1 == failure_index:
            raise requests.Timeout("secret text https://private.invalid/path?token=private")
        return Mock(json=lambda: {"success": True, "staged": True})

    client = SimpleNamespace(config=config(), base_url="http://device.invalid", request=request)
    with pytest.raises(PcmPlaybackError) as error:
        post_pcm_stream(client, [b"\x20\x10" * 12], tmp_path, audio_processing)
    assert error.value.started is False  # Existing playback/fallback contract is unchanged.
    assert len(sent) == failure_index + 1
    row = last_attempt()
    assert row["result"] == "uncertain"
    assert row["pcm"] == digest(b"".join(sent), len(sent))
    assert row["host_completed_pcm"] == digest(b"".join(sent[:-1]), len(sent) - 1)
    persisted = diagnostics.ring.path.read_text()
    for private in ("secret", "https://", "private.invalid", "token", "fixture-key"):
        assert private not in persisted


@pytest.mark.parametrize("failure", ["http", "json", "rejected"])
def test_response_failure_is_not_evidence_of_no_playback(tmp_path, failure):
    response = Mock()
    if failure == "http":
        response.raise_for_status.side_effect = requests.HTTPError("private response")
    elif failure == "json":
        response.json.side_effect = ValueError("private response")
    else:
        response.json.return_value = {"success": False, "error": "private response"}
    client = SimpleNamespace(config=config(), base_url="http://device.invalid", request=Mock(return_value=response))
    with pytest.raises(PcmPlaybackError):
        post_pcm_stream(client, [b"\x10\x20" * 3], tmp_path, audio_processing)
    assert client.request.call_count == 1
    row = last_attempt()
    assert row["result"] == "uncertain"
    assert row["host_completed_pcm"] == row["pcm"]
    assert "private response" not in json.dumps(row)


def test_invalid_input_before_send_has_no_payload(tmp_path):
    client = SimpleNamespace(config=config(), base_url="http://device.invalid", request=Mock())
    with pytest.raises(ValueError):
        post_pcm_stream(client, [b"\x01"], tmp_path, audio_processing)
    client.request.assert_not_called()
    assert last_attempt()["result"] == "failed_before_send"
    assert last_attempt()["pcm"] == digest(b"", 0)


@pytest.mark.parametrize("busy_seq", [0, 1, 2])
@pytest.mark.parametrize("outcome", ["success", "busy", "timeout"])
def test_relay_retry_keeps_logical_pcm_digest_and_counts_retry(monkeypatch, tmp_path, busy_seq, outcome):
    sends = []
    admitted = []
    rejected = False
    sleep = Mock()
    monkeypatch.setattr("mcp_server.stackchan_client.time.sleep", sleep)

    def request(_method, url, **kwargs):
        nonlocal rejected
        seq = int(parse_qs(urlsplit(url).query)["seq"][0])
        sends.append((url, kwargs))
        if seq == busy_seq:
            if not rejected or outcome == "busy":
                rejected = True
                response = requests.Response()
                response.status_code = 409
                response._content = b'{"error":"Device channel busy; command was not queued"}'
                response.raise_for_status()
            if outcome == "timeout":
                raise requests.ReadTimeout("completion unknown")
        admitted.append(kwargs["data"])
        return Mock(json=lambda: {"success": True, "staged": seq != 2})

    client = SimpleNamespace(config=config(transport="relay"), base_url="http://device.invalid", request=request)
    raw = struct.pack("<12h", *([20000, -16000, 12000, -8000] * 3))
    if outcome == "success":
        assert post_pcm_stream(client, [raw], tmp_path, audio_processing)["success"]
    else:
        with pytest.raises(PcmPlaybackError):
            post_pcm_stream(client, [raw], tmp_path, audio_processing)
    row = last_attempt()
    sleep.assert_called_once_with(1.5)
    assert sends[busy_seq] == sends[busy_seq + 1]
    logical = [kwargs["data"] for i, (_, kwargs) in enumerate(sends) if i != busy_seq + 1]
    assert row["pcm"] == digest(b"".join(logical), len(logical))
    assert row["host_completed_pcm"] == digest(b"".join(admitted), len(admitted))
    assert row["admission_retries"] == 1
    assert row["result"] == ("accepted" if outcome == "success" else "uncertain")
    assert row["playback_confirmed"] is False


class TcpSocket:
    def __init__(self, fail_send=None, reply=b"OK\n"):
        self.sent = []
        self.reply = bytearray(reply)
        self.fail_send = fail_send

    def __enter__(self):
        return self

    def __exit__(self, *_args):
        return False

    def settimeout(self, _timeout):
        pass

    def recv(self, _size):
        return bytes([self.reply.pop(0)]) if self.reply else b""

    def sendall(self, payload):
        self.sent.append(bytes(payload))
        if len(self.sent) == self.fail_send:
            raise OSError("partial write, unknown byte count")


@pytest.mark.parametrize("fail_send", [None, 3])
def test_tcp_crc_excludes_header_and_partial_send_is_uncertain(monkeypatch, tmp_path, fail_send):
    sock = TcpSocket(fail_send)
    monkeypatch.setattr(socket, "create_connection", Mock(return_value=sock))
    raw = struct.pack("<6h", *([12000] * 6))
    client = StackchanClient(config())
    if fail_send:
        with pytest.raises(PcmPlaybackError):
            post_pcm_tcp_stream(client, [raw[:4], raw[4:]], tmp_path, audio_processing)
    else:
        post_pcm_tcp_stream(client, [raw[:4], raw[4:]], tmp_path, audio_processing)
    row = last_attempt()
    assert sock.sent[0].startswith(f"STACKCHAN_PCM_STREAM/1 session={row['session_id']} ".encode())
    assert b"".join(sock.sent[1:]) != raw
    assert row["pcm"] == digest(b"".join(sock.sent[1:]), 2)
    completed = sock.sent[1:-1] if fail_send else sock.sent[1:]
    assert row["host_completed_pcm"] == digest(b"".join(completed), len(completed))
    assert row["result"] == ("uncertain" if fail_send else "sent_unverified")


@pytest.mark.parametrize("status", [{}, {"udp_last_frames_received": 2, "udp_last_end_reason": "end"}])
def test_udp_crc_covers_fade_padding_not_header_token_or_end_markers(monkeypatch, tmp_path, status):
    packets = []
    sock = Mock(sendto=lambda packet, _address: packets.append(packet))
    monkeypatch.setattr(socket, "socket", Mock(return_value=sock))
    monkeypatch.setattr("mcp_server.stackchan_client.time.sleep", lambda _seconds: None)
    completion = Mock(return_value=status)
    monkeypatch.setattr("mcp_server.stackchan_client.wait_for_udp_completion_status", completion)
    token = 0x1234ABCD
    wire_session = f"udp_{token:x}_42"
    client = SimpleNamespace(
        config=config(), start_audio_session=Mock(return_value={
            "success": True, "session": wire_session, "token": token, "udp_port": 9091,
        }),
    )
    raw = b"\x10\x20" * (PCM_UDP_FRAME_BYTES // 2 + 3)
    if status:
        result = post_pcm_udp_stream(client, [raw], tmp_path, audio_processing)
        assert wire_session not in str(result)
    else:
        with pytest.raises(PcmPlaybackError) as exc:
            post_pcm_udp_stream(client, [raw], tmp_path, audio_processing)
        assert wire_session not in str(exc.value)
    row = last_attempt()
    payloads = [packet[24:] for packet in packets if len(packet) > 24]
    assert len(payloads) == 2
    assert len(packets) == 5  # Existing three end markers, no new retries.
    assert payloads[-1][-4:] == b"\x00" * 4
    assert b"".join(payloads) != raw
    assert row["pcm"] == row["host_completed_pcm"] == digest(b"".join(payloads), 2)
    assert len(row["session_id"]) == 32
    assert row["result"] == ("sent_unverified" if status else "uncertain")
    for secret in (wire_session, str(token), f"{token:x}"):
        assert secret not in diagnostics.ring.path.read_text()
    client.start_audio_session.assert_called_once()
    completion.assert_called_once_with(client, wire_session)


class FakeMcp:
    def __init__(self):
        self.tools = {}

    def tool(self, **_kwargs):
        def decorate(function):
            self.tools[function.__name__] = function
            return function
        return decorate


@pytest.mark.parametrize("outcome", ["accepted", "timeout", "unconfirmed_start"])
def test_wav_say_crc_is_pcm_only_and_correlation_omits_url(monkeypatch, tmp_path, outcome):
    path = tmp_path / f"tts_123_{'a' * 32}.wav"
    pcm = struct.pack("<4h", 12, -900, 12000, 50)
    with wave.open(str(path), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(pcm)
    generate = Mock(return_value=path)
    monkeypatch.setattr(audio_processing, "generate_tts", generate)
    monkeypatch.setattr(mcp_tools, "start_audio_server", Mock())
    url = f"https://user:password@private.invalid/{path.name}?token=secret#private"
    monkeypatch.setattr(mcp_tools, "audio_url", lambda *_args: url)
    client = SimpleNamespace(
        play=Mock(return_value={"success": True}),
        playback_status=Mock(return_value={"playing": False, "started_ms": 10}),
        wait_for_playback_start=Mock(return_value={"started": outcome != "unconfirmed_start"}),
    )
    if outcome == "timeout":
        client.play.side_effect = requests.Timeout("private response and speech")
    mcp = FakeMcp()
    mcp_tools.register_tools(mcp, client, config(audio_mode="wav"), Mock())
    result = mcp.tools["stackchan_say"]("private utterance")
    row = last_attempt()
    assert row["pcm"] == digest(pcm, 1)
    assert row["pcm_scope"] == "wav_file"
    assert row["host_completed_pcm"] is None
    assert row["session_id"] is None
    assert row["voice_basename_sha256"] == hashlib.sha256(path.name.encode()).hexdigest()
    assert path.name not in diagnostics.ring.path.read_text()
    assert row["result"] == ("uncertain" if outcome == "timeout" else "accepted")
    assert row["playback_confirmed"] is False
    assert row["pcm"]["crc32"] != f"{zlib.crc32(path.read_bytes()):08x}"
    client.play.assert_called_once_with(url)
    client.playback_status.assert_called_once()
    generate.assert_called_once()
    if outcome == "unconfirmed_start":
        assert "start not confirmed" in result
    persisted = diagnostics.ring.path.read_text()
    for forbidden in ("private", "password", "secret", "https://", "utterance\""):
        assert forbidden not in persisted


def test_wav_inspection_failure_does_not_change_playback_evidence(tmp_path):
    with diagnostics.playback_attempt("wav") as attempt:
        attempt.inspect_wav(tmp_path / "missing.wav", "https://private.invalid/text-derived-name.wav")
        attempt.submitting()
        attempt.result = "accepted"
    assert last_attempt()["pcm"] is None
    assert last_attempt()["voice_basename_sha256"] is None
    assert last_attempt()["result"] == "accepted"


@pytest.mark.parametrize("channels,truncated", [(2, False), (1, True)])
def test_unusable_wav_fingerprint_is_unknown_not_a_valid_zero(tmp_path, channels, truncated):
    path = tmp_path / "source.wav"
    with wave.open(str(path), "wb") as wav:
        wav.setparams((channels, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(b"\x00\x00" * 10)
    if truncated:
        with path.open("r+b") as output:
            output.truncate(path.stat().st_size - 2)
    with diagnostics.playback_attempt("wav") as attempt:
        attempt.inspect_wav(path, f"https://private.invalid/tts_123_{'a' * 32}.wav")
        attempt.submitting()
        attempt.result = "accepted"
    assert last_attempt()["pcm"] is None
    assert last_attempt()["result"] == "accepted"


def test_identifiers_are_bounded_and_non_generated_names_are_omitted(tmp_path):
    with diagnostics.playback_attempt("wav") as attempt:
        attempt.set_session("https://private.invalid/secret")
        attempt.inspect_wav(tmp_path / "missing.wav", f"https://private.invalid/tts_{'1' * 1000}_{'a' * 32}.wav")
    assert last_attempt()["session_id"] is None
    assert last_attempt()["voice_basename_sha256"] is None


def test_existing_tcp_fallback_stays_in_one_utterance(monkeypatch, tmp_path):
    sock = TcpSocket(reply=b"NO\n")
    connect = Mock(return_value=sock)
    monkeypatch.setattr(socket, "create_connection", connect)
    tts = Mock(return_value=[b"\x10\x20" * 4])
    monkeypatch.setattr(audio_processing, "iter_fish_pcm_stream", tts)
    monkeypatch.setattr(mcp_tools, "AUDIO_DIR", tmp_path)
    client = StackchanClient(config(pcm_transport="auto"))
    client.request = Mock(return_value=Mock(json=lambda: {"success": True, "staged": True}))
    result = mcp_tools.post_preferred_pcm_stream(client, "private speech", "zh", client.config)
    records = diagnostics.ring.snapshot()
    assert result["success"]
    assert len(records) == 1
    assert [row["route"] for row in records[0]["attempts"]] == ["tcp", "staged"]
    assert [row["result"] for row in records[0]["attempts"]] == ["failed_before_send", "accepted"]
    assert records[0]["attempts"][0]["session_id"] != records[0]["attempts"][1]["session_id"]
    assert "private speech" not in json.dumps(records)
    connect.assert_called_once()
    client.request.assert_called_once()
    assert tts.call_count == 2  # Existing pre-send fallback policy, not a diagnostic retry.


def test_ring_bounds_atomic_private_snapshot_and_copy_isolation():
    for number in range(25):
        with diagnostics.playback_attempt("staged") as attempt:
            attempt.set_session(f"{number:032x}")
    rows = diagnostics.ring.snapshot()
    assert len(rows) == 20
    assert rows[0]["attempts"][0]["session_id"] == f"{5:032x}"
    assert len({row["utterance_id"] for row in rows}) == 20
    persisted = json.loads(diagnostics.ring.path.read_text())
    assert persisted == {"schema_version": 1, "utterances": rows}
    assert diagnostics.ring.path.stat().st_mode & 0o777 == 0o600
    assert diagnostics.ring.path.stat().st_size < 128 * 1024
    assert list(diagnostics.ring.path.parent.iterdir()) == [diagnostics.ring.path]
    rows.clear()
    assert len(diagnostics.ring.snapshot()) == 20


def test_attempt_limit_and_concurrent_contexts_are_isolated():
    def produce(number):
        with diagnostics.utterance():
            for _ in range(6):
                with diagnostics.playback_attempt("tcp") as attempt:
                    attempt.set_session(f"{number:032x}")

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(produce, range(25)))
    records = diagnostics.ring.snapshot()
    assert len(records) == 20
    for record in records:
        assert len(record["attempts"]) == 4
        assert record["attempts_dropped"] == 2
        assert len({attempt["session_id"] for attempt in record["attempts"]}) == 1
    assert len({record["utterance_id"] for record in records}) == 20
    assert diagnostics.ring.path.stat().st_size < 128 * 1024


def test_persistence_is_opt_in_and_outside_resolved_served_directory(monkeypatch, tmp_path):
    served = tmp_path / "served"
    served.mkdir()
    alias = served / "alias"
    alias.symlink_to(served, target_is_directory=True)
    monkeypatch.delenv("STACKCHAN_SAVE_PLAYBACK_DIAGNOSTICS", raising=False)
    assert diagnostics.snapshot_path(alias) is None
    monkeypatch.setenv("STACKCHAN_SAVE_PLAYBACK_DIAGNOSTICS", "1")
    assert diagnostics.snapshot_path(alias) == tmp_path / "served.playback-diagnostics.json"
    assert diagnostics.snapshot_path(served.parents[-1]) is None


def test_persistence_failure_cannot_mask_result_or_original_exception(monkeypatch):
    monkeypatch.setattr(diagnostics.os, "replace", Mock(side_effect=OSError("private path")))
    with diagnostics.playback_attempt("tcp") as attempt:
        attempt.submitting(b"\x00\x00")
        attempt.result = "sent_unverified"
    assert last_attempt()["result"] == "sent_unverified"
    assert diagnostics.ring.persistence_ok is False
    original = requests.Timeout("original failure")
    with pytest.raises(requests.Timeout) as caught, diagnostics.playback_attempt("staged") as attempt:
        attempt.submitting(b"\x00\x00")
        raise original
    assert caught.value is original
    assert last_attempt()["result"] == "uncertain"
    assert not list(diagnostics.ring.path.parent.iterdir())


def test_paused_speech_has_no_audio_attempt():
    mcp = FakeMcp()
    mcp_tools.register_tools(mcp, Mock(), config(audio_mode="paused"), Mock())
    assert "paused" in mcp.tools["stackchan_say"]("private speech")
    assert diagnostics.ring.snapshot() == []
