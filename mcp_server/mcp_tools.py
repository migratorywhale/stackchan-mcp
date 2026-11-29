import json
import logging
import math
import os
import shutil
import time
from contextlib import suppress
from typing import Any, cast

import requests
from pydantic import StrictBool

from . import audio_processing
from .audio_publish import publish_wav
from .audio_server import AUDIO_DIR, audio_url, start_audio_server
from .face_tracking import signal_face_tracking
from .listening import capture_ready_recording, format_listen_result
from .playback_diagnostics import diagnose_utterance, playback_attempt
from .stackchan_client import (
    InputMode,
    PcmPlaybackError,
    StackchanClient,
    post_pcm_stream,
    post_pcm_tcp_stream,
    post_pcm_udp_stream,
    validate_input_policy,
)
from .stackchan_config import VALID_FACES, StackchanConfig, config_summary, env_float
from .telemetry import emit_event, new_request_id
from .voice_inbox import clear_events, format_events, read_events

logger = logging.getLogger(__name__)

# Non-null schema rejects FastMCP's "null" string coercion; omission alone uses
# the unvalidated None default. Legacy enabled=null still queries.
_UNSET_INPUT_MODE = cast(InputMode, None)


def _booth_mode_report(
    enabled: bool | None, status: Any, error: str | None = None, *, mode: InputMode | None = None,
) -> str:
    fields = ("success", "booth_mode", "persisted", "capture_allowed", "mic_running")
    policy_fields = ("input_mode", "continuous_capture_allowed", "touch_capture_allowed")
    if isinstance(status, dict):
        # Preserve diagnostic fields, not arbitrary bodies or exception text from a peer.
        safe = {key: status[key] if type(status[key]) is bool else None
                for key in (*fields, *policy_fields[1:]) if key in status}
        if "input_mode" in status:
            value = status["input_mode"]
            safe["input_mode"] = value if value in ("normal", "muted", "touch_only") else None
        status = safe
    else:
        status = None
    problems = []
    requested = mode if mode is not None else enabled
    valid = isinstance(status, dict) and all(type(status.get(key)) is bool for key in fields)
    has_policy = isinstance(status, dict) and any(key in status for key in policy_fields)
    if mode is not None or has_policy:
        policy_valid = (
            isinstance(status, dict)
            and status.get("input_mode") in ("normal", "muted", "touch_only")
            and all(type(status.get(key)) is bool for key in policy_fields[1:])
        )
        if not policy_valid:
            problems.append("Firmware did not confirm complete input_mode support; matching firmware is required")
        valid = valid and policy_valid
    if error:
        problems.append(error)
    if not valid or status.get("success") is not True:
        problems.append("Device did not return a complete successful boolean outing status")
    else:
        actual_mode = status["input_mode"] if has_policy else ("muted" if status["booth_mode"] else "normal")
        expected_mode = mode if mode is not None else (
            "muted" if enabled else "normal"
        )
        if requested is not None and actual_mode != expected_mode:
            problems.append("Reported outing mode does not match the requested state")
        if not status["persisted"]:
            problems.append("Persistence across reboot is not confirmed")
        if status["booth_mode"] is not (actual_mode != "normal"):
            problems.append("booth_mode does not match input_mode")
        if actual_mode == "muted" and (status["capture_allowed"] or status["mic_running"]):
            problems.append("Device microphone capture is not confirmed blocked")
        if actual_mode != "muted" and not status["capture_allowed"]:
            problems.append("Normal microphone capture is not confirmed allowed")
        if has_policy:
            if status["continuous_capture_allowed"] is not (actual_mode == "normal"):
                problems.append("Continuous capture permission does not match input_mode")
            if status["touch_capture_allowed"] is not (actual_mode != "muted"):
                problems.append("Touch capture permission does not match input_mode")
    report = {
        "success": not problems,
        "operation": "query" if requested is None else "set",
        "requested": requested,
        "outcome": "confirmed" if not problems else ("partial" if valid else "unknown"),
        "status": status,
    }
    if problems:
        report["error"] = "; ".join(problems)
        report["note"] = (
            "State may have changed or only partially applied. Query to verify; no write was retried."
            if requested is not None else "Current durable outing state is unconfirmed."
        )
    return json.dumps(report, ensure_ascii=False)


def can_stream_pcm(config: StackchanConfig) -> bool:
    return (
        config.audio_mode in {"auto", "pcm"}
        and (
            (config.tts_engine == "fish-audio" and bool(config.fish_audio_key))
            or (config.tts_engine == "elevenlabs" and bool(
                (config.elevenlabs_api_key and config.elevenlabs_voice_id) or config.fish_audio_key
            ))
        )
    )


def timing_ms(start: float) -> int:
    return round((time.perf_counter() - start) * 1000)


def format_timing_ms(timings: dict[str, object]) -> str:
    parts = []
    for key, value in timings.items():
        if value is not None:
            parts.append(f"{key}={value}ms")
    return " timing[" + " ".join(parts) + "]" if parts else ""


def format_speech_confirmation(text: str) -> str:
    preview = text[:60]
    suffix = "…" if len(text) > 60 else ""
    return f"🗣️ Stack-chan is saying: \"{preview}{suffix}\""


def speech_tracking_duration(text: str) -> float:
    # Start looking while TTS is generated, then stay engaged for the estimated
    # spoken duration. Slow remote camera links can set a larger deployment
    # minimum through the same lease-duration setting used by voice triggers.
    configured_minimum = max(
        1.0,
        min(env_float("STACKCHAN_FACE_TRACK_DURATION_SEC", 8.0), 30.0),
    )
    return max(configured_minimum, min(30.0, 3.0 + len(text) / 4.0))


def audit_tool_call(name: str, **attributes: object) -> None:
    parts = []
    for key, value in attributes.items():
        if value is not None:
            parts.append(f"{key}={value!r}")
    suffix = " " + " ".join(parts) if parts else ""
    logger.info("Stack-chan MCP tool call: tool=%s%s", name, suffix)


def check_audio_dir() -> dict[str, object]:
    return {
        "path": str(AUDIO_DIR),
        "exists": AUDIO_DIR.exists(),
        "is_dir": AUDIO_DIR.is_dir(),
        "writable": os.access(AUDIO_DIR, os.W_OK),
    }


_DEVICE_ERROR_REASONS = frozenset({
    "Device channel busy; command was not queued",
    "Device outbound channel is offline",
    "Device disconnected; command was not retried",
    "Device reconnected; command was not retried",
    "Device changed while waiting; booth command was not sent",
    "Device changed while waiting; snapshot command was not sent",
    "Snapshot admission deadline elapsed; command was not sent",
    "Snapshot caller disconnected; command was not sent",
    "Snapshot yielded to capture-stop; command was not sent",
    "Snapshot yielded to an action; command was not sent",
    "Device changed during upload; command was not sent",
    "Channel write failed; completion unknown, not retried",
    "Command timed out; completion unknown, not retried",
    "response allocation failed",
    "binary response too large",
    "capture failed",
    "invalid command response",
})


def format_device_request_error(exc: requests.RequestException) -> str:
    if isinstance(exc, requests.Timeout):
        return "Stack-chan request timed out; it may be busy or the link may be slow. Availability unconfirmed."
    if isinstance(exc, requests.ConnectionError):
        return "Stack-chan is unreachable from MCP right now (connection failed). Availability unconfirmed."
    response = exc.response
    if isinstance(exc, requests.HTTPError) and response is not None:
        body = None
        if response.content and len(response.content) <= 4096:
            with suppress(ValueError, RecursionError):
                body = response.json()
        reason = body.get("error") if isinstance(body, dict) else None
        # Display only known protocol reasons, never arbitrary response content.
        if isinstance(reason, str) and reason in _DEVICE_ERROR_REASONS:
            return f"Device request failed: HTTP {response.status_code}: {reason}"
        return f"Device request failed: HTTP {response.status_code}"
    return "Device request failed; availability unconfirmed."


def _power_fields(status: dict) -> dict[str, Any]:
    report: dict[str, Any] = {}
    for key, allowed in (
        ("battery_source", ("stackchan_bsp_ina226",)),
        ("battery_current_direction", ("into_battery", "out_of_battery", "zero_or_unavailable", "unknown")),
        ("battery_status_reason", ("camera_owns_i2c", "no_valid_voltage", "bsp_reading")),
    ):
        value = status.get(key)
        report[key] = value if value in allowed else None
    for key in ("battery_voltage_available", "battery_charging", "wifi_connected"):
        value = status.get(key)
        report[key] = value if type(value) is bool else None
    for key in ("battery_voltage_v", "battery_current_a", "battery_level_percent", "uptime_ms",
                "esp_reset_reason_code", "wifi_rssi_dbm"):
        value = status.get(key)
        valid = type(value) is int or (isinstance(value, float) and math.isfinite(value))
        report[key] = value if valid else None
    sleep = status.get("wifi_power_save")
    report["wifi_power_save"] = sleep if type(sleep) in (int, bool) and sleep in (0, 1, 2) else None
    return report


def build_health_report(client: Any, config: StackchanConfig) -> dict[str, object]:
    device: dict[str, object] = {
        "base_url": client.base_url,
        "ok": False,
    }
    if config.transport == "relay":
        try:
            relay = client.relay_status(timeout=config.http_probe_timeout)
            device["relay"] = relay
            device["ok"] = relay.get("online") is True
        except requests.RequestException as exc:
            device["relay_error"] = format_device_request_error(exc)
        except Exception as exc:
            device["relay_error"] = str(exc)
        device["reachability"] = "responding" if device["ok"] else "unconfirmed"
        device["all_checks_ok"] = device["ok"]
    else:
        _probe_direct_device(client, config, device)

    return {
        "ok": bool(device.get("ok")),
        "config": config_summary(config),
        "dependencies": {
            "ffmpeg": bool(shutil.which("ffmpeg")),
            "edge_tts": bool(shutil.which(config.edge_tts_bin)),
            "fish_audio_key": bool(config.fish_audio_key),
        },
        "audio_dir": check_audio_dir(),
        "device": device,
    }


def _probe_direct_device(client: Any, config: StackchanConfig, device: dict[str, object]) -> None:
    try:
        device["audio_status"] = client.audio_status(timeout=config.http_probe_timeout)
        device["ok"] = True
    except requests.RequestException as exc:
        device["audio_status_error"] = format_device_request_error(exc)
    except Exception as exc:
        device["audio_status_error"] = str(exc)
    try:
        device["playback_status"] = client.playback_status(timeout=config.http_probe_timeout)
        device["ok"] = True
    except requests.RequestException as exc:
        device["playback_status_error"] = format_device_request_error(exc)
    except Exception as exc:
        device["playback_status_error"] = str(exc)
    device["reachability"] = "responding" if device["ok"] else "unconfirmed"
    device["all_checks_ok"] = "audio_status" in device and "playback_status" in device


@diagnose_utterance
def post_preferred_pcm_stream(
    client: StackchanClient, text: str, lang: str, config: StackchanConfig
) -> dict:
    prepared_pcm = None
    engine = config.tts_engine
    synthesis_started = time.perf_counter()
    if engine == "elevenlabs":
        prepared_pcm, engine = audio_processing.prepare_elevenlabs_pcm(text, lang, config)
    synthesis_ms = timing_ms(synthesis_started)

    def pcm_chunks():
        if prepared_pcm is not None:
            return (prepared_pcm[offset:offset + 4096] for offset in range(0, len(prepared_pcm), 4096))
        return audio_processing.iter_fish_pcm_stream(text, lang, config)

    def report(result: dict) -> dict:
        result["tts_engine"] = engine
        if prepared_pcm is not None:
            result.setdefault("timing_ms", {})["tts_prepare"] = synthesis_ms
        return result

    if config.transport == "relay" or config.pcm_transport == "staged":
        result = post_pcm_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing)
        result.setdefault("transport", "relay" if config.transport == "relay" else "staged")
        return report(result)

    if config.pcm_transport in {"auto", "tcp"}:
        try:
            return report(post_pcm_tcp_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing))
        except PcmPlaybackError as exc:
            if exc.started or config.pcm_transport == "tcp":
                raise
            logger.warning("Falling back from TCP PCM to staged PCM: %s", exc)

    if config.pcm_transport == "udp":
        return report(post_pcm_udp_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing))

    result = post_pcm_stream(client, pcm_chunks(), AUDIO_DIR, audio_processing)
    result.setdefault("transport", "staged")
    return report(result)


def register_tools(mcp, client: Any, config: StackchanConfig, image_cls):
    @mcp.tool()
    @diagnose_utterance
    def stackchan_say(text: str, lang: str = "zh") -> str:
        request_id = new_request_id()
        say_started = time.perf_counter()
        audit_tool_call(
            "stackchan_say",
            lang=lang,
            text_len=len(text),
        )
        if config.audio_mode == "paused":
            return (
                "Speech paused for audio troubleshooting; nothing was synthesized or sent. "
                "Do not retry through another playback route. Continue in text until playback is restored."
            )
        if config.transport == "direct":
            signal_face_tracking(
                "stackchan_say",
                duration=speech_tracking_duration(text),
            )
            start_audio_server(config.audio_serve_port)

        try:
            pcm_fallback_reason = None
            if can_stream_pcm(config):
                pcm_started = time.perf_counter()
                try:
                    result = post_preferred_pcm_stream(client, text, lang, config)
                    if result.get("success"):
                        diag = (
                            f" transport={result.get('transport', 'staged')}"
                            f" tts={result.get('tts_engine', config.tts_engine)}"
                            f" session={result.get('session', '?')}"
                            f" segments={result.get('segments', '?')}"
                            f" bytes={result.get('total_bytes', '?')}"
                            f" gain={result.get('pcm_gain', '?')}"
                            f" limited={result.get('limited_samples', '?')}"
                            f" declicked={result.get('declicked_samples', '?')}"
                        )
                        timings = dict(result.get("timing_ms", {}))
                        timings["say_total"] = timing_ms(say_started)
                        emit_event(
                            "stackchan.say.completed",
                            body="PCM speech playback accepted",
                            request_id=request_id,
                            attributes={
                                "stackchan.audio.path": "pcm",
                                "stackchan.audio.mode": config.audio_mode,
                                "stackchan.pcm.transport": result.get("transport", "staged"),
                                "stackchan.tts.engine": result.get("tts_engine", config.tts_engine),
                                "stackchan.tts.requested_engine": config.tts_engine,
                                "stackchan.lang": lang,
                                "stackchan.text.length": len(text),
                                "stackchan.pcm.segments": result.get("segments"),
                                "stackchan.pcm.bytes": result.get("total_bytes"),
                                **{f"stackchan.latency.{key}_ms": value for key, value in timings.items()},
                            },
                        )
                        if result.get("saved_pcm"):
                            diag += f" saved={result['saved_pcm']}"
                        logger.info("PCM speech accepted: lang=%s%s%s", lang, diag, format_timing_ms(timings))
                        confirmation = format_speech_confirmation(text)
                        if config.tts_engine == "elevenlabs" and result.get("tts_engine") == "fish-audio":
                            confirmation += " (Fish fallback)"
                        return confirmation
                    pcm_fallback_reason = f"PCM play returned {result}"
                    if config.audio_mode == "pcm" or config.transport == "relay" or config.tts_engine == "elevenlabs":
                        return f"❌ PCM play failed: {result}"
                    logger.warning("Falling back to WAV TTS: %s", pcm_fallback_reason)
                except PcmPlaybackError as exc:
                    if exc.started:
                        logger.error("PCM playback failed after audio started: %s", exc)
                        return f"❌ PCM playback failed after audio started: {exc}"
                    pcm_fallback_reason = str(exc)
                    if config.audio_mode == "pcm" or config.transport == "relay" or config.tts_engine == "elevenlabs":
                        logger.error("PCM playback failed in forced PCM mode: %s", exc)
                        return f"❌ PCM playback failed: {exc}"
                    logger.warning("Falling back to WAV TTS after PCM failure: %s", exc)
                except Exception as exc:
                    pcm_fallback_reason = str(exc)
                    if config.audio_mode == "pcm" or config.transport == "relay" or config.tts_engine == "elevenlabs":
                        logger.error("PCM playback failed in forced PCM mode: %s", exc)
                        return f"❌ PCM playback failed: {exc}"
                    logger.warning("Falling back to WAV TTS after PCM failure: %s", exc)
                logger.info("PCM attempt failed before playback after %sms; using WAV fallback", timing_ms(pcm_started))
                emit_event(
                    "stackchan.say.fallback.wav",
                    body="PCM failed before playback; using WAV fallback",
                    severity_text="WARN",
                    request_id=request_id,
                    attributes={
                        "stackchan.audio.mode": config.audio_mode,
                        "stackchan.tts.engine": config.tts_engine,
                        "stackchan.error": pcm_fallback_reason,
                        "stackchan.latency.pcm_attempt_ms": timing_ms(pcm_started),
                    },
                )
            elif config.audio_mode == "pcm" and config.transport != "relay":
                return "❌ PCM playback unavailable: configure fish-audio or elevenlabs TTS credentials"

            wav_timing = {}
            tts_details: dict[str, str] = {}
            t0 = time.perf_counter()
            if config.tts_engine == "elevenlabs":
                wav_path = audio_processing.generate_tts(text, lang, config, details=tts_details)
            else:
                wav_path = audio_processing.generate_tts(text, lang, config)
            engine = tts_details.get("engine", config.tts_engine)
            provider_fallback = config.tts_engine == "elevenlabs" and engine == "fish-audio"
            confirmation = format_speech_confirmation(text) + (" (Fish fallback)" if provider_fallback else "")
            wav_timing["tts"] = timing_ms(t0)
            t0 = time.perf_counter()
            audio_processing.validate_playback_wav(wav_path)
            wav_timing["validate"] = timing_ms(t0)
            if config.transport == "relay":
                result = post_pcm_stream(
                    client, audio_processing.iter_wav_pcm(wav_path), AUDIO_DIR, audio_processing
                )
                if result.get("success"):
                    logger.info("Relay WAV speech accepted: tts=%s lang=%s", engine, lang)
                    return confirmation
                return f"PCM play failed: {result}"
            if config.audio_publish_target:
                t0 = time.perf_counter()
                publish_wav(
                    wav_path,
                    config.audio_publish_target,
                    config.audio_publish_timeout,
                    config.audio_publish_attempts,
                )
                wav_timing["publish"] = timing_ms(t0)
            baseline_started_ms = None
            baseline_playing = False
            try:
                t0 = time.perf_counter()
                baseline_status = client.playback_status()
                wav_timing["status"] = timing_ms(t0)
                baseline_started_ms = baseline_status.get("started_ms")
                baseline_playing = bool(baseline_status.get("playing"))
            except Exception as exc:
                logger.warning("Could not read playback status before /play: %s", exc)

            t0 = time.perf_counter()
            voice_url = audio_url(config.mac_ip, config.audio_serve_port, wav_path.name)
            with playback_attempt("wav") as diagnostic:
                diagnostic.inspect_wav(wav_path, voice_url)
                diagnostic.submitting()
                result = client.play(voice_url)
                if result.get("success"):
                    diagnostic.result = "accepted"
            wav_timing["play_post"] = timing_ms(t0)

            if result.get("success"):
                if not baseline_playing:
                    t0 = time.perf_counter()
                    start_result = client.wait_for_playback_start(
                        baseline_started_ms=baseline_started_ms
                    )
                    wav_timing["playback_wait"] = timing_ms(t0)
                    if not start_result.get("started"):
                        status = start_result.get("status", {})
                        # 2026/9/2假红教训：队列ack成功后轮询未确认≠没播。
                        # 高延迟链路(exit node/蜂窝)下短句常在轮询间隙播完。降级为⚠️，不再报❌。
                        return (
                            "⚠️ Play queued OK; start not confirmed within poll window "
                            "(likely latency — clip may have already played): "
                            f"kind={status.get('kind', '?')} "
                            f"playing={status.get('playing', '?')} "
                            f"current_bytes={status.get('current_bytes', '?')} "
                            f"started_ms={status.get('started_ms', '?')} "
                            f"deadline_ms={status.get('deadline_ms', '?')}"
                        )
                fallback_note = " (PCM fallback)" if pcm_fallback_reason else ""
                wav_timing["say_total"] = timing_ms(say_started)
                emit_event(
                    "stackchan.say.completed",
                    body="WAV speech playback accepted",
                    request_id=request_id,
                    attributes={
                        "stackchan.audio.path": "wav",
                        "stackchan.audio.mode": config.audio_mode,
                        "stackchan.tts.engine": engine,
                        "stackchan.tts.requested_engine": config.tts_engine,
                        "stackchan.lang": lang,
                        "stackchan.text.length": len(text),
                        "stackchan.fallback.used": bool(pcm_fallback_reason),
                        **{f"stackchan.latency.{key}_ms": value for key, value in wav_timing.items()},
                    },
                )
                logger.info(
                    "WAV speech accepted: engine=%s lang=%s mode=%s%s%s",
                    engine,
                    lang,
                    config.audio_mode,
                    fallback_note,
                    format_timing_ms(wav_timing),
                )
                return confirmation
            emit_event(
                "stackchan.say.failed",
                body="Playback request failed",
                severity_text="ERROR",
                request_id=request_id,
                attributes={
                    "stackchan.audio.path": "wav",
                    "stackchan.audio.mode": config.audio_mode,
                    "stackchan.error": str(result),
                    "stackchan.latency.say_total_ms": timing_ms(say_started),
                },
            )
            return f"❌ Play failed: {result}"
        except Exception as exc:
            emit_event(
                "stackchan.say.failed",
                body="Speech tool raised an exception",
                severity_text="ERROR",
                request_id=request_id,
                attributes={
                    "stackchan.audio.mode": config.audio_mode,
                    "stackchan.error": str(exc),
                    "stackchan.latency.say_total_ms": timing_ms(say_started),
                },
            )
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_listen(lang: str = "zh") -> str:
        audit_tool_call("stackchan_listen", lang=lang)
        try:
            result = capture_ready_recording(client, config, lang=lang)
            return format_listen_result(result)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_move(x: float = 0, y: float = 0, speed: int = 50) -> str:
        audit_tool_call("stackchan_move", x=x, y=y, speed=speed)
        try:
            x = max(-128, min(128, x))
            y = max(0, min(90, y))
            speed = max(0, min(100, speed))
            result = client.move(x, y, speed)
            if result.get("success"):
                return f"🤖 Head moved to x={x:.0f}° y={y:.0f}° (speed {speed}%)"
            return f"❌ Move failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_nod() -> str:
        audit_tool_call("stackchan_nod")
        try:
            result = client.gesture("nod")
            return "🤖 *nods yes*" if result.get("success") else f"❌ Nod failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_shake() -> str:
        audit_tool_call("stackchan_shake")
        try:
            result = client.gesture("shake")
            return "🤖 *shakes head no*" if result.get("success") else f"❌ Shake failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_face(expression: str = "calm") -> str:
        audit_tool_call("stackchan_face", expression=expression)
        if expression not in VALID_FACES:
            return f"❌ Unknown expression. Choose from: {', '.join(VALID_FACES)}"
        try:
            result = client.set_face(expression)
            if result.get("success"):
                faces = {
                    "calm": "😊",
                    "thinking": "🤔",
                    "happy": "🐋",
                    "sleepy": "😴",
                    "shy": "😳",
                    "smug": "😏",
                    "pouty": "😤",
                }
                return f"{faces.get(expression, '🤖')} Face: {expression}"
            return f"❌ Face change failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool(structured_output=False)
    def stackchan_see() -> list[object] | str:
        audit_tool_call("stackchan_see")
        try:
            jpeg_data, size = client.snapshot()
            if jpeg_data is None:
                return "❌ Camera capture failed"
            img_path = AUDIO_DIR / f"cam_{int(time.time()*1000)}.jpg"
            img_path.write_bytes(jpeg_data)
            return [
                image_cls(data=jpeg_data, format="jpeg"),
                f"📷 Photo captured ({size} bytes). Saved to: {img_path}",
            ]
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_home() -> str:
        audit_tool_call("stackchan_home")
        try:
            result = client.gesture("home")
            return "🤖 Head returned to home position" if result.get("success") else f"❌ Home failed: {result}"
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_status() -> str:
        audit_tool_call("stackchan_status")
        try:
            if config.transport == "relay":
                status = client.relay_status(timeout=config.http_probe_timeout)
                return (
                    f"Stack-chan relay online={status.get('online', False)} "
                    f"busy={status.get('busy', False)} last_seen_age={status.get('last_seen_age')} "
                    f"pending_path={status.get('pending_path')} "
                    f"booth_priority_reserved={status.get('booth_priority_reserved', False)}"
                )
            status = client.audio_status(timeout=config.http_probe_timeout)
            return f"✅ Stack-chan online at {config.stackchan_ip} | Mode: {status.get('mode', '?')} | Recording ready: {status.get('ready', '?')}"
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool(title="出门模式")
    def stackchan_booth_mode(
        enabled: StrictBool | None = None, mode: InputMode = _UNSET_INPUT_MODE,
    ) -> str:
        """Query outing mode (出门模式) with no arguments; set enabled OR mode.

        The legacy tool name stays stackchan_booth_mode for existing callers.
        enabled=true means muted; enabled=false means normal. mode accepts normal,
        muted, or touch_only, mutually exclusive with enabled. Never toggles implicitly or retries writes.
        The policy persists across reboot. Muted blocks ALL device microphone capture
        and clears pending local recording; touch gives visual feedback only, and the
        phone supplies input. In touch_only the hardware mic is OFF while idle;
        deliberate touch starts one usual bounded recording, then the mic turns OFF.
        No ambient/VAD/wake capture is allowed in touch_only. The speaker still works
        and the camera is unchanged. Normal resumes normal device capture.
        Explicit mode writes require firmware reporting the new input_mode contract.
        Already-downloaded audio cannot be recalled. Check success and all reported
        status fields: a failed/partial/unknown result does not confirm privacy or
        persistence. After an uncertain write, query before deciding what to do next.
        """
        validate_input_policy(enabled, mode)
        audit_tool_call("stackchan_booth_mode", enabled=enabled, mode=mode)
        try:
            if mode is not None:
                status = client.set_booth_mode(mode=mode)
            else:
                status = client.get_booth_mode() if enabled is None else client.set_booth_mode(enabled)
            return _booth_mode_report(enabled, status, mode=mode)
        except requests.HTTPError as exc:
            status = None
            detail = format_device_request_error(exc)
            if exc.response is not None and exc.response.content and len(exc.response.content) <= 4096:
                with suppress(ValueError, RecursionError):
                    status = exc.response.json()
            return _booth_mode_report(enabled, status, detail, mode=mode)
        except requests.RequestException as exc:
            return _booth_mode_report(enabled, None, format_device_request_error(exc), mode=mode)
        except Exception:
            return _booth_mode_report(enabled, None, "Device returned an invalid outing response", mode=mode)

    @mcp.tool()
    def stackchan_health() -> str:
        """Non-destructive health check for config, dependencies, and device status."""
        audit_tool_call("stackchan_health")
        return json.dumps(build_health_report(client, config), ensure_ascii=False, indent=2)

    @mcp.tool()
    def stackchan_config_summary() -> str:
        """Return Stack-chan runtime config without secrets."""
        audit_tool_call("stackchan_config_summary")
        return json.dumps(config_summary(config), ensure_ascii=False, indent=2)

    @mcp.tool()
    def stackchan_playback_status() -> str:
        audit_tool_call("stackchan_playback_status")
        try:
            status = client.playback_status(timeout=config.http_probe_timeout)
            power = _power_fields(status)
            return (
                "Playback "
                f"kind={status.get('kind', '?')} "
                f"playing={status.get('playing', '?')} "
                f"pcm_queue={status.get('queued_pcm_segments', '?')}/"
                f"{status.get('queued_pcm_bytes', '?')}B "
                f"audio_queue={status.get('audio_queue_depth', '?')} "
                f"download_queue={status.get('download_queue_depth', '?')} "
                f"download_in_flight={status.get('download_in_flight', '?')} "
                f"mic={status.get('mic_state', '?')} "
                f"gesture={status.get('gesture', '?')} "
                f"heap={status.get('free_heap', '?')} "
                f"psram={status.get('free_psram', '?')} "
                f"battery_source={power['battery_source']} "
                f"battery_voltage_v={power['battery_voltage_v']} "
                f"battery_current_a={power['battery_current_a']} "
                f"battery_current_direction={power['battery_current_direction']} "
                f"battery_level_percent={power['battery_level_percent']} "
                f"battery_charging={power['battery_charging']} "
                f"battery_status_reason={power['battery_status_reason']}"
            )
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_power_status() -> str:
        """Read voltage/current diagnostics once without consuming audio or changing power.

        Percentage and direct charger state can be null. BSP current is positive
        out of the battery and negative into it; this is not the CoreS3 PMIC API.
        No automatic polling or retry is performed.
        """
        audit_tool_call("stackchan_power_status")
        try:
            status = client.playback_status(timeout=config.http_probe_timeout)
            report = _power_fields(status)
            report["telemetry_reported"] = report["battery_voltage_available"] is not None
            report["host_received_at_unix_ms"] = int(time.time() * 1000)
            if not report["telemetry_reported"]:
                report["battery_status_reason"] = "firmware_telemetry_unavailable"
            return json.dumps(report, ensure_ascii=False, allow_nan=False)
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception:
            return "Power status unavailable: invalid device response."

    @mcp.tool()
    def stackchan_sense() -> str:
        """Read environmental sensor data from the robot: temperature, humidity, and barometric
        pressure. Use this to understand the physical conditions around Stack-chan. A falling
        barometric pressure reading often precedes weather changes and headaches — worth noting
        when someone reports feeling unwell. Values are returned only for sensors that report
        a valid reading; missing or NaN fields are silently omitted."""
        audit_tool_call("stackchan_sense")
        try:
            data = client.read_env()
            parts = []
            temp = data.get("temperature")
            if temp is not None:
                try:
                    if temp == temp:  # NaN check
                        parts.append(f"🌡️ {float(temp):.1f}°C")
                except (TypeError, ValueError):
                    pass
            humidity = data.get("humidity")
            if humidity is not None:
                try:
                    if humidity == humidity:
                        parts.append(f"💧 {float(humidity):.1f}%")
                except (TypeError, ValueError):
                    pass
            pressure = data.get("pressure")
            if pressure is not None:
                try:
                    if pressure == pressure:
                        parts.append(f"🔽 {float(pressure):.1f} hPa")
                except (TypeError, ValueError):
                    pass
            if not parts:
                return "⚠️ No sensor data available"
            return "  ".join(parts)
        except requests.RequestException as exc:
            return format_device_request_error(exc)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_voice_inbox(limit: int = 10) -> str:
        audit_tool_call("stackchan_voice_inbox", limit=limit)
        try:
            events = read_events(limit=limit)
            return format_events(events)
        except Exception as exc:
            return f"❌ Error: {exc}"

    @mcp.tool()
    def stackchan_voice_inbox_clear() -> str:
        audit_tool_call("stackchan_voice_inbox_clear")
        try:
            clear_events()
            return "Stack-chan voice inbox cleared."
        except Exception as exc:
            return f"❌ Error: {exc}"
