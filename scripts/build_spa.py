#!/usr/bin/env python3
"""Build the pinned upstream Bambuddy React SPA on the host.

The Vite config writes the bundle to `.upstream/bambuddy/static` (outDir
`../static`). The host simulator auto-detects that directory and serves it at
`/` with SPA history fallback; for the ESP32-P4 copy its contents to
`/sdcard/bambuddy/static/`.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM = ROOT / ".upstream" / "bambuddy"
FRONTEND = UPSTREAM / "frontend"
STATIC = UPSTREAM / "static"


def run(cmd: list[str], cwd: Path) -> None:
    print("+ " + " ".join(cmd), flush=True)
    if os.name == "nt":
        subprocess.run(["cmd.exe", "/c", *cmd], cwd=str(cwd), check=True)
    else:
        subprocess.run(cmd, cwd=str(cwd), check=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build the upstream Bambuddy SPA for the host simulator")
    parser.add_argument("--skip-install", action="store_true", help="skip npm ci (reuse existing node_modules)")
    args = parser.parse_args()

    if not (UPSTREAM / ".git").exists():
        print(f"upstream cache not found at {UPSTREAM}; run scripts/import_upstream.py first", file=sys.stderr)
        return 1
    if shutil.which("node") is None or shutil.which("npm") is None:
        print("node and npm are required on the host (see frontend engines: node >= 22.12)", file=sys.stderr)
        return 1

    # The import tooling sparse-checks out backend/app only; add frontend for the build.
    subprocess.run(["git", "-C", str(UPSTREAM), "sparse-checkout", "add", "/frontend/"], check=False)
    if not (FRONTEND / "package.json").is_file():
        print(f"frontend sources missing under {FRONTEND}", file=sys.stderr)
        return 1

    # Local BambuTagger branding overlay (BambuTagger logo above the Bambuddy
    # logo, sidebar GitHub links to this port instead of upstream).
    from apply_spa_branding import apply_branding

    apply_branding(ROOT, UPSTREAM)

    if not args.skip_install:
        run(["npm", "ci"], FRONTEND)
    run(["npm", "run", "build"], FRONTEND)

    index = STATIC / "index.html"
    if not index.is_file():
        print(f"build finished without {index}", file=sys.stderr)
        return 1
    files = [p for p in STATIC.rglob("*") if p.is_file()]
    total = sum(p.stat().st_size for p in files)
    print(f"Built upstream Bambuddy SPA: {STATIC} ({len(files)} files, {total} bytes)")
    print("The simulator serves it at / automatically (--spa-dir/--no-spa; preview stays at /__preview__).")
    print("For the ESP32-P4 copy the contents of that directory to /sdcard/bambuddy/static/.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
