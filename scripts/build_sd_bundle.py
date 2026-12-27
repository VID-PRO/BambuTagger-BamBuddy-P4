#!/usr/bin/env python3
"""Build a copy-ready microSD bundle for the ESP32-P4 Bambuddy port.

Stages the layout expected under `/sdcard/bambuddy` (FAT32 SD card):
  static/              built upstream Bambuddy SPA (branded by scripts/build_spa.py)
  archives/ library/ uploads/ backups/ logs/ plate_calibration/ virtual_printer/
  manifest.json        bundle metadata (size, file list, upstream pin, SHA-256)

The SD card root receives the *contents* of the output directory (i.e. copy the
directory to the card as `bambuddy/`). The SQLite database and secret files are
created on first boot; existing data on the card is not touched by this script.

Usage:
  python scripts/build_sd_bundle.py                    # uses .upstream/bambuddy/static
  python scripts/build_sd_bundle.py --out dist/bambuddy-sd --zip dist/bambuddy-sd.zip
  python scripts/build_sd_bundle.py --spa-dir path/to/static --skip-spa
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import shutil
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SPA = ROOT / ".upstream" / "bambuddy" / "static"
DEFAULT_OUT = ROOT / "dist" / "bambuddy-sd"
DATA_DIRS = ("archives", "library", "uploads", "backups", "logs", "plate_calibration", "virtual_printer")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def upstream_pin() -> dict:
    lock = ROOT / "upstream.lock.json"
    try:
        data = json.loads(lock.read_text(encoding="utf-8"))
        if isinstance(data, dict):
            return {k: data[k] for k in ("commit", "app_version", "repo") if k in data}
    except (OSError, json.JSONDecodeError):
        pass
    return {}


def build_bundle(spa_dir: Path, out_dir: Path, *, copy_spa: bool, clean: bool) -> dict:
    if copy_spa:
        if not (spa_dir / "index.html").is_file():
            raise SystemExit(
                f"error: {spa_dir} has no index.html; run `python scripts/build_spa.py` first "
                "or pass --skip-spa"
            )
    if out_dir.exists() and clean:
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    if copy_spa:
        static_out = out_dir / "static"
        if static_out.exists():
            shutil.rmtree(static_out)
        shutil.copytree(spa_dir, static_out)
    for name in DATA_DIRS:
        (out_dir / name).mkdir(parents=True, exist_ok=True)

    files = sorted(p for p in out_dir.rglob("*") if p.is_file() and p.name != "manifest.json")
    total = sum(p.stat().st_size for p in files)
    manifest = {
        "bundle": "bambuddy-p4-sd",
        "format": 1,
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "destination": "/sdcard/bambuddy (copy the contents of this directory into SD:/bambuddy)",
        "upstream": upstream_pin(),
        "spa_included": copy_spa,
        "data_dirs": list(DATA_DIRS),
        "file_count": len(files),
        "total_bytes": total,
        "files": [
            {"path": p.relative_to(out_dir).as_posix(), "size": p.stat().st_size,
             "sha256": sha256_file(p)}
            for p in files
        ],
    }
    if copy_spa and (out_dir / "static" / "index.html").is_file():
        manifest["static_index_sha256"] = sha256_file(out_dir / "static" / "index.html")
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def make_zip(out_dir: Path, zip_path: Path) -> None:
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for p in sorted(out_dir.rglob("*")):
            if p.is_file():
                zf.write(p, Path("bambuddy") / p.relative_to(out_dir))
        for name in DATA_DIRS:
            if not any((out_dir / name).iterdir()):
                zf.writestr(f"bambuddy/{name}/.keep", "")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Stage the /sdcard/bambuddy bundle")
    parser.add_argument("--spa-dir", default=str(DEFAULT_SPA),
                        help="built SPA directory (default: .upstream/bambuddy/static)")
    parser.add_argument("--out", default=str(DEFAULT_OUT), help="output directory")
    parser.add_argument("--zip", default="", help="optional .zip output (top-level folder bambuddy/)")
    parser.add_argument("--skip-spa", action="store_true",
                        help="stage only the data directories + manifest without copying the SPA")
    parser.add_argument("--no-clean", action="store_true", help="keep existing output files")
    args = parser.parse_args(argv)

    spa_dir = Path(args.spa_dir).expanduser().resolve()
    out_dir = Path(args.out).expanduser().resolve()
    manifest = build_bundle(spa_dir, out_dir, copy_spa=not args.skip_spa, clean=not args.no_clean)
    print(f"SD bundle: {out_dir}")
    print(f"  files: {manifest['file_count']} ({manifest['total_bytes'] / (1024 * 1024):.2f} MiB)")
    print(f"  SPA:   {'included' if manifest['spa_included'] else 'skipped'}")
    if manifest["upstream"]:
        print(f"  pin:   {manifest['upstream'].get('commit', '?')}")
    if args.zip:
        zip_path = Path(args.zip).expanduser().resolve()
        make_zip(out_dir, zip_path)
        print(f"  zip:   {zip_path} ({zip_path.stat().st_size / (1024 * 1024):.2f} MiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
