#!/usr/bin/env python3
"""Create a clean portable Release zip from build/Release."""

import argparse
import hashlib
import re
import shutil
import subprocess
import zipfile
from pathlib import Path


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], text=True, stderr=subprocess.DEVNULL).strip()


def detect_version(build_dir: Path) -> str:
    version_file = build_dir.parent / "version.txt"
    if version_file.exists():
        value = version_file.read_text(encoding="utf-8").strip()
        if re.fullmatch(r"\d+\.\d+\.\d+", value):
            return value
    try:
        branch = git("rev-parse", "--abbrev-ref", "HEAD")
        m = re.fullmatch(r"baseline_(\d+\.\d+\.\d+)_dev", branch)
        if m:
            return m.group(1)
        tag = git("describe", "--tags", "--exact-match", "--match", "baseline_*", "HEAD")
        m = re.fullmatch(r"baseline_(\d+\.\d+\.\d+)", tag)
        if m:
            return m.group(1)
        tag = git("describe", "--tags", "--abbrev=0", "--match", "baseline_*", "HEAD")
        m = re.fullmatch(r"baseline_(\d+\.\d+\.\d+)", tag)
        if m:
            return m.group(1)
    except Exception:
        pass
    return "0.1.0"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default="build/Release")
    parser.add_argument("--out-dir", default="dist")
    parser.add_argument("--version", default="")
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    build_dir = (root / args.build_dir).resolve()
    out_dir = (root / args.out_dir).resolve()
    version = args.version or detect_version(build_dir)
    if not re.fullmatch(r"\d+\.\d+\.\d+", version):
        raise SystemExit(f"invalid version: {version}")
    if not (build_dir / "MutScrShare.exe").exists():
        raise SystemExit(f"missing {build_dir / 'MutScrShare.exe'}; build Release first")

    name = f"MutScrShare-{version}-win64"
    stage = out_dir / name
    out_dir.mkdir(parents=True, exist_ok=True)
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)

    shutil.copy2(build_dir / "MutScrShare.exe", stage / "MutScrShare.exe")
    for dll in sorted(build_dir.glob("*.dll")):
        shutil.copy2(dll, stage / dll.name)
    for sub in sorted(p for p in build_dir.iterdir() if p.is_dir()):
        shutil.copytree(sub, stage / sub.name)
    for doc in ("LICENSE", "README.md", "README.zh-CN.md"):
        if (root / doc).exists():
            shutil.copy2(root / doc, stage / doc)
    if (root / "docs").exists():
        shutil.copytree(root / "docs", stage / "docs")

    try:
        branch = git("rev-parse", "--abbrev-ref", "HEAD")
        commit = git("rev-parse", "--short", "HEAD")
    except Exception:
        branch, commit = "unknown", "unknown"
    (stage / "BUILD-INFO.txt").write_text(
        f"MutScrShare release package\n"
        f"Version: {version}\n"
        f"Branch: {branch}\n"
        f"Commit: {commit}\n"
        f"Configuration: Release (x64)\n",
        encoding="utf-8",
    )

    zip_path = out_dir / f"{name}.zip"
    if zip_path.exists():
        zip_path.unlink()
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for path in sorted(stage.rglob("*")):
            if path.is_file():
                zf.write(path, (Path(name) / path.relative_to(stage)).as_posix())
    with zipfile.ZipFile(zip_path) as zf:
        bad = zf.testzip()
        if bad:
            raise SystemExit(f"zip integrity failure: {bad}")

    print(f"zip={zip_path}")
    print(f"size={zip_path.stat().st_size}")
    print(f"sha256={hashlib.sha256(zip_path.read_bytes()).hexdigest()}")
    print(f"version={version}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
