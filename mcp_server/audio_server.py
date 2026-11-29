import logging
import os
import re
import stat
import tempfile
import threading
from contextlib import ExitStack
from functools import cache
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Literal

from .stackchan_config import DEFAULT_AUDIO_DIR

logger = logging.getLogger(__name__)

AUDIO_DIR = Path(os.environ.get("STACKCHAN_AUDIO_DIR", DEFAULT_AUDIO_DIR))
AUDIO_DIR.mkdir(parents=True, exist_ok=True)
AUDIO_DIR.chmod(0o700)
TEMP_AUDIO_DIR = AUDIO_DIR / ".tmp"
TEMP_AUDIO_DIR.mkdir(parents=True, exist_ok=True)
TEMP_AUDIO_DIR.chmod(0o700)

_http_server = None
_http_thread = None


@cache
def _private_temp_dir() -> Path:
    # Retain the existing temp-file lifetime for local inbox references after exit.
    base = Path(tempfile.gettempdir()).resolve()
    if base.is_relative_to(AUDIO_DIR.resolve()):
        raise ValueError("Recordings must be outside the HTTP audio directory")
    return Path(tempfile.mkdtemp(prefix="stackchan-recordings-", dir=base))


def recording_directory(directory: Path | None = None) -> Path:
    path = (directory or _private_temp_dir()).resolve()
    if path.is_relative_to(AUDIO_DIR.resolve()):
        raise ValueError("Recordings must be outside the HTTP audio directory")
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    return path


def save_recording(data: bytes, directory: Path, prefix: Literal["rec_", "upload_"]) -> Path:
    with tempfile.NamedTemporaryFile(dir=directory, prefix=prefix, suffix=".wav", delete=False) as f:
        f.write(data)
        return Path(f.name)


def _open_speech_readonly(path: str, flags: int) -> int:
    return os.open(path, flags | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0))


class QuietHandler(SimpleHTTPRequestHandler):
    # Abandoned sockets (firmware reboot / WiFi drop mid-download) self-terminate
    # instead of blocking a handler thread forever.
    timeout = 20

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(AUDIO_DIR), **kwargs)

    def log_message(self, format, *args):
        pass

    def send_head(self):
        match = re.fullmatch(r"/tts_(0|[1-9][0-9]{0,19})_([0-9a-f]{32})\.wav", self.path.partition("?")[0])
        if not match:
            self.send_error(404)
            return None
        # Build a canonical filename from two numbers, never from a URL path.
        filename = f"tts_{int(match[1])}_{int(match[2], 16):032x}.wav"
        path = Path(self.directory) / filename
        with ExitStack() as stack:
            try:
                before = path.lstat()
                if not stat.S_ISREG(before.st_mode):
                    raise FileNotFoundError
                file = stack.enter_context(open(path, "rb", opener=_open_speech_readonly))
                opened = os.fstat(file.fileno())
                # Also protects platforms without O_NOFOLLOW. Stream this very handle.
                if not before.st_ino or not os.path.samestat(before, opened):
                    raise FileNotFoundError
            except OSError:
                self.send_error(404)
                return None
            self.send_response(200)
            self.send_header("Content-Type", "audio/wav")
            self.send_header("Content-Length", str(opened.st_size))
            self.send_header("Last-Modified", self.date_time_string(opened.st_mtime))
            self.end_headers()
            stack.pop_all()
            return file

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        self.send_header("Pragma", "no-cache")
        self.send_header("X-Content-Type-Options", "nosniff")
        super().end_headers()


def start_audio_server(port: int) -> None:
    global _http_server, _http_thread
    if _http_server is not None:
        return
    try:
        # ThreadingHTTPServer: one hung client connection must not starve the
        # rest — the single-threaded HTTPServer deadlocked playback whenever a
        # download was interrupted (root cause of the "one bullet" silence bug).
        _http_server = ThreadingHTTPServer(("0.0.0.0", port), QuietHandler)  # noqa: S104 - device must fetch host audio over LAN.
        _http_thread = threading.Thread(target=_http_server.serve_forever, daemon=True)
        _http_thread.start()
    except OSError as exc:
        logger.warning("Audio server not started on port %d: %s", port, exc)


def audio_url(host: str, port: int, filename: str) -> str:
    return f"http://{host}:{port}/{filename}"
