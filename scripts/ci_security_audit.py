"""Repository security checks used by local development and GitHub Actions."""

from __future__ import annotations

import argparse
import configparser
import ipaddress
import re
import shutil
import subprocess
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

FACE_HEADERS = {"firmware/src/gif_assets.h", "firmware/src/gif_assets_local.h"}

FORBIDDEN_TRACKED_FILES = {
    ".env",
    "firmware/src/config.h",
}
REQUIRED_PUBLIC_FILES = {
    "CODE_OF_CONDUCT.md",
    "CONTRIBUTING.md",
    "LICENSE",
    "SECURITY.md",
    "SUPPORT.md",
    "THIRD_PARTY_NOTICES.md",
}

TOKEN_ASSIGNMENT_RE = re.compile(
    r"""(?<![A-Za-z0-9_${])
        (?P<name>FISH_AUDIO_KEY|STACKCHAN_UPLOAD_TOKEN|STACKCHAN_FRONTEND_TOKEN|STACKCHAN_MCP_AUTH_TOKEN)
        \s*[:=]\s*
        (?P<quote>["']?)
        (?P<value>[A-Za-z0-9_./+=:@-]+)
        (?P=quote)
    """,
    re.VERBOSE,
)
TRYCLOUDFLARE_RE = re.compile(r"https?://(?!\.\.\.)([A-Za-z0-9-]+)\.trycloudflare\.com")
IPV4_RE = re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}\b")
ACTION_USE_RE = re.compile(r"^\s*uses:\s*(?P<target>[^#\s]+)", re.MULTILINE)
PINNED_ACTION_RE = re.compile(r"@[0-9a-fA-F]{40}$")
EXACT_PIO_VERSION_RE = re.compile(r"[0-9]+(?:\.[0-9]+)*(?:[-+][A-Za-z0-9.-]+)?")
GIT_SHA_RE = re.compile(r"[0-9a-f]{40}")
LOCAL_MACOS_USER_PATH_RE = re.compile(r"/" r"Users/(?!REPLACE_WITH_)[^/\s<]+")

# Retired tunnel hostnames that must never reappear in tracked files. Built from
# split literals below so this module's own source never contains the
# contiguous substring it is checking for.
FORBIDDEN_HOSTNAME_SUBSTRINGS = ("migratory" "bird",)

PLACEHOLDER_VALUES = {
    "",
    "changeme",
    "change-me",
    "dummy",
    "example",
    "example-token",
    "existing-key",
    "fake",
    "fake-key",
    "new-key",
    "placeholder",
    "replace-me",
    "replace-with-your-fish-audio-api-key",
    "token",
    "your-fish-audio-api-key",
    "your-token",
    "your_key_here",
}


def forbidden_face_path(path: Path) -> bool:
    rel = relpath(path).casefold()
    return (
        rel in FACE_HEADERS
        or rel in {"faces", "firmware/private_faces"}
        or rel.startswith(("faces/", "firmware/private_faces/"))
        or (rel.startswith("firmware/data/") and rel.endswith((".png", ".gif")))
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-face-assets", action="store_true",
                        help="Check packaging paths before a public firmware build; read no assets.")
    args = parser.parse_args(argv)
    errors: list[str] = []
    files = tracked_files()
    private_paths = {path for path in files if forbidden_face_path(path)}
    if private_paths:
        errors.append(f"{len(private_paths)} local or retired face asset path(s) must not be tracked")
    if args.check_face_assets:
        # A reused worktree can contain an ignored header even if the index is clean.
        if any((ROOT / name).exists() or (ROOT / name).is_symlink() for name in FACE_HEADERS):
            errors.append("Remove local or retired generated face headers before a public build")
        for error in errors:
            print(error)
        return int(bool(errors))
    check_required_public_files(files, errors)

    for path in files:
        if path in private_paths or path.name == "CLAUDE.md":
            continue
        check_forbidden_path(path, errors)
        text = read_text(path)
        if text is None:
            continue
        check_private_ips(path, text, errors)
        check_public_tunnel_urls(path, text, errors)
        check_tokens(path, text, errors)
        check_forbidden_hostnames(path, text, errors)
        check_local_macos_paths(path, text, errors)
        if path.match(".github/workflows/*.yml") or path.match(".github/workflows/*.yaml"):
            check_action_pins(path, text, errors)

    check_python_dependency_pins(errors)
    check_platformio_dependency_pins(errors)

    if errors:
        print("Security audit failed:")
        for error in errors:
            print(f"- {error}")
        return 1

    print("Security audit passed.")
    return 0


def tracked_files() -> list[Path]:
    git = shutil.which("git")
    if git is None:
        raise RuntimeError("git executable was not found")
    result = subprocess.run(  # noqa: S603 - fixed git argv with resolved executable path.
        [git, "ls-files", "-z"],
        cwd=ROOT,
        check=True,
        stdout=subprocess.PIPE,
    )
    return [ROOT / name.decode() for name in result.stdout.split(b"\0") if name]


def read_text(path: Path) -> str | None:
    try:
        return path.read_text(encoding="utf-8")
    except UnicodeDecodeError:
        return None


def check_forbidden_path(path: Path, errors: list[str]) -> None:
    rel = relpath(path)
    if rel in FORBIDDEN_TRACKED_FILES:
        errors.append(f"{rel} must not be tracked")
    if path.name.startswith(".env.") and path.name != ".env.example":
        errors.append(f"{rel} must not be tracked; keep local env files untracked")
    if path.match("deploy/macos/*.plist") and not path.name.endswith(".plist.example"):
        errors.append(f"{rel} must not be tracked; commit only plist examples")
    if path.match("ops/launchd/*.plist") and not path.name.endswith(".plist.example"):
        errors.append(f"{rel} must not be tracked; commit only plist examples")


def check_required_public_files(files: list[Path], errors: list[str]) -> None:
    tracked = {relpath(path) for path in files}
    for required in sorted(REQUIRED_PUBLIC_FILES - tracked):
        errors.append(f"required public project file is missing: {required}")


def check_private_ips(path: Path, text: str, errors: list[str]) -> None:
    for match in IPV4_RE.finditer(text):
        value = match.group(0)
        try:
            ip = ipaddress.ip_address(value)
        except ValueError:
            continue
        if ip.version == 4 and ip.is_private and not is_allowed_example_ip(ip):
            errors.append(f"{relpath(path)} contains private LAN IP literal {value}")


def is_allowed_example_ip(ip: ipaddress.IPv4Address | ipaddress.IPv6Address) -> bool:
    if ip.version != 4:
        return False
    ip4 = ipaddress.IPv4Address(ip)
    return (
        ip4 in ipaddress.ip_network("127.0.0.0/8")
        or ip4 == ipaddress.IPv4Address("0.0.0.0")  # noqa: S104 - audit allowlist only.
        or ip4 in ipaddress.ip_network("192.0.2.0/24")
        or ip4 in ipaddress.ip_network("198.51.100.0/24")
        or ip4 in ipaddress.ip_network("203.0.113.0/24")
    )


def check_public_tunnel_urls(path: Path, text: str, errors: list[str]) -> None:
    for match in TRYCLOUDFLARE_RE.finditer(text):
        errors.append(f"{relpath(path)} contains concrete trycloudflare URL {match.group(0)}")


def check_tokens(path: Path, text: str, errors: list[str]) -> None:
    for match in TOKEN_ASSIGNMENT_RE.finditer(text):
        value = match.group("value").strip()
        if value.startswith("$"):
            continue
        if value.lower() not in PLACEHOLDER_VALUES:
            errors.append(f"{relpath(path)} contains non-placeholder {match.group('name')} value")


def check_forbidden_hostnames(path: Path, text: str, errors: list[str]) -> None:
    lowered = text.lower()
    for substring in FORBIDDEN_HOSTNAME_SUBSTRINGS:
        if substring in lowered:
            errors.append(f"{relpath(path)} contains retired tunnel hostname '{substring}...'")


def check_local_macos_paths(path: Path, text: str, errors: list[str]) -> None:
    if LOCAL_MACOS_USER_PATH_RE.search(text):
        errors.append(f"{relpath(path)} contains a deployment-specific macOS user path")


def check_action_pins(path: Path, text: str, errors: list[str]) -> None:
    for match in ACTION_USE_RE.finditer(text):
        target = match.group("target").strip("\"'")
        if target.startswith(("./", "docker://")):
            continue
        if not PINNED_ACTION_RE.search(target):
            errors.append(f"{relpath(path)} has unpinned GitHub Action: {target}")


def check_python_dependency_pins(errors: list[str]) -> None:
    data = tomllib.loads((ROOT / "pyproject.toml").read_text(encoding="utf-8"))
    dependencies = list(data.get("project", {}).get("dependencies", []))
    dependencies.extend(data.get("build-system", {}).get("requires", []))
    for group in data.get("dependency-groups", {}).values():
        if isinstance(group, list):
            dependencies.extend(item for item in group if isinstance(item, str))
    dependencies.extend(data.get("tool", {}).get("uv", {}).get("constraint-dependencies", []))

    for dep in dependencies:
        if not has_exact_python_version(dep):
            errors.append(f"pyproject.toml dependency must use exact == pin: {dep}")


def has_exact_python_version(spec: str) -> bool:
    _, separator, version = spec.partition("==")
    return bool(
        separator
        and version
        and "*" not in version
        and not any(op in version for op in "<>=~^")
    )


def check_platformio_dependency_pins(errors: list[str]) -> None:
    parser = configparser.ConfigParser()
    parser.read(ROOT / "firmware/platformio.ini", encoding="utf-8")

    for section in parser.sections():
        if parser.has_option(section, "platform"):
            platform = parser.get(section, "platform").strip()
            if platform and not has_exact_pio_version(platform):
                errors.append(f"firmware/platformio.ini {section}.platform must be pinned: {platform}")

        if not parser.has_option(section, "lib_deps"):
            continue
        for dep in parser.get(section, "lib_deps").splitlines():
            dep = dep.strip()
            if not dep or dep.startswith(("#", ";")):
                continue
            if not has_exact_pio_version(dep):
                errors.append(f"firmware/platformio.ini {section}.lib_deps must be pinned: {dep}")


def has_exact_pio_version(spec: str) -> bool:
    # Registry deps: owner/name@<exact semver>.
    if "@" in spec:
        version = spec.rsplit("@", 1)[1].strip()
        return bool(EXACT_PIO_VERSION_RE.fullmatch(version))
    # VCS deps: <url>#<ref>. Only a full 40-hex commit SHA is immutable;
    # branch names and tags are rejected on purpose.
    if "#" in spec:
        ref = spec.rsplit("#", 1)[1].strip()
        return bool(GIT_SHA_RE.fullmatch(ref))
    return False


def relpath(path: Path) -> str:
    return path.relative_to(ROOT).as_posix()


if __name__ == "__main__":
    raise SystemExit(main())
