#!/usr/bin/env python3
"""Host simulator for the BambuTagger-BamBuddy-P4 HTTP/Web-UI access (Phase 1).

Serves the same ``GET /api/health`` JSON shape as the ESP32-P4 firmware
(main/main.cpp + http_api.cpp), a SQLite-backed settings subset
(``/api/v1/settings`` GET/PUT/PATCH), the auth placeholder
(``/api/v1/auth/status``) and a small Web-UI preview so the access path can be
simulated on a PC without a flashed board. Standard library only.

The simulated SD-card database lives at ``.sim/bambuddy.db`` (git-ignored) and
uses the same upstream-compatible ``settings`` / ``bam_meta`` schema.

    python tools/simulate_p4.py
    # open http://127.0.0.1:8080
"""
from __future__ import annotations

import argparse
import json
import sqlite3
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parents[1]
SIM_WEB = ROOT / "tools" / "sim_web"
SIM_DATA = ROOT / ".sim"
BOARD_NAME = "Waveshare ESP32-P4-NANO-WIFI6-DB"
FIRMWARE_VERSION = "0.1.0-dev-sim"
UPSTREAM_VERSION = "1.4.1"
SQLITE_VERSION_SIM = "3.54.1 (sim)"

# Mirrors components/bam_storage/bam_storage.cpp (Phase-1 subset of AppSettings).
# kind: bool, float, int, string, enum
SETTINGS_SPEC: dict[str, tuple] = {
    "auto_archive": ("bool", True),
    "save_thumbnails": ("bool", True),
    "capture_finish_photo": ("bool", True),
    "finish_photo_restore_plate": ("bool", True),
    "delete_timelapse_from_printer": ("bool", False),
    "default_filament_cost": ("float", 25.0, 0.0, 1000000.0),
    "currency": ("string", "USD", 8),
    "energy_cost_per_kwh": ("float", 0.15, 0.0, 1000000.0),
    "energy_tracking_mode": ("enum", "total", ["total", "print"]),
    "energy_price_source": ("enum", "fixed", ["fixed", "homeassistant"]),
    "pause_warning_minutes": ("int", 5, 0, 1440),
    "ams_humidity_good": ("int", 40, 0, 100),
    "ams_humidity_fair": ("int", 60, 0, 100),
    "language": ("string", "en", 16),
}

STATE: dict[str, object] = {}


def db_path() -> Path:
    return Path(str(STATE["db_path"]))


def db_connect() -> sqlite3.Connection:
    return sqlite3.connect(db_path(), timeout=5.0)


def init_db() -> None:
    SIM_DATA.mkdir(parents=True, exist_ok=True)
    con = db_connect()
    try:
        con.executescript(
            """
            CREATE TABLE IF NOT EXISTS settings (
              id INTEGER PRIMARY KEY AUTOINCREMENT,
              key VARCHAR(100) NOT NULL UNIQUE,
              value TEXT NOT NULL,
              created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
              updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
            );
            CREATE UNIQUE INDEX IF NOT EXISTS ix_settings_key ON settings (key);
            CREATE TABLE IF NOT EXISTS bam_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
            INSERT OR IGNORE INTO bam_meta (key, value) VALUES ('schema_version', '1');
            """
        )
        con.commit()
    finally:
        con.close()


def _parse_stored(key: str, raw: str):
    spec = SETTINGS_SPEC[key]
    kind = spec[0]
    if kind == "bool":
        if raw in ("true", "True"):
            return True
        if raw in ("false", "False"):
            return False
        return None
    if kind == "int":
        try:
            value = int(raw)
        except ValueError:
            return None
        return value if spec[2] <= value <= spec[3] else None
    if kind == "float":
        try:
            value = float(raw)
        except ValueError:
            return None
        return value if spec[2] <= value <= spec[3] else None
    if kind == "enum":
        return raw if raw in spec[2] else None
    if len(raw) > spec[2]:
        return None
    return raw


def get_settings() -> dict[str, object]:
    out: dict[str, object] = {key: spec[1] for key, spec in SETTINGS_SPEC.items()}
    if not db_path().exists():
        return out
    con = db_connect()
    try:
        for key, value in con.execute("SELECT key, value FROM settings"):
            if key not in SETTINGS_SPEC:
                continue
            parsed = _parse_stored(key, value)
            if parsed is not None:
                out[key] = parsed
    except sqlite3.Error:
        pass
    finally:
        con.close()
    return out


def validate_setting(key: str, value: object) -> tuple[object | None, str | None]:
    """Returns (stored_text, error)."""
    spec = SETTINGS_SPEC[key]
    kind = spec[0]
    if value is None:
        return None, f"{key}: null is not supported by the Phase-1 subset"
    if kind == "bool":
        if not isinstance(value, bool):
            return None, f"{key} must be a boolean"
        return ("true" if value else "false"), None
    if kind == "int":
        if isinstance(value, bool) or not isinstance(value, int):
            if isinstance(value, float) and value.is_integer():
                value = int(value)
            else:
                return None, f"{key} must be an integer"
        if not (spec[2] <= value <= spec[3]):
            return None, f"{key} is out of range ({spec[2]}..{spec[3]})"
        return str(value), None
    if kind == "float":
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None, f"{key} must be a number"
        if not (spec[2] <= float(value) <= spec[3]):
            return None, f"{key} is out of range ({spec[2]}..{spec[3]})"
        return f"{float(value):.10g}", None
    if not isinstance(value, str):
        return None, f"{key} must be a string"
    if kind == "enum":
        if value not in spec[2]:
            return None, f"{key} has an unsupported value"
        return value, None
    if len(value) > spec[2]:
        return None, f"{key} must not exceed {spec[2]} characters"
    return value, None


def apply_settings(patch: object) -> str | None:
    if not isinstance(patch, dict):
        return "settings update must be a JSON object"
    updates: list[tuple[str, str]] = []
    for key, value in patch.items():
        if key not in SETTINGS_SPEC:
            continue  # partial Phase-1 subset: ignore not-yet-ported settings
        stored, err = validate_setting(key, value)
        if err:
            return err
        updates.append((key, stored or ""))
    try:
        con = db_connect()
        try:
            with con:
                for key, stored in updates:
                    con.execute(
                        "INSERT INTO settings (key, value, created_at, updated_at) "
                        "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
                        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP",
                        (key, stored),
                    )
        finally:
            con.close()
    except sqlite3.Error as exc:
        return f"database error: {exc}"
    return None


def database_payload() -> dict[str, object]:
    payload: dict[str, object] = {
        "ready": False,
        "path": "/sdcard/bambuddy/bambuddy.db",
        "sqlite_version": SQLITE_VERSION_SIM,
        "journal_mode": "",
        "schema_version": 0,
        "table_count": 0,
        "size_bytes": 0,
        "memory_used": 0,
        "error": "",
    }
    if not bool(STATE.get("sd_mounted")):
        payload["error"] = "microSD not mounted (simulated --no-sd)"
        return payload
    path = db_path()
    if not path.exists():
        payload["error"] = "database file missing"
        return payload
    try:
        con = db_connect()
        try:
            journal = con.execute("PRAGMA journal_mode").fetchone()[0]
            row = con.execute("SELECT value FROM bam_meta WHERE key='schema_version'").fetchone()
            schema_version = int(row[0]) if row else 0
            tables = con.execute(
                "SELECT count(*) FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
            ).fetchone()[0]
        finally:
            con.close()
        payload.update(
            ready=True,
            journal_mode=str(journal),
            schema_version=schema_version,
            table_count=int(tables),
            size_bytes=path.stat().st_size,
        )
    except (sqlite3.Error, ValueError) as exc:
        payload["error"] = f"database error: {exc}"
    return payload


def health_payload() -> dict[str, object]:
    started = float(STATE["started"])
    return {
        "status": "ok",
        "service": "bambuddy-p4",
        "board": BOARD_NAME,
        "firmware_version": FIRMWARE_VERSION,
        "upstream_target": UPSTREAM_VERSION,
        "storage": {
            "sdcard_mounted": bool(STATE["sd_mounted"]),
            "mount": "/sdcard",
            "data_dir": "/sdcard/bambuddy",
            "database": "/sdcard/bambuddy/bambuddy.db",
        },
        "database": database_payload(),
        "network": {
            "ethernet_started": True,
            "ethernet_has_ip": True,
            "ethernet_ip": str(STATE["ip"]),
            "wifi": "ESP32-C5 via ESP-Hosted (Simulation: nicht gestartet)",
        },
        "uptime_ms": int((time.time() - started) * 1000),
    }


class Handler(BaseHTTPRequestHandler):
    server_version = "BamBuddy-P4-Sim/0.1"

    def _send(self, code: int, content_type: str, body: bytes, cache: bool = False) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store" if not cache else "public, max-age=300")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _json(self, code: int, obj: object) -> None:
        self._send(
            code,
            "application/json; charset=utf-8",
            (json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"),
        )

    def _error(self, code: int, detail: str) -> None:
        self._json(code, {"detail": detail})

    def _read_json(self) -> tuple[object | None, str | None]:
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            return None, "Invalid request body"
        if length <= 0 or length > 16384:
            return None, "Invalid request body"
        raw = self.rfile.read(length)
        try:
            return json.loads(raw.decode("utf-8")), None
        except (UnicodeDecodeError, json.JSONDecodeError):
            return None, "Invalid JSON body"

    def _serve_file(self, path: Path, content_type: str, cache: bool = True) -> None:
        try:
            self._send(200, content_type, path.read_bytes(), cache=cache)
        except OSError:
            self._error(404, "asset missing")

    def do_HEAD(self) -> None:  # noqa: N802
        self.do_GET()

    def do_GET(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if path == "/api/health":
            self._json(200, health_payload())
            return
        if path in ("/api/v1/settings", "/api/v1/settings/"):
            self._json(200, get_settings())
            return
        if path == "/api/v1/auth/status":
            # Phase-1 placeholder: auth core not ported yet.
            self._json(200, {"auth_enabled": False, "requires_setup": False})
            return
        if path in ("/", "/index.html"):
            self._serve_file(SIM_WEB / "index.html", "text/html; charset=utf-8", cache=False)
            return
        if path in ("/favicon.ico", "/assets/favicon.ico"):
            icon = ROOT / "Logo" / "favicon.ico"
            if icon.exists():
                self._serve_file(icon, "image/x-icon")
            else:
                self._send(204, "image/x-icon", b"")
            return
        if path == "/favicon.svg":
            svg = ROOT / "Logo" / "favicon.svg"
            if svg.exists():
                self._serve_file(svg, "image/svg+xml")
            else:
                self._send(204, "image/svg+xml", b"")
            return
        if path in ("/assets/logo.png", "/assets/bambutagger.png"):
            self._serve_file(ROOT / "Logo" / "bambutagger.png", "image/png")
            return
        if path == "/assets/klein.png":
            self._serve_file(ROOT / "Logo" / "klein.png", "image/png")
            return
        self._error(404, "Not Found")

    def _handle_settings_update(self) -> None:
        path = urlparse(self.path).path
        if path not in ("/api/v1/settings", "/api/v1/settings/"):
            self._error(404, "Not Found")
            return
        if not bool(STATE.get("sd_mounted")):
            self._error(422, "database not ready (microSD missing or database open failed)")
            return
        payload, err = self._read_json()
        if err:
            self._error(400, err)
            return
        problem = apply_settings(payload)
        if problem:
            self._error(422, problem)
            return
        self._json(200, get_settings())

    def do_PUT(self) -> None:  # noqa: N802
        self._handle_settings_update()

    def do_PATCH(self) -> None:  # noqa: N802
        self._handle_settings_update()

    def log_message(self, fmt: str, *args: object) -> None:
        print(f"[sim] {self.address_string()} {fmt % args}", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="Simulate BambuTagger-BamBuddy-P4 HTTP/Web-UI access")
    parser.add_argument("--host", default="127.0.0.1", help="bind address (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8080, help="HTTP port (default: 8080)")
    parser.add_argument("--ip", default="192.168.88.220", help="simulated Ethernet IPv4 address")
    parser.add_argument("--no-sd", action="store_true", help="simulate a missing/unmounted microSD card")
    parser.add_argument("--reset-sim-db", action="store_true", help="delete .sim/bambuddy.db before start")
    args = parser.parse_args()

    if args.reset_sim_db and (SIM_DATA / "bambuddy.db").exists():
        (SIM_DATA / "bambuddy.db").unlink()
    STATE.update(
        started=time.time(),
        sd_mounted=not args.no_sd,
        ip=args.ip,
        db_path=(SIM_DATA / "bambuddy.db"),
    )
    if not args.no_sd:
        init_db()

    httpd = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"BambuTagger-BamBuddy-P4 simulation (Phase 1) listening on http://{args.host}:{args.port}")
    print("  GET  /api/health              -> simulated P4 health JSON (incl. database)")
    print("  GET/PUT/PATCH /api/v1/settings -> SQLite-backed settings subset (.sim/bambuddy.db)")
    print("  GET  /api/v1/auth/status      -> placeholder (auth not ported yet)")
    print("  GET  /                        -> Phase-1 web UI preview")
    print(f"  SD mount: {'disabled (--no-sd)' if args.no_sd else 'simulated mounted at /sdcard/bambuddy'}")
    print("Press Ctrl+C to stop.")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping simulation.")
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
