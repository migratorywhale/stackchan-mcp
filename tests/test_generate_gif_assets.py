import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from scripts import ci_security_audit, generate_gif_assets


def write_expression_set(data_dir: Path) -> dict[str, bytes]:
    data_dir.mkdir()
    contents: dict[str, bytes] = {}
    for index, expression in enumerate(generate_gif_assets.EXPECTED_EXPRESSIONS):
        payload = b"GIF89a" + bytes([index])
        contents[expression] = payload
        (data_dir / f"{chr(ord('A') + index)}_{expression}.gif").write_bytes(payload)
    return contents


def test_find_expression_files_requires_complete_known_set(tmp_path: Path) -> None:
    data_dir = tmp_path / "data"
    write_expression_set(data_dir)

    files = generate_gif_assets.find_expression_files(data_dir)

    assert tuple(files) == generate_gif_assets.EXPECTED_EXPRESSIONS

    (data_dir / "Z_unknown.gif").write_bytes(b"GIF89a")
    with pytest.raises(ValueError, match="Unexpected GIF filenames"):
        generate_gif_assets.find_expression_files(data_dir)


def test_find_expression_files_does_not_accept_partial_input(tmp_path: Path) -> None:
    data_dir = tmp_path / "data"
    data_dir.mkdir()
    (data_dir / "A_calm.gif").write_bytes(b"GIF89a")

    with pytest.raises(ValueError, match="Missing GIF expressions"):
        generate_gif_assets.find_expression_files(data_dir)


def test_render_header_is_deterministic_and_write_is_atomic(tmp_path: Path) -> None:
    data_dir = tmp_path / "data"
    contents = write_expression_set(data_dir)
    files = generate_gif_assets.find_expression_files(data_dir)

    first = generate_gif_assets.render_header(files)
    second = generate_gif_assets.render_header(files)

    assert first == second
    assert first.startswith("#pragma once")
    for expression, payload in contents.items():
        assert f"face_gif_{expression}[]" in first
        assert generate_gif_assets.format_bytes(payload) in first

    output = tmp_path / "generated" / "gif_assets.h"
    generate_gif_assets.write_atomic(output, first)
    assert output.read_text(encoding="utf-8") == first


def test_cli_defaults_use_only_private_inputs_and_local_output(monkeypatch, tmp_path):
    root = tmp_path / "checkout"
    firmware = root / "firmware"
    firmware.mkdir(parents=True)
    write_expression_set(firmware / "data")  # Synthetic old layout; never use it implicitly.
    monkeypatch.chdir(tmp_path)
    monkeypatch.setattr(generate_gif_assets, "ROOT", root)
    monkeypatch.setattr(sys, "argv", ["generate_gif_assets"])
    assert generate_gif_assets.main() == 1
    assert not (firmware / "src").exists()

    files = write_expression_set(firmware / "private_faces")
    monkeypatch.setattr(sys, "argv", ["generate_gif_assets", "--check"])
    output = firmware / "src" / "gif_assets_local.h"
    assert generate_gif_assets.main() == 1
    assert not output.exists()
    monkeypatch.setattr(sys, "argv", ["generate_gif_assets"])
    assert generate_gif_assets.main() == 0
    assert list(output.parent.iterdir()) == [output]
    assert generate_gif_assets.format_bytes(files["happy"]) in output.read_text()
    monkeypatch.setattr(sys, "argv", ["generate_gif_assets", "--check"])
    assert generate_gif_assets.main() == 0
    output.write_text("stale")
    assert generate_gif_assets.main() == 1
    assert output.read_text() == "stale"


def test_cli_does_not_follow_output_symlink(monkeypatch, tmp_path):
    data = tmp_path / "input"
    write_expression_set(data)
    target = tmp_path / "public.h"
    target.write_text("public")
    link = tmp_path / "local.h"
    link.symlink_to(target)
    monkeypatch.setattr(sys, "argv", ["generate_gif_assets", "--data-dir", str(data), "--output", str(link)])
    assert generate_gif_assets.main() == 1
    assert target.read_text() == "public"


PRIVATE_PATHS = (
    "faces/nested/example.png", "firmware/private_faces/nested/example.txt",
    "firmware/data/example.gif", "firmware/data/sub/example.PNG",
    "firmware/src/gif_assets.h", "firmware/src/gif_assets_local.h",
)
PUBLIC_PATHS = (
    "docs/example.png", "firmware/data/index.json", "firmware/src/face_renderer.cpp",
    "firmware/private_faces_example/README.md",
)


def test_packaging_rules_match_git_ignores(tmp_path, monkeypatch):
    git = shutil.which("git")
    assert git is not None
    shutil.copyfile(ci_security_audit.ROOT / ".gitignore", tmp_path / ".gitignore")
    monkeypatch.setenv("GIT_CONFIG_NOSYSTEM", "1")
    monkeypatch.setenv("HOME", str(tmp_path))
    subprocess.run([git, "init", "-q"], cwd=tmp_path, check=True)  # noqa: S603 - synthetic repo
    paths = (*PRIVATE_PATHS, *PUBLIC_PATHS)
    ignored = subprocess.run(  # noqa: S603 - path queries only
        [git, "check-ignore", "--stdin"], cwd=tmp_path, input="\n".join(paths) + "\n",
        text=True, check=True, capture_output=True,
    )
    assert set(ignored.stdout.splitlines()) == set(PRIVATE_PATHS)
    monkeypatch.setattr(ci_security_audit, "ROOT", tmp_path)
    assert {p for p in paths if ci_security_audit.forbidden_face_path(tmp_path / p)} == set(PRIVATE_PATHS)


def test_audit_rejects_tracked_art_by_path_without_opening_it(monkeypatch, tmp_path):
    monkeypatch.setattr(ci_security_audit, "ROOT", tmp_path)
    monkeypatch.setattr(ci_security_audit, "tracked_files", lambda: [tmp_path / p for p in PRIVATE_PATHS])
    monkeypatch.setattr(ci_security_audit, "read_text", lambda _: pytest.fail("opened an artwork path"))
    for name in ("check_required_public_files", "check_python_dependency_pins", "check_platformio_dependency_pins"):
        monkeypatch.setattr(ci_security_audit, name, lambda *_: None)
    assert ci_security_audit.main([]) == 1
    assert ci_security_audit.main(["--check-face-assets"]) == 1


def test_public_build_guard_rejects_even_an_ignored_header(monkeypatch, tmp_path):
    monkeypatch.setattr(ci_security_audit, "ROOT", tmp_path)
    monkeypatch.setattr(ci_security_audit, "tracked_files", lambda: [tmp_path / p for p in PUBLIC_PATHS])
    assert ci_security_audit.main(["--check-face-assets"]) == 0
    output = tmp_path / "firmware/src/gif_assets_local.h"
    output.parent.mkdir(parents=True)
    output.touch()
    assert ci_security_audit.main(["--check-face-assets"]) == 1
