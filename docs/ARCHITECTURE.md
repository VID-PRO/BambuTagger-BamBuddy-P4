# Architecture

## 1. Baseline and constraints

Upstream Bambuddy (`maziggy/bambuddy`, pinned in `upstream.lock.json`) is a Python 3.11+
application:

| Area | Upstream scale (pinned commit) | Runtime need |
| --- | --- | --- |
| Backend | 75 route modules / 873 endpoints, 233 service modules, 73 models, FastAPI + SQLAlchemy async; 498 Python files / ~251,950 lines in `backend/app` | CPython, large dependency set, SQLite/PostgreSQL |
| Frontend | React 19 + Vite SPA, 41 pages, 254 components, 17 locales, 1,039 files under `frontend/src` | Static JS/CSS (can be served from SD) |
| Heavy / host integrations | ffmpeg, PDFium, git, slicers, MCP server, cloud providers, RTSP camera proxy, virtual printer, emails, OIDC/LDAP, … | Linux/host binaries or external services |
| Hardware | ESP32-P4NRW32X: 32 MB PSRAM, 16 MB flash, 360 MHz dual-core RISC-V + LP core, no MMU, no integrated radio | ESP-IDF/FreeRTOS native firmware |
| Network | 100 Mbps Ethernet (IP101GRI) + ESP32-C5 Wi-Fi 6/BLE via ESP-Hosted SDIO | lwIP, ESP-Hosted, mbedTLS |
| Storage | microSD 4-bit SDMMC | FATFS on SD; DB, archives, logs, static UI all on SD |

Consequences:

1. **No Python runtime.** The P4 cannot run CPython/FastAPI/SQLAlchemy unchanged (no Linux, no
   MMU, RAM/flash far below the Python dependency footprint). "Migration" therefore means a
   **native C++/ESP-IDF port** of the backend, keeping HTTP API, DB schema/data and frontend
   compatible.
2. **Upstream is the specification.** `scripts/import_upstream.py` pins commits, extracts the
   route/model/file inventory and maps changed files to local targets. Upstream commits are
   imported regularly and ported deliberately; the two codebases stay separate (no forked
   Python tree).
3. **Frontend is reused.** The upstream React SPA is built with Node (`npm ci && npm run build`)
   and its `dist/` is placed on the SD card (`/sdcard/bambuddy/static`); the P4 serves those
   static files. The API must match what the SPA calls (`/api/v1/...`, WebSocket endpoint).
4. **Host-only features need companion offload or alternatives** (ffmpeg/RTSP, PDFium, git
   backup/restore, MCP server, external slicer executables, email/OIDC/LDAP providers, …).
   They are classified in `upstream/port-map.json` and tracked in the roadmap.

## 2. Firmware architecture

```text
┌────────────────────────────────────────────────────────────────────┐
│                        ESP-IDF / FreeRTOS                          │
│                                                                    │
│  main/http_app ── components/web (static SPA from SD, API glue)    │
│         │                                                          │
│  components/api/routes/*  ── HTTP/JSON handlers, auth middleware   │
│         │                                                          │
│  components/services/*   ── print queue, printers MQTT/FTPS,       │
│         │                   inventory/spools, archives/3MF,        │
│         │                   notifications, maintenance …           │
│         │                                                          │
│  components/storage ── SQLite VFS on SD (/sdcard/bambuddy),        │
│         │               schema/migrations, archive files, backups  │
│  components/core ── config, auth/JWT/API keys, crypto, logs,       │
│         │           event bus, task supervision                    │
└─────────┼───────────────────────────────┬──────────────────────────┘
          │                               │
   SDMMC 4-bit                     Ethernet RMII (IP101GRI)
   /sdcard/bambuddy                + ESP32-C5 Wi-Fi/BT via ESP-Hosted
```

### Task / memory model

- Both HP cores are used: core 0 for networking/HTTP/WebSocket and core 1 for services/DB/queue
  workers (or per-component task pinning tuned later). The LP core is available for low-power
  housekeeping (NVS/RTC), not required initially.
- Large buffers (HTTP bodies, 3MF/zip working data, SQLite page cache, camera/JPEG buffers) are
  allocated in **PSRAM** (`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`, ESP-IDF `SPIRAM_USE_MALLOC`
  configuration). Internal RAM is reserved for DMA, stacks and small hot buffers.
- Internal/PSRAM stacks and watchdog rules follow the other BambuTagger ESP32 projects:
  long network/HTTP/JSON work runs in dedicated worker tasks, never in the HTTP server task or
  the main loop.
- Flash stays small: application + assets in two ~7.5 MB OTA slots; large data lives on SD.

### Networking

- **Ethernet** (primary): internal EMAC RMII + IP101GRI PHY, PHY address 1, 50 MHz REF_CLK from
  PHY, reset GPIO51. DHCP with static IP fallback via settings; hostname/mDNS `bambuddy-p4` later
  configurable.
- **Wi-Fi 6 / BT LE** (secondary): ESP32-C5-MINI-1U connected over 4-bit SDIO with ESP-Hosted
  (pins in `docs/HARDWARE.md`). ESP32-P4 has no built-in radio. ESP-Hosted integration adds the
  C5 Wi-Fi STA/AP interface on top of the same `esp_netif`/lwIP stack; not enabled yet (Phase 1).
- HTTP: ESP-IDF `esp_http_server`/`httpd` (or an async server component) on port **8000**
  (upstream default), static SPA from SD, `/api/v1/*` REST, SSE/WebSocket for live updates.
  Current handlers live in `main/http_api.cpp` (health, settings, auth routes) with a wildcard
  static/SPA fallback; `max_uri_handlers` and the HTTP task stack (16 KB for PBKDF2/JSON) are
  raised for the growing route set.
- TLS: mbedTLS (ESP-IDF) for printer MQTT/FTPS, GitHub/cloud APIs, email etc.; certificate
  bundles/keys stored on SD or in NVS/encrypted partition. Phase 1b uses mbedTLS PBKDF2/HMAC
  (+ hardware SHA) for auth and SNTP for wall-clock time.

## 3. Data model / API compatibility

- Target DB file: `/sdcard/bambuddy/bambuddy.db`, SQLite-compatible schema derived from upstream
  SQLAlchemy models (`backend/app/models/*`). Migration runner must handle upstream schema
  changes (see `docs/STORAGE.md`).
- Implemented so far: Phase-1 `settings` subset in `components/bam_storage/`, the auth core
  (`users`, `groups`, `user_groups`, `auth_ephemeral_tokens`, `auth_rate_limit_events`, seeded
  default groups, PBKDF2 password hashes, HS256 JWTs with revocation, TOTP 2FA in `user_totp`,
  native QR PNG rendering, opaque `websocket`/`media` tokens in `auth_ephemeral_tokens`)
  and the Phase-1c admin core (`api_keys`, `group_printers`, `group_locations`, permission gate,
  API key/user/group CRUD) in `components/bam_auth/` — contract and deviations in
  `docs/AUTH.md`. Phase-2 domain tables/code (`printers`, `locations`, `spool`, `filaments`,
  `spool_assignment`, `printer_locations`; schema v7) live in `components/bam_domain/` — see
  `docs/DOMAIN.md` (domain event hook for realtime broadcasts: `docs/REALTIME.md`). Phase-2c
  maintenance tracking (`maintenance_types`, `printer_maintenance`, `maintenance_history`,
  `maintenance_log_entries`; schema v9) lives in `components/bam_maintenance/` - see
  `docs/MAINTENANCE.md`. Print archives (`print_archives`; schema v10, 24 tables) live in
  `components/bam_archives/` (`bam_archives.cpp`, `bam_threemf.cpp` for 3MF ZIP/XML/JSON
  metadata + PNG thumbnails; stored under `archives/`) - see `docs/ARCHIVES.md`. The print
  queue (`print_queue`; schema v11) lives in `components/bam_queue/` - see
  `docs/QUEUE.md`. Managed library files and folders (`library_files` v12, `library_folders`
  v13, tags v14, variant groups v15, archive photos column v16, timelapse path column v17,
print_log_entries v18, archive_aliases v19 + archive confirm columns v20 + print batches v21 + queue variants v22 + projects/project_bom_items v23 + finance/cost centers v24 + external library file mtime v25 + user_otp_codes v26 + notification tables v27 + oidc_providers/user_oidc_links/long_lived_tokens v28, 50 tables, stored under `library/`, with
  trash/restore/purge) live in `components/bam_library/` - see `docs/LIBRARY.md`. Projects and
  project BOM items (schema v23) live in `components/bam_projects/` - see `docs/PROJECTS.md`.
  External library folders and scanning (schema v25 adds `library_files.fs_modified_at`, no new
tables; firmware creates/scan routes keep the upstream default-disabled `BAMBUDDY_EXTERNAL_ROOTS`
behaviour since the P4 has no host allowlist) live in `components/bam_library/` - see
`docs/LIBRARY.md`. Finance cost centers/wallets/ledger (schema v24) live in `components/bam_finance/` - see
  `docs/FINANCE.md`. Remaining domain models (…), printer connectivity as MQTT/FTPS
  client and live slot configuration follow in Phase 2c–4; the realtime WebSocket hub lives in
  `main/ws_hub.{h,cpp}`.
- API endpoint inventory: `upstream/routes.json` is generated from upstream route files; each
  endpoint is implemented in `components/api/routes/<module>.cpp` and tracked in the port map.
- API contract tests should exercise the same endpoints with JSON fixtures captured from the
  Python reference; host-compatible core logic is tested with native C++ unit tests.
- Existing database/archive migration: copy upstream `bambuddy.db`, `archives/`, `library/`,
  `plate_calibration/`, etc. onto the SD card under `/sdcard/bambuddy/`; schema upgrades not yet
  supported natively must be performed by a host-side migration tool (future
  `tools/` Python helper) before first boot.

## 4. Upstream change flow

1. `python scripts/import_upstream.py check` reports whether `main` moved.
2. `python scripts/import_upstream.py report --ref main` writes
   `upstream/reports/<date>-<old>-<new>.md` listing commits and each changed file with its
   handling class and local target (`components/...`).
3. Implement/adapt the local native code (and frontend build if `frontend/` changed), update
   tests and docs.
4. `python scripts/import_upstream.py import --ref main` pins the new commit, updates
   `upstream.lock.json`, regenerates `upstream/inventory.json`/`upstream/routes.json` and
   `docs/upstream/INVENTORY.md`.
5. Build `idf.py build`, run host tests/conformance checks and only then flash.

See [UPSTREAM_SYNC.md](UPSTREAM_SYNC.md) for commands and rules.
