import asyncio
import io
import json
import os
import wave
from dataclasses import replace
from types import SimpleNamespace
from unittest.mock import Mock

import pytest
import requests
from mcp.server.fastmcp import FastMCP
from mcp.server.fastmcp.exceptions import ToolError

from mcp_server import mcp_tools, stackchan_config
from mcp_server.listening import capture_ready_recording, format_listen_result
from mcp_server.stackchan_client import StackchanClient
from scripts.stackchan_voice_bridge import recording_source_from_result

STATUS_FIELDS = ("success", "booth_mode", "persisted", "capture_allowed", "mic_running")


def booth_status(enabled=True, **overrides):
    return {
        "success": True,
        "booth_mode": enabled,
        "persisted": True,
        "capture_allowed": not enabled,
        "mic_running": not enabled,
        **overrides,
    }


def input_status(mode="normal", **overrides):
    return booth_status(
        mode != "normal",
        input_mode=mode,
        capture_allowed=mode != "muted",
        continuous_capture_allowed=mode == "normal",
        touch_capture_allowed=mode != "muted",
        mic_running=mode == "normal",
    ) | overrides


def response(body, status=200):
    result = requests.Response()
    result.status_code = status
    result._content = json.dumps(body).encode()
    return result


def forbidden(*_args, **_kwargs):
    raise AssertionError("Unexpected network, device, subprocess, or audio operation")


@pytest.fixture(autouse=True)
def isolated_environment(monkeypatch, tmp_path):
    for name in tuple(os.environ):
        if name.startswith(("STACKCHAN_", "FISH_AUDIO_")) or name in {
            "MAC_IP", "TTS_ENGINE", "AUDIO_SERVE_PORT", "EDGE_TTS_BIN"
        }:
            monkeypatch.delenv(name)
    monkeypatch.setattr(stackchan_config, "load_dotenv", lambda: None)
    monkeypatch.setattr(stackchan_config, "resolve_mac_ip", lambda *_args: "192.0.2.10")
    monkeypatch.setattr("requests.sessions.Session.request", forbidden)
    monkeypatch.setattr("mcp_server.stackchan_client.socket.create_connection", forbidden)
    monkeypatch.setattr("mcp_server.stackchan_client.subprocess.run", forbidden)
    monkeypatch.setattr(mcp_tools, "signal_face_tracking", forbidden)
    monkeypatch.setattr(mcp_tools, "start_audio_server", forbidden)
    monkeypatch.setattr(mcp_tools, "AUDIO_DIR", tmp_path)


@pytest.fixture
def config():
    return replace(stackchan_config.load_config(), stackchan_ip="192.0.2.20")


@pytest.fixture
def device():
    client = Mock(spec=["get_booth_mode", "set_booth_mode"])
    client.get_booth_mode.return_value = booth_status()
    client.set_booth_mode.side_effect = booth_status
    return client


@pytest.fixture
def mcp(config, device):
    mcp = FastMCP("booth-test")
    mcp_tools.register_tools(mcp, device, config, image_cls=None)
    return mcp


@pytest.fixture
def tool(mcp):
    return mcp._tool_manager.get_tool("stackchan_booth_mode")


@pytest.mark.parametrize("transport", ["direct", "relay", "curl"])
@pytest.mark.parametrize("arguments", [
    {}, {"enabled": True}, {"enabled": False},
    {"mode": "normal"}, {"mode": "muted"}, {"mode": "touch_only"},
])
def test_client_maps_booth_status_and_explicit_writes(config, monkeypatch, transport, arguments):
    calls = []
    body = input_status(arguments["mode"]) if "mode" in arguments else booth_status(arguments.get("enabled", True))
    expected_method = "POST" if arguments else "GET"
    payload = arguments or None
    timeout = config.http_command_timeout if arguments else config.http_status_timeout
    if transport == "relay":
        config = replace(config, transport="relay", relay_token="test-relay-token")
        timeout = max(timeout, 22)
    if transport == "curl":
        monkeypatch.setenv("STACKCHAN_HTTP_TRANSPORT", "curl")

        def run(command, **kwargs):
            calls.append(command)
            assert command[:2] == ["/usr/bin/curl", "--disable"]
            assert command[command.index("--request") + 1] == expected_method
            assert command[command.index("--max-time") + 1] == str(timeout)
            assert command[-1] == "http://192.0.2.20:80/booth"
            assert "--retry" not in command
            assert "--location" not in command
            assert kwargs["input"] == (None if payload is None else json.dumps(payload).encode())
            return SimpleNamespace(returncode=0, stdout=json.dumps(body).encode() + b"\n200", stderr=b"")

        monkeypatch.setattr("mcp_server.stackchan_client.subprocess.run", run)
    else:
        def request(session, method, url, **kwargs):
            calls.append((method, url, kwargs))
            assert method.upper() == expected_method
            assert url == (
                "http://127.0.0.1:8766/device/booth" if transport == "relay"
                else "http://192.0.2.20:80/booth"
            )
            assert kwargs.get("json") == payload
            assert kwargs["allow_redirects"] is False
            assert kwargs["timeout"] == timeout
            assert session.get_adapter(url).max_retries.total == 0
            if transport == "relay":
                assert session.trust_env is False
                assert kwargs["headers"]["Authorization"] == "Bearer test-relay-token"
            return response(body)

        monkeypatch.setattr("requests.sessions.Session.request", request)
    client = StackchanClient(config)
    result = client.set_booth_mode(**arguments) if arguments else client.get_booth_mode()
    assert result == body
    assert len(calls) == 1


@pytest.mark.parametrize("enabled", [None, 0, 1, 0.0, "true", "false", [], {}])
def test_client_rejects_nonboolean_writes_without_a_request(config, enabled):
    with pytest.raises(ValueError, match="boolean"):
        StackchanClient(config).set_booth_mode(enabled)


@pytest.mark.parametrize("transport", ["direct", "relay", "curl"])
@pytest.mark.parametrize("arguments", [
    {}, {"enabled": True}, {"enabled": False},
    {"mode": "normal"}, {"mode": "muted"}, {"mode": "touch_only"},
])
@pytest.mark.parametrize("code", [302, 307, 400, 404, 409, 500, 503, 504])
def test_client_rejects_http_errors_without_retry(config, monkeypatch, transport, arguments, code):
    calls = []
    body = {"success": False, "error": "transition incomplete"}
    if transport == "relay":
        config = replace(config, transport="relay", relay_token="test-relay-token")
    if transport == "curl":
        monkeypatch.setenv("STACKCHAN_HTTP_TRANSPORT", "curl")

        def run(*_args, **_kwargs):
            calls.append(code)
            return SimpleNamespace(returncode=0, stdout=json.dumps(body).encode() + f"\n{code}".encode(), stderr=b"")

        monkeypatch.setattr("mcp_server.stackchan_client.subprocess.run", run)
    else:
        def request(*_args, **kwargs):
            calls.append(code)
            assert kwargs["allow_redirects"] is False
            return response(body, code)

        monkeypatch.setattr("requests.sessions.Session.request", request)
    client = StackchanClient(config)
    with pytest.raises(requests.HTTPError) as error:
        client.set_booth_mode(**arguments) if arguments else client.get_booth_mode()
    assert error.value.response.status_code == code
    assert error.value.response.json() == body
    assert calls == [code]


@pytest.mark.parametrize("arguments", [{}, {"enabled": None}, {"enabled": True}, {"enabled": False}])
def test_tool_only_queries_or_explicitly_sets_once(tool, device, arguments):
    content = asyncio.run(tool.run(arguments, convert_result=True))
    json.dumps(content[1])
    result = json.loads(content[1]["result"])
    enabled = arguments.get("enabled")
    assert result["success"] is True
    assert result["outcome"] == "confirmed"
    assert result["requested"] is enabled
    if enabled is None:
        assert result["operation"] == "query"
        device.get_booth_mode.assert_called_once_with()
        device.set_booth_mode.assert_not_called()
    else:
        assert result["operation"] == "set"
        assert result["status"] == booth_status(enabled)
        device.set_booth_mode.assert_called_once_with(enabled)
        device.get_booth_mode.assert_not_called()


@pytest.mark.parametrize("enabled", [0, 1, 0.0, 1.0, "true", "false", "yes", "0", "", [], {}])
def test_fastmcp_rejects_coercible_nonboolean_arguments(mcp, tool, device, enabled):
    with pytest.raises(ToolError, match="valid boolean"):
        asyncio.run(mcp.call_tool("stackchan_booth_mode", {"enabled": enabled}))
    with pytest.raises(ValueError, match="JSON boolean"):
        tool.fn(enabled)
    assert device.mock_calls == []


@pytest.mark.parametrize("arguments", [{"enabled": "null"}, {"toggle": True}, {"enable": True}])
def test_fastmcp_normalized_null_or_unknown_keys_can_only_query(mcp, device, arguments):
    # Pinned FastMCP parses "null" before Pydantic validation and ignores extra keys.
    asyncio.run(mcp.call_tool("stackchan_booth_mode", arguments))
    device.get_booth_mode.assert_called_once_with()
    device.set_booth_mode.assert_not_called()


def test_unknown_keys_do_not_change_explicit_boolean_write(mcp, device):
    asyncio.run(mcp.call_tool("stackchan_booth_mode", {"enabled": False, "toggle": True}))
    device.set_booth_mode.assert_called_once_with(False)
    device.get_booth_mode.assert_not_called()


def test_direct_python_call_still_rejects_null_string(tool, device):
    with pytest.raises(ValueError, match="JSON boolean"):
        tool.fn("null")
    assert device.mock_calls == []


def test_outing_display_name_preserves_the_existing_tool_contract(mcp):
    advertised = next(
        item for item in asyncio.run(mcp.list_tools()) if item.name == "stackchan_booth_mode"
    )
    assert advertised.title == "出门模式"
    assert "出门模式" in advertised.description
    assert "outing mode" in advertised.description


def test_tool_schema_and_operating_caveats(tool):
    assert "enabled" not in tool.parameters.get("required", [])
    assert tool.parameters["properties"]["enabled"]["anyOf"] == [{"type": "boolean"}, {"type": "null"}]
    assert "mode" not in tool.parameters.get("required", [])
    assert tool.parameters["properties"]["mode"]["enum"] == ["normal", "muted", "touch_only"]
    assert tool.parameters["properties"]["mode"]["type"] == "string"
    for text in (
        "persists across reboot", "ALL device microphone capture", "pending local recording",
        "speaker still works", "phone supplies input", "Already-downloaded audio cannot be recalled",
        "camera is", "visual feedback only", "Never toggles implicitly or retries writes",
        "hardware mic is OFF while idle", "No ambient/VAD/wake capture",
    ):
        assert text in tool.description


@pytest.mark.parametrize("status", [None, False, True, [], "on", {}, {"success": True}])
def test_tool_reports_unknown_for_malformed_status(tool, device, status):
    device.get_booth_mode.return_value = status
    result = json.loads(asyncio.run(tool.run({})))
    assert result["success"] is False
    assert result["outcome"] == "unknown"
    assert result["status"] == (status if isinstance(status, dict) else None)
    device.get_booth_mode.assert_called_once_with()
    device.set_booth_mode.assert_not_called()


@pytest.mark.parametrize("field", STATUS_FIELDS)
@pytest.mark.parametrize("value", [None, "true", "false", 0, 1, [], {}])
def test_tool_requires_actual_booleans_in_all_status_fields(tool, device, field, value):
    status = booth_status(**{field: value})
    device.get_booth_mode.return_value = status
    result = json.loads(asyncio.run(tool.run({})))
    assert result["success"] is False
    assert result["status"] == (status | {field: None})


@pytest.mark.parametrize("field", STATUS_FIELDS)
def test_tool_rejects_missing_status_fields(tool, device, field):
    status = booth_status()
    del status[field]
    device.get_booth_mode.return_value = status
    assert json.loads(asyncio.run(tool.run({})))["success"] is False


@pytest.mark.parametrize("enabled,status,message", [
    (True, booth_status(False), "does not match"),
    (False, booth_status(True), "does not match"),
    (True, booth_status(persisted=False), "Persistence"),
    (True, booth_status(capture_allowed=True), "not confirmed blocked"),
    (True, booth_status(mic_running=True), "not confirmed blocked"),
    (False, booth_status(False, capture_allowed=False), "not confirmed allowed"),
    (True, booth_status(success=False, error="NVS failed"), "successful boolean"),
])
def test_tool_exposes_partial_results_without_compensating_writes(tool, device, enabled, status, message):
    device.set_booth_mode.side_effect = None
    device.set_booth_mode.return_value = status
    result = json.loads(asyncio.run(tool.run({"enabled": enabled})))
    assert result["success"] is False
    assert result["outcome"] == "partial"
    assert result["status"] == {key: status[key] for key in STATUS_FIELDS}
    assert message in result["error"]
    assert "no write was retried" in result["note"]
    device.set_booth_mode.assert_called_once_with(enabled)
    device.get_booth_mode.assert_not_called()


def test_disabled_mode_does_not_require_mic_running_during_playback(tool, device):
    device.get_booth_mode.return_value = booth_status(False, mic_running=False)
    assert json.loads(asyncio.run(tool.run({})))["success"] is True


@pytest.mark.parametrize("enabled", [None, True, False])
@pytest.mark.parametrize("error", [requests.Timeout("timed out"), requests.ConnectionError("offline"), ValueError("invalid JSON")])
def test_tool_failure_keeps_completion_unknown_and_never_retries(tool, device, enabled, error):
    operation = device.get_booth_mode if enabled is None else device.set_booth_mode
    operation.side_effect = error
    result = json.loads(asyncio.run(tool.run({"enabled": enabled})))
    assert result["success"] is False
    assert result["outcome"] == "unknown"
    assert result["error"]
    assert len(device.mock_calls) == 1
    if enabled is not None:
        assert "State may have changed" in result["note"]
        assert "no write was retried" in result["note"]


@pytest.mark.parametrize("status", [
    {"error": "firmware unsupported"},
    booth_status(success=False, persisted=False, error="flash write failed"),
    booth_status(),
])
def test_tool_reports_only_protocol_fields_even_when_http_error_claims_success(tool, device, status):
    device.set_booth_mode.side_effect = requests.HTTPError("Service unavailable", response=response(status, 503))
    result = json.loads(asyncio.run(tool.run({"enabled": True})))
    assert result["success"] is False
    assert "HTTP 503" in result["error"]
    assert result["status"] == {key: val for key, val in status.items() if key in STATUS_FIELDS}
    assert len(device.mock_calls) == 1


def test_tool_redacts_non_json_http_error(tool, device):
    error_response = response(None, 502)
    error_response._content = b"upstream unavailable"
    device.get_booth_mode.side_effect = requests.HTTPError(response=error_response)
    result = json.loads(asyncio.run(tool.run({})))
    assert result["success"] is False
    assert result["outcome"] == "unknown"
    assert "HTTP 502" in result["error"]
    assert "upstream unavailable" not in result["error"]


@pytest.mark.parametrize("mode", ["normal", "muted", "touch_only"])
def test_tool_sets_exact_mode_once(tool, device, mode):
    device.set_booth_mode.side_effect = None
    device.set_booth_mode.return_value = input_status(mode)
    result = json.loads(asyncio.run(tool.run({"mode": mode})))
    assert result["success"] is True
    assert result["outcome"] == "confirmed"
    assert result["requested"] == mode
    assert result["operation"] == "set"
    assert result["status"] == input_status(mode)
    device.set_booth_mode.assert_called_once_with(mode=mode)
    device.get_booth_mode.assert_not_called()


@pytest.mark.parametrize("mode", ["normal", "muted", "touch_only"])
@pytest.mark.parametrize("enabled", [True, False])
def test_mode_and_enabled_are_mutually_exclusive(config, mcp, tool, device, mode, enabled):
    arguments = {"enabled": enabled, "mode": mode}
    with pytest.raises(ValueError, match="mutually exclusive"):
        StackchanClient(config).set_booth_mode(**arguments)
    with pytest.raises(ToolError, match="mutually exclusive"):
        asyncio.run(mcp.call_tool("stackchan_booth_mode", arguments))
    with pytest.raises(ValueError, match="mutually exclusive"):
        tool.fn(**arguments)
    assert device.mock_calls == []


@pytest.mark.parametrize("mode", ["", "invalid", "MUTED", "touch-only", "null", " normal", 0, True, [], {}])
def test_unknown_modes_fail_before_any_request(config, mcp, tool, device, mode):
    with pytest.raises(ValueError, match="mode must"):
        StackchanClient(config).set_booth_mode(mode=mode)
    with pytest.raises(ToolError):
        asyncio.run(mcp.call_tool("stackchan_booth_mode", {"mode": mode}))
    with pytest.raises(ValueError, match="mode must"):
        tool.fn(mode=mode)
    assert device.mock_calls == []


def test_supplied_null_mode_is_not_a_valid_mcp_mode(mcp, device):
    with pytest.raises(ToolError):
        asyncio.run(mcp.call_tool("stackchan_booth_mode", {"mode": None}))
    assert device.mock_calls == []


@pytest.mark.parametrize("mode", ["normal", "muted", "touch_only"])
@pytest.mark.parametrize("enabled", [True, False])
def test_old_firmware_cannot_confirm_explicit_mode(tool, device, mode, enabled):
    device.set_booth_mode.side_effect = None
    device.set_booth_mode.return_value = booth_status(enabled)
    result = json.loads(asyncio.run(tool.run({"mode": mode})))
    assert result["success"] is False
    assert result["outcome"] == "unknown"
    assert "matching firmware is required" in result["error"]
    assert result["status"] == booth_status(enabled)
    assert len(device.mock_calls) == 1


@pytest.mark.parametrize("mode", ["normal", "muted", "touch_only"])
def test_tool_queries_new_policy_without_inferring_full_mute_from_booth_flag(tool, device, mode):
    device.get_booth_mode.return_value = input_status(mode)
    result = json.loads(asyncio.run(tool.run({})))
    assert result["success"] is True
    assert result["status"] == input_status(mode)


@pytest.mark.parametrize("enabled", [True, False])
def test_legacy_write_requires_exact_policy_not_just_booth_flag(tool, device, enabled):
    device.set_booth_mode.side_effect = None
    device.set_booth_mode.return_value = input_status("touch_only")
    result = json.loads(asyncio.run(tool.run({"enabled": enabled})))
    assert result["success"] is False
    assert "does not match" in result["error"]


@pytest.mark.parametrize("enabled", [True, False])
def test_legacy_write_accepts_matching_new_status(tool, device, enabled):
    device.set_booth_mode.side_effect = None
    device.set_booth_mode.return_value = input_status("muted" if enabled else "normal")
    result = json.loads(asyncio.run(tool.run({"enabled": enabled})))
    assert result["success"] is True
    assert result["requested"] is enabled
    device.set_booth_mode.assert_called_once_with(enabled)


@pytest.mark.parametrize("field", ["input_mode", "continuous_capture_allowed", "touch_capture_allowed"])
@pytest.mark.parametrize("value", [None, "true", 0, 1, [], {}])
def test_new_status_requires_typed_policy_fields(tool, device, field, value):
    device.get_booth_mode.return_value = input_status("touch_only", **{field: value})
    result = json.loads(asyncio.run(tool.run({})))
    assert result["success"] is False
    assert result["outcome"] == "unknown"


@pytest.mark.parametrize("field", ["input_mode", "continuous_capture_allowed", "touch_capture_allowed"])
def test_new_status_requires_all_policy_fields(tool, device, field):
    status = input_status("touch_only")
    del status[field]
    device.get_booth_mode.return_value = status
    assert json.loads(asyncio.run(tool.run({})))["success"] is False


@pytest.mark.parametrize("mode", ["normal", "muted", "touch_only"])
@pytest.mark.parametrize("field", ["booth_mode", "capture_allowed", "continuous_capture_allowed", "touch_capture_allowed"])
def test_status_permissions_must_match_policy(tool, device, mode, field):
    status = input_status(mode)
    status[field] = not status[field]
    device.get_booth_mode.return_value = status
    result = json.loads(asyncio.run(tool.run({})))
    assert result["success"] is False
    assert result["outcome"] == "partial"


def test_touch_only_mic_can_run_during_deliberate_recording(tool, device):
    device.get_booth_mode.return_value = input_status("touch_only", mic_running=True)
    assert json.loads(asyncio.run(tool.run({})))["success"] is True


@pytest.mark.parametrize("status", [input_status("normal"), input_status("muted"), input_status("touch_only", persisted=False)])
def test_mode_write_reports_mismatch_or_failed_persistence(tool, device, status):
    device.set_booth_mode.side_effect = None
    device.set_booth_mode.return_value = status
    result = json.loads(asyncio.run(tool.run({"mode": "touch_only"})))
    assert result["success"] is False
    assert result["outcome"] == "partial"
    assert len(device.mock_calls) == 1


@pytest.mark.parametrize("error", [
    requests.Timeout("timed out"), requests.ConnectionError("offline"), ValueError("invalid JSON"),
    requests.HTTPError("unsupported", response=response(booth_status(), 400)),
    requests.HTTPError("failed", response=response(input_status("touch_only"), 503)),
])
def test_mode_write_failure_never_retries_or_falls_back_to_boolean(tool, device, error):
    device.set_booth_mode.side_effect = error
    result = json.loads(asyncio.run(tool.run({"mode": "touch_only"})))
    assert result["success"] is False
    assert result["requested"] == "touch_only"
    assert "no write was retried" in result["note"]
    device.set_booth_mode.assert_called_once_with(mode="touch_only")
    device.get_booth_mode.assert_not_called()


@pytest.mark.parametrize("status", [
    {"booth_mode": True},
    {"capture_allowed": False},
    {"input_mode": "muted"},
    input_status("muted"),
    input_status("touch_only", capture_allowed=False),
    input_status("normal", booth_mode=True),
    {"input_mode": "unknown"},
    {"input_mode": None},
])
@pytest.mark.parametrize("ready", [False, True])
def test_muted_or_unknown_policy_never_downloads_or_transcribes(config, monkeypatch, tmp_path, status, ready):
    client = Mock(spec=StackchanClient)
    client.audio_status.return_value = status | {"ready": ready}
    client.get_audio.side_effect = forbidden
    monkeypatch.setattr(mcp_tools.audio_processing, "transcribe_audio", forbidden)
    result = capture_ready_recording(client, config, audio_dir=tmp_path)
    assert result["ready"] is False
    assert result["consumed"] is False
    assert result["status"] == status | {"ready": ready}
    assert "input policy blocks" in format_listen_result(result)
    client.get_audio.assert_not_called()
    assert not list(tmp_path.iterdir())


@pytest.mark.parametrize("status", [
    {}, booth_status(False), input_status("normal"),
    input_status("touch_only"), input_status("touch_only", mic_running=True),
])
def test_compatible_policies_deliver_ready_recordings(config, monkeypatch, tmp_path, status):
    client = Mock(spec=StackchanClient)
    client.audio_status.return_value = status | {"ready": True, "source": "touch"}
    client.get_audio.return_value = b"RIFF-test-wav"
    transcribe = Mock(return_value={"text": "test touch", "duration": 1, "language": "en"})
    monkeypatch.setattr(mcp_tools.audio_processing, "transcribe_audio", transcribe)
    config = replace(config, fish_audio_key="test-key")
    result = capture_ready_recording(client, config, lang="en", audio_dir=tmp_path)
    assert result["ready"] is True
    assert result["consumed"] is True
    assert recording_source_from_result(result) == "touch"
    assert result["text"] == "test touch"
    assert result["audio_bytes"] == len(b"RIFF-test-wav")
    client.get_audio.assert_called_once_with()
    transcribe.assert_called_once()


def test_touch_only_idle_does_not_claim_continuous_listening(config):
    client = Mock(spec=StackchanClient)
    client.audio_status.return_value = input_status("touch_only", ready=False)
    result = capture_ready_recording(client, config)
    assert result["ready"] is False
    assert result["consumed"] is False
    assert "deliberate touch" in format_listen_result(result)
    assert "listening" not in format_listen_result(result)
    client.get_audio.assert_not_called()


@pytest.mark.parametrize("source", [{}, {"source": "unknown"}, {"source": "voice"}, {"source": None}])
def test_touch_only_requires_deliberate_source_before_consuming(config, source, tmp_path):
    client = Mock(spec=StackchanClient)
    client.audio_status.return_value = input_status("touch_only", ready=True, **source)
    result = capture_ready_recording(client, config, audio_dir=tmp_path)
    assert not result["consumed"]
    assert "input policy blocks" in result["error"]
    client.get_audio.assert_not_called()
    assert not list(tmp_path.iterdir())


def test_thirty_second_recording_reaches_asr_intact(config, monkeypatch, tmp_path):
    audio = io.BytesIO()
    with wave.open(audio, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(16000)
        wav.writeframes(b"\x00\x04" * (16000 * 30))
    data = audio.getvalue()
    assert len(data) == 960044
    client = Mock(spec=StackchanClient)
    client.audio_status.return_value = input_status(
        "touch_only", ready=True, source="touch", mic_state="idle",
        last_recording_finish_reason="max", last_recording_duration_ms=30000,
        last_recording_stored=True,
    )
    client.get_audio.return_value = data
    config = replace(config, fish_audio_key="test-key")

    def post_asr(url, *, headers, files, data, timeout):
        assert url == "https://api.fish.audio/v1/asr"
        assert headers == {"Authorization": "Bearer test-key", "model": "transcribe-1-pro"}
        assert files["audio"].read() == audio.getvalue()
        assert data == {"language": "zh", "diarize": "false", "tag_audio_events": "false",
                        "ignore_timestamps": "true"}
        assert timeout == config.fish_asr_timeout
        return response({"text": "complete thirty second recording", "duration": 30, "language": "zh"})

    post = Mock(side_effect=post_asr)
    monkeypatch.setattr(mcp_tools.audio_processing.requests, "post", post)
    result = capture_ready_recording(client, config, audio_dir=tmp_path)
    assert result["consumed"] is True
    assert result["audio_bytes"] == len(data)
    assert result["duration"] == 30
    assert result["status"]["last_recording_finish_reason"] == "max"
    assert result["status"]["last_recording_duration_ms"] == 30000
    assert recording_source_from_result(result) == "touch"
    client.get_audio.assert_called_once_with()
    post.assert_called_once()
