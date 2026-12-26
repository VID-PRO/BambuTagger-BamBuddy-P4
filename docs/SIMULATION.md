# Web-UI simulation on the host

The Phase-1d/2a firmware exposes `GET /api/health`, `GET/PUT/PATCH /api/v1/settings`, the auth
core (`/api/v1/auth/status|setup|login|me|logout|disable`), TOTP 2FA
(`/api/v1/auth/2fa/status|totp/setup|totp/enable|totp/disable|totp/regenerate-backup-codes|verify`),
the permission-gated admin API (`/api/v1/api-keys`, `/api/v1/users`, `/api/v1/groups`), the
Phase-2a domain API (`/api/v1/printers`, `/api/v1/inventory/locations`,
`/api/v1/inventory/spools`) and static SPA hosting on port 8000. To try the HTTP/Web-UI access
without a flashed ESP32-P4-NANO-WIFI6-DB, a host simulator is included in `tools/`.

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
| `--no-sd` | off | Simulate an unmounted/missing microSD card (safe-mode display, API routes answer 503) |
| `--reset-sim-db` | off | Delete `.sim/bambuddy.db` before start (fresh install, `requires_setup: true`) |

The simulator uses only the Python standard library (`http.server`, `sqlite3`, `hashlib`,
`hmac`, `struct`); no packages to install. It mirrors the firmware contract:

- `GET /api/health` — same JSON schema as `main/http_api.cpp` (`status`, `service`, `board`,
  `firmware_version`, `upstream_target`, `storage`, `database` incl. schema v5 / 14 tables,
  `network`, `uptime_ms`)
- `GET/PUT/PATCH /api/v1/settings` — SQLite-backed settings subset, **permission-gated when
  auth is enabled** (`settings:read` / `settings:update`). Without an SD card / auth storage
  the gated endpoints answer 503 like the firmware.
- `GET /api/v1/auth/status`, `POST /api/v1/auth/setup|login|logout|disable`,
  `GET /api/v1/auth/me` — passlib-compatible `$pbkdf2-sha256$29000$...` hashes, HS256 JWTs
  (`sub/exp/jti/iat`, `jti` revocation), login rate limits, `WWW-Authenticate: Bearer`, API
  keys on `/me` (`X-API-Key` / `Bearer bb_...`), see [AUTH.md](AUTH.md).
- **TOTP 2FA** — `GET /api/v1/auth/2fa/status`, `POST /api/v1/auth/2fa/totp/setup` (empty body
  allowed), `/totp/enable`, `/totp/disable`, `/totp/regenerate-backup-codes`,
  `POST /api/v1/auth/2fa/verify`. When TOTP is enabled, `/auth/login` returns
  `requires_2fa: true` + `pre_auth_token` and sets the `2fa_challenge` cookie
  (`Set-Cookie: 2fa_challenge=...; HttpOnly; Path=/api/v1/auth/2fa; Max-Age=300; SameSite=Lax`);
  `/2fa/verify` requires the matching cookie, a TOTP/backup code and returns the JWT. The
  response contains `qr_code_b64: ""` plus an extra `otpauth_uri` field (no QR PNG encoder on
  the P4).
- `GET/POST /api/v1/api-keys`, `GET/PATCH/DELETE /api/v1/api-keys/{id}`; `GET/POST
  /api/v1/users`, `GET /users/slim`, `GET/PATCH/DELETE /users/{id}`, `POST
  /users/me/change-password`; `GET /groups/permissions`, `GET/POST /groups`,
  `GET/PATCH/DELETE /groups/{id}`, `POST/DELETE /groups/{id}/users/{user_id}` — admin APIs
  behind the permission gate.
- **Phase 2a domain** (details [DOMAIN.md](DOMAIN.md)): `GET/POST /api/v1/printers`,
  `GET/PATCH/DELETE /api/v1/printers/{id}`; `GET/POST /api/v1/inventory/locations`,
  `PATCH/DELETE /api/v1/inventory/locations/{id}`; `GET/POST /api/v1/inventory/spools`
  (`?include_archived=true`), `GET/PATCH/DELETE /api/v1/inventory/spools/{id}`. API-key callers
  never receive printer `access_code`; write routes need `printers:create/update/delete`
  (admin-only for keys) or `inventory:update` (`can_manage_inventory` for keys).
- `GET /` — Web-UI preview (`tools/sim_web/index.html`) with the BambuTagger logo from `Logo/`,
  live `/api/health` and `/api/v1/auth/status` data, SQLite status, SD layout preview, raw API
  response, the login form and (after login or with `?demo=1`) the admin card (users, groups,
  API keys, "API-Key erstellen") and the Phase-2 card (printers, storage locations, spools).

The simulator DB (`.sim/bambuddy.db`) uses the same schema v5 as the firmware (14 tables), the
seeded system groups (`components/bam_auth/default_groups.json`), the permission catalog and
API-key scope map (`components/bam_auth/permissions.json`) and the JWT secret in
`.sim/.jwt_secret`. Everything under `.sim/` is git-ignored.

## Example API checks

```powershell
# First-run auth setup (only while auth is disabled) + login
Invoke-RestMethod http://127.0.0.1:8080/api/v1/auth/setup -Method Post -ContentType 'application/json' `
  -Body '{"auth_enabled":true,"admin_username":"admin","admin_password":"Admin123!"}'
$login = Invoke-RestMethod http://127.0.0.1:8080/api/v1/auth/login -Method Post `
  -ContentType 'application/json' -Body '{"username":"admin","password":"Admin123!"}'
$h = @{ Authorization = "Bearer $($login.access_token)" }

# Settings now require the JWT; API-key + user/group admin
Invoke-RestMethod http://127.0.0.1:8080/api/v1/settings -Headers $h
$key = Invoke-RestMethod http://127.0.0.1:8080/api/v1/api-keys -Method Post -Headers $h `
  -ContentType 'application/json' -Body '{"name":"SpoolBuddy Kiosk","can_read_status":true,"can_queue":true}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/auth/me -Headers @{ 'X-API-Key' = $key.key }
Invoke-RestMethod http://127.0.0.1:8080/api/v1/groups -Headers $h

# Phase 2a domain: location -> printer -> spool
$loc = Invoke-RestMethod http://127.0.0.1:8080/api/v1/inventory/locations -Method Post -Headers $h `
  -ContentType 'application/json' -Body '{"name":"Drybox 10","identifier":"Regal 1"}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/printers -Method Post -Headers $h -ContentType 'application/json' `
  -Body '{"name":"X1C","serial_number":"01P00A000000001","ip_address":"192.168.88.101","access_code":"12345678","model":"X1 Carbon","location":"Werkstatt"}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/inventory/spools -Method Post -Headers $h -ContentType 'application/json' `
  -Body "{`"material`":`"PLA`",`"color_name`":`"Jade White`",`"brand`":`"Bambu Lab`",`"weight_used`":120.5,`"location_id`":$($loc.id)}"
Invoke-RestMethod http://127.0.0.1:8080/api/v1/inventory/spools -Headers $h
Invoke-RestMethod http://127.0.0.1:8080/api/v1/printers -Headers @{ 'X-API-Key' = $key.key }   # no access_code
```

TOTP 2FA (any TOTP app / `pyotp` / the simulator's `totp_code_for_counter`):
`POST /api/v1/auth/2fa/totp/setup` → `secret`; `POST /auth/2fa/totp/enable` with the current
code → backup codes; the next `POST /auth/login` returns `requires_2fa` + cookie, and
`POST /auth/2fa/verify` with `pre_auth_token`, code and the `2fa_challenge` cookie yields the
JWT. Backup codes work with `"method": "backup"` (normalised to upper case).

The host simulator and the firmware share the same SQLite schema, permission/catalog files and
crypto/TOTP formats, so the Python tests pin the shared contract:

- `tests/test_simulator_auth.py` — PBKDF2 passlib compatibility, JWT, setup/login/me/logout/disable,
  rate limits, reboot persistence, `--no-sd`
- `tests/test_simulator_admin.py` — permission gate, API-key lifecycle/scopes/`/me`, user CRUD,
  password change + revocation, last-admin protection, group CRUD/membership
- `tests/test_simulator_twofa.py` — RFC 6238 vectors, TOTP setup/enable/login challenge/verify,
  replay guard, backup-code consumption/regeneration, cookie binding, 2FA rate limit
- `tests/test_simulator_domain.py` — printers, locations (rename cascade/delete guard), spools
  (defaults, validation, weight lock, location resolution, archived filter)
- `tests/test_import_upstream.py` — upstream import/report/inventory tooling

## What is simulated vs. real

| Simulated | Real implementation |
| --- | --- |
| `/api/health`, `/api/v1/settings`, `/api/v1/auth/*`, `/api/v1/2fa/*`, `/api/v1/api-keys|users|groups`, `/api/v1/printers`, `/api/v1/inventory/*` | `main/http_api.cpp` + `components/bam_storage` + `components/bam_auth` + `components/bam_domain` on ESP32-P4 |
| Host SQLite file `.sim/bambuddy.db` (Python `sqlite3`, schema v5) | SQLite 3.54.1 on microSD via `esp_sqlite3` (`/sdcard/bambuddy/bambuddy.db`) |
| `.sim/.jwt_secret`, real wall clock | `/sdcard/bambuddy/.jwt_secret`, persisted clock floor + SNTP on the board |
| Python PBKDF2/HMAC/TOTP (`hashlib`/`hmac`) | mbedTLS PBKDF2/HMAC-SHA256/SHA1 with ESP32-P4 hardware acceleration |
| Phase-1d/2 preview page (`?demo=1` fills in the demo admin) | Later: upstream React SPA built with `npm run build` and served from `/sdcard/bambuddy/static` |
| SD layout list (demo data) | Data directories created on microSD at boot |
| Printers without MQTT/FTPS connection test | Phase 2b adds the MQTT/FTPS client; `printer_ids` lists are still rejected |

The simulator intentionally does **not** fake the full Bambuddy REST API; it verifies the access
path, health contract, storage/auth/2FA/admin/domain APIs and network presentation while the
native port grows. Email OTP, forgot/reset password, SMTP, LDAP/OIDC, ws/media tokens, MQTT/FTPS,
3MF archives, queue and WebSocket updates are not implemented yet (see [AUTH.md](AUTH.md) and
[DOMAIN.md](DOMAIN.md)).

## Screenshots

The images in `docs/screenshots/` were captured from this simulator (headless Chrome,
1280 px viewport, `?demo=1` auto-login):

- `simulation-overview.png` — dashboard viewport (board, storage, network, auth card with 2FA
  endpoints) — 1280×1120
- `simulation-full.png` — full page including the admin card (users/groups/API keys), the
  Phase-2 domain card (printers/locations/spools), API response, SD layout and roadmap —
  1280×2620

Regenerate after UI changes:

```powershell
# Demo state used for the screenshots:
#   simulate_p4.py --reset-sim-db; setup admin/Admin123!; locations "Drybox 10" (identifier
#   "Regal 1", renamed later to "Shelf 1") + "Lab Shelf"; printers "X1C Werkstatt" (X1 Carbon,
#   Werkstatt) + "A1 mini Regal" (A1 mini, Regal); spools PLA Jade White (120.5 g, Shelf 1),
#   PETG Schwarz (340 g, Lab Shelf), ABS Grau (55 g, Shelf 1), TPU Blau (0 g); API key
#   "SpoolBuddy Kiosk" (read+queue, used once). The 2FA flow was exercised via HTTP and TOTP
#   disabled again before the screenshots (demo auto-login uses password only).
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,1120 `
  --virtual-time-budget=7000 --screenshot=docs/screenshots/simulation-overview.png 'http://127.0.0.1:8080/?demo=1'
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,2620 `
  --virtual-time-budget=7000 --screenshot=docs/screenshots/simulation-full.png 'http://127.0.0.1:8080/?demo=1'
```
