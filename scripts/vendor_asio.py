#!/usr/bin/env python3
# SPDX-License-Identifier: ISC
"""Vendor standalone Asio headers into 3rdparty/asio.

Fetches a clean shallow snapshot from upstream chriskohlhoff/asio, strips
autotools/git metadata from include/, replaces 3rdparty/asio/{include,COPYING,
LICENSE_1_0.txt,README}, and preserves 3rdparty/asio/CMakeLists.txt.

Examples:
    python scripts/vendor_asio.py
    python scripts/vendor_asio.py --latest-tag
    python scripts/vendor_asio.py --ref asio-1-39-0
    python scripts/vendor_asio.py --ref 18358e8d --dry-run
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_REPO = "https://github.com/chriskohlhoff/asio.git"
IGNORED_INCLUDE_FILES = {".gitignore", "Makefile.am", "Makefile.in"}
ROOT_FILES = ("COPYING", "LICENSE_1_0.txt", "README")
TAG_PATTERN = re.compile(r"^asio-(\d+)-(\d+)-(\d+)$")
VERSION_PATTERN = re.compile(r"#define\s+ASIO_VERSION\s+(\d+)")


def _repo_root() -> Path:
    return Path(__file__).resolve().parent.parent


def _run_git(args: list[str], cwd: Path | None = None) -> str:
    cmd = ["git", "-c", "core.autocrlf=false", *args]
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed ({proc.returncode}): {' '.join(cmd)}\n{proc.stderr.strip()}"
        )
    return proc.stdout


def _handle_remove_readonly(func, path: str, _exc_info) -> None:
    os.chmod(path, stat.S_IWRITE)
    func(path)


def _rmtree(path: Path) -> None:
    if not path.exists():
        return
    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=_handle_remove_readonly)
    else:
        shutil.rmtree(path, onerror=_handle_remove_readonly)


def _resolve_latest_tag(repo: str) -> str:
    output = _run_git(["ls-remote", "--tags", repo, "asio-*"])
    candidates: list[tuple[tuple[int, int, int], str]] = []
    for line in output.splitlines():
        parts = line.split("\t")
        if len(parts) != 2:
            continue
        ref = parts[1]
        if ref.endswith("^{}"):
            continue
        name = ref.removeprefix("refs/tags/")
        match = TAG_PATTERN.match(name)
        if match:
            ver = (int(match.group(1)), int(match.group(2)), int(match.group(3)))
            candidates.append((ver, name))
    if not candidates:
        raise RuntimeError(f"No release tags matching asio-X-Y-Z found at {repo}")
    candidates.sort(key=lambda item: item[0], reverse=True)
    return candidates[0][1]


def _fetch_upstream(repo: str, ref: str, dest: Path) -> dict[str, str]:
    _run_git(["init", "-q"], cwd=dest)
    _run_git(["remote", "add", "origin", repo], cwd=dest)
    _run_git(["fetch", "--depth", "1", "--filter=blob:none", "origin", ref], cwd=dest)
    _run_git(["checkout", "-q", "--detach", "FETCH_HEAD"], cwd=dest)

    sha = _run_git(["rev-parse", "HEAD"], cwd=dest).strip()
    short_sha = _run_git(["rev-parse", "--short=12", "HEAD"], cwd=dest).strip()
    commit_date = _run_git(["show", "-s", "--format=%cs", "HEAD"], cwd=dest).strip()
    subject = _run_git(["show", "-s", "--format=%s", "HEAD"], cwd=dest).strip()
    return {
        "sha": sha,
        "short_sha": short_sha,
        "date": commit_date,
        "subject": subject,
    }


def _read_asio_version(include_dir: Path) -> str:
    version_hpp = include_dir / "asio" / "version.hpp"
    if not version_hpp.is_file():
        return "unknown"
    text = version_hpp.read_text(encoding="utf-8", errors="replace")
    match = VERSION_PATTERN.search(text)
    if not match:
        return "unknown"
    raw = int(match.group(1))
    major = raw // 100000
    minor = (raw // 100) % 1000
    patch = raw % 100
    return f"{major}.{minor}.{patch} ({raw})"


def _collect_include_files(include_dir: Path) -> dict[Path, Path]:
    files: dict[Path, Path] = {}
    if not include_dir.exists():
        return files
    for path in include_dir.rglob("*"):
        if not path.is_file():
            continue
        rel = path.relative_to(include_dir)
        if rel.name in IGNORED_INCLUDE_FILES:
            continue
        files[rel] = path
    return files


def _same_text_content(lhs: Path, rhs: Path) -> bool:
    return (
        lhs.read_bytes().replace(b"\r\n", b"\n")
        == rhs.read_bytes().replace(b"\r\n", b"\n")
    )


def _diff_summary(
    current_dir: Path, upstream_dir: Path
) -> tuple[list[Path], list[Path], list[Path]]:
    cur_files = _collect_include_files(current_dir / "include")
    new_files = _collect_include_files(upstream_dir / "include")

    added = sorted(rel for rel in new_files if rel not in cur_files)
    removed = sorted(rel for rel in cur_files if rel not in new_files)
    modified = sorted(
        rel
        for rel in new_files
        if rel in cur_files and not _same_text_content(cur_files[rel], new_files[rel])
    )
    return added, modified, removed


def _apply_vendor(upstream_dir: Path, target_dir: Path) -> None:
    for name in ROOT_FILES:
        src = upstream_dir / name
        if not src.is_file():
            raise RuntimeError(f"Expected upstream file missing: {src}")

    upstream_include = upstream_dir / "include"
    if not upstream_include.is_dir():
        raise RuntimeError(f"Expected upstream include/ directory missing: {upstream_include}")

    target_dir.mkdir(parents=True, exist_ok=True)
    cmake_file = target_dir / "CMakeLists.txt"
    if not cmake_file.is_file():
        raise RuntimeError(f"Missing {cmake_file}; refusing to overwrite unexpected target")

    new_files = _collect_include_files(upstream_include)
    unexpected = [rel for rel in new_files if rel.suffix not in {".hpp", ".ipp"}]
    if unexpected:
        sample = ", ".join(str(p) for p in unexpected[:5])
        print(f"Note: non-.hpp/.ipp files included: {sample}", file=sys.stderr)

    staged_include = target_dir / ".include.staging"
    _rmtree(staged_include)
    staged_include.mkdir(parents=True, exist_ok=True)

    try:
        for rel, src in new_files.items():
            dst = staged_include / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)

        for name in ROOT_FILES:
            shutil.copyfile(upstream_dir / name, target_dir / name)

        target_include = target_dir / "include"
        _rmtree(target_include)
        staged_include.rename(target_include)
    except Exception:
        _rmtree(staged_include)
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Vendor standalone Asio headers from upstream Git into 3rdparty/asio."
    )
    parser.add_argument(
        "--repo",
        default=DEFAULT_REPO,
        help=f"Upstream Asio git URL (default: {DEFAULT_REPO})",
    )
    ref_group = parser.add_mutually_exclusive_group()
    ref_group.add_argument(
        "--ref",
        default="master",
        help="Git branch, tag, or commit SHA to vendor (default: master)",
    )
    ref_group.add_argument(
        "--latest-tag",
        action="store_true",
        help="Resolve and vendor the newest upstream asio-X-Y-Z release tag",
    )
    parser.add_argument(
        "--target",
        type=Path,
        default=_repo_root() / "3rdparty" / "asio",
        help="Destination directory (default: <repo>/3rdparty/asio)",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Fetch and report changes without modifying the target directory",
    )
    args = parser.parse_args(argv)

    ref = _resolve_latest_tag(args.repo) if args.latest_tag else args.ref
    target_dir = args.target.resolve()

    tmp_root = Path(tempfile.mkdtemp(prefix="astrial-vendor-asio-"))
    try:
        print(f"Fetching {args.repo} @ {ref} ...")
        meta = _fetch_upstream(args.repo, ref, tmp_root)
        new_version = _read_asio_version(tmp_root / "include")
        cur_version = _read_asio_version(target_dir / "include")
        added, modified, removed = _diff_summary(target_dir, tmp_root)

        print(f"Current version : {cur_version}")
        print(f"Upstream version: {new_version}")
        print(f"Upstream commit : {meta['sha']} ({meta['date']})")
        print(f"Upstream subject: {meta['subject']}")
        print(
            f"Include changes : +{len(added)} added, ~{len(modified)} modified, -{len(removed)} removed"
        )

        if args.dry_run:
            print("Dry run complete; no files modified.")
            return 0

        _apply_vendor(tmp_root, target_dir)
        print(f"Updated {target_dir} to Asio {new_version} ({meta['short_sha']}).")
        return 0
    finally:
        _rmtree(tmp_root)


if __name__ == "__main__":
    raise SystemExit(main())
