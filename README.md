<p align="center">
  <img src="Logo/klein.png" alt="BambuTagger" width="220">
</p>

# BambuTagger-BamBuddy-P4

Native ESP-IDF port of the **[Bambuddy](https://github.com/maziggy/bambuddy)** server to the
**Waveshare ESP32-P4-NANO-WIFI6-DB** — persistent storage on microSD, wired 100 Mbps Ethernet,
Wi-Fi 6 / Bluetooth 5 LE through the onboard ESP32-C5 co-processor.

Repository: <https://github.com/VID-PRO/BambuTagger-BamBuddy-P4> · Upstream: <https://github.com/maziggy/bambuddy>

> [!IMPORTANT]
> **Feasibility / approach:** Upstream Bambuddy is a Python 3.11+ / FastAPI / SQLAlchemy server
> with 498 backend-app Python files (~252,000 lines), 75 route modules exposing 873 API
> endpoints, 233 service modules, 73 SQLAlchemy models, a React SPA with 41 pages, and host
> tooling (ffmpeg, PDFium, git, slicers, …). The ESP32-P4 has no MMU/Linux and only 32 MB PSRAM +
> 16 MB flash, so "migrating the full server" cannot mean running the Python stack. This project
> is a **native C++/ESP-IDF reimplementation** that keeps Bambuddy's HTTP API, data model and
> web UI compatible, runs the database and files from the SD card, and tracks upstream commits
> through an import/porting workflow. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
> [docs/upstream/INVENTORY.md](docs/upstream/INVENTORY.md) and
> [docs/ROADMAP.md](docs/ROADMAP.md).

## Hardware

| Component | Detail |
| --- | --- |
| Board | **Waveshare ESP32-P4-NANO-WIFI6-DB** (SKU 35554) |
| SoC | ESP32-P4NRW32X, dual-core RISC-V HP up to 360 MHz + LP core, FPU/DSP, 32 MB PSRAM in package |
| Flash | 16 MB NOR flash |
| Wireless | ESP32-C5-MINI-1U co-processor: 2.4/5 GHz Wi-Fi 6 + Bluetooth 5 LE via ESP-Hosted over 4-bit SDIO |
| Ethernet | 100 Mbps RJ45, internal EMAC (RMII) + IP101GRI PHY (address 1) |
| Storage | microSD slot on SDIO 3.0 / SDMMC 4-bit (power enable GPIO45 active low) |
| Other | MIPI-DSI, MIPI-CSI, USB 2.0 HS OTG, ES8311 audio, PoE module header |

**Storage:** everything persistent lives on the microSD card under `/sdcard/bambuddy/`
(SQLite database `bambuddy.db`, archives, library, backups, logs, uploaded frontend, certificates
and configuration). Only a small boot/recovery NVS partition stays in flash. Details:
[docs/STORAGE.md](docs/STORAGE.md), pin map: [docs/HARDWARE.md](docs/HARDWARE.md).

### Web-UI-Simulation (Host, ohne ESP32-P4)

Der aktuelle Server (Phase 2, Software-Slices) lässt sich auf dem PC simulieren – inklusive Web-UI-Vorschau,
Health-API, SQLite-Status, Settings, Auth-Kern mit TOTP-2FA (inkl. QR-PNG), ws/media-Token,
Admin-APIs (API-Keys, Benutzer, Gruppen, Permission-Gate) und Domain-APIs (Drucker, Lagerorte,
Spulen-Inventar, Filament-Katalog, AMS-Slot-Zuweisungen und Drucker-Standorte):

```powershell
python scripts/build_spa.py   # Upstream-SPA host-seitig bauen (npm ci + build -> .upstream/bambuddy/static)
python tools/simulate_p4.py
# -> http://127.0.0.1:8080  echte Bambuddy-SPA (Login admin / Admin123! im Demo-Zustand)
# -> http://127.0.0.1:8080/__preview__?demo=1  eingebaute Status-Vorschau (Demo-Login)
# Optionen: --port, --ip, --no-sd, --reset-sim-db, --spa-dir, --no-spa (siehe docs/SIMULATION.md)
```

Die Seite ruft `GET /api/health` und `GET /api/v1/auth/status` per `fetch()` ab (gleiches
JSON-Schema wie die Firmware) und zeigt Board, Speicher auf microSD (`/sdcard/bambuddy/...`),
SQLite-Status, Ethernet/C5-WLAN-Status, den Auth-Status mit Login-Testformular, nach dem Login
Benutzer, Gruppen, API-Keys sowie Drucker, Lagerorte, Spulen, Filament-Katalog,
AMS-Zuweisungen, Drucker-Standorte und Wartungsstand (inkl. „API-Key erstellen“),
die rohe API-Antwort und das geplante SD-Kartenlayout. Die echte Bambuddy-React-SPA wird
mit `scripts/build_spa.py` host-seitig gebaut und vom Simulator automatisch unter `/`
ausgeliefert (History-Fallback für tiefe Routen; `/__preview__` bleibt die Status-Vorschau;
für das P4 werden die Dateien nach `/sdcard/bambuddy/static/` kopiert). Das Branding
(BambuTagger-Logo mit `Powered by` unter dem Bambuddy-Logo in Sidebar, Login und Setup;
GitHub-Links unten im Menü auf `VID-PRO/BambuTagger-BamBuddy-P4`) setzt
`scripts/apply_spa_branding.py` vor jedem Build.
wird von der SD-Karte unter `/sdcard/bambuddy/static` ausgeliefert.

#### Screenshots der Simulation

Die Screenshots zeigen die eingebaute Status-Vorschau unter `/__preview__?demo=1`.

![BambuTagger-BamBuddy-P4 Simulation – Übersicht](docs/screenshots/simulation-overview.png)

*Dashboard-Ansicht: simuliertes Board, microSD-Speicher, Ethernet/WLAN und Auth-Kern inkl.
2FA-Endpunkten (1280×1120).*

![BambuTagger-BamBuddy-P4 Simulation – vollständige Seite](docs/screenshots/simulation-full.png)

*Vollständige Seite inkl. Demo-Login, Benutzer/Gruppen/API-Keys, Drucker/Lagerorte/Spulen,
Filament-Katalog/AMS-Zuweisungen, Drucker-Standorten, API-Antwort, SD-Layout und Roadmap
(1280×2775).*

Details und Optionen: [docs/SIMULATION.md](docs/SIMULATION.md).

## Current state — Phase 2 (2a/2b + 2c software slices; hardware verification & live printer connectivity open)

### Phase 0 (bootstrap) — done

- [x] Upstream baseline pinned in `upstream.lock.json` (Bambuddy `1.4.1`)
- [x] Blobless upstream cache + import/report/inventory tooling (`scripts/import_upstream.py`)
- [x] Upstream route/file inventory generated from the pinned commit
- [x] ESP-IDF skeleton for `esp32p4`: NVS, microSD (`/sdcard/bambuddy`), Ethernet
  (internal EMAC + IP101GRI, DHCP), HTTP server on port 8000

### Phase 1a (storage & API foundation) — done

- [x] **SQLite on microSD** via managed component `chunlinboss/esp_sqlite3` 0.3.3
  (SQLite 3.54.1, PSRAM-preferred allocator): `/sdcard/bambuddy/bambuddy.db`,
  rollback journal (`DELETE`), `synchronous=FULL`, foreign keys on, 1 MiB page cache,
  mutex-serialized single-process access, schema version in `bam_meta`
- [x] Upstream-compatible `settings` table (`id, key, value, created_at, updated_at`) and a
  14-field Phase-1 subset of `AppSettings` (`auto_archive`, `save_thumbnails`,
  `default_filament_cost`, `currency`, `energy_*`, `language`, …); unknown keys are ignored
  on PUT/PATCH for forward compatibility
- [x] `GET /api/health` with `database` block (ready, SQLite version, journal mode, schema
  version, table count, size, memory used, error)
- [x] `GET/PUT/PATCH /api/v1/settings` (and trailing-slash variants) — typed validation,
  SQLite-backed, defaults from the upstream schema
- [x] Static SPA hosting: serves files from `/sdcard/bambuddy/static` (built upstream
  React SPA), SPA history fallback to `index.html`, and a built-in placeholder page with
  Logo if the SPA is not installed yet
- [x] SD data layout created at boot (`archives/`, `library/`, `uploads/`, `backups/`,
  `logs/`, `plate_calibration/`, `static/`, `virtual_printer/`)

### Phase 1b (auth core) — done (details: [docs/AUTH.md](docs/AUTH.md))

- [x] `users`, `groups`, `user_groups`, `auth_ephemeral_tokens`, `auth_rate_limit_events`
  tables (schema v2) + system groups seeded from the pinned upstream permissions JSON
- [x] `POST /api/v1/auth/setup`, `GET /api/v1/auth/status`, `POST /api/v1/auth/login`,
  `GET /api/v1/auth/me`, `POST /api/v1/auth/logout`, `POST /api/v1/auth/disable`
- [x] passlib-compatible `pbkdf2_sha256` hashes (29000 rounds, ab64, mbedTLS PBKDF2 with P4
  SHA acceleration), HS256 JWTs (`sub/exp/jti/iat`, 24 h default, `session_max_hours` clamp),
  `jti` revocation table, password-change freshness check
- [x] Login rate limiting (10 failures/username, 20/IP per 15 min), per-user/group
  permissions in `/me`, setup password complexity and admin creation
- [x] Clock floor persisted in `bam_meta` (no battery RTC), `/sdcard/bambuddy/.jwt_secret`
  and SNTP time sync once Ethernet has a lease
- [x] Host simulator mirrors the auth core (stdlib PBKDF2/HMAC/JWT, same schema, tests in
  `tests/test_simulator_auth.py`), Web-UI preview with auth card and login form

### Phase 1c (permission gate & admin APIs) — done (details: [docs/AUTH.md](docs/AUTH.md))

- [x] Permission gate on protected routes: JWT users (admin bypass, group permissions) and
  API keys (`X-API-Key` / `Bearer bb_...`, upstream scope map); `GET/PUT/PATCH
  /api/v1/settings` now require `settings:read` / `settings:update` when auth is enabled
- [x] API keys: `GET/POST /api/v1/api-keys`, `GET/PATCH/DELETE /api/v1/api-keys/{id}`;
  `bb_` + 32 random bytes, passlib hash + prefix lookup, per-minute `last_used`, expiry,
  `can_*` flags, owner binding, `can_access_cloud` guard, `/auth/me` for API keys
- [x] Users: `GET /api/v1/users`, `/users/slim`, `/users/{id}`, `POST/PATCH/DELETE`, own
  `POST /users/me/change-password` (rate-limited, revokes the presented JWT); admin + last-admin
  guard rails, role follows Administrators membership, API keys removed with the owner
- [x] Groups: `GET /api/v1/groups/permissions` (upstream categories/labels),
  `GET/POST /api/v1/groups`, `GET/PATCH/DELETE /groups/{id}`, add/remove member endpoints;
  system-group protections, permission validation, locations + filament rule cleaning
- [x] Schema v3 (10 tables): `api_keys`, `group_printers`, `group_locations` added;
  `permissions.json` generated from upstream `permissions.py` + `core/auth.py`
- [x] Simulator mirrors the admin APIs and serves an authenticated preview (`?demo=1`);
  tests in `tests/test_simulator_admin.py`

### Phase 1d (TOTP 2FA) — done (details: [docs/AUTH.md](docs/AUTH.md))

- [x] `GET /api/v1/auth/2fa/status`, `POST /api/v1/auth/2fa/totp/setup`,
  `/totp/enable`, `/totp/disable`, `/totp/regenerate-backup-codes`, `POST
  /api/v1/auth/2fa/verify`
- [x] RFC 6238 TOTP (SHA-1, 30 s, 6 digits, ±1 window) with strictly increasing replay
  counter; 10 single-use backup codes (passlib hashes); `2fa_attempt` rate-limit bucket
- [x] Login challenge: `requires_2fa: true` + single-use pre-auth token bound to an HttpOnly
  `2fa_challenge` cookie; verify exchanges it for a normal JWT; schema v4 (`user_totp`)
- [x] Simulator mirrors the TOTP flow (`tests/test_simulator_twofa.py`, RFC 6238 vectors)

### Phase 1e host slice (TOTP QR PNG, opaque ws/media tokens & auth email flows) — done (details: [docs/AUTH.md](docs/AUTH.md))

- [x] `/api/v1/auth/2fa/totp/setup` returns `qr_code_b64` as base64 PNG (native byte-mode QR
  encoder `components/bam_auth/bam_qr.cpp`: ECC M, versions 1..12, 6 px/module, 2-module quiet
  zone, best mask; ROM miniz PNG writer); `otpauth_uri` remains as overflow fallback
- [x] `POST /api/v1/auth/ws-token` (`websocket:connect`; API keys `can_read_status`) and
  `POST /api/v1/auth/media-token` (any authenticated caller): 60-minute reusable, type-isolated
  tokens in `auth_ephemeral_tokens`, JWT-`iat` session dating, API-key id/prefix binding
- [x] Verification helpers (`bam_auth_verify_ws_token`, `bam_auth_verify_media_token`,
  `bam_auth_ws_principal_may_connect`) ready for the Phase-2c `/api/v1/ws` and media routes;
  simulator + `tests/test_simulator_tokens.py` and QR checks in `test_simulator_twofa.py`
- [x] Phase-1e rest: SMTP settings + test (`/auth/smtp`, `/auth/smtp/test`, lwIP/mbedTLS SMTP
  client), advanced-auth enable/disable, forgot/reset-password single-use links with rate
  limits, email OTP 2FA (`/2fa/email/*`, `method=email` verify, `user_otp_codes`), admin 2FA
  reset clearing both factors, TOTP secret Fernet-compatible encryption at rest
  (`.mfa_encryption_key`, boot migration) and `/auth/encryption-status`; schema v26;
  simulator + `tests/test_simulator_auth_email.py`;
  OIDC provider management with encrypted client secrets, LDAP settings/test (directory
  search/provision + live LDAP/OIDC login flows deferred) and long-lived camera tokens
  (`bblt_`, hashed, revocable) added in schema v28 / 50 tables; simulator +
  `tests/test_simulator_oidc_ldap_tokens.py`

### Phase 2a (printers & core inventory) — done (details: [docs/DOMAIN.md](docs/DOMAIN.md))

- [x] Printers CRUD (`/api/v1/printers`, `/api/v1/printers/{id}`): subset of upstream fields,
  `printers:*` permissions, `access_code` hidden from API keys; no MQTT connection test yet
- [x] Inventory locations CRUD (`/api/v1/inventory/locations`), case-insensitive duplicate
  check, rename cascade to spool `storage_location`, delete guarded while spools are assigned
- [x] Spool inventory CRUD (`/api/v1/inventory/spools`, `?include_archived=true`): defaults
  and validation, weight auto-lock, drying-date semantics, location resolution rules
- [x] Schema v5 (`printers`, `locations`, `spool`; 14 tables total); simulator mirrors the
  APIs (`tests/test_simulator_domain.py`), preview shows a Phase-2 domain card

### Phase 2b (filament catalog, spool lifecycle, AMS assignments & printer locations) — done (details: [docs/DOMAIN.md](docs/DOMAIN.md))

- [x] Filament catalog `/api/v1/filament-catalog`: list/create/get/patch/delete,
  `seed-defaults` (9 idempotent built-ins), `calculate-cost`, `by-type/{type}` (case-insensitive
  substring); `filaments:*` permissions (`filaments:read` maps to `can_read_status`)
- [x] Spool lifecycle: `POST /api/v1/inventory/spools/{id}/archive|restore|reset-consumed-counter`
  (archive releases AMS slots and sets `archived_at`)
- [x] AMS slot assignments: `GET/POST /api/v1/inventory/assignments` (`?printer_id=`),
  `DELETE /api/v1/inventory/assignments/{printer_id}/{ams_id}/{tray_id}`; upsert per slot,
  `move=true` reassigns; `inventory:view_assignments` / `inventory:update`; responses mirror
  `SpoolAssignmentResponse` (`configured=false`, `printer_offline=true` until MQTT lands)
- [x] Printer locations `/api/v1/printer-locations`: union of styled rows and
  `printers.location` in natural order, create/patch (rename cascade to printers and
  `group_locations` grants)/delete/assign, case-insensitive duplicate `409`, grant changes
  admin-only under auth; `printers.location` normalized (trim, blank → null)
- [x] Schema v7 (`filaments`, `spool_assignment`, `printer_locations`; 17 tables total);
  simulator + `tests/test_simulator_catalog.py`; preview domain card shows filament count,
  assignments and printer locations

### Phase 2c slices: realtime WebSocket & maintenance tracking — done (details: [docs/REALTIME.md](docs/REALTIME.md), [docs/MAINTENANCE.md](docs/MAINTENANCE.md))

- [x] `GET /api/v1/ws?token=<ws-token>` (RFC 6455, ESP-IDF `CONFIG_HTTPD_WS_SUPPORT` +
  `PRE_HANDSHAKE_CB_SUPPORT`): ws-token + `websocket:connect` verified before the handshake
  (auth off accepts anonymous), post-upgrade re-check, max 8 clients, ping/pong JSON,
  `get_status` accepted silently until MQTT telemetry exists, invalid JSON closes the socket
- [x] Domain event hook `bam_domain_set_event_callback` (after commits, outside DB locks):
  `inventory_changed`, `spool_assignment_changed` (target, vacated slots on move, freed slots
  on archive/delete), `printer_locations_changed`, `printer_plates_changed`; filament catalog
  writes stay silent like upstream
- [x] Simulator runs a real stdlib RFC 6455 server with token/permission re-validation on every
  broadcast (Close 4401), auth setup/disable closing clients, tests in
  `tests/test_simulator_websocket.py`
- [x] Maintenance tracking `/api/v1/maintenance/*` (`components/bam_maintenance`, schema v15 /
   30 tables): types CRUD + 9 default types (`restore-defaults`), printer maintenance
  overview/status (hours/days/prints/grams intervals, due/warning), item patch/assign/remove,
  `perform` reset with history + audit log (actor identity), log paging/age-based deletion and
  entry deletion, summary, print-hours offset (`PATCH /printers/{id}/hours?total_hours=`);
  simulator mirror + `tests/test_simulator_maintenance.py`, preview shows maintenance due counts
- [x] External sidebar links core (`/api/v1/external-links` CRUD + `PUT /reorder`, permissions
  `external_links:*`, schema v9 adds `external_links` + `external_link_badges`; icon upload/badge
  reporting deferred); simulator + `tests/test_simulator_external_links.py`
- [x] Print archives core (`/api/v1/archives/*`, `components/bam_archives`, schema v15 /
   30 tables incl. `print_archives`): multipart 3MF upload (metadata/time/filament/bed/nozzle/layer
  extraction + PNG thumbnail from `Metadata/slice_info.config`, `project_settings.config`,
  `plate_1.png`), list/get/PATCH (null/max/enum rules)/soft+hard delete/favorite, raw download
  (attachment/inline), media-token or header gated thumbnail with ETag, ownership gates
  `archives:read|update|delete_all|own` (404 hides invisible rows, 403 own-delete mismatch);
  files under `/sdcard/bambuddy/archives/`; simulator + `tests/test_simulator_archives.py`
  (merge/search/stats/bulk upload deferred)
- [x] Archive tags + admin purge + delete queue guard (`GET /api/v1/archives/tags`, `PUT/DELETE
  /api/v1/archives/tags/{tag_name}`, `GET /api/v1/archives/purge/preview`, `POST
  /api/v1/archives/purge`, `GET/PUT /api/v1/archives/purge/settings`; schema stays v15 / 30
  tables): CSV-tag counts scoped by ownership, token rename/delete across active archives
  (trimmed, deduped, URL-decoded path, `archives:update_all`), purge preview/execute by last
  activity (`COALESCE(completed_at, started_at, created_at)`), favourites always kept, printing
  queue items skipped, soft vs `purge_stats=true` hard delete, queue rows cascaded; delete now
  answers `409` while related queue items print and removes related queue rows on both paths;
  admin-only `archives:purge` settings persisted in `settings` (`archive_auto_purge_*`);
  simulator + `tests/test_simulator_archives_tags_purge.py` (stats/merge/search and
  auto-purge sweeper deferred)
- [x] G-code extraction + slicer download tokens (`GET /api/v1/archives/{id}/gcode`, `GET
  /api/v1/library/files/{id}/gcode`, `POST .../slicer-token`, `GET
  .../dl/{token}/{filename}`; schema stays v15 / 30 tables): plate selection by lowest
  `plate_<n>.gcode` / exact `?plate=N` (zero-padded numbers match, archives only read
  `Metadata/*.gcode`, library accepts any `*.gcode`), `text/plain; charset=utf-8` G-code
  responses (16 MiB entry cap -> 413), inline validation/404 messages; 5-minute
  `slicer_download` tokens in `auth_ephemeral_tokens` bound to `archive:<id>` /
  `library:<id>` (multi-use within TTL, token-only download, wrong resource/expired -> 403,
  `Content-Disposition` filename from the row); ownership read gates; simulator +
  `tests/test_simulator_gcode_slicer.py`
- [x] Print queue core (`/api/v1/queue/*`, `components/bam_queue`, schema v11 added `print_queue`):
  list with `printer_id` (`-1` = unassigned, includes matching unassigned model jobs), `target_model`,
  comma-separated `status`; create from archives with `quantity`, `insert_at_top`/`insert_position`
  shifting, model normalization + active-printer check, cross-model G-code gate, scheduler review
  gate (`queue:start_unreviewed`/`queue:update_all`), archive ownership + `archives:reprint_*`
  gates, tri-state print options, `ams_mapping`/`filament_overrides`, `scheduled_time` with UTC
  offset conversion; PATCH pending items (null clearing, printer/model mutual exclusion, G-code
  gate, `clears_plate` permission, `manual_start` review gate), cancel, delete (`printing` blocked),
  reorder (`queue:update_all`), own/all ownership (`queue:*_all|own`, API keys `can_queue`/
  `can_read_status`); simulator + `tests/test_simulator_queue.py` (dispatch/start/stop, batches,
  queue variants implemented (dispatch-time resolution deferred); history/todo/bulk/duplicate/
batches implemented; library-file sources since the library slice)
- [x] Library files core (`/api/v1/library/files/*`, `components/bam_library`, schema v12 added
  `library_files`; now schema v15 /  30 tables): multipart 3MF upload (FAT32-safe filename validation, PNG
  thumbnail + metadata extraction with `print_name` stripped, SHA-256 duplicates/`duplicate_of`,
  `?clears_plate=` needing `printers:clear_plate`, files under `/sdcard/bambuddy/library/`),
  list (`folder_id`/`include_root`/`internal_only`/`external_only`), get (FileResponse with
  metadata/duplicates), PUT (`filename` revalidation, notes/external_url/clears_plate, null
  ignored), soft delete to trash (`deleted_at`), download, media-token/header thumbnail;
  ownership `library:read|update|delete_all|own` + `library:upload`; queue `library_file_id`
  sources with G-code gate, metadata enrichment and inherited `clears_plate`; simulator +
  `tests/test_simulator_library.py` (non-3MF deferred; sliced classification and variants in the later slice)
- [x] Library folders (`/api/v1/library/folders*`, schema v13 added `library_folders`, now 30 tables):
  tree listing with nested children, file counts and bubbled `latest_activity_at`; create/get/
  PUT (`name`, `parent_id` with self/cycle checks, `project_id`/`archive_id` link + unlink,
  `shared`); ownership/shared visibility + `can_write`/`can_rename`/`can_delete` fields
  (read_own sees own, shared, folders with own live files + ancestors); upload `?folder_id=` and
  PUT `folder_id` move with writable-folder gates; cascade delete removes files/thumbnails/rows,
  cancels pending queue rows and clears `library_file_id`; simulator +
  `tests/test_simulator_library_folders.py` (external folders/scan/readme deferred)
- [x] Library trash + admin purge (`/api/v1/library/trash*`, `/api/v1/library/purge*`): trash
  list (`limit`/`offset`, `retention_days`, `auto_purge_at`, delete_all sees all / delete_own own
  rows), restore, permanent delete with file/thumbnail unlink + queue reference release
  (pending/skipped rows cancelled with `'<file>' was deleted from the library`), empty trash in
  caller scope; trash/auto-purge settings persisted under `settings` (`library:purge`, admin
  only); purge preview (`older_than_days`, `include_never_printed`, count/bytes/sample) and
  purge execute (moves matching active files to trash, idempotent); schema stays v15 / 30
  tables; simulator + `tests/test_simulator_library_trash.py` (background sweeper/auto-purge
  loop deferred)
- [x] Library tags (`/api/v1/library/tags*`, schema v14 adds `library_tags` +
  `library_file_tags`, now 30 tables): catalog list (ordered `lower(name)`, `file_count` filtered to
  own active files for read_own), create/dedupe (201/409 case-insensitive `name_key`),
  PATCH rename (409 on other-key duplicate), DELETE tag (204, associations dropped); bulk-assign
  `add`/`remove`/`replace` over the caller-visible active file scope with idempotent counts;
  file list `tags: [{id, name}]`; cross-cutting `?tag_ids=` AND filter (repeated params,
  bypasses folder/root scoping); permissions `library:update_all|own` (API keys
  `can_manage_library`); simulator + preview `Tags: N` + `tests/test_simulator_library_tags.py`
- [x] Library variant groups (`/api/v1/library/variant-groups*`, schema v15 adds
  `file_variant_groups` + uses `library_files.variant_group_id|variant_position|variant_target_model`,
  30 tables): 3MF upload classifies sliced output as `file_type: "gcode.3mf"` when the ZIP carries
  a `*.gcode` plate; create (201, >=2 members, at least one model each, duplicate-file/group/model
  errors, default name, explicit `target_model` persisted normalized), by-file and by-id get
  (read_own sees own members only, masked names / `another file` messages), PATCH rename +
  exact-set reorder, add member (appended), remove member (204, dissolves below two live
  members), delete group (204, ungroups files), ownership `library:update_all|own` with
  foreign-member 403; file list `variant_group_id`/`variant_count` always and
  `variant_group_name`/`variant_position`/`variant_group_editable`/`variant_elsewhere` +
  extras appended with `?with_variant_members=true`; simulator + preview `Varianten: N` +
  `tests/test_simulator_variants.py` (queue cross-model variants/photos deferred)
- [x] Library stats + bulk operations (`GET /api/v1/library/stats`, `POST
  /api/v1/library/files/move`, `POST /api/v1/library/bulk-delete`; schema stays v15 / 30
  tables): read-scoped stats (`total_files`, visible `total_folders`, `total_size_bytes`,
  `files_by_type`, `total_prints`, SD `disk_*_bytes`), move (`file_ids`, `folder_id` null =
  root, writable-folder gate, non-owned skipped with structured `skipped_reasons`,
  duplicates processed per occurrence), bulk delete (active files soft-deleted to trash;
  folder ids cascade-delete their subtree, release queue references and count direct active
  files only); ownership `library:update_all|own` / `delete_all|own`; simulator +
  `tests/test_simulator_library_bulk.py`
- [x] Library bulk add-to-queue (`POST /api/v1/library/files/add-to-queue`, schema stays v15 /
  30 tables): `queue:create` gate (API keys `can_queue`), batch `printer_id` / normalized
  `target_model` targeting with active-printer canonical spelling, ownership-scoped file
  visibility, per-file errors (`File not found`, `Not a sliced file...`, unsliced-3MF message,
  `File not found on disk`, G-code mismatch), inferred model via `variant_target_model` /
  metadata, multi-plate `plate_id` (lowest numbered `Metadata/plate_<n>.gcode`), used-filament
  requirements per printed plate, settings-driven defaults (`default_confirm_outcome`,
  `default_*_cali`, `default_vibration_cali`, `default_layer_inspect`, `default_timelapse`),
  review gate `manual_start`, inherited `clears_plate`, max-position append across all queue
  rows; structured 400 when nothing was added; 3MF plate/filament helpers in `bam_threemf`;
  simulator + `tests/test_simulator_library_add_to_queue.py` (notifications/WS job-added
  deferred; printer scope added in a later slice)
- [x] Library folder lookups + markdown readme (`GET /api/v1/library/folders/by-project/{id}`,
  `/by-archive/{id}`, `/folders/{id}/readme`; schema stays v15 / 30 tables): project/archive
  folder lists as `FolderResponse` arrays filtered by read visibility (`by-archive` returns
  `[]` for missing/deleted/invisible archives), readme selection (active `.md` files in the
  folder, own-only for read_own; `README`/`readme` then `description`, else alphabetical
  lower-case filename), 512 KiB cap + UTF-8 replacement, missing file/markdown messages;
  simulator + `tests/test_simulator_library_folder_lookups.py` (markdown uploads need future
  non-3MF file types)
- [x] Archive + library plates + plate thumbnails (`GET /api/v1/archives/{id}/plates`,
  `/archives/{id}/plate-thumbnail/{i}`, `/library/files/{id}/plates`,
  `/library/files/{id}/plate-thumbnail/{i}`; schema stays v15 / 30 tables): plate indices from
  numbered `Metadata/plate_<n>.gcode` else `plate_<n>.json`/`.png` fallback; name/object
  precedence (`plater_name` -> slice_info object -> plate JSON `bbox_objects` ->
  `model_settings` object ids / `Object <id>`); per-plate time/weight/filaments (used flags,
  `slot_id` sort, 1-decimal rounding) and archive-only `bed_type`/`has_gcode`; early-minimal
  shape when a readable ZIP has no plate metadata or library filename isn't `.3mf`; malformed
  `slice_info.config` / bad filament id or `used_m` abort to full empty-plate shape; signed
  plate-thumbnail index serving `Metadata/plate_<n>.png` via the existing media-token/header
  ownership gate; plates also compute `mixed_filaments`/`has_mixed_filaments` (sliced
  per-plate entries with sublayer ratio/gradient recipes, unsliced all project mixes),
  embedded presets, build volume and design/filament-setting overrides; simulator +
  `tests/test_simulator_plates.py`
- [x] Filament requirements + mixed filaments (`GET /api/v1/archives/{id}/filament-requirements`,
  `GET /api/v1/library/files/{id}/filament-requirements`; schema stays v15 / 30 tables):
  slice_info filaments collected per requested `plate_id` (first matching `<plate>` by `index`)
  or across every plate without a filter (document order, duplicates kept), used-flag
  filtering, 1-decimal grams, used_m 0 when empty, tray index, sorted by slot; `full_slots`
  widens to physical project slots (`used_in_plate` false rows without tray index, leftovers
  appended); project_settings fallback with all project physical slots + mixes; mixed slots
  from `<mixed_filament>` entries (first per slot, components, ratios, gradient) with
  `filament_mixed_*` recipes; `variable_layer_height` from `layer_heights_profile.txt`;
  non-3MF library minimal shape; malformed slice_info / invalid UTF-8 / bad filament id or
  used_m keep partial rows (mixed + layer flag survive); query validation + ownership/API-key
  gates; simulator + `tests/test_simulator_filament_requirements.py` (slicer sidecar preview,
  3MF geometry slot scoping and nozzle/rack annotations deferred)
- [x] Plate metadata extras (archives/library `/plates`; schema stays v15 / 30 tables):
  `embedded_printer`/`embedded_process` from `printer_settings_id`/`print_settings_id`
  (string or first non-empty list entry, trimmed); `build_volume` `{x, y, z}` from
  `printable_area` `"XxY"` corner spans + `printable_height` (256 defaults per missing side,
  `null` without area or positive height, also carried in the early-minimal no-plate shape);
  `design_overrides` from `different_settings_to_system[0]` sorted by key with raw values,
  printer-coupled exact/substring rules and preset-defining flags; per-slot
  `design_filament_setting_overrides` for `nozzle_temperature[_initial_layer]` (int 165..360),
  `filament_flow_ratio` (>0..2), `filament_retraction_length` (0..20),
  `filament_max_volumetric_speed` (>0..200) normalised as numeric strings (string/number
  inputs, plain decimals, `nil`/out-of-range/invalid skipped, first usable value, per-slot or
  dual-nozzle `filament_self_index` layout, `{}` for slots without values; wrong
  `different_settings_to_system` length disables both override lists); extras stay on
  malformed `slice_info.config` full-shape aborts; simulator +
  `tests/test_simulator_plate_extras.py`
- [x] Queue bulk update (`PATCH /api/v1/queue/bulk`; schema stays v15 / 30 tables):
  ownership gate `queue:update_all|own`, schema validation for item_ids/printer_id/
  scheduled_time/bools/tri-states/preheat/chamber temperature 0..65/label/billing fields
  (unknown fields ignored, NOT NULL explicit nulls dropped, nullable nulls clear), empty ids
  and no-fields 400s, unique-id fetch (unknown ignored, duplicates deduped), non-pending /
  not-owned / review-gated `manual_start=false` skips, clears_plate pre-check 403 before any
  write, printer rebind (incl. null) clearing target_model/target_location/ams_mapping/
  skip_filament_check with cross-model mismatch skips and same-printer no-op, transactional
  row updates, exact `Updated N items[, skipped ...]` message/count response; simulator +
  `tests/test_simulator_queue_bulk.py` (queue duplicate/batches/variants/todo,
  realtime queue toasts and billing storage deferred)
- [x] Queue duplicate (`POST /api/v1/queue/duplicate`; schema stays v15 / 30 tables):
  `queue:create` gate, 1..500 integer `item_ids` (extra fields ignored, deduped in order),
  visibility via queue read-all/read-own ownership, duplicable statuses (`pending`, `printing`,
  `completed`, `failed`, `cancelled`, `skipped`), active archive/library + read/reprint
  permission checks, skipped cleanup-without-archive rows, SQL clone at max(position)+1 with
  copied file/target/printer/print-options/mappings/overrides/label, fresh `pending` run with
  cleared schedule/run/error fields, model-target jobs dropping scheduler-picked
  printer/ams_mapping/skip_filament_check, held-job `manual_start` reset and review forcing,
  `created_ids` + `skipped_count` over unique ids; simulator +
  `tests/test_simulator_queue_duplicate.py` (batches, variants, budgets, announcements deferred)
- [x] Queue after-failure resume (`POST /api/v1/queue/printer/{id}/resume`,
  `POST /api/v1/queue/model/{model}/resume`; schema stays v15 / 30 tables): `queue:update_all`
  gate, printer existence/404, acknowledgements of `failed`/`aborted` rows with
  `gate_acknowledged=0`, exact `Previous print failed or was aborted` skipped rows restored to
  pending with cleared error/completed_at, URL-decoded normalized model lookup across active
  printers (`{acknowledged, restored}` / `{acknowledged, printers}`), idempotent zero counts;
  simulator + `tests/test_simulator_queue_resume.py`
- [x] Archive delete-impact + named file download (`GET /api/v1/archives/{id}/delete-impact`,
  `/archives/{id}/file/{filename}`; schema stays v15 / 30 tables): related queue row count and
  currently-printing count over `print_queue.archive_id`, stored 3MF download under cosmetic
  URL filename with archive filename disposition and 3MF content type, visibility/read scope
  gates and error paths; simulator + `tests/test_simulator_archive_impact_file.py`
- [x] Archive duplicates + similar (`GET /api/v1/archives/{id}/duplicates`,
  `/archives/{id}/similar`; schema stays v15 / 30 tables): exact hash matches then
  name+hash/name-only similar duplicates with newest-first order and 10-row caps, similar
  list ranked by same print name (100) / same content hash (95) / same filament type (50)
  deduplicated and limited (`limit` validation), own-only creator filtering for read_own,
  soft-deleted exclusion; simulator + `tests/test_simulator_archive_similar.py`
- [x] Archive capabilities (`GET /api/v1/archives/{id}/capabilities`; schema stays v15 / 30
  tables): `has_model` (`*.model` with `<mesh`/`<vertex`), `has_gcode` (`*.gcode` member),
  `has_source` false, `build_volume` from project settings with 256 defaults, `filament_colors`
  from used `slice_info.config` filaments/mixed slots (`#00AE42` gaps) or project settings
  `filament_colour`, invalid ZIP 400/missing file 404/visibility scopes; simulator +
  `tests/test_simulator_archive_capabilities.py`
- [x] Archive no-3MF warning (`GET /api/v1/archives/no-3mf-warning`; schema stays v15 / 30
  tables): 30-day active archive `extra_data.no_3mf_available` detection with reason priority
  (`ftps_cooloff` > `ftp_transfer_failed` > `internal_storage` > `no_external_storage` >
  `internal_history`), malformed/old/deleted rows ignored, ownership/API-key read scopes;
  simulator + `tests/test_simulator_archive_warning.py`
- [x] Archive source 3MF (`POST/GET/DELETE /api/v1/archives/{id}/source`,
  `/source/{filename}`; schema stays v15 / 30 tables): multipart source upload with basename
  `.3mf` + `PK\x03\x04` validation, storage under `<archive dir>/source/` replacing previous
  files, stored-basename/URL-name downloads with 3MF content type, delete clearing
  `source_3mf_path`, capabilities source preference/fallback; simulator +
  `tests/test_simulator_archive_source.py`
- [x] Source slicer tokens + upload-source (`POST /archives/{id}/source-slicer-token`,
  `GET /archives/{id}/source-dl/{token}/{filename}`, `POST /archives/upload-source`; schema
  stays v15 / 30 tables): `source:<id>` reusable 300 s token download route with URL filename
  `.3mf` suffix and missing-disk/archive errors, upload-source matching newest active archive
  by exact `print_name`, filename prefix, then case-insensitive `print_name` substring with
  `_source` derivation and `.3mf`/ZIP validation, `archives:update_all`/`can_manage_archives`
  gates; simulator + `tests/test_simulator_archive_source_tokens.py`
- [x] Archive F3D attachment (`POST/GET/DELETE /api/v1/archives/{id}/f3d`; schema stays
  v15 / 30 tables): `.f3d` multipart upload under `<archive dir>/f3d/` with replacement and
  old-file cleanup, download with octet-stream/stored basename disposition, delete clearing
  `f3d_path`, visibility/ownership/API-key scopes; simulator +
  `tests/test_simulator_archive_f3d.py`
- [x] Archive/library realtime events (`/api/v1/ws`): `archive_created` on archive upload,
  `archive_updated` on PATCH/favorite/delete/source/F3D/upload-source, `library_files_changed`
  on library file/folder/tag/variant/move/bulk/purge/trash mutations (GETs/settings silent);
  simulator + `tests/test_simulator_realtime_archive_library.py`
- [x] Archive reprint deprecation stub (`POST /api/v1/archives/{id}/reprint?printer_id=N`):
  `queue:create` gate (API keys `can_queue`), required signed-int `printer_id` query (`422
  Invalid request`), fixed `410 Direct archive reprint has been removed...` response; simulator
  + `tests/test_simulator_archive_reprint.py`
- [x] Queue start-now + stop DB paths (`POST /api/v1/queue/{id}/start-now|stop`; schema stays
  v15 / 30 tables): ownership/404 checks, start-now 409 not-preheating, stop printing-only
  validation + offline cancellation error/`completed_at`, linked printing archive cancelled
  with `userCancelled` + archive_updated event, API-key scopes; simulator +
  `tests/test_simulator_queue_start_stop.py`
- [x] Queue manual start DB path (`POST /api/v1/queue/{id}/start`; schema stays v15 / 30
  tables): ownership + review gate, pending-only validation, `skip_filament_check` query/flag
  persistence, clears `manual_start`/`filament_short`, claims unowned `created_by_id`,
  returns updated item; simulator + `tests/test_simulator_queue_start.py`
- [x] Archive QR code (`GET /api/v1/archives/{id}/qrcode`): media-token/ownership gate,
  QR PNG over the archive download URL (ECC M, box 10, border 2; default natural size,
  resized for other `size` values), RFC 6266 filename, size validation; simulator +
  `tests/test_simulator_archive_qrcode.py`
- [x] Archive search fallback (`GET /api/v1/archives/search`, `POST /api/v1/archives/search/rebuild-index`):
  LIKE search across print_name/filename/tags/notes/designer/filament_type with
  printer/project/status/paging filters and ownership gates; rebuild-index count message;
  simulator + `tests/test_simulator_archive_search.py`
- [x] Archive project page (`GET/PATCH /api/v1/archives/{id}/project-page`,
  `GET /api/v1/archives/{id}/project-image/{path}`): 3D model metadata with HTML entity
  decoding + mesh skipping, Auxiliaries image lists, media-token image serving, escaped
  PATCH metadata rewrite of stored 3MF ZIP; simulator +
  `tests/test_simulator_archive_project_page.py`
- [x] Archive last-per-printer fallback (`GET /api/v1/archives/last-per-printer`): one
  latest active archive card per printer ordered by started_at/created_at/id within
  ownership scope (no print-log runs yet); simulator +
  `tests/test_simulator_archive_last_per_printer.py`
- [x] Archive CSV export (`GET /api/v1/archives/export`): 34-column whitelist/labels/defaults,
  formula-safe CSV cells, search/printer/project/status/date filters, ownership + API-key
  gates, xlsx missing-openpyxl error; simulator +
  `tests/test_simulator_archive_export.py`
- [x] Archive hash backfill (`POST /api/v1/archives/backfill-hashes`): SHA-256 for rows with
  NULL content_hash, per-id missing-file errors, idempotent; simulator +
  `tests/test_simulator_archive_backfill_hashes.py`
- [x] Archive bulk upload (`POST /api/v1/archives/upload-bulk`): multiple `files` parts with
  per-file validation/error index reports, prefer-filename/printer/ownership rules and
  `archive_created` events; simulator + `tests/test_simulator_archive_upload_bulk.py`
- [x] Archive comparison (`GET /api/v1/archives/compare?archive_ids=...`): 2-5 archive
  field comparison (formatted/raw values, differences) and success/failure correlation
  insights with ownership/API-key gates; simulator +
  `tests/test_simulator_archive_compare.py`
- [x] Archive result photos (`POST/GET/DELETE /api/v1/archives/{id}/photos*`, schema v16 adds
  `print_archives.photos`, still 30 tables): `.jpg/.jpeg/.png/.webp` upload, per-archive
  photos directory, `photos` list in ArchiveResponse, media-token image serving, delete with
  NULL when last photo removed; simulator + `tests/test_simulator_archive_photos.py`
- [x] Archive timelapse video (`POST /api/v1/archives/{id}/timelapse/upload`,
  `GET/DELETE /api/v1/archives/{id}/timelapse`, `POST /api/v1/archives/{id}/media-download-token`,
  `GET /api/v1/archives/{id}/media/dl/{token}/{filename}`, schema v17 adds
  `print_archives.timelapse_path`, still 30 tables): `.mp4/.avi/.mkv` upload, media
  streaming headers/ETag, single-use download tokens, media-token auth; simulator +
  `tests/test_simulator_archive_timelapse.py`
- [x] Print-log table + archive runs (`print_log_entries`, schema v18 / 31 tables, now v19 / 32 with archive merge;
  `GET /api/v1/archives/{id}/runs`): newest-first finished runs, hidden `running` rows,
  archive-photo filtering, single-run estimate fallback; simulator +
  `tests/test_simulator_archive_runs.py`
- [x] Print log API (`GET/DELETE /api/v1/print-log`, `PATCH/DELETE /api/v1/print-log/{id}`,
  `GET /api/v1/print-log/{id}/thumbnail`, schema v18 / 31 tables, v19 / 32 with archive merge): filtering, whitelisted
  sort with NULLs last, paging, classification edits + archive latest-run mirror,
  clear/open-run protection, thumbnail self-heal, ownership/media-token/API-key gates;
  simulator + `tests/test_simulator_print_log.py`
- [x] Archive prints calendar + run timelapse (`GET /api/v1/archives/prints`,
  `GET /api/v1/archives/{id}/runs/{run_id}/timelapse`): ended-run date range over visible
  active archives, per-run timelapse serving with path safety, ETag and media-token gate;
  simulator + `tests/test_simulator_archive_prints.py`
- [x] Archive slim events (`GET /api/v1/archives/slim`): per-run print-log events joined
  with archive estimates, actual-time fallback, date/paging/created_by filters and
  `stats:filter_by_user` gate; simulator + `tests/test_simulator_archive_slim.py`
- [x] Failure analysis (`GET /api/v1/archives/analysis/failures`): rates, rejects/failures
  breakdowns incl. deleted-printer names, 24h histogram, recent failures, weekly trend,
  date/days/project/user filters + `stats:filter_by_user` gate; simulator +
  `tests/test_simulator_failure_analysis.py`
- [x] Stats CSV export (`GET /api/v1/archives/stats/export`): failure-analysis summary with
  reason/filament/printer/weekly-trend sections, `stats:read` + `stats:filter_by_user`
  gates, xlsx stub error; simulator + `tests/test_simulator_stats_export.py`
- [x] Archive quick stats (`GET /api/v1/archives/stats`): per-run counts, time/filament/
  cost/wear totals, filament/printer breakdowns + historic printer names, time accuracy,
  per-print vs total energy mode, date/created_by filters and stats gates; simulator +
  `tests/test_simulator_archive_stats.py`
- [x] Recalculate archive costs (`POST /api/v1/archives/recalculate-costs`): filament
  catalogue/default rate pricing, half-up rounding, latest completed run mirror, Spoolman
  preserve mode, `archives:update_all` gate; simulator +
  `tests/test_simulator_archive_recalculate_costs.py`
- [x] Archive alias resolution and print-file guard (`GET /api/v1/archives/{id}` resolves
  merged ids via `archive_aliases`; `POST /api/v1/archives/{id}/print-file` returns the
  409 conflict for existing print files with ownership/visibility gates); simulator +
  `tests/test_simulator_archive_alias_print_file.py`
- [x] Outcome confirmation links (`GET/POST /api/v1/archives/confirm/{token}/{verdict}`,
  schema v20 adds archive verdict/confirm columns, v21 adds print batches / 34 tables):
  unauthenticated capability
  tokens, HTML prompt/already-answered pages, one-tap self-submit gating, single-use token
  retirement, latest-run archive mirror, external_url link; simulator +
  `tests/test_simulator_archive_confirm.py`
- [x] Archive merge (`GET /api/v1/archives/merge-count|merge-preview`,
  `POST /api/v1/archives/merge`, schema v19 adds `archive_aliases`, now v20 / 32): duplicate
  groups by hash/owner/project, busy/recent/running/queued and conflicting-file skips,
  run/queue/folder moves, photo merge, flattened aliases, soft-delete; simulator +
  `tests/test_simulator_archive_merge.py`
- [x] Library ZIP extraction (`POST /api/v1/library/files/extract-zip`): nested folder
  recreation, ZIP-named folder reuse, flattening, external-folder gates, clears_plate
  permission, per-file errors; simulator + `tests/test_simulator_library_extract_zip.py`
- [x] Non-3MF library uploads (`POST /api/v1/library/files`): generic file_type
  classification, raw storage, gcode embedded thumbnail extraction, small-image thumbnail
  copy, duplicate detection; simulator + `tests/test_simulator_library_non3mf.py`
- [x] Legacy library print 410 stub and static printer stubs (`/printers/usb-cameras`,
  `/printers/developer-mode-warnings`): simulator +
  `tests/test_simulator_library_print_printers_stubs.py`
- [x] Library preview thumbnails (`POST /api/v1/library/files/{id}/preview-thumbnail`):
  client PNG validation (size/dimensions), one-time storage under `library/thumbnails/`,
  file-type/ownership gates; simulator + `tests/test_simulator_library_preview_thumbnail.py`
- [x] Upstream Bambuddy React SPA (host-side build): `scripts/build_spa.py` builds the pinned
  upstream `frontend/` into `.upstream/bambuddy/static`; the simulator auto-serves it at `/`
  (assets MIME/cache, SPA history fallback, `--spa-dir`/`--no-spa`, built-in status preview at
  `/__preview__`); BambuTagger branding overlay (`scripts/apply_spa_branding.py`: logo with
  `Powered by` below the Bambuddy logo in sidebar/login/setup, favicons/PWA icons, sidebar
  GitHub links to this repo); SPA compatibility stubs + archive limit 10000, headless-Chrome
  route smoke test (`scripts/spa_smoke.mjs`), fixture conformance harness
  (`scripts/conformance_report.py`, `docs/upstream/CONFORMANCE.md`); simulator +
  `tests/test_simulator_spa*.py`, `tests/test_conformance_fixtures.py`
- [x] Printer scope for library folder archive links + add-to-queue (#1727): hidden
  out-of-scope links/404s, run-visible archives, add-to-queue printer/model scope; simulator +
  `tests/test_simulator_printer_scope_library.py`
- [x] Printer scope for projects (#1727): scoped archive previews/archive and queue lists/
  timeline/file-progress queue counts, BOM archive links and batch add/remove links; simulator
  + `tests/test_simulator_printer_scope_projects.py`
- [x] Printer scope for archives (#1727): by-run visibility, scoped views, hidden media,
  whole-archive 403s, stats/prints/merge/recalc/backfill/upload scope; simulator +
  `tests/test_simulator_printer_scope_archives.py`
- [x] Filament scope policies (#3522): group allow/block rules in `/auth/me` and user/API-key
  responses (`filament_policies`), `POST /queue` 3MF requirement judging with overrides (403
  naming blocked filaments); simulator + `tests/test_simulator_filament_scope.py`
- [x] Printer scope filtering for WebSocket broadcasts (#1727): per-printer events filtered by
  the token principal's live scope; simulator + `tests/test_simulator_printer_scope_ws.py`
- [x] Printer scope on the print queue (#1727): non-strict list/history/todo/clear/reorder,
  per-item 404s, archive printed-in-scope checks, model-target refusal for restricted API
  keys, scoped batches/duplicate/resume/update/bulk; simulator +
  `tests/test_simulator_printer_scope_queue.py`
- [x] Printer scope on print log, maintenance and inventory AMS assignments (#1727): scoped
  list/clear/export/cleanup, 404 per-id gates, media-token scope, scope-limited move; simulator
  + `tests/test_simulator_printer_scope_routes.py`
- [x] Printer scope core (#1727): group/API-key `printer_ids` validation + persistence (unknown
  ids -> `400 Invalid printers`), restricted-group picks + granted locations and API-key ∩
  owner scope resolution, `/api/v1/printers` + `/api/v1/printer-locations` filtering and
  write guards, `access_code` visibility, printer-delete cleanup; simulator +
  `tests/test_simulator_printer_scope.py`
- [x] External library folders + scan (schema v25 adds `library_files.fs_modified_at`; 50 tables
  since v28 adds `user_otp_codes` + notification + OIDC/token tables):
  `/api/v1/library/folders/external` validation and `/api/v1/library/folders/{id}/scan`
  recursive sync (thumbnails/metadata, hidden filtering, fs mtimes, cleanup, queue/variant
  release); simulator + `tests/test_simulator_library_external_folders.py`; firmware keeps the
  upstream default-disabled response for external mounts (no host env allowlist on P4)
- [x] Finance wallet transactions & ledger: deposit/withdraw/manual charge, transaction
  listings/edit/void, ledger rebuild; simulator + `tests/test_simulator_finance_transactions.py`
- [x] Finance cost centers & wallets (schema v24 / 42 tables adds `cost_centers`,
  `cost_center_members`, `user_wallets`, `wallet_transactions`, `budget_reservations`):
  user defaults, balances/currency, cost-center CRUD/budgets/members, usage/reserved math,
  permission/admin/API-key gates; simulator + `tests/test_simulator_finance_cost_centers.py`
  (`docs/FINANCE.md`)
- [x] Project export/import: `/projects/{id}/export?format=json|zip`, `/projects/import`,
  `/projects/import/file` (JSON/ZIP, linked library files, path safety, scopes); simulator +
  `tests/test_simulator_projects_export.py`
- [x] Project activity: `/projects/{id}/archives`, `/projects/{id}/queue` (owner-scoped),
  `/projects/{id}/file-progress`, `/projects/{id}/timeline`; simulator +
  `tests/test_simulator_projects_activity.py`
- [x] Project extras: templates (list/from-template/create-template with BOM copy), BOM
  endpoints, add/remove archives + add-queue (owner-based row scoping), cover image
  upload/serve/delete with media tokens; simulator + `tests/test_simulator_projects_extras.py`
- [x] Projects core (schema v23 / 37 tables adds `projects` + `project_bom_items`): CRUD,
  priorities/status/URL validation, hierarchy/subtree roll-up stats, quick list stats and
  archive previews, delete reparent/unlink, permission/API-key scopes; simulator +
  `tests/test_simulator_projects.py` (`docs/PROJECTS.md`)
- [x] Cross-model queue variants (`print_queue_variants`, schema v22 / 35 tables): `POST
  /api/v1/queue` `variants` validation/resolution, per-candidate settings/requirements,
  first-model item mirror, quantity copies + auto-batch, response variant summaries;
  simulator + `tests/test_simulator_queue_variants.py`
- [x] Library file photos (`POST/GET/DELETE /api/v1/library/files/{id}/photos*`): stored
  under `library/photos/<id>/`, 10 MB/image allowlist validation, `photos` list and
  `photo_count` in file responses, media-token/ownership gates; simulator +
  `tests/test_simulator_library_photos.py`
- [x] Print batches (`POST/GET /api/v1/queue/batches`, `GET/PATCH/DELETE
  /api/v1/queue/batches/{id}`, `POST /api/v1/queue/batches/{id}/dispatch|ungroup`,
  schema v21 / 34 tables adds `print_batches`/`print_batch_plates`): targets, progress/cost
  roll-up, status refresh, external links, plate-clone dispatch, ungroup/cancel, queue batch
  binding and quantity auto-batching; simulator + `tests/test_simulator_queue_batches.py`
- [x] Queue todo list (`GET /api/v1/queue/todo`): grouped start_staged/restore_file/
  plate_changer_empty entries, name fallbacks, model/location matching, scheduled exclusion,
  permission-dependent can_start and API-key scopes; simulator +
  `tests/test_simulator_queue_todo.py`
- [x] Queue history (`GET /api/v1/queue/history`, `POST /api/v1/queue/history/clear`):
  printer/status/location/label filters, date/name/printer sorting with reverse,
  paging, scoped locations list, ownership/API-key gates and filtered clear (batchless
  `kept=0`); simulator + `tests/test_simulator_queue_history.py`
- [x] Archive plate preview (`GET /api/v1/archives/{id}/plate-preview`): slice_info plate
  index selection with fallbacks to plate_1/thumbnail/any non-small plate PNG,
  invalid-ZIP/not-found errors and media-token gate; simulator +
  `tests/test_simulator_archive_plate_preview.py`
- [x] Phase 1e rest: email OTP, forgot/reset password, SMTP, advanced-auth mode,
  `user_totp.secret` encryption, OIDC provider CRUD (encrypted client secrets),
  LDAP settings/connection test, long-lived camera tokens; live LDAP search/provision +
  OIDC/LDAP login flows still deferred
- [x] Host live printer telemetry in the simulator (`tools/bambu_lan.py`,
  `--live-printers`/`BAM_SIM_LIVE_PRINTERS=1`): read-only MQTT/TLS `pushall` report mapped
  onto `PrinterStatus` (state/progress/layers/temps/AMS trays/vt_tray/SD/Wi-Fi/light) with
  3 s cache and cached/stub fallback; `POST /printers/{id}/refresh-status`; tests in
  `tests/test_simulator_live_printer.py` (firmware live MQTT/FTPS still part of board bring-up)
- [x] Phase 3 software slice: notifications, message templates & background sweepers
  (`docs/NOTIFICATIONS.md`): provider CRUD with write-only secret masking/merge and printer
  scope, test-config/test-all/provider-test, logs list/stats/clear with scope filtering,
  app-message channels + 20/min rate limit, 44 seeded templates + variables/preview/update/reset,
  per-user email preferences, and the 15-minute sweeper (auth token/rate-event/OTP pruning,
  library trash retention, throttled library/archive auto-purges); schema v27 / 47 tables;
  email delivery via the shared SMTP client on the P4 (simulator also delivers HTTP providers);
  simulator + `tests/test_simulator_notifications.py`, `tests/test_simulator_sweepers.py`
- [x] **BuddySearch configuration** (`docs/BUDDYSEARCH.md`): new **Settings → BuddySearch**
  tab directly below WLED (SPA overlay `scripts/spa_overlay/BuddySearchSettings.tsx` injected
  by `scripts/apply_spa_branding.py`), up to 8 hosts like SpoolBuddy, save/remove rows and
  mDNS discovery (`_http._tcp.local` + `GET /api/meta` with `"BuddySearch"` in `name`);
  `GET /api/v1/buddysearch/config`, `PUT/PATCH/POST /api/v1/buddysearch/config`,
  `POST /api/v1/buddysearch/scan` (settings:read / settings:update gates), persisted as JSON
  array in `settings` key `buddysearch_urls` (default `http://bambutagger-buddysearch.local`,
  empty list disables; schema stays v28 / 50 tables); active **Filament/Inventory search**
  results are forwarded (debounced 250 ms in the SPA, coalesced 120 ms on the server) via
  `POST /api/v1/buddysearch/search` (`inventory:read`) to all targets as
  `POST <target>/api/search` with `{"query","ids"}` (max 512 ids; empty search sends
  `{"query":"","ids":[]}` to clear); **device settings** (Location-Format, LED-Optik,
  4 Regale pro Gerät) via `GET/PUT /api/v1/buddysearch/locations` and
  `POST /api/v1/buddysearch/locations/pull` stored in `buddysearch_locations` (auto-pull
  `GET <url>/api/config`, save pushes `PUT /api/config/bambuddy` + `PUT /api/config/led`),
  with working `.local` mDNS resolution on port 5353; firmware `components/bam_buddysearch`
  with managed `espressif/mdns`, simulator stdlib mDNS/probe + worker + locations,
  `tests/test_simulator_buddysearch.py`
- [ ] Phase 2c remaining hardware/companion work: MQTT/FTPS printer connectivity and live
  telemetry (`printer_status`/`get_status`, assignment auto-configure, live queue
  dispatch/scheduler/start/stop against real printers), camera/WLED/drying/plate detection,
  live notification event dispatch, cloud/HA/Spoolman, server-side slicing/geometry
  preview/STL/PDF thumbnails, remaining media routes for library/printer images/icons and
  runtime variant dispatch
- [ ] Remaining `/api/v1/*` routes/models (LDAP/OIDC SSO flows, long-lived tokens, ...) and
  API conformance harness extensions
- [ ] ESP32-C5 Wi-Fi 6 / BLE via ESP-Hosted as second network interface

> Firmware compiles with ESP-IDF 5.5.1 (`idf.py set-target esp32p4 && idf.py build`).
> Hardware runtime verification (SD mount, Ethernet link, SQLite on SD, auth flow, SPA
> serving) is still pending. Build outputs are in `build/` (ignored by git).

## Deploy / microSD bundle / CI

See [docs/DEPLOY.md](docs/DEPLOY.md) for the full deployment flow. Short version:

```powershell
idf.py set-target esp32p4
idf.py build                     # -> build/BambuTagger-BamBuddy-P4.bin
python scripts/build_spa.py      # optional: branded upstream SPA -> .upstream/bambuddy/static
python scripts/build_sd_bundle.py --out dist/bambuddy-sd --zip dist/bambuddy-sd.zip
# copy dist/bambuddy-sd/* to SD:/bambuddy, insert card, flash the board:
idf.py -p COMx flash monitor
python scripts/verify_release.py --skip-git   # static checks used by CI
```

The firmware creates `bambuddy.db`, `.jwt_secret` and `.mfa_encryption_key` on the card at first
boot; back them up together (schema v27 / 47 tables). Persistent data lives only on the microSD
card (`/sdcard/bambuddy`), never in flash.

## Build (ESP-IDF 5.5+)

Requirements: ESP-IDF v5.5.x with the ESP32-P4 RISC-V toolchain (Waveshare BSP examples require
`>= 5.5`).

```powershell
# Windows PowerShell, adapt paths to your ESP-IDF installation
. C:\Users\info\esp\v5.5\esp-idf\export.ps1
idf.py set-target esp32p4
idf.py build
# optional hardware flash / monitor (serial is UART0 via the board's USB-C CH343 at 115200)
idf.py -p COMx flash monitor
```

> **Windows note:** the `esp_sqlite3` Kconfig contains non-ASCII prompts; if `kconfgen` fails
> with a `UnicodeDecodeError`, run the build with `PYTHONUTF8=1` and remove a stale `sdkconfig`
> once (e.g. `set PYTHONUTF8=1` before `export.bat` / `idf.py`). The component manager
> downloads `chunlinboss/esp_sqlite3` into the git-ignored `managed_components/` directory;
> `dependencies.lock` records the resolved version.

For a specific chip revision use the Waveshare revision defaults as described in
[docs/HARDWARE.md](docs/HARDWARE.md). The build produces `build/BambuTagger-BamBuddy-P4.bin` /
`build/BambuTagger-BamBuddy-P4.elf`; partition layout is in `partitions.csv` (two ~7.5 MB OTA
slots).

## Upstream sync / porting workflow

The upstream source is **not vendored**; it is fetched on demand into a git-ignored blobless
cache (`.upstream/bambuddy`). The imported revision is pinned in `upstream.lock.json` and mapped
to local components by `upstream/port-map.json`.

```python
# Is upstream newer than the pin?
python scripts/import_upstream.py check

# Generate a porting report (commits, changed files, handling class, local target) — read only
python scripts/import_upstream.py report --ref main

# Import: fetch newest upstream, write report, update lock, regenerate inventory
python scripts/import_upstream.py import --ref main

# Regenerate inventory/routes for the pinned commit
python scripts/import_upstream.py inventory
```

Generated artifacts:

- `upstream/inventory.json` — file/domain summary of the pinned upstream commit
- `upstream/routes.json` — all FastAPI endpoints (method, path, function, file, line)
- `docs/upstream/INVENTORY.md` — human-readable summary
- `upstream/reports/<date>-<old>..<new>.md` — porting checklist for imported commits

Workflow for a new upstream commit: run `report` → review changed paths by handling class
(`port`, `port-with-adaptation`, `host-only-or-companion`, `upstream-spa`, …) → implement/adapt
the local C++ code at the suggested target → rebuild `frontend` if changed and copy `dist/` to the
SD card → `import` to advance the pin. If `backend/app/core/permissions.py` or `core/auth.py`
changed, run `python scripts/gen_default_groups.py` to refresh
`components/bam_auth/default_groups.json` and `permissions.json`.
More: [docs/UPSTREAM_SYNC.md](docs/UPSTREAM_SYNC.md).

## Repository layout

```text
CMakeLists.txt             ESP-IDF project entry
sdkconfig.defaults         P4 board defaults (16 MB flash, 32 MB PSRAM, FATFS LFN, SQLite, ...)
partitions.csv             two OTA app slots (~7.5 MB each), NVS, coredata
components/
  bam_storage/             SQLite on SD + settings table/subset + DB access helpers (esp_sqlite3)
  bam_auth/                auth core + admin APIs + TOTP 2FA + QR PNG encoder + ws/media tokens
    default_groups.json    generated upstream system groups (seeded into `groups`)
    permissions.json       generated upstream permission catalog + API-key scope map
  bam_domain/              Phase-2 domain: printers, locations, spools, filament catalog, assignments, printer locations
  bam_maintenance/         Phase-2c maintenance: types, per-printer tasks, history, audit log, summary
  bam_archives/            Phase-2c print archives: 3MF ZIP/XML/JSON metadata + thumbnail/gcode extraction, archive CRUD, tags, purge/settings, delete queue guard, gcode
  bam_queue/               Phase-2c print queue: create from archives/library files + bulk add-to-queue, PATCH/cancel/delete/reorder, ownership gates
  bam_library/             Phase-2c library: folders tree/CRUD + access rules, tags + bulk-assign, variant groups, stats/bulk move+delete, managed 3MF uploads (gcode.3mf), list/get/PUT, trash/restore/purge
  bam_notifications/       Phase 3: notification providers/logs/templates, user email preferences, seeded default templates JSON
  bam_buddysearch/         Settings -> BuddySearch config (max 8 hosts), device settings (location format/LED/4 shelves per device), mDNS discovery/resolution + /api/meta and /api/config client, background search forwarder
main/
  board_config.h           pins for ESP32-P4-NANO-WIFI6-DB + app constants
  main.cpp                 boot: NVS, SD layout, Ethernet, SQLite + auth + domain init, SNTP, HTTP
  http_api.h/.cpp          /api/* routes (health, settings, auth, 2fa, admin, domain) + SPA
  ws_hub.h/.cpp            Phase-2c realtime WebSocket hub (/api/v1/ws, token gate, broadcasts)
  sweepers.h/.cpp          Phase 3 background task: auth pruning, trash retention, library/archive auto-purge
  idf_component.yml        managed dependencies chunlinboss/esp_sqlite3 ^0.3.3, espressif/mdns ^1.8.0
docs/
  ARCHITECTURE.md          native port architecture + upstream mapping
  AUTH.md                  auth/admin/2FA contract: endpoints, gate, hashing/JWT/TOTP, limits
  DOMAIN.md                Phase-2 contract: printers, locations, spools, filaments, assignments, printer locations, deviations
  REALTIME.md              Phase-2c contract: /api/v1/ws auth gate, messages, domain broadcast events, deviations
  MAINTENANCE.md           Phase-2c contract: maintenance types/tasks/status, perform/log, summary, deviations
  EXTERNAL_LINKS.md        Phase-2c contract: external sidebar links CRUD + reorder, deferred badge/icon
  ARCHIVES.md              Phase-2c contract: 3MF print archives upload/metadata/ownership, tags, admin purge, delete queue guard, gcode/slicer tokens, deferred routes
  QUEUE.md                 Phase-2c contract: print queue create/filter/patch/cancel/reorder, deferred dispatch
  LIBRARY.md               Phase-2c contract: library files 3MF upload/list/PUT/trash/download/thumbnail, gcode/slicer tokens, folders tree/CRUD/lookups/readme, tags, variant groups, stats/bulk ops + add-to-queue, queue sources
  NOTIFICATIONS.md         Phase-3 contract: notification providers/logs/templates, app messages, user email prefs, sweepers
  BUDDYSEARCH.md           Settings -> BuddySearch config tab, mDNS discovery, Filament search forwarding, storage, permissions
  DEPLOY.md                Build, flash, microSD bundle, backup/restore, verification and CI guide
PROJECTS.md              Phase-2c contract: projects CRUD, hierarchy/tree, stats, archive previews, BOM table
FINANCE.md               Phase-2c contract: finance defaults, cost centers, budgets, balances, ledger tables
  STORAGE.md               SD card layout, SQLite-on-SD rules, data migration
  HARDWARE.md              board specs, pin table, network co-processor
  ROADMAP.md               phased migration plan and feature priority
  UPSTREAM_SYNC.md         branch/import workflow for upstream commits
  SIMULATION.md            host Web-UI simulation + screenshot commands
  NOTIFICATIONS.md         Phase-3 contract: notification providers/logs/templates, app messages, user prefs, sweepers
  screenshots/             README/simulation screenshots
  upstream/INVENTORY.md    generated upstream stats/route list
tools/
  simulate_p4.py           stdlib host simulator (health, settings, BuddySearch config/scan/search, auth/2FA/email/SMTP, admin, domain, maintenance, archives, queue, library, notifications/templates/sweepers, WS hub, schema v28)
  bambu_lan.py             stdlib Bambu LAN client for host live telemetry (MQTT/TLS 8883 + implicit FTPS 990)
  sim_web/index.html       Phase-1d/2 Web-UI preview (auth, admin, domain cards, demo login)
upstream.lock.json         pinned upstream commit + app version
upstream/port-map.json     upstream path -> area/handling/local target rules
upstream/inventory.json    generated file/domain inventory
upstream/routes.json       generated FastAPI route inventory
scripts/import_upstream.py sync/inventory/report tool (stdlib only)
scripts/gen_default_groups.py  regenerates default_groups.json + permissions.json from upstream
scripts/spa_overlay/       tracked SPA overlay sources injected by apply_spa_branding.py (BuddySearchSettings.tsx, BuddySearchLocations.tsx, buddySearchForward.ts)
tests/                     unittest suite (import tooling + simulator auth/2FA/tokens/admin/domain/WS/maintenance/archives(+tags/purge/gcode)/queue/library contract, incl. gcode/slicer tokens, folders/tags/variants/bulk ops/add-to-queue)
scripts/build_spa.py          build upstream SPA + branding overlay into .upstream/bambuddy/static
scripts/apply_spa_branding.py idempotent BambuTagger branding overlay (logo stack, repo links, icons)
scripts/spa_smoke.mjs         headless-Chrome SPA route smoke test (CDP, no npm deps)
scripts/build_sd_bundle.py    stage /sdcard/bambuddy layout (+ optional zip) for deployment
scripts/conformance_report.py fixture vs upstream/routes.json coverage report (docs/upstream/CONFORMANCE.md)
scripts/verify_release.py     fast static checks for CI (compile, JSON, conformance, schema, git whitespace)
scripts/export_readme_pdf.py  headless README -> BambuTagger-BamBuddy-P4.pdf export (run before pushing)
.upstream/                 git-ignored blobless upstream git cache
```

## License

Upstream Bambuddy is licensed under **AGPL-3.0**. This port is intended to be distributed under
the same license; keep the license and attribution notices when porting upstream code or
shipping a network-accessible modified version.
