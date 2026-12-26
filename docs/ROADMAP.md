# Roadmap — native Bambuddy port on ESP32-P4

The migration is intentionally split into phases. Each phase keeps the upstream inventory
(`upstream/routes.json`, `upstream/inventory.json`) as the source of truth and updates the port
map/report workflow. "Complete" means feature/API parity for the server, not running Python.

## Phase 0 — Bootstrap (done)

- ESP-IDF project for `esp32p4` targeting Waveshare ESP32-P4-NANO-WIFI6-DB.
- NVS, microSD mount at `/sdcard/bambuddy` (FatFS, 4-bit SDMMC, GPIO45 power enable).
- Ethernet 100 Mbps (internal EMAC + IP101GRI) with DHCP.
- Minimal HTTP server (`GET /` and `GET /api/health`) on port 8000.
- Upstream pin, import/report/inventory tools, initial route/file inventory.

**Exit criteria:** firmware builds; board boots, mounts SD, gets Ethernet IP, serves `/api/health`.

## Phase 1 — Core server & storage foundation (current: 1a–1c done, 1d open)

- [x] SQLite 3 on SD via `chunlinboss/esp_sqlite3` 0.3.3 (SQLite 3.54.1, custom ESP-IDF VFS,
      PSRAM-preferred allocator, rollback journal `DELETE`, `synchronous=FULL`, foreign keys,
      1 MiB page cache, mutex serialization, `bam_meta` schema version, schema v2).
- [x] Upstream-compatible `settings` table (`id, key, value, created_at, updated_at`) and a
      14-field Phase-1 subset of `AppSettings` with typed validation and defaults.
- [x] HTTP endpoints: `GET /api/health` (+ `database` block), `GET/PUT/PATCH /api/v1/settings`.
- [x] Static SPA hosting from `/sdcard/bambuddy/static` with history fallback and built-in
      Logo placeholder page when the SPA is not installed yet; SD directory layout auto-created.
- [x] **Auth core** (native, `components/bam_auth` + `docs/AUTH.md`):
      - upstream-compatible `users`, `groups`, `user_groups`, `auth_ephemeral_tokens`,
        `auth_rate_limit_events` tables; system groups seeded from upstream permissions JSON
      - `POST /auth/setup`, `GET /auth/status`, `POST /auth/login`, `GET /auth/me`,
        `POST /auth/logout`, `POST /auth/disable` under `/api/v1`
      - passlib-compatible `pbkdf2_sha256` (29000 rounds, ab64, mbedTLS/hardware SHA) and
        HS256 JWTs (`sub/exp/jti/iat`, 24 h default, `session_max_hours` clamp, jti revocation,
        password-change freshness)
      - login rate limiting (10/user, 20/IP per 15 min), admin detection via
        Administrators group/role, permissions in `/me`
      - clock floor in `bam_meta` + `.jwt_secret` on SD + SNTP time sync after DHCP lease
- [x] **Phase 1c: permission gate & admin APIs** (contract/details in `docs/AUTH.md`):
      - permission gate for protected routes (JWT users via groups/role; API keys via
        `X-API-Key` or `Bearer bb_...` with the upstream `_APIKEY_SCOPE_BY_PERMISSION` map);
        `/api/v1/settings` now requires `settings:read` / `settings:update` when auth is enabled
      - API keys CRUD (`/api/v1/api-keys`), passlib hash + prefix lookup, per-minute
        `last_used`, expiry, `can_*` scopes, owner binding, `can_access_cloud` guard,
        `/auth/me` support
      - users CRUD (`/api/v1/users`, `/users/slim`), admin + last-admin guard rails, role
        follows Administrators membership, own password change (`/users/me/change-password`)
        with rate limit and token revocation
      - groups CRUD (`/api/v1/groups`, `/groups/permissions`, membership), upstream permission
        catalog/categories (generated `permissions.json`), system-group protections, locations
        and filament rules stored/validated
      - schema v3 (`api_keys`, `group_printers`, `group_locations`; 10 tables total)
      - simulator mirrors everything (`?demo=1` preview, tests in `tests/test_simulator_admin.py`)
- [ ] Auth follow-ups (Phase 1d): 2FA (TOTP/backup codes/email OTP), forgot/reset password,
      SMTP, LDAP/OIDC, ws/media tokens, long-lived tokens, advanced-auth mode; enforce
      printer/filament scopes once printer tables exist.
- [ ] More `/api/v1/*` routes/models from `upstream/routes.json` and an API conformance
      harness against upstream fixtures (simulator covers health/settings/auth/admin APIs).
- [ ] Native host-side C++ tests for storage/auth logic (current host tests cover the Python
      simulator contract; firmware logic verified by ESP-IDF build + hardware bring-up).
- [ ] Optional Wi-Fi 6 / BLE via ESP32-C5 (ESP-Hosted SDIO) as second network interface.

**Exit criteria:** credentials/auth flow works; settings persist across reboot on SD; SPA
loads from SD and talks to the ported API; core jobs survive network loss.

## Phase 2 — Printers & core inventory

- Printer CRUD, MQTT status/telemetry client (Bambu local protocol, TLS), FTPS file client for
  print jobs/timelapse/bed mesh (mbedTLS), printer discovery (SSDP/ARP/mDNS).
- AMS trays, spools/inventory CRUD, spoolman integration (if required), storage locations.
- Print archive upload flow (slicer → server) and core archive metadata; 3MF parser (zip/miniz,
  XML/JSON metadata).
- WebSocket/SSE live updates used by the upstream frontend (dashboard/printer pages).

## Phase 3 — Library, archives, queue, automation

- Library/file management (browse/upload/download/delete), 3MF metadata/preview thumbnails,
  gcode checks, archive merge/split where feasible natively.
- Print queue & scheduler, maintenance counters/reminders, smart plugs, notifications
  (webhook/MQTT/HA/email via SMTP), label printing (native or companion), statistics/finance
  endpoints.
- Camera: P4 H.264/JPEG hardware + snapshot/camera proxy subset; RTSP/ffmpeg-dependent features
  stay companion/host-only.
- Backups to SD; GitHub/git backup & MCP server remain companion/deferred unless explicitly
  scoped.

## Phase 4 — Parity & hardening

- Systematic endpoint coverage against `upstream/routes.json`; close gaps reported by import
  reports.
- Performance tuning (PSRAM buffers, TCP windows, keep-alive, DB indexes), SD wear and
  corruption recovery, OTA updates, factory reset, diagnostics/log export.
- Release workflow: CI builds P4 firmware, host tests, upstream diff report artifact; flash
  instructions and migration tooling for existing Bambuddy databases.

## Known host-only / companion candidates

Defined in `upstream/port-map.json`; reviewed on every upstream import:

- MCP server (`backend/app/mcp_server/`)
- Git-based backup/restore & provider integrations (`git_providers/`, `github_backup.py`,
  `github_restore.py`, `local_backup.py`)
- Cloud integrations (Bambu Cloud, Orca Cloud, MakerWorld, Manyfold, Obico, OctoEverywhere,
  Filaman) — may work via TLS where feasible, otherwise companion
- External slicer pipelines, ffmpeg/PDFium/git dependencies, host CLI (`backend/app/cli.py`)

## Next immediate steps

1. Flash and verify the Phase-1c firmware on the board: SD mount (GPIO45), Ethernet IP101 link
   (address 1, reset 51), SQLite DB creation on SD (schema v3), settings + auth persistence
   across reboot, PBKDF2 login/API-key timing, permission gate with real JWTs, SNTP sync and
   clock-floor restore.
2. Build the upstream React SPA (`npm ci && npm run build`), copy `dist/` to
   `/sdcard/bambuddy/static/` and verify serving/fallback + login/user/group admin flow on the
   device.
3. Phase 1d: 2FA (TOTP), forgot/reset password, ws/media tokens, then port further
   `/api/v1/*` routes/models from `upstream/routes.json` (printers, inventory, archives).
4. Add API conformance fixtures and CI artifact upload for the P4 firmware.
