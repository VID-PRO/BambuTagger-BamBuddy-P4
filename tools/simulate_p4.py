#!/usr/bin/env python3
"""Host simulator for the BambuTagger-BamBuddy-P4 HTTP/Web-UI access (Phase 1b).

Serves the same HTTP contract as the ESP32-P4 firmware
(main/http_api.cpp + components/bam_storage + components/bam_auth):

    GET  /api/health
    GET/PUT/PATCH /api/v1/settings
    GET  /api/v1/auth/status
    POST /api/v1/auth/setup | /login | /logout | /disable
    GET  /api/v1/auth/me

so the access path can be simulated on a PC without a flashed board. Standard
library only. The simulated SD-card database lives at ``.sim/bambuddy.db``
(git-ignored) and uses the same SQLite schema as the firmware (schema v2:
settings, bam_meta, users, groups, user_groups, auth_ephemeral_tokens,
auth_rate_limit_events). Password hashes are passlib-compatible
``$pbkdf2-sha256$...`` (29000 rounds, ab64) and access tokens are HS256 JWTs
with the same claims (sub, exp, jti, iat), so host tooling and firmware stay
interchangeable. The JWT secret is persisted at ``.sim/.jwt_secret``.

    python tools/simulate_p4.py
    # open http://127.0.0.1:8080
"""
from __future__ import annotations

import argparse
import base64
import calendar
import hashlib
import hmac
import json
import re
import secrets
import sqlite3
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parents[1]
SIM_WEB = ROOT / "tools" / "sim_web"
SIM_DATA = ROOT / ".sim"
DEFAULT_GROUPS_PATH = ROOT / "components" / "bam_auth" / "default_groups.json"
PERMISSIONS_PATH = ROOT / "components" / "bam_auth" / "permissions.json"
BOARD_NAME = "Waveshare ESP32-P4-NANO-WIFI6-DB"
FIRMWARE_VERSION = "0.1.0-dev-sim"
UPSTREAM_VERSION = "1.4.1"
SQLITE_VERSION_SIM = "3.54.1 (sim)"

# Auth constants mirrored from components/bam_auth/bam_auth.cpp (upstream
# core/auth.py + api/routes/mfa.py).
PBKDF2_ROUNDS = 29000
MAX_LOGIN_ATTEMPTS = 10
MAX_LOGIN_IP_ATTEMPTS = 20
LOCKOUT_WINDOW_SECONDS = 15 * 60
ACCESS_TOKEN_MINUTES = 24 * 60
SESSION_MAX_HOURS_CEILING = 720
STORAGE_NOT_READY = "Authentication storage not ready (microSD missing or database open failed)"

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

SETTINGS_SCHEMA = """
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

# Mirrors components/bam_auth/bam_auth.cpp create_auth_schema_locked().
AUTH_SCHEMA = """
CREATE TABLE IF NOT EXISTS users (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  username VARCHAR(100) NOT NULL UNIQUE,
  email VARCHAR(255) UNIQUE,
  password_hash VARCHAR(255),
  role VARCHAR(20) DEFAULT 'user',
  auth_source VARCHAR(20) DEFAULT 'local',
  is_active BOOLEAN DEFAULT 1,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  password_changed_at DATETIME
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_users_username ON users (username);
CREATE UNIQUE INDEX IF NOT EXISTS ix_users_email ON users (email);
CREATE TABLE IF NOT EXISTS groups (
  id INTEGER PRIMARY KEY,
  name VARCHAR(100) NOT NULL UNIQUE,
  description VARCHAR(500),
  permissions JSON,
  is_system BOOLEAN DEFAULT 0,
  restrict_printers BOOLEAN DEFAULT 0,
  restrict_filaments BOOLEAN DEFAULT 0,
  filament_rule_mode VARCHAR(10) DEFAULT 'block',
  filament_rules JSON,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_groups_name ON groups (name);
CREATE TABLE IF NOT EXISTS user_groups (
  user_id INTEGER NOT NULL,
  group_id INTEGER NOT NULL,
  PRIMARY KEY (user_id, group_id),
  FOREIGN KEY(user_id) REFERENCES users (id) ON DELETE CASCADE,
  FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS auth_ephemeral_tokens (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  token VARCHAR(128) NOT NULL UNIQUE,
  token_type VARCHAR(20) NOT NULL,
  username VARCHAR(150),
  provider_id INTEGER,
  api_key_id INTEGER,
  nonce VARCHAR(128),
  code_verifier VARCHAR(128),
  challenge_id VARCHAR(128),
  expires_at DATETIME NOT NULL,
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_auth_ephemeral_tokens_token ON auth_ephemeral_tokens (token);
CREATE TABLE IF NOT EXISTS auth_rate_limit_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  username VARCHAR(150) NOT NULL,
  event_type VARCHAR(20) NOT NULL,
  occurred_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_auth_rate_limit_events_username ON auth_rate_limit_events (username);
CREATE TABLE IF NOT EXISTS group_printers (
  group_id INTEGER NOT NULL,
  printer_id INTEGER NOT NULL,
  PRIMARY KEY (group_id, printer_id),
  FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS group_locations (
  group_id INTEGER NOT NULL,
  location VARCHAR(100) NOT NULL,
  PRIMARY KEY (group_id, location),
  FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS api_keys (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(100) NOT NULL,
  key_hash VARCHAR(255) NOT NULL,
  key_prefix VARCHAR(20) NOT NULL,
  user_id INTEGER REFERENCES users (id) ON DELETE CASCADE,
  can_queue BOOLEAN DEFAULT 1,
  can_control_printer BOOLEAN DEFAULT 0,
  can_read_status BOOLEAN DEFAULT 1,
  can_manage_library BOOLEAN DEFAULT 1,
  can_manage_inventory BOOLEAN DEFAULT 1,
  can_manage_maintenance BOOLEAN DEFAULT 1,
  can_manage_archives BOOLEAN DEFAULT 1,
  can_manage_projects BOOLEAN DEFAULT 1,
  can_access_cloud BOOLEAN DEFAULT 0,
  can_update_energy_cost BOOLEAN DEFAULT 0,
  can_send_notifications BOOLEAN DEFAULT 0,
  printer_ids JSON,
  enabled BOOLEAN DEFAULT 1,
  last_used DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  expires_at DATETIME
);
CREATE INDEX IF NOT EXISTS ix_api_keys_user_id ON api_keys (user_id);
INSERT INTO bam_meta (key, value) VALUES ('schema_version', '3')
  ON CONFLICT(key) DO UPDATE SET value='3';
"""

STATE: dict[str, object] = {}


def db_path() -> Path:
    return Path(str(STATE["db_path"]))


def db_connect() -> sqlite3.Connection:
    con = sqlite3.connect(db_path(), timeout=5.0, isolation_level="")
    con.row_factory = sqlite3.Row
    return con


def default_groups() -> dict[str, dict]:
    cached = STATE.get("default_groups")
    if isinstance(cached, dict):
        return cached
    try:
        data = json.loads(DEFAULT_GROUPS_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    STATE["default_groups"] = data
    return data


def permissions_catalog() -> dict:
    cached = STATE.get("permissions_catalog")
    if isinstance(cached, dict):
        return cached
    try:
        data = json.loads(PERMISSIONS_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    all_permissions = [p for p in data.get("all_permissions", []) if isinstance(p, str)]
    scopes_raw = data.get("api_key_scopes", {})
    api_key_scopes: dict[str, list[str]] = {}
    if isinstance(scopes_raw, dict):
        for perm, flags in scopes_raw.items():
            if isinstance(perm, str) and isinstance(flags, list):
                api_key_scopes[perm] = [f for f in flags if isinstance(f, str)]
    catalog = {
        "all_permissions": all_permissions,
        "all_permissions_sorted": sorted(set(all_permissions)),
        "categories": data.get("categories", []),
        "api_key_scopes": api_key_scopes,
    }
    STATE["permissions_catalog"] = catalog
    return catalog


def permission_is_valid(perm: str) -> bool:
    return perm in permissions_catalog()["all_permissions_sorted"]


def init_db() -> None:
    SIM_DATA.mkdir(parents=True, exist_ok=True)
    con = db_connect()
    try:
        con.executescript(SETTINGS_SCHEMA)
        con.executescript(AUTH_SCHEMA)
        for name, cfg in default_groups().items():
            if not isinstance(cfg, dict):
                continue
            if con.execute("SELECT 1 FROM groups WHERE name = ?", (name,)).fetchone():
                continue
            permissions = cfg.get("permissions") if isinstance(cfg.get("permissions"), list) else []
            con.execute(
                "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                "VALUES (?, ?, ?, ?, 0, 0, 'block', CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (
                    name,
                    str(cfg.get("description", "")),
                    json.dumps(permissions, separators=(",", ":")),
                    1 if cfg.get("is_system") else 0,
                ),
            )
        con.execute("DELETE FROM auth_ephemeral_tokens WHERE expires_at < datetime('now', '-1 day')")
        con.commit()
    finally:
        con.close()


def _setting_get(con: sqlite3.Connection, key: str) -> str | None:
    row = con.execute("SELECT value FROM settings WHERE key = ?", (key,)).fetchone()
    return None if row is None else str(row["value"])


def _setting_bool(con: sqlite3.Connection, key: str, default: bool) -> bool:
    raw = _setting_get(con, key)
    if raw is None:
        return default
    value = raw.strip().lower()
    if value == "true":
        return True
    if value == "false":
        return False
    return default


def _set_setting(con: sqlite3.Connection, key: str, value: str) -> None:
    con.execute(
        "INSERT INTO settings (key, value, created_at, updated_at) "
        "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP",
        (key, value),
    )


def _is_auth_enabled(con: sqlite3.Connection) -> bool:
    return _setting_bool(con, "auth_enabled", False)


def _is_setup_completed(con: sqlite3.Connection) -> bool:
    return _setting_bool(con, "setup_completed", False)


# ---- crypto (passlib pbkdf2_sha256 + HS256 JWT, stdlib only) ----------------


def ab64_encode(data: bytes) -> str:
    """passlib adapted base64: standard base64, '+' -> '.', no padding."""
    return base64.b64encode(data).decode("ascii").rstrip("=").replace("+", ".")


def ab64_decode(text: str) -> bytes:
    padded = text.replace(".", "+") + "=" * (-len(text) % 4)
    return base64.b64decode(padded, validate=True)


def password_hash_create(password: str, rounds: int = PBKDF2_ROUNDS) -> str:
    salt = secrets.token_bytes(16)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, rounds, dklen=32)
    return f"$pbkdf2-sha256${rounds}${ab64_encode(salt)}${ab64_encode(digest)}"


def password_hash_verify(password: str, encoded: str) -> bool:
    """Verifies passlib's $pbkdf2-sha256$<rounds>$<salt>$<checksum> format."""
    try:
        if not encoded.startswith("$pbkdf2-sha256$"):
            return False
        parts = encoded.split("$")
        if len(parts) != 5 or parts[0] != "":
            return False
        rounds = int(parts[2])
        if rounds < 1 or rounds > 1_000_000:
            return False
        salt = ab64_decode(parts[3])
        expected = ab64_decode(parts[4])
        if len(expected) != 32:
            return False
    except (ValueError, base64.binascii.Error):
        return False
    digest = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, rounds, dklen=32)
    return hmac.compare_digest(digest, expected)


def _b64url_encode(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).decode("ascii").rstrip("=")


def _b64url_decode(text: str) -> bytes:
    if not re.fullmatch(r"[A-Za-z0-9_-]*", text):
        raise ValueError("invalid base64url")
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def jwt_create(username: str, now: int, expire_minutes: int, jti: str, secret: str | None = None) -> str:
    key = str(STATE.get("jwt_secret", "")) if secret is None else secret
    header = {"alg": "HS256", "typ": "JWT"}
    payload = {"sub": username, "exp": now + expire_minutes * 60, "jti": jti, "iat": now}
    head = _b64url_encode(json.dumps(header, separators=(",", ":")).encode("utf-8"))
    body = _b64url_encode(json.dumps(payload, separators=(",", ":")).encode("utf-8"))
    signing_input = f"{head}.{body}"
    signature = hmac.new(key.encode("utf-8"), signing_input.encode("ascii"), hashlib.sha256).digest()
    return f"{signing_input}.{_b64url_encode(signature)}"


def jwt_decode_verify(token: str, secret: str | None = None) -> dict | None:
    """Returns verified claims or None (signature, header alg, claim types)."""
    key = str(STATE.get("jwt_secret", "")) if secret is None else secret
    if not key or len(token) > 2048:
        return None
    parts = token.split(".")
    if len(parts) != 3 or not all(parts):
        return None
    try:
        signing_input = f"{parts[0]}.{parts[1]}"
        signature = _b64url_decode(parts[2])
        expected = hmac.new(key.encode("utf-8"), signing_input.encode("ascii"), hashlib.sha256).digest()
        if len(signature) != 32 or not hmac.compare_digest(signature, expected):
            return None
        header = json.loads(_b64url_decode(parts[0]).decode("utf-8"))
        payload = json.loads(_b64url_decode(parts[1]).decode("utf-8"))
    except (ValueError, UnicodeDecodeError, json.JSONDecodeError):
        return None
    if not isinstance(header, dict) or header.get("alg") != "HS256":
        return None
    if not isinstance(payload, dict):
        return None
    sub, jti, iat, exp = payload.get("sub"), payload.get("jti"), payload.get("iat"), payload.get("exp")
    if not isinstance(sub, str) or not sub or not isinstance(jti, str) or not jti:
        return None
    if isinstance(iat, bool) or isinstance(exp, bool) or not isinstance(iat, (int, float)) or not isinstance(exp, (int, float)):
        return None
    if exp <= 0:
        return None
    return {"sub": sub, "jti": jti, "iat": int(iat), "exp": int(exp)}


def _load_or_create_jwt_secret() -> None:
    SIM_DATA.mkdir(parents=True, exist_ok=True)
    path = SIM_DATA / ".jwt_secret"
    try:
        existing = path.read_text(encoding="ascii").strip()
    except OSError:
        existing = ""
    if len(existing) >= 32:
        STATE["jwt_secret"] = existing
        return
    secret = secrets.token_hex(48)
    try:
        path.write_text(secret, encoding="ascii")
    except OSError:
        pass
    STATE["jwt_secret"] = secret


# ---- auth core (mirrors components/bam_auth/bam_auth.cpp) ------------------


def _now() -> int:
    return int(time.time())


def _utc_from_epoch(epoch: int) -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(epoch))


def _token_is_fresh(iat: int, user: dict) -> bool:
    changed = user.get("password_changed_at")
    if not changed:
        return True
    try:
        parsed = calendar.timegm(time.strptime(str(changed)[:19], "%Y-%m-%d %H:%M:%S"))
    except ValueError:
        return True
    return iat >= parsed


def _password_complexity_error(password: str) -> str | None:
    # Same checks/messages as upstream backend/app/schemas/auth.py.
    if not re.search(r"[A-Z]", password):
        return "Password must contain at least one uppercase letter"
    if not re.search(r"[a-z]", password):
        return "Password must contain at least one lowercase letter"
    if not re.search(r"\d", password):
        return "Password must contain at least one digit"
    if not re.search(r"[^A-Za-z0-9]", password):
        return "Password must contain at least one special character"
    return None


def _load_user(con: sqlite3.Connection, column: str, needle: str) -> dict | None:
    base = "SELECT id, username, email, password_hash, role, auth_source, is_active, created_at, password_changed_at FROM users "
    if column == "username":
        row = con.execute(base + "WHERE lower(username) = lower(?) LIMIT 1", (needle,)).fetchone()
    else:
        row = con.execute(base + "WHERE email IS NOT NULL AND lower(email) = lower(?) LIMIT 1", (needle,)).fetchone()
    if row is None:
        return None
    user = {
        "id": int(row["id"]),
        "username": row["username"],
        "email": row["email"],
        "password_hash": row["password_hash"],
        "role": row["role"] or "user",
        "auth_source": row["auth_source"] or "local",
        "is_active": bool(row["is_active"]),
        "created_at": row["created_at"] or "",
        "password_changed_at": row["password_changed_at"],
    }
    groups = con.execute(
        "SELECT g.id, g.name, g.permissions FROM groups g JOIN user_groups ug ON ug.group_id = g.id "
        "WHERE ug.user_id = ? ORDER BY g.name",
        (user["id"],),
    ).fetchall()
    permissions: set[str] = set()
    for group in groups:
        raw = group["permissions"]
        if not raw:
            continue
        try:
            parsed = json.loads(raw)
        except (TypeError, json.JSONDecodeError):
            continue
        if isinstance(parsed, list):
            permissions.update(item for item in parsed if isinstance(item, str))
    user["groups"] = [{"id": int(g["id"]), "name": g["name"]} for g in groups]
    user["permissions"] = sorted(permissions)
    user["is_admin"] = user["role"] == "admin" or any(g["name"] == "Administrators" for g in groups)
    return user


def _user_to_response(user: dict) -> dict:
    created = str(user.get("created_at") or "")
    if " " in created:
        created = created.replace(" ", "T", 1)
    return {
        "id": user["id"],
        "username": user["username"],
        "email": user.get("email"),
        "role": user["role"],
        "is_active": bool(user["is_active"]),
        "is_admin": bool(user["is_admin"]),
        "auth_source": user["auth_source"],
        "groups": user["groups"],
        "permissions": user["permissions"],
        "filament_policies": None,
        "created_at": created,
    }


def _rate_limited(con: sqlite3.Connection, bucket: str, event_type: str, max_attempts: int) -> bool:
    row = con.execute(
        "SELECT count(*) FROM auth_rate_limit_events WHERE username = ? AND event_type = ? "
        "AND occurred_at > datetime('now', ?)",
        (bucket, event_type, f"-{LOCKOUT_WINDOW_SECONDS} seconds"),
    ).fetchone()
    return int(row[0]) >= max_attempts


def _record_rate_limit(con: sqlite3.Connection, bucket: str, event_type: str) -> None:
    con.execute(
        "INSERT INTO auth_rate_limit_events (username, event_type, occurred_at) VALUES (?, ?, CURRENT_TIMESTAMP)",
        (bucket, event_type),
    )
    con.execute("DELETE FROM auth_rate_limit_events WHERE occurred_at < datetime('now', '-1 day')")
    con.commit()


def _session_max_minutes(con: sqlite3.Connection) -> int:
    raw = _setting_get(con, "session_max_hours")
    if raw is None or not raw.strip():
        return ACCESS_TOKEN_MINUTES
    try:
        hours = int(raw.strip())
    except ValueError:
        return ACCESS_TOKEN_MINUTES
    if hours < 1:
        return ACCESS_TOKEN_MINUTES
    return min(hours, SESSION_MAX_HOURS_CEILING) * 60


def _extract_bearer(authorization: str | None) -> str:
    if not authorization:
        return ""
    parts = authorization.strip().split(None, 1)
    if len(parts) != 2 or parts[0].lower() != "bearer":
        return ""
    return parts[1].strip()


def _resolve_token_user(token: str) -> dict | None:
    claims = jwt_decode_verify(token)
    if claims is None or _now() >= claims["exp"]:
        return None
    con = db_connect()
    try:
        if con.execute(
            "SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1",
            (claims["jti"],),
        ).fetchone():
            return None
        user = _load_user(con, "username", claims["sub"])
        if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
            return None
        return user
    finally:
        con.close()


def auth_status() -> dict:
    if not STATE.get("sd_mounted"):
        return {"auth_enabled": False, "requires_setup": True}
    con = db_connect()
    try:
        return {"auth_enabled": _is_auth_enabled(con), "requires_setup": not _is_setup_completed(con)}
    finally:
        con.close()


def auth_setup(payload: object) -> tuple[int, dict]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    want_auth = payload.get("auth_enabled")
    if not isinstance(want_auth, bool):
        return 422, {"detail": "Invalid request"}
    admin_username = payload.get("admin_username")
    admin_password = payload.get("admin_password")
    if admin_username is not None and (not isinstance(admin_username, str) or len(admin_username) > 150):
        return 422, {"detail": "Invalid request"}
    if admin_password is not None and (not isinstance(admin_password, str) or len(admin_password) > 256):
        return 422, {"detail": "Invalid request"}

    con = db_connect()
    try:
        if _is_auth_enabled(con):
            return 403, {"detail": "Authentication is already configured. Use the admin panel to modify auth settings."}

        need_create = False
        if want_auth:
            admin_count = con.execute("SELECT count(*) FROM users WHERE role = 'admin'").fetchone()[0]
            need_create = int(admin_count) == 0

        password_hash = None
        if want_auth and need_create:
            if not admin_username or not admin_password:
                return 400, {
                    "detail": "Admin username and password are required when enabling authentication "
                    "(no admin users exist)"
                }
            problem = _password_complexity_error(admin_password)
            if problem:
                return 400, {"detail": problem}
            if con.execute("SELECT 1 FROM users WHERE lower(username) = lower(?) LIMIT 1", (admin_username,)).fetchone():
                return 400, {"detail": "User with this username already exists"}
            password_hash = password_hash_create(admin_password)

        admin_created = False
        try:
            con.execute("BEGIN IMMEDIATE")
            if want_auth and need_create:
                cur = con.execute(
                    "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, "
                    "updated_at, password_changed_at) VALUES (?, NULL, ?, 'admin', 'local', 1, CURRENT_TIMESTAMP, "
                    "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                    (admin_username, password_hash),
                )
                user_id = cur.lastrowid
                row = con.execute("SELECT id FROM groups WHERE name = 'Administrators' LIMIT 1").fetchone()
                if row is None:
                    admins = default_groups().get("Administrators", {})
                    perms = admins.get("permissions") if isinstance(admins.get("permissions"), list) else ["*"]
                    cur2 = con.execute(
                        "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                        "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                        "VALUES ('Administrators', ?, ?, 1, 0, 0, 'block', CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                        (
                            str(admins.get("description", "Full access to all features and settings")),
                            json.dumps(perms, separators=(",", ":")),
                        ),
                    )
                    group_id = cur2.lastrowid
                else:
                    group_id = row["id"]
                con.execute("INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?, ?)", (user_id, group_id))
                admin_created = True
            _set_setting(con, "auth_enabled", "true" if want_auth else "false")
            _set_setting(con, "setup_completed", "true")
            con.execute("COMMIT")
        except sqlite3.Error:
            try:
                con.execute("ROLLBACK")
            except sqlite3.Error:
                pass
            return 500, {"detail": "Setup failed"}
        return 200, {"auth_enabled": want_auth, "admin_created": admin_created}
    finally:
        con.close()


def auth_login(payload: object, client_ip: str) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}, False
    username = payload.get("username")
    password = payload.get("password")
    if not isinstance(username, str) or not isinstance(password, str):
        return 422, {"detail": "Invalid request"}, False
    if len(username) > 150 or len(password) > 256:
        return 422, {"detail": "Invalid request"}, False

    user_bucket = username.lower()
    ip_bucket = (client_ip or "unknown").lower()
    con = db_connect()
    try:
        if not _is_auth_enabled(con):
            return 400, {"detail": "Authentication is not enabled"}, False
        if _rate_limited(con, user_bucket, "login_attempt", MAX_LOGIN_ATTEMPTS) or _rate_limited(
            con, ip_bucket, "login_ip", MAX_LOGIN_IP_ATTEMPTS
        ):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False

        local_allowed = _setting_bool(con, "local_login_enabled", True)
        user = None
        if local_allowed:
            user = _load_user(con, "username", username)
            if user is None and _setting_bool(con, "advanced_auth_enabled", False):
                user = _load_user(con, "email", username)
        verified = bool(
            user
            and user["auth_source"] == "local"
            and user["is_active"]
            and user.get("password_hash")
            and password_hash_verify(password, user["password_hash"])
        )
        if not verified:
            _record_rate_limit(con, user_bucket, "login_attempt")
            _record_rate_limit(con, ip_bucket, "login_ip")
            return 401, {"detail": "Incorrect username or password"}, True

        con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = ?", (user_bucket, "login_attempt"))
        con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = ?", (ip_bucket, "login_ip"))
        con.commit()
        expire_minutes = _session_max_minutes(con)
        token = jwt_create(user["username"], _now(), expire_minutes, secrets.token_hex(16))
        body = {
            "access_token": token,
            "token_type": "bearer",
            "user": _user_to_response(user),
            "requires_2fa": False,
            "pre_auth_token": None,
            "two_fa_methods": [],
        }
        return 200, body, False
    finally:
        con.close()


def auth_me(authorization: str | None, x_api_key: str | None = None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    # X-API-Key takes precedence; an invalid key falls through to Bearer.
    if x_api_key:
        ks, key, owner = api_key_authenticate(x_api_key)
        if ks == "ok":
            return 200, _api_key_me_response(key, owner), False
        if ks == "owner_inactive":
            return 403, {"detail": "API key owner is deactivated or no longer exists"}, False
    token = _extract_bearer(authorization)
    if not token:
        return 401, {"detail": "Authentication required"}, True
    if token.startswith("bb_"):
        ks, key, owner = api_key_authenticate(token)
        if ks == "ok":
            return 200, _api_key_me_response(key, owner), False
        if ks == "owner_inactive":
            return 403, {"detail": "API key owner is deactivated or no longer exists"}, False
        return 401, {"detail": "Invalid API key"}, True
    user = _resolve_token_user(token)
    if user is None:
        return 401, {"detail": "Could not validate credentials"}, True
    return 200, _user_to_response(user), False


def auth_logout(authorization: str | None) -> tuple[int, dict]:
    if STATE.get("sd_mounted"):
        token = _extract_bearer(authorization)
        if token:
            claims = jwt_decode_verify(token)
            if claims is not None and claims["exp"] > 0:
                con = db_connect()
                try:
                    con.execute(
                        "INSERT OR IGNORE INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
                        "VALUES (?, 'revoked_jti', ?, ?, CURRENT_TIMESTAMP)",
                        (claims["jti"], claims["sub"], _utc_from_epoch(claims["exp"])),
                    )
                    con.commit()
                finally:
                    con.close()
    return 200, {"message": "Logged out successfully"}


def auth_disable(authorization: str | None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    token = _extract_bearer(authorization)
    if not token:
        return 401, {"detail": "Authentication required"}, True
    user = _resolve_token_user(token)
    if user is None:
        return 401, {"detail": "Could not validate credentials"}, True
    if not user["is_admin"]:
        return 403, {"detail": "Only admins can disable authentication"}, False
    con = db_connect()
    try:
        _set_setting(con, "auth_enabled", "false")
        con.commit()
    finally:
        con.close()
    return 200, {"message": "Authentication disabled successfully", "auth_enabled": False}, False


# ---- Phase-1c admin core: API keys, users, groups, permission gate --------
# Mirrors components/bam_auth/bam_auth_admin.cpp (upstream api_keys.py,
# users.py, groups.py and the permission dependencies in core/auth.py).

API_KEY_FLAGS = (
    "can_queue", "can_control_printer", "can_read_status", "can_manage_library", "can_manage_inventory",
    "can_manage_maintenance", "can_manage_archives", "can_manage_projects", "can_access_cloud",
    "can_update_energy_cost", "can_send_notifications",
)
API_KEY_CREATE_DEFAULTS = {
    "can_queue": True, "can_control_printer": False, "can_read_status": True, "can_manage_library": True,
    "can_manage_inventory": True, "can_manage_maintenance": True, "can_manage_archives": True,
    "can_manage_projects": True, "can_access_cloud": False, "can_update_energy_cost": False,
    "can_send_notifications": False,
}
_API_KEY_COLUMNS = "id, name, key_prefix, key_hash, user_id, " + ", ".join(API_KEY_FLAGS) + \
    ", printer_ids, enabled, last_used, created_at, expires_at"


def _iso(value: object) -> str | None:
    if value is None:
        return None
    return str(value).replace(" ", "T", 1)


def _parse_dt_input(raw: object) -> str | None:
    if not isinstance(raw, str) or len(raw) < 19:
        return None
    try:
        parsed = time.strptime(raw[:19].replace("T", " "), "%Y-%m-%d %H:%M:%S")
    except ValueError:
        return None
    tail = raw[19:]
    if tail and tail[0] not in ".Z+- ":
        return None
    return time.strftime("%Y-%m-%d %H:%M:%S", parsed)


def _is_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _has_permission(user: dict, perm: str) -> bool:
    return bool(user.get("is_admin")) or perm in user.get("permissions", [])


def _load_user_by_id(con: sqlite3.Connection, user_id: int) -> dict | None:
    row = con.execute("SELECT username FROM users WHERE id = ?", (user_id,)).fetchone()
    if row is None:
        return None
    return _load_user(con, "username", row["username"])


def _other_active_admin(con: sqlite3.Connection, user_id: int) -> bool:
    return con.execute(
        "SELECT 1 FROM users u WHERE u.id != ? AND u.is_active = 1 AND (u.role = 'admin' OR EXISTS ("
        "SELECT 1 FROM user_groups ug JOIN groups g ON g.id = ug.group_id WHERE ug.user_id = u.id AND "
        "g.name = 'Administrators')) LIMIT 1",
        (user_id,),
    ).fetchone() is not None


def _other_admin_for_delete(con: sqlite3.Connection, user_id: int) -> bool:
    return con.execute(
        "SELECT 1 FROM users u WHERE u.id != ? AND (u.role = 'admin' OR (u.is_active = 1 AND EXISTS ("
        "SELECT 1 FROM user_groups ug JOIN groups g ON g.id = ug.group_id WHERE ug.user_id = u.id AND "
        "g.name = 'Administrators'))) LIMIT 1",
        (user_id,),
    ).fetchone() is not None


def _is_group_member(con: sqlite3.Connection, group_id: int, user_id: int) -> bool:
    return con.execute(
        "SELECT 1 FROM user_groups WHERE group_id = ? AND user_id = ? LIMIT 1", (group_id, user_id)
    ).fetchone() is not None


def _find_group_id_by_name(con: sqlite3.Connection, name: str) -> int | None:
    row = con.execute("SELECT id FROM groups WHERE name = ? LIMIT 1", (name,)).fetchone()
    return int(row["id"]) if row is not None else None


def _resolve_group_ids(con: sqlite3.Connection, ids: list[int]) -> list[int] | None:
    resolved: list[int] = []
    for gid in ids:
        if con.execute("SELECT 1 FROM groups WHERE id = ? LIMIT 1", (gid,)).fetchone() is None:
            return None
        if gid not in resolved:
            resolved.append(gid)
    return resolved


def _replace_user_groups(con: sqlite3.Connection, user_id: int, group_ids: list[int]) -> None:
    con.execute("DELETE FROM user_groups WHERE user_id = ?", (user_id,))
    for gid in group_ids:
        con.execute("INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?, ?)", (user_id, gid))


def _drop_pending_tokens(con: sqlite3.Connection, username: str) -> None:
    con.execute(
        "DELETE FROM auth_ephemeral_tokens WHERE lower(username) = lower(?) AND token_type != 'revoked_jti'",
        (username,),
    )


def _drop_api_key_tokens(con: sqlite3.Connection, api_key_id: int) -> None:
    con.execute("DELETE FROM auth_ephemeral_tokens WHERE api_key_id = ?", (api_key_id,))


def _drop_api_keys_tokens_for_owner(con: sqlite3.Connection, user_id: int) -> None:
    con.execute(
        "DELETE FROM auth_ephemeral_tokens WHERE api_key_id IN (SELECT id FROM api_keys WHERE user_id = ?)",
        (user_id,),
    )


# -- API keys -----------------------------------------------------------------

def _api_key_row_to_dict(row: sqlite3.Row | dict) -> dict:
    data = dict(row)
    data["has_owner"] = data.get("user_id") is not None
    for flag in API_KEY_FLAGS:
        data[flag] = bool(data[flag])
    data["enabled"] = bool(data["enabled"])
    return data


def _api_key_expired(key: dict) -> bool:
    if not key.get("expires_at"):
        return False
    try:
        expires = calendar.timegm(time.strptime(str(key["expires_at"])[:19].replace("T", " "), "%Y-%m-%d %H:%M:%S"))
    except ValueError:
        return False
    return expires < _now()


def _api_key_to_response(key: dict, full_key: str | None = None) -> dict:
    out: dict[str, object] = {
        "id": int(key["id"]),
        "name": key["name"],
        "key_prefix": key["key_prefix"],
        "user_id": int(key["user_id"]) if key.get("user_id") is not None else None,
    }
    for flag in API_KEY_FLAGS:
        out[flag] = bool(key.get(flag))
    printer_ids = None
    if key.get("printer_ids") is not None:
        try:
            parsed = json.loads(key["printer_ids"])
            if isinstance(parsed, list):
                printer_ids = parsed
        except (TypeError, json.JSONDecodeError):
            printer_ids = None
    out["printer_ids"] = printer_ids
    out["enabled"] = bool(key.get("enabled", True))
    out["last_used"] = _iso(key.get("last_used"))
    out["created_at"] = _iso(key.get("created_at"))
    out["expires_at"] = _iso(key.get("expires_at"))
    if full_key is not None:
        out["key"] = full_key
    return out


def _api_key_effective_permissions(key: dict, owner: dict | None) -> list[str]:
    scopes = permissions_catalog()["api_key_scopes"]
    result: list[str] = []
    for perm, flags in scopes.items():
        if not flags or not all(bool(key.get(flag)) for flag in flags):
            continue
        if owner is not None and not _has_permission(owner, perm):
            continue
        result.append(perm)
    return sorted(set(result))


def _api_key_me_response(key: dict, owner: dict | None) -> dict:
    return {
        "id": owner["id"] if owner is not None else 0,
        "username": owner["username"] if owner is not None else f"api-key:{key['key_prefix']}",
        "email": None,
        "role": "user",
        "is_active": True,
        "is_admin": False,
        "auth_source": owner["auth_source"] if owner is not None else "local",
        "groups": [],
        "permissions": _api_key_effective_permissions(key, owner),
        "filament_policies": None,
        "created_at": _iso(key["created_at"]),
    }


def api_key_authenticate(key_value: str) -> tuple[str, dict | None, dict | None]:
    """Returns (status, key, owner): status is 'ok' | 'invalid' | 'owner_inactive'."""
    if not STATE.get("sd_mounted") or not isinstance(key_value, str) or len(key_value) < 8 or len(key_value) > 512:
        return "invalid", None, None
    lookup = key_value[:8].replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_") + "%"
    con = db_connect()
    try:
        rows = con.execute(
            f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE enabled = 1 AND key_prefix LIKE ? ESCAPE '\\'",
            (lookup,),
        ).fetchall()
        for row in rows:
            if not password_hash_verify(key_value, row["key_hash"]):
                continue
            fresh = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (row["id"],)).fetchone()
            if fresh is None or not fresh["enabled"]:
                continue
            key = _api_key_row_to_dict(fresh)
            if _api_key_expired(key):
                return "invalid", None, None
            con.execute(
                "UPDATE api_keys SET last_used = CURRENT_TIMESTAMP WHERE id = ? "
                "AND (last_used IS NULL OR last_used <= datetime('now', '-60 seconds'))",
                (key["id"],),
            )
            con.commit()
            if key["user_id"] is not None:
                owner = _load_user_by_id(con, int(key["user_id"]))
                if owner is None or not owner["is_active"]:
                    return "owner_inactive", key, None
                return "ok", key, owner
            return "ok", key, None
        return "invalid", None, None
    finally:
        con.close()


def api_keys_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute(
            f"SELECT {_API_KEY_COLUMNS} FROM api_keys ORDER BY created_at DESC, id DESC"
        ).fetchall()
        return 200, [_api_key_to_response(_api_key_row_to_dict(r)) for r in rows]
    finally:
        con.close()


def api_keys_create(caller: dict, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str) or not name or len(name) > 100:
        return 422, {"detail": "Invalid request"}
    flags = dict(API_KEY_CREATE_DEFAULTS)
    for flag in API_KEY_FLAGS:
        if flag in payload and payload[flag] is not None:
            if not isinstance(payload[flag], bool):
                return 422, {"detail": "Invalid request"}
            flags[flag] = payload[flag]
    printer_ids = None
    if payload.get("printer_ids") is not None:
        raw_ids = payload["printer_ids"]
        if not isinstance(raw_ids, list) or not all(_is_int(v) for v in raw_ids):
            return 422, {"detail": "Invalid request"}
        printer_ids = list(raw_ids)
    expires_at = None
    if payload.get("expires_at") is not None:
        expires_at = _parse_dt_input(payload["expires_at"])
        if expires_at is None:
            return 422, {"detail": "Invalid request"}
    has_owner = bool(caller and caller.get("has_user") and caller.get("user_id"))
    if flags["can_access_cloud"] and not has_owner:
        return 400, {"detail": "can_access_cloud requires authentication to be enabled (per-user cloud tokens)"}
    if printer_ids:
        return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in printer_ids)}

    full_key = "bb_" + secrets.token_urlsafe(32)
    key_prefix = full_key[:8] + "..."
    key_hash = password_hash_create(full_key)
    con = db_connect()
    try:
        columns = ["name", "key_hash", "key_prefix", "user_id", *API_KEY_FLAGS, "printer_ids", "enabled", "created_at", "expires_at"]
        values = [name, key_hash, key_prefix, caller["user_id"] if has_owner else None, *[flags[f] for f in API_KEY_FLAGS],
                  json.dumps(printer_ids) if printer_ids is not None else None, 1, _now_sqlite(), expires_at]
        cur = con.execute(
            f"INSERT INTO api_keys ({', '.join(columns)}) VALUES ({', '.join('?' for _ in columns)})", values
        )
        con.commit()
        row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (cur.lastrowid,)).fetchone()
        return 201, _api_key_to_response(_api_key_row_to_dict(row), full_key=full_key)
    finally:
        con.close()


def _now_sqlite() -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime())


def api_keys_get(key_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (key_id,)).fetchone()
        if row is None:
            return 404, {"detail": "API key not found"}
        return 200, _api_key_to_response(_api_key_row_to_dict(row))
    finally:
        con.close()


def api_keys_update(key_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (key_id,)).fetchone()
        if row is None:
            return 404, {"detail": "API key not found"}
        key = _api_key_row_to_dict(row)

        if payload.get("name") is not None:
            name = payload["name"]
            if not isinstance(name, str) or not name or len(name) > 100:
                return 422, {"detail": "Invalid request"}
            key["name"] = name
        for flag in API_KEY_FLAGS:
            if flag in payload and payload[flag] is not None:
                if not isinstance(payload[flag], bool):
                    return 422, {"detail": "Invalid request"}
                key[flag] = payload[flag]
        if payload.get("enabled") is not None:
            if not isinstance(payload["enabled"], bool):
                return 422, {"detail": "Invalid request"}
            key["enabled"] = payload["enabled"]
        if payload.get("can_access_cloud") is True and key.get("user_id") is None:
            return 400, {"detail": "can_access_cloud requires the API key to have an owner; recreate the key after upgrading"}
        if payload.get("printer_ids") is not None:
            raw_ids = payload["printer_ids"]
            if not isinstance(raw_ids, list) or not all(_is_int(v) for v in raw_ids):
                return 422, {"detail": "Invalid request"}
            if raw_ids:
                return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in raw_ids)}
            key["printer_ids"] = "[]"
        if payload.get("expires_at") is not None:
            expires_at = _parse_dt_input(payload["expires_at"])
            if expires_at is None:
                return 422, {"detail": "Invalid request"}
            key["expires_at"] = expires_at

        assignments = ["name = ?", *(f"{flag} = ?" for flag in API_KEY_FLAGS), "printer_ids = ?", "enabled = ?", "expires_at = ?"]
        values = [key["name"], *[1 if key[flag] else 0 for flag in API_KEY_FLAGS], key["printer_ids"],
                  1 if key["enabled"] else 0, key["expires_at"], key_id]
        con.execute(f"UPDATE api_keys SET {', '.join(assignments)} WHERE id = ?", values)
        if not key["enabled"] or _api_key_expired(key):
            _drop_api_key_tokens(con, key_id)
        con.commit()
        fresh = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (key_id,)).fetchone()
        return 200, _api_key_to_response(_api_key_row_to_dict(fresh))
    finally:
        con.close()


def api_keys_delete(key_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM api_keys WHERE id = ?", (key_id,)).fetchone() is None:
            return 404, {"detail": "API key not found"}
        _drop_api_key_tokens(con, key_id)
        con.execute("DELETE FROM api_keys WHERE id = ?", (key_id,))
        con.commit()
        return 200, {"message": "API key deleted"}
    finally:
        con.close()


# -- Users --------------------------------------------------------------------

def users_list(slim: bool = False) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if slim:
            rows = con.execute("SELECT id, username FROM users ORDER BY username").fetchall()
            return 200, [{"id": int(r["id"]), "username": r["username"]} for r in rows]
        ids = [int(r["id"]) for r in con.execute("SELECT id FROM users ORDER BY created_at, id").fetchall()]
        users = [_load_user_by_id(con, uid) for uid in ids]
        return 200, [_user_to_response(u) for u in users if u is not None]
    finally:
        con.close()


def users_get(user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        return 200, _user_to_response(user)
    finally:
        con.close()


def _user_ids_from_groups(con: sqlite3.Connection, group_ids: list[int]) -> bool:
    return all(con.execute("SELECT 1 FROM groups WHERE id = ?", (gid,)).fetchone() is not None for gid in group_ids)


def _group_set_is_admin(con: sqlite3.Connection, group_ids: list[int]) -> bool:
    admin_id = _find_group_id_by_name(con, "Administrators")
    return admin_id is not None and admin_id in group_ids


def users_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    username = payload.get("username")
    if not isinstance(username, str) or len(username) > 150:
        return 422, {"detail": "Invalid request"}
    password = payload.get("password")
    password_present = password is not None
    if password_present and (not isinstance(password, str) or len(password) > 256):
        return 422, {"detail": "Invalid request"}
    email = payload.get("email")
    if email is not None and (not isinstance(email, str) or len(email) > 254):
        return 422, {"detail": "Invalid request"}
    role = payload.get("role", "user")
    if role is None:
        role = "user"
    if not isinstance(role, str):
        return 422, {"detail": "Invalid request"}
    group_ids_raw = payload.get("group_ids")
    group_ids_present = group_ids_raw is not None
    if group_ids_present and (not isinstance(group_ids_raw, list) or not all(_is_int(v) for v in group_ids_raw)):
        return 422, {"detail": "Invalid request"}
    group_ids = list(group_ids_raw) if group_ids_present else []

    if password_present:
        problem = _password_complexity_error(password)
        if problem:
            return 422, {"detail": problem}
    con = db_connect()
    try:
        if _setting_bool(con, "advanced_auth_enabled", False):
            return 400, {"detail": "Advanced authentication is not supported yet"}
        if not password_present or not password:
            return 400, {"detail": "Password is required when advanced authentication is disabled"}
        if role not in ("admin", "user"):
            return 400, {"detail": "Role must be 'admin' or 'user'"}
        if con.execute("SELECT 1 FROM users WHERE lower(username) = lower(?) LIMIT 1", (username,)).fetchone():
            return 400, {"detail": "Username already exists"}
        has_email = isinstance(email, str) and email != ""
        if has_email and con.execute("SELECT 1 FROM users WHERE email IS NOT NULL AND lower(email) = lower(?) LIMIT 1", (email,)).fetchone():
            return 400, {"detail": "Email already exists"}
        groups: list[int] = []
        if group_ids_present:
            if not _user_ids_from_groups(con, group_ids):
                return 400, {"detail": "One or more group IDs are invalid"}
            groups = list(dict.fromkeys(group_ids))
        elif role == "admin":
            admin_id = _find_group_id_by_name(con, "Administrators")
            if admin_id is not None:
                groups = [admin_id]
        final_role = "admin" if _group_set_is_admin(con, groups) else "user"
        cur = con.execute(
            "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, updated_at, "
            "password_changed_at) VALUES (?, ?, ?, ?, 'local', 1, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
            (username, email if has_email else None, password_hash_create(password), final_role),
        )
        new_id = int(cur.lastrowid)
        _replace_user_groups(con, new_id, groups)
        con.commit()
        user = _load_user_by_id(con, new_id)
        return 201, _user_to_response(user)
    finally:
        con.close()


def users_update(user_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    username = payload.get("username")
    username_present = username is not None
    if username_present and (not isinstance(username, str) or len(username) > 150):
        return 422, {"detail": "Invalid request"}
    password = payload.get("password")
    password_present = password is not None
    if password_present and (not isinstance(password, str) or len(password) > 256):
        return 422, {"detail": "Invalid request"}
    email = payload.get("email")
    email_present = email is not None
    if email_present and (not isinstance(email, str) or len(email) > 254):
        return 422, {"detail": "Invalid request"}
    role = payload.get("role")
    role_present = role is not None
    if role_present and not isinstance(role, str):
        return 422, {"detail": "Invalid request"}
    is_active = payload.get("is_active")
    is_active_present = is_active is not None
    if is_active_present and not isinstance(is_active, bool):
        return 422, {"detail": "Invalid request"}
    group_ids_raw = payload.get("group_ids")
    group_ids_present = group_ids_raw is not None
    if group_ids_present and (not isinstance(group_ids_raw, list) or not all(_is_int(v) for v in group_ids_raw)):
        return 422, {"detail": "Invalid request"}
    if password_present:
        problem = _password_complexity_error(password)
        if problem:
            return 422, {"detail": problem}

    con = db_connect()
    try:
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        if role_present and role not in ("admin", "user"):
            return 400, {"detail": "Role must be 'admin' or 'user'"}
        row = con.execute("SELECT email FROM users WHERE id = ?", (user_id,)).fetchone()
        has_email_now = row["email"] is not None
        current_email = row["email"] or ""

        have_new_groups = False
        new_groups: list[int] = []
        if group_ids_present:
            resolved = _resolve_group_ids(con, list(group_ids_raw))
            if resolved is None:
                return 400, {"detail": "One or more group IDs are invalid"}
            new_groups = resolved
            have_new_groups = True
        elif role_present:
            new_groups = [g["id"] for g in user["groups"] if g["name"] != "Administrators"]
            if role == "admin":
                admin_id = _find_group_id_by_name(con, "Administrators")
                if admin_id is not None:
                    new_groups.append(admin_id)
            have_new_groups = True

        stays_active = is_active if is_active_present else user["is_active"]
        stays_admin = _group_set_is_admin(con, new_groups) if have_new_groups else bool(user["is_admin"])
        if user["is_admin"] and user["is_active"] and not (stays_active and stays_admin):
            if not _other_active_admin(con, user_id):
                detail = "Cannot deactivate the last admin user" if not stays_active else "Cannot remove admin rights from the last admin user"
                return 400, {"detail": detail}

        new_username = user["username"]
        name_changed = False
        if username_present and username != user["username"]:
            if con.execute("SELECT 1 FROM users WHERE lower(username) = lower(?) AND id != ? LIMIT 1", (username, user_id)).fetchone():
                return 400, {"detail": "Username already exists"}
            _drop_pending_tokens(con, user["username"])
            new_username = username
            name_changed = True

        new_email = current_email
        email_final = has_email_now
        if email_present:
            if email == "":
                if has_email_now:
                    if _setting_bool(con, "advanced_auth_enabled", False):
                        return 400, {"detail": "Email is required when advanced authentication is enabled"}
                    email_final = False
            else:
                if con.execute("SELECT 1 FROM users WHERE email IS NOT NULL AND lower(email) = lower(?) AND id != ? LIMIT 1", (email, user_id)).fetchone():
                    return 400, {"detail": "Email already exists"}
                new_email = email
                email_final = True

        new_hash = user.get("password_hash")
        password_changed = False
        if password_present:
            if user["auth_source"] == "ldap":
                return 400, {"detail": "Cannot set password for LDAP users"}
            new_hash = password_hash_create(password)
            _drop_pending_tokens(con, user["username"])
            password_changed = True

        if is_active_present and user["is_active"] and not is_active:
            _drop_pending_tokens(con, user["username"])
            _drop_api_keys_tokens_for_owner(con, user_id)

        final_role = user["role"]
        if have_new_groups:
            final_role = "admin" if _group_set_is_admin(con, new_groups) else "user"
        con.execute(
            "UPDATE users SET username = ?, email = ?, password_hash = ?, role = ?, is_active = ?, updated_at = CURRENT_TIMESTAMP, "
            "password_changed_at = CASE WHEN ? THEN CURRENT_TIMESTAMP ELSE password_changed_at END WHERE id = ?",
            (new_username, new_email if email_final else None, new_hash, final_role,
             1 if (is_active if is_active_present else user["is_active"]) else 0,
             1 if (name_changed or password_changed) else 0, user_id),
        )
        if have_new_groups:
            _replace_user_groups(con, user_id, new_groups)
        con.commit()
        fresh = _load_user_by_id(con, user_id)
        return 200, _user_to_response(fresh)
    finally:
        con.close()


def users_delete(caller: dict, user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        if user["is_admin"] and not _other_admin_for_delete(con, user_id):
            return 400, {"detail": "Cannot delete the last admin user"}
        if caller and caller.get("has_user") and caller.get("user_id") == user_id:
            return 400, {"detail": "Cannot delete your own account"}
        key_ids = [int(r["id"]) for r in con.execute("SELECT id FROM api_keys WHERE user_id = ?", (user_id,)).fetchall()]
        for key_id in key_ids:
            _drop_api_key_tokens(con, key_id)
        con.execute("DELETE FROM api_keys WHERE user_id = ?", (user_id,))
        _drop_pending_tokens(con, user["username"])
        con.execute("DELETE FROM user_groups WHERE user_id = ?", (user_id,))
        con.execute("DELETE FROM users WHERE id = ?", (user_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def users_change_password(authorization: str | None, payload: object) -> tuple[int, object, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    token = _extract_bearer(authorization)
    if not token:
        return 401, {"detail": "Authentication required to change password"}, False
    if token.startswith("bb_"):
        return 401, {"detail": "Could not validate credentials"}, True
    claims = jwt_decode_verify(token)
    if claims is None or _now() >= claims["exp"]:
        return 401, {"detail": "Could not validate credentials"}, True
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1", (claims["jti"],)).fetchone():
            return 401, {"detail": "Could not validate credentials"}, True
        user = _load_user(con, "username", claims["sub"])
        if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
            return 401, {"detail": "Could not validate credentials"}, True
        if not isinstance(payload, dict):
            return 422, {"detail": "Invalid request"}, False
        current_password = payload.get("current_password")
        new_password = payload.get("new_password")
        if not isinstance(current_password, str) or not isinstance(new_password, str) or len(current_password) > 256 or len(new_password) > 256:
            return 422, {"detail": "Invalid request"}, False
        if len(new_password) < 8:
            return 422, {"detail": "String should have at least 8 characters"}, False
        problem = _password_complexity_error(new_password)
        if problem:
            return 422, {"detail": problem}, False
        if user["auth_source"] == "ldap":
            return 400, {"detail": "Cannot change password for LDAP users - passwords are managed by the LDAP server"}, False
        has_hash = con.execute("SELECT password_hash FROM users WHERE id = ?", (user["id"],)).fetchone()["password_hash"]
        if not has_hash:
            return 400, {"detail": "Account has no local password set"}, False
        bucket = user["username"].lower()
        if _rate_limited(con, bucket, "password_change", 5):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False
        if not password_hash_verify(current_password, has_hash):
            _record_rate_limit(con, bucket, "password_change")
            return 400, {"detail": "Current password is incorrect"}, False
        con.execute(
            "UPDATE users SET password_hash = ?, password_changed_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (password_hash_create(new_password), user["id"]),
        )
        _drop_pending_tokens(con, user["username"])
        con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = 'password_change'", (bucket,))
        con.execute(
            "INSERT OR IGNORE INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
            "VALUES (?, 'revoked_jti', ?, ?, CURRENT_TIMESTAMP)",
            (claims["jti"], user["username"], _utc_from_epoch(claims["exp"])),
        )
        con.commit()
        return 200, {"message": "Password changed successfully"}, False
    finally:
        con.close()


# -- Groups -------------------------------------------------------------------

def _load_group(con: sqlite3.Connection, group_id: int) -> dict | None:
    row = con.execute(
        "SELECT id, name, description, permissions, is_system, restrict_printers, restrict_filaments, "
        "filament_rule_mode, filament_rules, created_at, updated_at FROM groups WHERE id = ? LIMIT 1",
        (group_id,),
    ).fetchone()
    if row is None:
        return None
    permissions: list[str] = []
    if row["permissions"]:
        try:
            parsed = json.loads(row["permissions"])
            if isinstance(parsed, list):
                permissions = [p for p in parsed if isinstance(p, str)]
        except json.JSONDecodeError:
            permissions = []
    rules: list = []
    if row["filament_rules"]:
        try:
            parsed_rules = json.loads(row["filament_rules"])
            if isinstance(parsed_rules, list):
                rules = parsed_rules
        except json.JSONDecodeError:
            rules = []
    printers = [int(r[0]) for r in con.execute("SELECT printer_id FROM group_printers WHERE group_id = ? ORDER BY printer_id", (group_id,)).fetchall()]
    locations = [r[0] for r in con.execute("SELECT location FROM group_locations WHERE group_id = ? ORDER BY location", (group_id,)).fetchall()]
    user_count = int(con.execute("SELECT count(*) FROM user_groups WHERE group_id = ?", (group_id,)).fetchone()[0])
    return {
        "id": int(row["id"]),
        "name": row["name"],
        "description": row["description"],
        "permissions": permissions,
        "is_system": bool(row["is_system"]),
        "restrict_printers": bool(row["restrict_printers"]),
        "restrict_filaments": bool(row["restrict_filaments"]),
        "filament_rule_mode": row["filament_rule_mode"] or "block",
        "filament_rules": rules,
        "created_at": row["created_at"],
        "updated_at": row["updated_at"],
        "printer_ids": printers,
        "locations": locations,
        "user_count": user_count,
    }


def _group_to_response(con: sqlite3.Connection, group: dict, include_users: bool = False) -> dict:
    out: dict[str, object] = {
        "id": group["id"],
        "name": group["name"],
        "description": group["description"],
        "permissions": group["permissions"],
        "is_system": group["is_system"],
        "restrict_printers": group["restrict_printers"],
        "printer_ids": group["printer_ids"],
        "locations": group["locations"],
        "restrict_filaments": group["restrict_filaments"],
        "filament_rule_mode": group["filament_rule_mode"],
        "filament_rules": group["filament_rules"],
        "user_count": group["user_count"],
        "created_at": _iso(group["created_at"]),
        "updated_at": _iso(group["updated_at"]),
    }
    if include_users:
        out["users"] = [
            {"id": int(r["id"]), "username": r["username"], "is_active": bool(r["is_active"])}
            for r in con.execute(
                "SELECT u.id, u.username, u.is_active FROM users u JOIN user_groups ug ON ug.user_id = u.id "
                "WHERE ug.group_id = ? ORDER BY u.username",
                (group["id"],),
            ).fetchall()
        ]
    return out


def _clean_filament_rules(rules: object) -> list[dict] | None:
    if rules is None:
        return []
    if not isinstance(rules, list):
        return None
    cleaned: list[dict] = []
    seen: set[tuple[str, str]] = set()
    for item in rules:
        if not isinstance(item, dict):
            return None
        match, value = item.get("match"), item.get("value")
        if match not in ("material", "filament_id") or not isinstance(value, str):
            return None
        value = value.strip()
        if not value or len(value) > 64:
            return None
        if (match, value) in seen:
            continue
        seen.add((match, value))
        cleaned.append({"match": match, "value": value})
    return cleaned


def _clean_locations(locations: list[str]) -> list[str] | None:
    cleaned: set[str] = set()
    for raw in locations:
        loc = raw.strip()
        if not loc:
            continue
        if len(loc) > 100:
            return None
        cleaned.add(loc)
    return sorted(cleaned)


def _replace_group_locations(con: sqlite3.Connection, group_id: int, locations: list[str]) -> None:
    con.execute("DELETE FROM group_locations WHERE group_id = ?", (group_id,))
    for loc in locations:
        con.execute("INSERT OR IGNORE INTO group_locations (group_id, location) VALUES (?, ?)", (group_id, loc))


def groups_permissions() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    catalog = permissions_catalog()
    return 200, {"categories": catalog["categories"], "all_permissions": catalog["all_permissions"]}


def groups_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        ids = [int(r["id"]) for r in con.execute("SELECT id FROM groups ORDER BY name").fetchall()]
        out = []
        for gid in ids:
            group = _load_group(con, gid)
            if group is not None:
                out.append(_group_to_response(con, group))
        return 200, out
    finally:
        con.close()


def groups_get(group_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        return 200, _group_to_response(con, group, include_users=True)
    finally:
        con.close()


def groups_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str) or not name or len(name) > 100:
        return 422, {"detail": "Invalid request"}
    description = payload.get("description")
    if description is not None and (not isinstance(description, str) or len(description) > 500):
        return 422, {"detail": "Invalid request"}
    permissions_raw = payload.get("permissions")
    permissions: list[str] = []
    if permissions_raw is not None:
        if not isinstance(permissions_raw, list) or not all(isinstance(p, str) for p in permissions_raw):
            return 422, {"detail": "Invalid request"}
        permissions = list(permissions_raw)
        invalid = [p for p in permissions if not permission_is_valid(p)]
        if invalid:
            return 400, {"detail": "Invalid permissions: " + ", ".join(invalid)}
    restrict_printers = payload.get("restrict_printers", False)
    restrict_filaments = payload.get("restrict_filaments", False)
    if restrict_printers is None:
        restrict_printers = False
    if restrict_filaments is None:
        restrict_filaments = False
    if not isinstance(restrict_printers, bool) or not isinstance(restrict_filaments, bool):
        return 422, {"detail": "Invalid request"}
    printer_ids_raw = payload.get("printer_ids")
    if printer_ids_raw is not None and (not isinstance(printer_ids_raw, list) or not all(_is_int(v) for v in printer_ids_raw)):
        return 422, {"detail": "Invalid request"}
    locations_raw = payload.get("locations")
    if locations_raw is not None and (not isinstance(locations_raw, list) or not all(isinstance(v, str) for v in locations_raw)):
        return 422, {"detail": "Invalid request"}
    mode = payload.get("filament_rule_mode", "block")
    if mode is None:
        mode = "block"
    if mode not in ("allow", "block"):
        return 422, {"detail": "Invalid request"}
    rules = _clean_filament_rules(payload.get("filament_rules"))
    if rules is None:
        return 422, {"detail": "Invalid request"}
    if restrict_printers and name == "Administrators":
        return 400, {"detail": "Administrators always see every printer"}
    if restrict_filaments and name == "Administrators":
        return 400, {"detail": "Administrators can always use every filament"}
    printer_ids = list(printer_ids_raw) if printer_ids_raw is not None else []
    if printer_ids:
        return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in printer_ids)}
    clean_locs = _clean_locations(locations_raw) if locations_raw is not None else []
    if clean_locs is None:
        return 400, {"detail": "Location names are at most 100 characters"}

    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM groups WHERE name = ? LIMIT 1", (name,)).fetchone():
            return 400, {"detail": "Group name already exists"}
        cur = con.execute(
            "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, restrict_filaments, "
            "filament_rule_mode, filament_rules, created_at, updated_at) VALUES (?, ?, ?, 0, ?, ?, ?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
            (name, description, json.dumps(permissions, separators=(",", ":")), 1 if restrict_printers else 0,
             1 if restrict_filaments else 0, mode, json.dumps(rules, separators=(",", ":"))),
        )
        new_id = int(cur.lastrowid)
        if clean_locs:
            _replace_group_locations(con, new_id, clean_locs)
        con.commit()
        group = _load_group(con, new_id)
        return 201, _group_to_response(con, group)
    finally:
        con.close()


def groups_update(group_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        name = group["name"]
        if payload.get("name") is not None:
            raw_name = payload["name"]
            if not isinstance(raw_name, str) or not raw_name or len(raw_name) > 100:
                return 422, {"detail": "Invalid request"}
            if raw_name != group["name"]:
                if group["is_system"]:
                    return 400, {"detail": "Cannot rename system groups"}
                if con.execute("SELECT 1 FROM groups WHERE name = ? AND id != ? LIMIT 1", (raw_name, group_id)).fetchone():
                    return 400, {"detail": "Group name already exists"}
                name = raw_name
        description = group["description"]
        if payload.get("description") is not None:
            if not isinstance(payload["description"], str) or len(payload["description"]) > 500:
                return 422, {"detail": "Invalid request"}
            description = payload["description"]
        permissions = list(group["permissions"])
        if payload.get("permissions") is not None:
            if group["is_system"]:
                return 400, {"detail": "Cannot modify permissions of system groups"}
            raw_perms = payload["permissions"]
            if not isinstance(raw_perms, list) or not all(isinstance(p, str) for p in raw_perms):
                return 422, {"detail": "Invalid request"}
            invalid = [p for p in raw_perms if not permission_is_valid(p)]
            if invalid:
                return 400, {"detail": "Invalid permissions: " + ", ".join(invalid)}
            permissions = list(raw_perms)
        restrict_printers = group["restrict_printers"]
        restrict_filaments = group["restrict_filaments"]
        if payload.get("restrict_printers") is not None:
            if not isinstance(payload["restrict_printers"], bool):
                return 422, {"detail": "Invalid request"}
            want = payload["restrict_printers"]
            if want and name == "Administrators" and not restrict_printers:
                return 400, {"detail": "Administrators always see every printer"}
            restrict_printers = want
        if payload.get("restrict_filaments") is not None:
            if not isinstance(payload["restrict_filaments"], bool):
                return 422, {"detail": "Invalid request"}
            want = payload["restrict_filaments"]
            if want and name == "Administrators" and not group["restrict_filaments"]:
                return 400, {"detail": "Administrators can always use every filament"}
            restrict_filaments = want
        if payload.get("printer_ids") is not None:
            raw_ids = payload["printer_ids"]
            if not isinstance(raw_ids, list) or not all(_is_int(v) for v in raw_ids):
                return 422, {"detail": "Invalid request"}
            if raw_ids:
                return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in raw_ids)}
        locations_update = None
        if payload.get("locations") is not None:
            raw_locs = payload["locations"]
            if not isinstance(raw_locs, list) or not all(isinstance(v, str) for v in raw_locs):
                return 422, {"detail": "Invalid request"}
            clean_locs = _clean_locations(raw_locs)
            if clean_locs is None:
                return 400, {"detail": "Location names are at most 100 characters"}
            locations_update = clean_locs
        mode = group["filament_rule_mode"]
        if payload.get("filament_rule_mode") is not None:
            if payload["filament_rule_mode"] not in ("allow", "block"):
                return 422, {"detail": "Invalid request"}
            mode = payload["filament_rule_mode"]
        rules = group["filament_rules"]
        if payload.get("filament_rules") is not None:
            cleaned_rules = _clean_filament_rules(payload["filament_rules"])
            if cleaned_rules is None:
                return 422, {"detail": "Invalid request"}
            rules = cleaned_rules

        con.execute(
            "UPDATE groups SET name = ?, description = ?, permissions = ?, restrict_printers = ?, restrict_filaments = ?, "
            "filament_rule_mode = ?, filament_rules = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (name, description, json.dumps(permissions, separators=(",", ":")), 1 if restrict_printers else 0,
             1 if restrict_filaments else 0, mode, json.dumps(rules, separators=(",", ":")), group_id),
        )
        if locations_update is not None:
            _replace_group_locations(con, group_id, locations_update)
        con.commit()
        fresh = _load_group(con, group_id)
        return 200, _group_to_response(con, fresh)
    finally:
        con.close()


def groups_delete(group_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        if group["is_system"]:
            return 400, {"detail": "Cannot delete system groups"}
        con.execute("DELETE FROM group_printers WHERE group_id = ?", (group_id,))
        con.execute("DELETE FROM group_locations WHERE group_id = ?", (group_id,))
        con.execute("DELETE FROM user_groups WHERE group_id = ?", (group_id,))
        con.execute("DELETE FROM groups WHERE id = ?", (group_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def groups_add_user(group_id: int, user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        if _load_user_by_id(con, user_id) is None:
            return 404, {"detail": "User not found"}
        if _is_group_member(con, group_id, user_id):
            return 400, {"detail": "User is already in this group"}
        con.execute("INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?, ?)", (user_id, group_id))
        if group["name"] == "Administrators":
            con.execute("UPDATE users SET role = 'admin', updated_at = CURRENT_TIMESTAMP WHERE id = ?", (user_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def groups_remove_user(group_id: int, user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        if not _is_group_member(con, group_id, user_id):
            return 400, {"detail": "User is not in this group"}
        if group["name"] == "Administrators" and user["is_active"] and not _other_active_admin(con, user_id):
            return 400, {"detail": "Cannot remove admin rights from the last admin user"}
        con.execute("DELETE FROM user_groups WHERE user_id = ? AND group_id = ?", (user_id, group_id))
        if group["name"] == "Administrators":
            con.execute("UPDATE users SET role = 'user', updated_at = CURRENT_TIMESTAMP WHERE id = ?", (user_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


# -- Permission gate (mirrors upstream RequirePermissionIfAuthEnabled etc.) ----

def _auth_failure(code: int, detail: str, www: bool = False) -> dict:
    return {"allowed": False, "caller": None, "status": code, "detail": detail, "www": www}


def _api_key_permission_failure(key: dict, owner: dict | None, perm: str) -> str:
    flags = permissions_catalog()["api_key_scopes"].get(perm)
    if not flags:
        return "API keys cannot be used for administrative operations"
    missing = [flag for flag in flags if not bool(key.get(flag))]
    if missing:
        return "API key does not have " + " and ".join(f"'{flag}'" for flag in missing) + " permission"
    if owner is not None and not _has_permission(owner, perm):
        return f"API key owner does not have '{perm}' permission"
    return ""


def authorize(authorization: str | None, x_api_key: str | None, permissions: tuple[str, ...] = (),
              require_any: bool = False, require_admin: bool = False) -> dict:
    caller = {
        "auth_enabled": False, "via_api_key": False, "via_jwt": False, "has_user": False,
        "user_id": 0, "username": "", "is_admin": False,
    }
    if not STATE.get("sd_mounted"):
        return _auth_failure(503, STORAGE_NOT_READY)
    con = db_connect()
    try:
        auth_enabled = _is_auth_enabled(con)
        caller["auth_enabled"] = auth_enabled
        if not auth_enabled:
            return {"allowed": True, "caller": caller, "status": 200, "detail": "", "www": False}

        key: dict | None = None
        owner: dict | None = None
        via_key = False
        if x_api_key:
            ks, key, owner = api_key_authenticate(x_api_key)
            if ks == "ok":
                via_key = True
            elif ks == "owner_inactive":
                return _auth_failure(403, "API key owner is deactivated or no longer exists")
        user: dict | None = None
        if not via_key:
            token = _extract_bearer(authorization)
            if not token:
                return _auth_failure(401, "Authentication required", True)
            if token.startswith("bb_"):
                ks, key, owner = api_key_authenticate(token)
                if ks == "ok":
                    via_key = True
                elif ks == "owner_inactive":
                    return _auth_failure(403, "API key owner is deactivated or no longer exists")
                else:
                    return _auth_failure(401, "Invalid API key", True)
            else:
                claims = jwt_decode_verify(token)
                if claims is None or _now() >= claims["exp"]:
                    return _auth_failure(401, "Could not validate credentials", True)
                if con.execute("SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1", (claims["jti"],)).fetchone():
                    return _auth_failure(401, "Could not validate credentials", True)
                user = _load_user(con, "username", claims["sub"])
                if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
                    return _auth_failure(401, "Could not validate credentials", True)

        allowed = {"allowed": True, "caller": caller, "status": 200, "detail": "", "www": False}
        if via_key:
            assert key is not None
            caller["via_api_key"] = True
            if owner is not None:
                caller.update(has_user=True, user_id=owner["id"], username=owner["username"], is_admin=False)
            else:
                caller.update(username=f"api-key:{key['key_prefix']}", is_admin=False)
            if require_admin:
                return _auth_failure(403, "Admin operations require a user role; API keys cannot be admins")
            if permissions:
                last_failure = "API keys cannot be used for unspecified permissions"
                for perm in permissions:
                    failure = _api_key_permission_failure(key, owner, perm)
                    if not failure:
                        if require_any:
                            return allowed
                        continue
                    if not require_any:
                        return _auth_failure(403, failure)
                    last_failure = failure
                if require_any:
                    return _auth_failure(403, last_failure)
            return allowed

        assert user is not None
        caller.update(via_jwt=True, has_user=True, user_id=user["id"], username=user["username"], is_admin=bool(user["is_admin"]))
        if require_admin and not caller["is_admin"]:
            return _auth_failure(403, "Requires admin role")
        if permissions:
            if require_any:
                if any(_has_permission(user, perm) for perm in permissions):
                    return allowed
            elif all(_has_permission(user, perm) for perm in permissions):
                return allowed
            return _auth_failure(403, "Missing required permissions: " + ", ".join(permissions))
        return allowed
    finally:
        con.close()


# ---- settings subset (mirrors components/bam_storage/bam_storage.cpp) ------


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
    if not STATE.get("sd_mounted") or not db_path().exists():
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

    def _json(self, code: int, obj: object, www_auth: bool = False) -> None:
        if www_auth:
            # Header must be sent before end_headers(); replicate _send here.
            body = (json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("WWW-Authenticate", "Bearer")
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)
            return
        self._send(
            code,
            "application/json; charset=utf-8",
            (json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"),
        )

    def _error(self, code: int, detail: str) -> None:
        self._json(code, {"detail": detail})

    def _result(self, code: int, body: object, www: bool = False) -> None:
        """Sends an endpoint result; 204 is sent without a body."""
        if code == 204:
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            return
        self._json(code, body, www)

    def _authorize(self, permissions: tuple[str, ...] = (), require_any: bool = False,
                   require_admin: bool = False) -> dict:
        return authorize(self.headers.get("Authorization"), self.headers.get("X-API-Key"),
                         permissions, require_any=require_any, require_admin=require_admin)

    def _send_gate_failure(self, res: dict) -> None:
        self._result(res["status"], {"detail": res["detail"]}, res["www"])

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

    def _auth_endpoint(self, path: str) -> bool:
        if not path.startswith("/api/v1/auth/"):
            return False
        if path == "/api/v1/auth/status" and self.command in ("GET", "HEAD"):
            self._json(200, auth_status())
            return True
        if path == "/api/v1/auth/me" and self.command in ("GET", "HEAD"):
            status, body, www = auth_me(self.headers.get("Authorization"), self.headers.get("X-API-Key"))
            self._json(status, body, www)
            return True
        if self.command == "POST":
            if path == "/api/v1/auth/logout":
                status, body = auth_logout(self.headers.get("Authorization"))
                self._json(status, body)
                return True
            if path == "/api/v1/auth/disable":
                status, body, www = auth_disable(self.headers.get("Authorization"))
                self._json(status, body, www)
                return True
            if path in ("/api/v1/auth/setup", "/api/v1/auth/login"):
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                if path == "/api/v1/auth/setup":
                    status, body = auth_setup(payload)
                    self._json(status, body)
                else:
                    status, body, www = auth_login(payload, self.client_address[0])
                    self._json(status, body, www)
                return True
        self._error(404, "Not Found")
        return True

    def _route_api_keys(self, method: str, rest: list[str]) -> None:
        if not rest:
            if method == "GET":
                res = self._authorize(("api_keys:read",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                return self._result(*api_keys_list())
            if method == "POST":
                res = self._authorize(("api_keys:create",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*api_keys_create(res["caller"], payload))
            return self._error(405, "Method Not Allowed")
        if len(rest) != 1 or not rest[0].isdigit():
            return self._error(404, "Not Found")
        key_id = int(rest[0])
        spec = {"GET": ("api_keys:read",), "PATCH": ("api_keys:update",), "DELETE": ("api_keys:delete",)}.get(method)
        if spec is None:
            return self._error(405, "Method Not Allowed")
        res = self._authorize(spec)
        if not res["allowed"]:
            return self._send_gate_failure(res)
        if method == "GET":
            return self._result(*api_keys_get(key_id))
        if method == "PATCH":
            payload, err = self._read_json()
            if err:
                return self._error(400, err)
            return self._result(*api_keys_update(key_id, payload))
        return self._result(*api_keys_delete(key_id))

    def _route_users(self, method: str, rest: list[str]) -> None:
        if not rest:
            if method == "GET":
                res = self._authorize(("users:read",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                return self._result(*users_list(False))
            if method == "POST":
                res = self._authorize(("users:create",), require_admin=True)
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*users_create(payload))
            return self._error(405, "Method Not Allowed")
        if rest == ["slim"] and method == "GET":
            res = self._authorize(("users:read_slim", "users:read"), require_any=True)
            if not res["allowed"]:
                return self._send_gate_failure(res)
            return self._result(*users_list(True))
        if rest == ["me", "change-password"] and method == "POST":
            payload, err = self._read_json()
            if err:
                return self._error(400, err)
            return self._result(*users_change_password(self.headers.get("Authorization"), payload))
        if len(rest) != 1 or not rest[0].isdigit():
            return self._error(404, "Not Found")
        user_id = int(rest[0])
        spec = {
            "GET": (("users:read",), False),
            "PATCH": (("users:update",), True),
            "DELETE": (("users:delete",), True),
        }.get(method)
        if spec is None:
            return self._error(405, "Method Not Allowed")
        res = self._authorize(spec[0], require_admin=spec[1])
        if not res["allowed"]:
            return self._send_gate_failure(res)
        if method == "GET":
            return self._result(*users_get(user_id))
        if method == "PATCH":
            payload, err = self._read_json()
            if err:
                return self._error(400, err)
            return self._result(*users_update(user_id, payload))
        return self._result(*users_delete(res["caller"], user_id))

    def _route_groups(self, method: str, rest: list[str]) -> None:
        if rest == ["permissions"] and method == "GET":
            res = self._authorize(("groups:read",))
            if not res["allowed"]:
                return self._send_gate_failure(res)
            return self._result(*groups_permissions())
        if not rest:
            if method == "GET":
                res = self._authorize(("groups:read",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                return self._result(*groups_list())
            if method == "POST":
                res = self._authorize(("groups:create",), require_admin=True)
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*groups_create(payload))
            return self._error(405, "Method Not Allowed")
        if len(rest) == 1 and rest[0].isdigit():
            group_id = int(rest[0])
            spec = {
                "GET": (("groups:read",), False),
                "PATCH": (("groups:update",), True),
                "DELETE": (("groups:delete",), True),
            }.get(method)
            if spec is None:
                return self._error(405, "Method Not Allowed")
            res = self._authorize(spec[0], require_admin=spec[1])
            if not res["allowed"]:
                return self._send_gate_failure(res)
            if method == "GET":
                return self._result(*groups_get(group_id))
            if method == "PATCH":
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*groups_update(group_id, payload))
            return self._result(*groups_delete(group_id))
        if len(rest) == 3 and rest[1] == "users" and rest[0].isdigit() and rest[2].isdigit():
            if method not in ("POST", "DELETE"):
                return self._error(405, "Method Not Allowed")
            res = self._authorize(("groups:update",), require_admin=True)
            if not res["allowed"]:
                return self._send_gate_failure(res)
            if method == "POST":
                return self._result(*groups_add_user(int(rest[0]), int(rest[2])))
            return self._result(*groups_remove_user(int(rest[0]), int(rest[2])))
        return self._error(404, "Not Found")

    def _admin_request(self, path: str, method: str) -> bool:
        prefixes = ("/api/v1/api-keys", "/api/v1/users", "/api/v1/groups")
        if not any(path == prefix or path.startswith(prefix + "/") for prefix in prefixes):
            return False
        segs = [s for s in path.split("/") if s]
        resource = segs[2] if len(segs) > 2 else ""
        rest = segs[3:]
        if resource == "api-keys":
            self._route_api_keys(method, rest)
        elif resource == "users":
            self._route_users(method, rest)
        elif resource == "groups":
            self._route_groups(method, rest)
        return True

    def do_HEAD(self) -> None:  # noqa: N802
        self.do_GET()

    def do_GET(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if path == "/api/health":
            self._json(200, health_payload())
            return
        if path in ("/api/v1/settings", "/api/v1/settings/"):
            res = self._authorize(("settings:read",))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return
            self._json(200, get_settings())
            return
        if self._auth_endpoint(path):
            return
        if self._admin_request(path, "GET"):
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

    def _handle_settings_update(self, method: str) -> None:
        path = urlparse(self.path).path
        if path in ("/api/v1/settings", "/api/v1/settings/"):
            res = self._authorize(("settings:update",))
            if not res["allowed"]:
                self._send_gate_failure(res)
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
            return
        if self._admin_request(path, method):
            return
        self._error(404, "Not Found")

    def do_PUT(self) -> None:  # noqa: N802
        self._handle_settings_update("PUT")

    def do_PATCH(self) -> None:  # noqa: N802
        self._handle_settings_update("PATCH")

    def do_DELETE(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if self._admin_request(path, "DELETE"):
            return
        self._error(404, "Not Found")

    def do_POST(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if self._auth_endpoint(path):
            return
        if self._admin_request(path, "POST"):
            return
        self._error(404, "Not Found")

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
    STATE.clear()
    STATE.update(
        started=time.time(),
        sd_mounted=not args.no_sd,
        ip=args.ip,
        db_path=(SIM_DATA / "bambuddy.db"),
    )
    STATE["default_groups"] = default_groups()
    if not args.no_sd:
        init_db()
        _load_or_create_jwt_secret()

    httpd = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"BambuTagger-BamBuddy-P4 simulation (Phase 1c) listening on http://{args.host}:{args.port}")
    print("  GET  /api/health                      -> simulated P4 health JSON (incl. database)")
    print("  GET/PUT/PATCH /api/v1/settings        -> SQLite-backed settings subset (.sim/bambuddy.db)")
    print("  GET  /api/v1/auth/status              -> auth state (setup_completed/auth_enabled)")
    print("  POST /api/v1/auth/setup|login|logout|disable, GET /api/v1/auth/me")
    print("  /api/v1/api-keys, /api/v1/users, /api/v1/groups -> Phase-1c admin APIs (permission-gated)")
    print("  GET  /                                -> Phase-1c web UI preview")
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
