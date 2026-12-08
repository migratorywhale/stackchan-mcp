import logging
import os
import shutil
import struct
import subprocess
import time
import uuid
import wave
from pathlib import Path

import requests

from .audio_server import AUDIO_DIR, TEMP_AUDIO_DIR
from .elevenlabs_tts import TtsSynthesisError, collect_pcm, synthesize_pcm
from .stackchan_config import (
    EDGE_VOICES,
    PCM_CHANNELS,
    PCM_CONTENT_TYPE,
    PCM_SAMPLE_RATE,
    PCM_SAMPLE_WIDTH,
    VALID_FISH_ASR_MODELS,
    StackchanConfig,
)

logger = logging.getLogger(__name__)


def new_tts_stem() -> str:
    return f"tts_{int(time.time() * 1000)}_{uuid.uuid4().hex}"


def raise_for_fish_status(resp: requests.Response) -> None:
    try:
        resp.raise_for_status()
        return
    except requests.HTTPError as exc:
        try:
            detail = resp.text.strip()
        except Exception:
            detail = ""
        if len(detail) > 500:
            detail = detail[:500] + "…"
        message = str(exc)
        if detail:
            message = f"{message}; Fish response: {detail}"
        raise requests.HTTPError(message, response=resp) from exc


def validate_playback_wav(wav_path: Path) -> None:
    try:
        with wave.open(str(wav_path), "rb") as wav:
            channels = wav.getnchannels()
            sample_rate = wav.getframerate()
            sample_width = wav.getsampwidth()
            compression = wav.getcomptype()
            frame_count = wav.getnframes()

            if (
                compression != "NONE"
                or channels != 1
                or sample_rate != PCM_SAMPLE_RATE
                or sample_width != PCM_SAMPLE_WIDTH
            ):
                raise ValueError(
                    "unsupported WAV format: "
                    f"compression={compression} channels={channels} "
                    f"rate={sample_rate} width={sample_width}"
                )
            if frame_count <= 0:
                raise ValueError("WAV has no audio frames")

            pcm = wav.readframes(frame_count)
            expected_bytes = frame_count * channels * sample_width
            if len(pcm) != expected_bytes:
                raise ValueError(f"truncated WAV data: got={len(pcm)} expected={expected_bytes}")
    except (EOFError, wave.Error) as exc:
        raise ValueError(f"invalid WAV file: {exc}") from exc


def publish_validated_wav(temp_wav_path: Path, final_stem: str) -> Path:
    validate_playback_wav(temp_wav_path)
    final_path = AUDIO_DIR / f"{final_stem}.wav"
    os.replace(temp_wav_path, final_path)
    return final_path


def require_executable(name: str) -> str:
    executable = shutil.which(name)
    if not executable:
        raise RuntimeError(f"Required executable not found on PATH: {name}")
    return executable


def tts_edge(text: str, lang: str, config: StackchanConfig) -> Path:
    voice = EDGE_VOICES.get(lang, EDGE_VOICES["zh"])
    stem = new_tts_stem()
    mp3_path = TEMP_AUDIO_DIR / f"{stem}.mp3"
    temp_wav_path = TEMP_AUDIO_DIR / f"{stem}.wav"
    ffmpeg_bin = require_executable("ffmpeg")
    try:
        subprocess.run(  # noqa: S603 - shell=False and executable/args are controlled.
            [
                config.edge_tts_bin,
                "--voice",
                voice,
                "--text",
                text,
                "--write-media",
                str(mp3_path),
            ],
            check=True,
            capture_output=True,
        )
        subprocess.run(  # noqa: S603 - shell=False and executable/args are controlled.
            [
                ffmpeg_bin,
                "-y",
                "-i",
                str(mp3_path),
                "-ar",
                str(PCM_SAMPLE_RATE),
                "-ac",
                "1",
                "-sample_fmt",
                "s16",
                str(temp_wav_path),
            ],
            check=True,
            capture_output=True,
        )
        return publish_validated_wav(temp_wav_path, stem)
    finally:
        mp3_path.unlink(missing_ok=True)
        temp_wav_path.unlink(missing_ok=True)


def fish_tts_headers(config: StackchanConfig) -> dict[str, str]:
    headers = {"Authorization": f"Bearer {config.fish_audio_key}", "Content-Type": "application/json"}
    if config.fish_tts_model:
        headers["model"] = config.fish_tts_model
    return headers


def tts_fish(text: str, lang: str, config: StackchanConfig) -> Path:
    model_id = config.fish_audio_model_zh if lang == "zh" else config.fish_audio_model_en
    stem = new_tts_stem()
    raw_path = TEMP_AUDIO_DIR / f"{stem}_raw.wav"
    temp_wav_path = TEMP_AUDIO_DIR / f"{stem}.wav"
    ffmpeg_bin = require_executable("ffmpeg")
    try:
        resp = requests.post(
            "https://api.fish.audio/v1/tts",
            headers=fish_tts_headers(config),
            json={
                "text": text,
                "reference_id": model_id,
                "format": "wav",
                "sample_rate": PCM_SAMPLE_RATE,
            },
            timeout=config.fish_tts_timeout,
        )
        raise_for_fish_status(resp)
        raw_path.write_bytes(resp.content)
        subprocess.run(  # noqa: S603 - shell=False and executable/args are controlled.
            [
                ffmpeg_bin,
                "-y",
                "-i",
                str(raw_path),
                "-af",
                "loudnorm=I=-16:TP=-3:LRA=11,alimiter=limit=0.9:attack=0.1:release=50",
                "-ar",
                str(PCM_SAMPLE_RATE),
                "-ac",
                "1",
                "-sample_fmt",
                "s16",
                str(temp_wav_path),
            ],
            check=True,
            capture_output=True,
        )
        return publish_validated_wav(temp_wav_path, stem)
    finally:
        raw_path.unlink(missing_ok=True)
        temp_wav_path.unlink(missing_ok=True)


def generate_tts(
    text: str, lang: str, config: StackchanConfig, *, details: dict[str, str] | None = None
) -> Path:
    if config.tts_engine == "elevenlabs":
        pcm, engine = prepare_elevenlabs_pcm(text, lang, config)
        if details is not None:
            details["engine"] = engine
        stem = new_tts_stem()
        temp_wav_path = TEMP_AUDIO_DIR / f"{stem}.wav"
        try:
            with wave.open(str(temp_wav_path), "wb") as wav:
                wav.setnchannels(PCM_CHANNELS)
                wav.setsampwidth(PCM_SAMPLE_WIDTH)
                wav.setframerate(PCM_SAMPLE_RATE)
                wav.writeframes(pcm)
            return publish_validated_wav(temp_wav_path, stem)
        finally:
            temp_wav_path.unlink(missing_ok=True)
    if config.tts_engine == "fish-audio" and config.fish_audio_key:
        return tts_fish(text, lang, config)
    return tts_edge(text, lang, config)


def prepare_elevenlabs_pcm(text: str, lang: str, config: StackchanConfig) -> tuple[bytes, str]:
    try:
        return synthesize_pcm(text, config), "elevenlabs"
    except TtsSynthesisError as exc:
        if not config.fish_audio_key:
            raise TtsSynthesisError(f"{exc}; Fish fallback is not configured") from None
        logger.warning("ElevenLabs unavailable; synthesizing once with Fish: %s", exc)

    # Never expose a partial provider response to the body before switching voices.
    chunks = iter_fish_pcm_stream(text, lang, config)
    try:
        pcm = collect_pcm(
            chunks,
            max_bytes=config.max_pcm_payload_bytes,
            deadline=time.monotonic() + config.fish_tts_timeout,
        )
    except (requests.RequestException, ValueError) as exc:
        raise TtsSynthesisError(f"Fish fallback failed ({type(exc).__name__})") from None
    finally:
        chunks.close()
    return pcm, "fish-audio"


def iter_wav_pcm(wav_path: Path):
    """Read validated TTS audio without forwarding the WAV container to the device."""
    validate_playback_wav(wav_path)
    with wave.open(str(wav_path), "rb") as wav:
        while chunk := wav.readframes(24 * 1024):
            yield chunk


def validate_pcm_contract(sample_rate: int, channels: int, sample_width: int) -> None:
    if sample_rate != PCM_SAMPLE_RATE or channels != PCM_CHANNELS or sample_width != PCM_SAMPLE_WIDTH:
        raise ValueError(
            f"unsupported PCM format: rate={sample_rate} channels={channels} width={sample_width}"
        )


def condition_pcm_chunk(chunk: bytes, *, gain: float, limit: float) -> tuple[bytes, int]:
    if not chunk:
        return chunk, 0
    if len(chunk) % PCM_SAMPLE_WIDTH != 0:
        raise ValueError(f"invalid PCM payload size: {len(chunk)}")

    peak = int(32767 * limit)
    out = bytearray(len(chunk))
    limited = 0
    for offset in range(0, len(chunk), PCM_SAMPLE_WIDTH):
        sample = struct.unpack_from("<h", chunk, offset)[0]
        scaled = int(sample * gain)
        if scaled > peak:
            scaled = peak
            limited += 1
        elif scaled < -peak:
            scaled = -peak
            limited += 1
        struct.pack_into("<h", out, offset, scaled)
    return bytes(out), limited


def declick_pcm_segment(segment: bytes, previous_tail_sample: int | None, samples: int) -> tuple[bytes, int]:
    if previous_tail_sample is None or samples == 0:
        return segment, 0
    if len(segment) % PCM_SAMPLE_WIDTH != 0:
        raise ValueError(f"invalid PCM payload size: {len(segment)}")

    sample_count = len(segment) // PCM_SAMPLE_WIDTH
    ramp_samples = min(samples, sample_count)
    out = bytearray(segment)
    for index in range(ramp_samples):
        current = struct.unpack_from("<h", segment, index * PCM_SAMPLE_WIDTH)[0]
        weight = (index + 1) / (ramp_samples + 1)
        smoothed = round(previous_tail_sample + (current - previous_tail_sample) * weight)
        struct.pack_into("<h", out, index * PCM_SAMPLE_WIDTH, smoothed)
    return bytes(out), ramp_samples


def choose_pcm_segment_cut(buffer: bytearray, target_bytes: int, zero_cross_window: int) -> int:
    target_bytes -= target_bytes % PCM_SAMPLE_WIDTH
    if len(buffer) <= target_bytes or zero_cross_window == 0:
        return target_bytes

    target_sample = target_bytes // PCM_SAMPLE_WIDTH
    start_sample = max(1, target_sample - zero_cross_window)
    best_sample = target_sample
    best_score = abs(struct.unpack_from("<h", buffer, target_bytes - PCM_SAMPLE_WIDTH)[0])

    for sample_index in range(start_sample, target_sample):
        prev_sample = struct.unpack_from("<h", buffer, (sample_index - 1) * PCM_SAMPLE_WIDTH)[0]
        sample = struct.unpack_from("<h", buffer, sample_index * PCM_SAMPLE_WIDTH)[0]
        score = abs(sample)
        if (prev_sample <= 0 <= sample) or (prev_sample >= 0 >= sample):
            score = -1
        if score < best_score:
            best_score = score
            best_sample = sample_index
            if score == -1:
                break

    return max(PCM_SAMPLE_WIDTH, best_sample * PCM_SAMPLE_WIDTH)


def iter_fish_pcm_stream(text: str, lang: str, config: StackchanConfig):
    validate_pcm_contract(PCM_SAMPLE_RATE, PCM_CHANNELS, PCM_SAMPLE_WIDTH)
    model_id = config.fish_audio_model_zh if lang == "zh" else config.fish_audio_model_en
    resp = requests.post(
        "https://api.fish.audio/v1/tts",
        headers={**fish_tts_headers(config), "Accept": PCM_CONTENT_TYPE},
        json={
            "text": text,
            "reference_id": model_id,
            "format": "pcm",
            "sample_rate": PCM_SAMPLE_RATE,
        },
        stream=True,
        timeout=config.fish_tts_timeout,
    )
    try:
        raise_for_fish_status(resp)
        for chunk in resp.iter_content(chunk_size=config.fish_stream_chunk_bytes):
            if chunk:
                yield chunk
    finally:
        resp.close()


def transcribe_audio(wav_path: Path, lang: str, config: StackchanConfig) -> dict:
    if config.fish_asr_model not in VALID_FISH_ASR_MODELS:
        raise ValueError("Unsupported Fish ASR model")
    data = {"language": lang}
    if config.fish_asr_model == "transcribe-1-pro":
        data.update(diarize="false", tag_audio_events="false", ignore_timestamps="true")
    with open(wav_path, "rb") as f:
        resp = requests.post(
            "https://api.fish.audio/v1/asr",
            headers={"Authorization": f"Bearer {config.fish_audio_key}", "model": config.fish_asr_model},
            files={"audio": f},
            data=data,
            timeout=config.fish_asr_timeout,
        )
    resp.raise_for_status()
    return resp.json()
