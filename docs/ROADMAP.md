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

## Phase 1 — Core server & storage foundation (current, partially implemented)

- [x] SQLite 3 on SD via `chunlinboss/esp_sqlite3` 0.3.3 (SQLite 3.54.1, custom ESP-IDF VFS,
      PSRAM-preferred allocator, rollback journal `DELETE`, `synchronous=FULL`, foreign keys,
      1 MiB page cache, mutex serialization, `bam_meta` schema version).
- [x] Upstream-compatible `settings` table (`id, key, value, created_at, updated_at`) and a
      14-field Phase-1 subset of `AppSettings` with typed validation and defaults.
- [x] HTTP endpoints: `GET /api/health` (+ `database` block), `GET/PUT/PATCH /api/v1/settings`,
      `GET /api/v1/auth/status` placeholder.
- [x] Static SPA hosting from `/sdcard/bambuddy/static` with history fallback and built-in
      Logo placeholder page when the SPA is not installed yet; SD directory layout auto-created.
- [ ] Auth core: first-run setup, users/login, sessions/JWT, API keys, permissions, MFA,
      password hashing (mbedTLS), secret storage.
- [ ] More `/api/v1/*` routes/models from `upstream/routes.json` and an API conformance
      harness against upstream fixtures.
- [ ] Optional Wi-Fi 6 / BLE via ESP32-C5 (ESP-Hosted SDIO) as second network interface.
- [ ] Host-side C++ tests for storage/settings logic and expanded simulator parity.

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

1. Flash and verify the Phase-1 firmware on the board: SD mount (GPIO45), Ethernet IP101 link
   (address 1, reset 51), SQLite DB creation on SD, settings PUT/PATCH persistence across reboot.
2. Build the upstream React SPA (`npm ci && npm run build`), copy `dist/` to
   `/sdcard/bambuddy/static/` and verify serving/fallback on the device.
3. Implement auth core (first-run setup, login/session or JWT, API keys, permissions) and secret
   encryption, then port further `/api/v1/*` routes/models from `upstream/routes.json`.
4. Add API conformance fixtures/host tests and CI artifact upload for the P4 firmware.
