import json
import os
from dataclasses import fields, replace
from unittest.mock import Mock

import pytest
import requests

from mcp_server import audio_processing, stackchan_config


@pytest.fixture
def config(monkeypatch):
    for name in os.environ:
        if name.startswith(("STACKCHAN_", "FISH_AUDIO_", "ELEVENLABS_")):
            monkeypatch.delenv(name)
    monkeypatch.setattr(stackchan_config, "load_dotenv", lambda: None)
    monkeypatch.setattr(stackchan_config, "resolve_mac_ip", lambda *_args: "192.0.2.10")
    return replace(stackchan_config.load_config(), fish_audio_key="test-asr-key")


def test_asr_defaults_to_pro_and_reports_nonsecret_model(config):
    assert config.fish_asr_model == "transcribe-1-pro"
    summary = stackchan_config.config_summary(config)
    assert summary["asr"] == {"engine": "fish-audio", "model": "transcribe-1-pro"}
    assert config.fish_audio_key not in json.dumps(summary)


@pytest.mark.parametrize("model", ["transcribe-1", "transcribe-1-pro"])
def test_asr_model_env_selects_known_model(config, monkeypatch, model):
    monkeypatch.setenv("STACKCHAN_FISH_ASR_MODEL", model)
    assert stackchan_config.load_config().fish_asr_model == model


@pytest.mark.parametrize("model", ["", "transcribe-1pro", "unknown", "Transcribe-1-Pro"])
def test_asr_model_typo_fails_instead_of_silently_selecting_old_model(config, monkeypatch, model):
    monkeypatch.setenv("STACKCHAN_FISH_ASR_MODEL", model)
    with pytest.raises(ValueError, match="STACKCHAN_FISH_ASR_MODEL"):
        stackchan_config.load_config()


@pytest.mark.parametrize("absent", [{"fish_asr_model", "fish_tts_model"}, {"fish_tts_model"}])
def test_existing_positional_config_constructor_keeps_its_layout(config, absent):
    previous = [getattr(config, item.name) for item in fields(config)
                if item.name not in absent]
    assert stackchan_config.StackchanConfig(*previous) == config


@pytest.mark.parametrize("model", ["transcribe-1", "transcribe-1-pro"])
@pytest.mark.parametrize("lang", ["zh", "ja"])
def test_asr_request_contract(config, monkeypatch, tmp_path, model, lang):
    config = replace(config, fish_asr_model=model)
    path = tmp_path / "sample.wav"
    path.write_bytes(b"test-audio")
    result = {"text": "sample transcript", "duration": 1.0, "language": lang,
              "segments": [], "request_id": "test-request"}
    response = Mock(spec=requests.Response)
    response.json.return_value = result

    def send(url, *, headers, files, data, timeout):
        assert url == "https://api.fish.audio/v1/asr"
        assert headers == {"Authorization": "Bearer test-asr-key", "model": model}
        assert files["audio"].read() == b"test-audio"
        expected = {"language": lang}
        if model == "transcribe-1-pro":
            expected.update(diarize="false", tag_audio_events="false", ignore_timestamps="true")
        assert data == expected
        assert timeout == config.fish_asr_timeout
        return response

    post = Mock(side_effect=send)
    monkeypatch.setattr(audio_processing.requests, "post", post)
    assert audio_processing.transcribe_audio(path, lang, config) == result
    response.raise_for_status.assert_called_once_with()
    post.assert_called_once()
    assert post.call_args.kwargs["files"]["audio"].closed


@pytest.mark.parametrize("error", [requests.Timeout("timeout"), requests.HTTPError("HTTP error")])
def test_asr_failure_is_not_retried_or_silently_fallen_back(config, monkeypatch, tmp_path, error):
    path = tmp_path / "sample.wav"
    path.write_bytes(b"test-audio")
    post = Mock(side_effect=error)
    monkeypatch.setattr(audio_processing.requests, "post", post)
    with pytest.raises(type(error)):
        audio_processing.transcribe_audio(path, "zh", config)
    post.assert_called_once()


def test_invalid_direct_config_does_not_open_audio_or_call_fish(config, monkeypatch, tmp_path):
    post = Mock()
    monkeypatch.setattr(audio_processing.requests, "post", post)
    with pytest.raises(ValueError, match="ASR model"):
        audio_processing.transcribe_audio(
            tmp_path / "nonexistent.wav", "zh", replace(config, fish_asr_model="typo")
        )
    post.assert_not_called()


def test_bridge_start_logs_active_model_without_transcribing(config, monkeypatch, capsys):
    from mcp_server import stackchan_client
    from scripts import stackchan_voice_bridge as bridge

    monkeypatch.setattr(bridge, "load_env_file", lambda _path: None)
    monkeypatch.setattr(stackchan_config, "load_config", lambda: config)
    client = Mock()
    client.audio_status.return_value = {"ready": False}
    monkeypatch.setattr(stackchan_client, "StackchanClient", lambda _config: client)
    monkeypatch.setattr("sys.argv", ["bridge", "--dry-run", "--once", "--no-inbox"])
    assert bridge.main() == 0
    events = [json.loads(line) for line in capsys.readouterr().out.splitlines()]
    assert events[0]["type"] == "start"
    assert events[0]["asr_model"] == "transcribe-1-pro"
    assert events[0]["dry_run"] is True
    assert config.fish_audio_key not in json.dumps(events)
    assert events[1]["type"] == "status"
    client.get_audio.assert_not_called()
