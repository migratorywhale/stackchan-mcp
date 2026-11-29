"""Run the actual face task against a memory LCD and the cached AnimatedGIF decoder."""

import shutil
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
FW = HERE.parent.parent
DECODER = FW / ".pio/libdeps/m5stack-cores3/AnimatedGIF/src"


def main():
    compiler = shutil.which("c++")
    if not compiler:
        raise RuntimeError("A native C++17 compiler is required")
    with tempfile.TemporaryDirectory(dir=FW / ".pio") as scratch:
        tmp = Path(scratch)
        # Give the test fixture precedence even if private art exists beside the original source.
        shutil.copyfile(FW / "src/face_service.cpp", tmp / "face_service.cpp")
        # The harness supplies the narrow hardware/task interfaces it exercises.
        for name in ("M5Unified.h", "SPIFFS.h", "freertos/FreeRTOS.h", "freertos/semphr.h"):
            stub = tmp / name
            stub.parent.mkdir(parents=True, exist_ok=True)
            stub.touch()
        for mode in ("public", "local"):
            binary = tmp / mode
            flags = ["-DSTACKCHAN_USE_PUBLIC_CONFIG"] if mode == "public" else []
            subprocess.run([  # noqa: S603 - fixed source files and resolved native compiler.
                compiler, "-std=c++17", "-D__LINUX__", *flags,
                "-I", str(tmp), "-I", str(HERE / "fixture"), "-I", str(FW / "src"), "-I", str(DECODER),
                "-x", "c++", str(HERE / "renderer.inc"), str(FW / "src/face_names.cpp"),
                str(DECODER / "AnimatedGIF.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True)  # noqa: S603 - freshly built test executable.
            print(f"{mode} renderer passed")


if __name__ == "__main__":
    main()
