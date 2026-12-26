# Web-UI simulation on the host

The Phase-1c firmware exposes `GET /api/health`, `GET/PUT/PATCH /api/v1/settings`, the auth
core (`/api/v1/auth/status|setup|login|me|logout|disable`) and the permission-gated admin API
(`/api/v1/api-keys`, `/api/v1/users`, `/api/v1/groups`) plus static SPA hosting on port 8000.
To try the HTTP/Web-UI access without a flashed ESP32-P4-NANO-WIFI6-DB, a host simulator is
included in `tools/`.

## Start

```powershell
python tools/simulate_p4.py
# -> http://127.0.0.1:8080            fresh install (requires_setup: true)
# -> http://127.0.0.1:8080/?demo=1    auto-login preview with admin / Admin123! (after setup)
```

Options:

| Option | Default | Meaning |
| --- | --- | --- |
| `--host` | `127.0.0.1` | Bind address (use `0.0.0.0` to reach it from the LAN) |
| `--port` | `8080` | HTTP port (the real firmware uses 8000) |
| `--ip` | `192.168.88.220` | Simulated Ethernet IPv4 reported by `/api/health` |
| `--no-sd` | off | Simulate an unmounted/missing microSD card (safe-mode display, auth/admin routes answer 503) |
| `--reset-sim-db` | off | Delete `.sim/bambuddy.db` before start (fresh install, `requires_setup: true`) |

The simulator uses only the Python standard library (`http.server`, `sqlite3`, `hashlib`,
`hmac`); no packages to install. It mirrors the firmware contract:

- `GET /api/health` — same JSON schema as `main/http_api.cpp` (`status`, `service`, `board`,
  `firmware_version`, `upstream_target`, `storage`, `database` incl. schema v3 / 10 tables,
  `network`, `uptime_ms`)
- `GET/PUT/PATCH /api/v1/settings` — SQLite-backed settings subset, **permission-gated when
  auth is enabled** (`settings:read` / `settings:update`, same as firmware). Without an SD
  card or auth storage the gated endpoints answer 503 like the firmware.
- `GET /api/v1/auth/status`, `POST /api/v1/auth/setup|login|logout|disable`,
  `GET /api/v1/auth/me` — same contract/status codes as `components/bam_auth` (details:
  [AUTH.md](AUTH.md)): passlib-compatible `$pbkdf2-sha256$29000$...` hashes, HS256 JWTs
  (`sub/exp/jti/iat`, `jti` revocation), login rate limits, `WWW-Authenticate: Bearer`, API
  keys accepted on `/me` (`X-API-Key` / `Bearer bb_...`).
- `GET/POST /api/v1/api-keys`, `GET/PATCH/DELETE /api/v1/api-keys/{id}` — API-key CRUD
  (`can_*` flags, `expires_at`, prefix + passlib hash, full `bb_...` key returned once).
- `GET/POST /api/v1/users`, `GET /api/v1/users/slim`, `GET/PATCH/DELETE /api/v1/users/{id}`,
  `POST /api/v1/users/me/change-password` — user CRUD, role follows Administrators
  membership, last-admin guards, own password change with rate limit + presented-token
  revocation.
- `GET /api/v1/groups/permissions`, `GET/POST /api/v1/groups`,
  `GET/PATCH/DELETE /api/v1/groups/{id}`, `POST/DELETE /api/v1/groups/{id}/users/{user_id}` —
  group CRUD, membership, system-group protections, locations + filament rules.
- `GET /` — Phase-1c Web-UI preview (`tools/sim_web/index.html`) with the BambuTagger logo from
  `Logo/`, live `/api/health` and `/api/v1/auth/status` data, SQLite status, SD layout preview,
  raw API response, the login form and (after login or with `?demo=1`) the admin card listing
  users, groups and API keys with an "API-Key erstellen" button.

The simulator DB (`.sim/bambuddy.db`) uses the same schema v3 as the firmware (10 tables) and
the seeded system groups from `components/bam_auth/default_groups.json`; the permission
catalog and API-key scope map come from `components/bam_auth/permissions.json`. The JWT secret
is persisted in `.sim/.jwt_secret`. Everything under `.sim/` is git-ignored.

## Example API checks

```powershell
# First-run auth setup (only while auth is disabled) + login
Invoke-RestMethod http://127.0.0.1:8080/api/v1/auth/setup -Method Post -ContentType 'application/json' `
  -Body '{"auth_enabled":true,"admin_username":"admin","admin_password":"Admin123!"}'
$login = Invoke-RestMethod http://127.0.0.1:8080/api/v1/auth/login -Method Post `
  -ContentType 'application/json' -Body '{"username":"admin","password":"Admin123!"}'
$h = @{ Authorization = "Bearer $($login.access_token)" }

# Settings now require the JWT (401 without it); create an API key and a user/group
Invoke-RestMethod http://127.0.0.1:8080/api/v1/settings -Headers $h
$key = Invoke-RestMethod http://127.0.0.1:8080/api/v1/api-keys -Method Post -Headers $h `
  -ContentType 'application/json' -Body '{"name":"SpoolBuddy Kiosk","can_read_status":true,"can_queue":true}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/auth/me -Headers @{ 'X-API-Key' = $key.key }
Invoke-RestMethod http://127.0.0.1:8080/api/v1/settings -Headers @{ 'X-API-Key' = $key.key }   # allowed (can_read_status)
# PATCH /api/v1/settings with that key -> 403 "API keys cannot be used for administrative operations"
Invoke-RestMethod http://127.0.0.1:8080/api/v1/users -Method Post -Headers $h `
  -ContentType 'application/json' -Body '{"username":"lisa","password":"Lisapass1!","email":"lisa@example.com"}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/groups -Headers $h
Invoke-RestMethod http://127.0.0.1:8080/api/v1/groups/permissions -Headers $h
```

The host simulator and the firmware share the same SQLite schema, permission/catalog files and
crypto formats, so the Python tests pin the shared contract:

- `tests/test_simulator_auth.py` — PBKDF2 passlib compatibility (reference hash from passlib
  1.7.4), JWT, setup/login/me/logout/disable, rate limits, reboot persistence, `--no-sd`
- `tests/test_simulator_admin.py` — permission gate, API-key lifecycle/scopes/`/me`, user CRUD,
  password change + revocation, last-admin protection, group CRUD/membership, schema v3
- `tests/test_import_upstream.py` — upstream import/report/inventory tooling

## What is simulated vs. real

| Simulated | Real implementation |
| --- | --- |
| `/api/health`, `/api/v1/settings`, `/api/v1/auth/*`, `/api/v1/api-keys\|users\|groups` | `main/http_api.cpp` + `components/bam_storage` + `components/bam_auth` on ESP32-P4 |
| Host SQLite file `.sim/bambuddy.db` (Python `sqlite3`, schema v3) | SQLite 3.54.1 on microSD via `esp_sqlite3` (`/sdcard/bambuddy/bambuddy.db`) |
| `.sim/.jwt_secret`, real wall clock | `/sdcard/bambuddy/.jwt_secret`, persisted clock floor + SNTP on the board |
| Python PBKDF2/HMAC (`hashlib`/`hmac`) | mbedTLS PBKDF2/HMAC with ESP32-P4 SHA acceleration |
| Phase-1c preview page (`?demo=1` fills in the demo admin) | Later: upstream React SPA built with `npm run build` and served from `/sdcard/bambuddy/static` |
| SD layout list (demo data) | Data directories created on microSD at boot |
| No printers table | `printer_ids` lists are rejected (no printers yet); filament/printer scopes are stored only |

The simulator intentionally does **not** fake the full Bambuddy REST API; it verifies the access
path, health contract, storage/auth/admin APIs and network presentation while the native port
grows. 2FA, forgot/reset password, SMTP, LDAP/OIDC and ws/media tokens are not implemented yet
(see [AUTH.md](AUTH.md)).

## Screenshots

The images in `docs/screenshots/` were captured from this simulator (headless Chrome,
1280 px viewport, `?demo=1` auto-login):

- `simulation-overview.png` — dashboard viewport (board, storage, network, auth card) — 1280×1010
- `simulation-full.png` — full page including the admin card (users/groups/API keys), API
  response, SD layout and roadmap — 1280×2140

Regenerate after UI changes:

```powershell
# with the simulator running on 127.0.0.1:8080; demo state used for the screenshots:
#   --reset-sim-db; POST /auth/setup admin/Admin123!; create user "lisa", group "Lab Team",
#   API keys "SpoolBuddy Kiosk" + "Drucker-Watcher 2" (the kiosk key is used once for /me)
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,1010 `
  --virtual-time-budget=6000 --screenshot=docs/screenshots/simulation-overview.png 'http://127.0.0.1:8080/?demo=1'
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,2140 `
  --virtual-time-budget=6000 --screenshot=docs/screenshots/simulation-full.png 'http://127.0.0.1:8080/?demo=1'
```
