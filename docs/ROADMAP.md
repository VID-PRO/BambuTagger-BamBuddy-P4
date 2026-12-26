# Roadmap — native Bambuddy port on ESP32-P4

The migration is intentionally split into phases. Each phase keeps the upstream inventory
(`upstream/routes.json`, `upstream/inventory.json`) as the source of truth and updates the port
map/report workflow. "Complete" means feature/API parity for the server, not running Python.

## Phase 0 — Bootstrap (current)

- ESP-IDF project for `esp32p4` targeting Waveshare ESP32-P4-NANO-WIFI6-DB.
- NVS, microSD mount at `/sdcard/bambuddy` (FatFS, 4-bit SDMMC, GPIO45 power enable).
- Ethernet 100 Mbps (internal EMAC + IP101GRI) with DHCP.
- Minimal HTTP server (`GET /` and `GET /api/health`) on port 8000.
- Upstream pin, import/report/inventory tools, initial route/file inventory.

**Exit criteria:** firmware builds; board boots, mounts SD, gets Ethernet IP, serves `/api/health`.

## Phase 1 — Core server & storage foundation

- SQLite 3 on SD via custom VFS with PSRAM page cache; single-writer worker.
- Config/settings model + `/api/v1/settings*` subset; encryption/secret storage.
- Auth core: user/login/session or JWT, API keys, permissions skeleton matching upstream paths.
- HTTP app framework for JSON routes with path params/query validation; route registration
  matching `upstream/routes.json`.
- Serve upstream SPA from `/sdcard/bambuddy/static` (history fallback).
- Host-side tests for core/storage; API conformance harness against upstream fixtures.
- Wi-Fi 6 via ESP32-C5 / ESP-Hosted as optional second network interface.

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

1. Compile-check and flash the Phase 0 skeleton on the board; verify SD mount (GPIO45) and
   Ethernet IP101 link (address 1, reset 51).
2. Add the upstream C++ frontend/static file server from SD + route registration skeleton.
3. Integrate SQLite on SD (custom VFS) and start with settings/auth/models from the inventory.
4. Add CI workflow (ESP-IDF build + Python import tooling tests + upstream check report).
