from pathlib import Path
from typing import Any

from . import audio_processing
from .audio_server import recording_directory, save_recording
from .stackchan_client import StackchanClient
from .stackchan_config import StackchanConfig


def capture_ready_recording(
    client: StackchanClient,
    config: StackchanConfig,
    *,
    lang: str = "zh",
    audio_dir: Path | None = None,
) -> dict[str, Any]:
    """Consume and transcribe the current recording only when the device says it is ready."""
    status = client.audio_status()
    input_mode = status.get("input_mode")
    # booth_mode also means touch_only on new firmware, not necessarily full mute.
    if (
        ("capture_allowed" in status and status["capture_allowed"] is not True)
        or ("input_mode" in status and input_mode not in ("normal", "touch_only"))
        or ("booth_mode" in status and status["booth_mode"] is not (input_mode == "touch_only"))
        or ("touch_capture_allowed" in status and status["touch_capture_allowed"] is not True)
        or ("continuous_capture_allowed" in status
            and status["continuous_capture_allowed"] is not (input_mode == "normal"))
        or (input_mode == "touch_only" and status.get("ready") and status.get("source") != "touch")
    ):
        return {
            "ready": False,
            "consumed": False,
            "status": status,
            "error": "Device input policy blocks microphone audio consumption.",
        }
    if status.get("ready") is not True:
        return {
            "ready": False,
            "consumed": False,
            "status": status,
        }

    if not config.fish_audio_key:
        return {
            "ready": True,
            "consumed": False,
            "status": status,
            "error": "Fish Audio key is not configured; set FISH_AUDIO_KEY before consuming audio.",
        }

    directory = recording_directory(audio_dir)
    audio_data = client.get_audio()
    if audio_data is None:
        return {
            "ready": True,
            "consumed": False,
            "status": status,
            "error": "Failed to fetch audio from Stack-chan",
        }

    wav_path = save_recording(audio_data, directory, "rec_")

    asr_result = audio_processing.transcribe_audio(wav_path, lang, config)
    return {
        "ready": True,
        "consumed": True,
        "status": status,
        "wav_path": str(wav_path),
        "audio_bytes": len(audio_data),
        "text": asr_result.get("text", ""),
        "duration": asr_result.get("duration", 0),
        "language": asr_result.get("language", "?"),
    }


def format_listen_result(result: dict[str, Any]) -> str:
    if result.get("error"):
        return f"❌ {result['error']}"

    if not result.get("ready"):
        if result.get("status", {}).get("input_mode") == "touch_only":
            return "No recording ready. Touch-only input is enabled; deliberate touch starts a bounded recording."
        return "🎤 No recording ready. Stack-chan is listening... (speak to it and try again)"

    text = result.get("text", "")
    duration = result.get("duration", 0)
    language = result.get("language", "?")
    if text:
        return f"👂 Heard ({duration:.1f}s, {language}): \"{text}\""

    audio_bytes = result.get("audio_bytes", 0)
    return (
        f"🎤 Recording captured ({audio_bytes} bytes, {duration:.1f}s) "
        f"but ASR returned empty text. Detected language: {language}. Audio may be too quiet."
    )
