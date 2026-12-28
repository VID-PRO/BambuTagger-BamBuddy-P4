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

## Phase 1 — Core server & storage foundation (1a–1d core + 1e host slice done, 1e rest open)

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
- [x] **Phase 1d: TOTP two-factor authentication** (contract in `docs/AUTH.md`):
      - `/api/v1/auth/2fa/status`, `/2fa/totp/setup`, `/2fa/totp/enable`, `/2fa/totp/disable`,
        `/2fa/totp/regenerate-backup-codes`, `/2fa/verify`
      - RFC 6238 TOTP (SHA-1, 30 s, 6 digits, ±1 window) with strictly increasing replay counter,
        10 single-use backup codes (passlib hashes), `2fa_attempt` rate-limit bucket
      - login challenge: `requires_2fa`, single-use pre-auth token (`auth_ephemeral_tokens`),
        `2fa_challenge` HttpOnly cookie binding; verify exchanges it for a JWT
      - schema v4 (`user_totp`); simulator + `tests/test_simulator_twofa.py` (RFC vectors)
- [x] **Phase 1e host slice: TOTP QR PNG + opaque ws/media tokens** (contract in `docs/AUTH.md`):
      - `/api/v1/auth/2fa/totp/setup` returns `qr_code_b64` as a base64 PNG (native byte-mode QR
        encoder `components/bam_auth/bam_qr.cpp`: ECC M, versions 1..12, box_size 6, border 2,
        best-mask penalty; ROM miniz PNG writer); `otpauth_uri` stays as the overflow fallback
      - `POST /api/v1/auth/ws-token` (`websocket:connect`) and `POST /api/v1/auth/media-token`
        (authenticated): 60-minute reusable type-isolated tokens in `auth_ephemeral_tokens`,
        JWT-`iat` session dating, API-key id/prefix binding, `principal_may_connect` re-check
        helpers for the Phase-2c `/api/v1/ws` + media routes
      - simulator + `tests/test_simulator_tokens.py`, QR/PNG checks in
        `tests/test_simulator_twofa.py`; host-verified C++ QR matrix/pixels against python-qrcode
- [x] **Phase-1e rest: SMTP, password reset, email OTP, advanced auth, secret encryption**
      (contract in `docs/AUTH.md`): `/auth/smtp` GET/POST + `/auth/smtp/test` (Fernet-locked
      credentials, destination-bound password retention, lwIP/mbedTLS SMTP client),
      `/auth/advanced-auth/enable|disable`, `/auth/forgot-password` + `/confirm` + admin
      `/auth/reset-password` single-use 1 h link tokens with per-email/per-IP rate limits,
      `/auth/2fa/email/*` enable/confirm/disable/send + `method=email` verify with hashed
      10-minute codes (`user_otp_codes`, schema v26 / 43 tables), admin 2FA reset clearing both
      factors, TOTP secret Fernet-compatible encryption at rest (`.mfa_encryption_key`, boot
      migration) and `/auth/encryption-status`; simulator parity + `tests/test_simulator_auth_email.py`
- [x] **OIDC provider management, LDAP settings/test & long-lived camera tokens**
      (schema v28 / 50 tables, `docs/AUTH.md`): OIDC provider CRUD (public/all listings,
      encrypted `client_secret` via Fernet, scopes/claim/group-mapping validation, at most one
      enabled autologin provider, links list/remove, deferred authorize/callback/exchange 503),
      LDAP settings keys in `/api/v1/settings` (bind password write-only) + `/auth/ldap/test`
      TCP connectivity probe + explicit deferred search/provision, long-lived camera tokens
      (`POST/GET /auth/tokens`, `/tokens/all`, `DELETE /auth/tokens/{id}`, `bblt_<prefix>_<secret>`,
      PBKDF2-hashed, 365-day cap, scopes camera_stream/camwall/overlay, verify helper) in
      firmware + simulator; `tests/test_simulator_oidc_ldap_tokens.py`
- [ ] Auth/identity follow-ups still open: LDAP directory search/provision + LDAP/OIDC login
      flows (need live directory/IdP), notification HTTP transports on P4/live dispatch.
 from `upstream/routes.json` and an API conformance
      harness against upstream fixtures (simulator covers health/settings/auth/admin APIs).
- [ ] Native host-side C++ tests for storage/auth logic (current host tests cover the Python
      simulator contract; firmware logic verified by ESP-IDF build + hardware bring-up).
- [ ] Optional Wi-Fi 6 / BLE via ESP32-C5 (ESP-Hosted SDIO) as second network interface.

**Exit criteria:** credentials/auth flow works; settings persist across reboot on SD; SPA
loads from SD and talks to the ported API; core jobs survive network loss.

## Phase 2 — Printers & core inventory (2a + 2b + 2c software slices done; hardware/live printer work open)

- [x] **Phase 2a: domain foundation** (`components/bam_domain`, contract in `docs/DOMAIN.md`):
      - printers CRUD (`/api/v1/printers`, `/api/v1/printers/{id}`; subset of upstream fields,
        no MQTT connection test yet, `printer:*` permissions, `access_code` hidden from API keys)
      - inventory locations CRUD (`/api/v1/inventory/locations`, rename cascade to spool
        `storage_location`, delete blocked while spools are assigned)
      - spool inventory CRUD (`/api/v1/inventory/spools`, `?include_archived=true`), weight
        auto-lock, drying-date semantics, location resolution, validation/defaults
      - schema v5 (`printers`, `locations`, `spool`), simulator + `tests/test_simulator_domain.py`
- [x] **Phase 2b: catalog, lifecycle, assignments & printer locations**
      (contract in `docs/DOMAIN.md`):
      - filament catalog `/api/v1/filament-catalog`: CRUD, `seed-defaults` (9 built-ins,
        idempotent), `calculate-cost`, `by-type/{type}`; `filaments:*` permissions
      - spool lifecycle: `/inventory/spools/{id}/archive|restore|reset-consumed-counter`
        (archive releases AMS slots)
      - AMS assignments: `GET/POST /inventory/assignments`, `DELETE
        /inventory/assignments/{printer_id}/{ams_id}/{tray_id}`; per-slot upsert, `move=true`,
        `SpoolAssignmentResponse` shape (`configured=false`/`printer_offline=true` until MQTT)
      - printer locations `/api/v1/printer-locations`: union with `printers.location`, natural
        sort, style create/patch, rename cascade to printers and `group_locations` grants,
        delete ungrouping, assign; grant-changing writes admin-only under auth (#1727 subset)
      - schema v7 (`filaments`, `spool_assignment`, `printer_locations`; 17 tables), simulator +
        `tests/test_simulator_catalog.py`, Web-UI preview card updated
- [x] **Phase 2c first slice: realtime WebSocket `/api/v1/ws`** (contract in `docs/REALTIME.md`):
      - `CONFIG_HTTPD_WS_SUPPORT` + `PRE_HANDSHAKE_CB_SUPPORT`; `main/ws_hub.{h,cpp}` verifies
        the ws token and `websocket:connect` before the handshake, re-checks after upgrade,
        caps clients at 8, answers JSON ping/pong, validates JSON input, accepts `get_status`
        without a reply until MQTT telemetry exists, closes revoked sessions with 4401
      - domain event hook `bam_domain_set_event_callback` (after commits, outside DB locks):
        `inventory_changed`, `spool_assignment_changed` (target/vacated/freed slots),
        `printer_locations_changed`, `printer_plates_changed`; filament catalog stays silent
      - simulator implements a real stdlib RFC 6455 server with per-broadcast token/permission
        re-validation; `tests/test_simulator_websocket.py`; no initial `printer_status` frames
        (printer-scope filtering added in a later slice)
- [x] **Phase 2c second slice: maintenance tracking** (`components/bam_maintenance`, contract in
      `docs/MAINTENANCE.md`):
      - types CRUD with 9 seeded default types (`restore-defaults`, system name/description
        protection, soft delete), printer maintenance overview/status (hours/days/prints/grams
        intervals, 10 % warning window, due/warning counts, auto-created system rows), item
        patch/assign/remove, `perform` resets with history + audit log (actor identity), log
        paging/age cleanup/entry delete, summary, print-hours offset
      - schema v9 added (`maintenance_types`, `printer_maintenance`, `maintenance_history`,
        `maintenance_log_entries`; schema is now v15 / 30 tables after archives + queue + library/tags), simulator + `tests/test_simulator_maintenance.py`,
        preview maintenance line; CSV exports (`/log/export`, `/printers/{id}/log/export`) and admin 2FA reset (`DELETE /auth/2fa/admin/{user_id}`) included; H3C model types deferred
- [x] **Phase 2c: external sidebar links core** (`/api/v1/external-links` CRUD + `PUT /reorder`,
      permissions `external_links:*`, schema v9 `external_links`/`external_link_badges` (23 tables then),
      simulator + `tests/test_simulator_external_links.py`; badge reporting and custom icons deferred).
- [x] **Phase 2c: print archives core** (`components/bam_archives/`, `/api/v1/archives/*`,
      contract in `docs/ARCHIVES.md`): 3MF multipart upload with ZIP/XML/JSON metadata extraction
      (`Metadata/slice_info.config`, `Metadata/project_settings.config`, PNG thumbnail
      `Metadata/plate_1.png`/`thumbnail.png`), list/get/PATCH (null handling, ranges/enums),
      soft delete + `?purge_stats=true`, favorite toggle, download (attachment/inline),
      thumbnail via media token or header ownership with ETag; ownership gates
      `archives:read|update|delete_all|own` (invisible rows 404), files in `archives/`, schema
      v10 added (`print_archives`, schema is now v11 / 25 tables), simulator + preview archive
      count + `tests/test_simulator_archives.py`; plates/plate thumbnails/bulk/merge/search/
      stats and `archive_created`/`archive_updated` WS events deferred.
- [x] **Phase 2c: archive tags + admin purge + delete queue guard**
      (`/api/v1/archives/tags*`, `/api/v1/archives/purge*`, `docs/ARCHIVES.md`): CSV tag counts
      scoped by ownership, token rename/delete across active archives (trimmed, deduped,
      URL-decoded path, `archives:update_all`), purge preview/execute by last activity
      `COALESCE(completed_at, started_at, created_at)` with favourites kept, printing queue
      items skipped, soft vs `purge_stats=true` hard delete and queue rows cascaded; single
      delete now 409s while related queue items print and removes related queue rows on both
      paths; admin-only `archives:purge` settings persisted under `archive_auto_purge_*`
      (auto-purge sweeper added in Phase 3); simulator + `tests/test_simulator_archives_tags_purge.py`;
      archive stats/plates/merge/search deferred.
- [x] **Phase 2c: G-code extraction + slicer download tokens**
      (`/api/v1/archives/{id}/gcode`, `/api/v1/library/files/{id}/gcode`,
      `POST .../slicer-token`, `GET .../dl/{token}/{filename}`, `docs/ARCHIVES.md` +
      `docs/LIBRARY.md`): lowest-numbered `plate_<n>.gcode` default / exact `?plate=N`
      (zero-padded numbers match, archive route only `Metadata/*.gcode`, library any
      `*.gcode`), 16 MiB cap (`413 G-code too large`), corrupt zip `400 Invalid 3MF file`,
      exact missing/unsupported messages; 5-minute resource-bound `slicer_download` tokens in
      `auth_ephemeral_tokens` (nonce `archive:<id>` / `library:<id>`, pruned on mint,
      multi-use within TTL, token-only download with 403 on wrong resource/expiry);
      ownership read gates (`archives:read_all|own`, `library:read_all|own`), API keys
      `can_read_status`; simulator + `tests/test_simulator_gcode_slicer.py`; slicer upload/slice
      flows remain deferred.
- [x] **Phase 2c: library bulk add-to-queue** (`POST /api/v1/library/files/add-to-queue`,
      `docs/LIBRARY.md` + `docs/QUEUE.md`): `queue:create` gate (API keys `can_queue`), batch
      `printer_id` / normalized `target_model` targeting (canonical active-printer spelling,
      mutual-exclusion + model errors), ownership-scoped visibility, per-file errors incl.
      unsliced/corrupt 3MF and G-code mismatch, inferred target model via
      `variant_target_model`/metadata, multi-plate `plate_id` (lowest numbered
      `Metadata/plate_<n>.gcode`) and per-plate used-filament requirements (slice_info
      `used_g`/slicer flags), settings-driven `default_*` print options + `confirm_outcome`,
      review-gated `manual_start`, inherited `clears_plate`, max-position append across all
      queue rows, structured 400 when nothing was added; `bam_threemf` plate/filament helpers;
      simulator + `tests/test_simulator_library_add_to_queue.py`; job-added announcements
      deferred and printer scope added in a later slice.
- [x] **Phase 2c: library folder lookups + markdown readme**
      (`GET /api/v1/library/folders/by-project/{id}`, `/by-archive/{id}`,
      `/folders/{id}/readme`, `docs/LIBRARY.md`): visible `FolderResponse` arrays ordered by
      name with project/archive links (`by-archive` answers `[]` when the archive is
      missing/deleted/invisible), readme picks active `*.md` (own-only for read_own) by
      README/readme, description, then lower-case filename, caps at 512 KiB and replaces
      invalid UTF-8; simulator + `tests/test_simulator_library_folder_lookups.py`; markdown
      uploads wait for non-3MF file types.
- [x] **Phase 2c: archive + library plates and plate thumbnails**
      (`GET /api/v1/archives/{id}/plates`, `/archives/{id}/plate-thumbnail/{i}`,
      `/library/files/{id}/plates`, `/library/files/{id}/plate-thumbnail/{i}`,
      `docs/ARCHIVES.md` + `docs/LIBRARY.md`): plate indices from numbered
      `Metadata/plate_<n>.gcode` members else `plate_<n>.json`/`.png` fallback; names/objects
      from `model_settings.config` (`plater_name`, `object_id` -> object name / `Object <id>`),
      `slice_info.config` objects, `plate_<n>.json` `bbox_objects`, `"Object <id>"`; per-plate
      predictions/weights/filaments (used flags, sorted, rounded), archive `bed_type`; early
      minimal shape for no plate metadata / non-3MF library files; XML/UTF-8/filament
      conversion errors abort to full empty-plate shape; signed plate-thumbnail index serving
      `Metadata/plate_<n>.png` through the existing media-token/ownership gate; archive-only
      `has_gcode`, no library `bed_type`; mixed filaments/presets/overrides/build volume kept as
      empty/null; simulator + `tests/test_simulator_plates.py`.
- [x] **Phase 2c: filament requirements + mixed filaments**
      (`GET /api/v1/archives/{id}/filament-requirements`,
      `/library/files/{id}/filament-requirements`, `docs/ARCHIVES.md` + `docs/LIBRARY.md`):
      slice_info per-plate/all-plate filaments (used flags, 1-decimal rounding, sorted, tray
      index, `used_in_plate`), `full_slots` widening against project physical slots (unused
      rows without tray index + leftover slots), `project_settings.config` fallback incl. all
      project mixes, `<mixed_filament>` parsing + sublayer ratios/gradient recipes,
      `layer_heights_profile.txt` flag, non-3MF library minimal shape, malformed slice_info /
      bad filament id / bad used_m partial-row abort, query validation, ownership/API-key
      gates; plate `mixed_filaments`/`has_mixed_filaments` populated (sliced per-plate,
      unsliced all project mixes, geometry scoping + sidecar preview + nozzle/rack annotations
      deferred); simulator + `tests/test_simulator_filament_requirements.py`.
- [x] **Phase 2c: plate metadata extras** (archives/library `/plates`,
      `docs/ARCHIVES.md` + `docs/LIBRARY.md`): `embedded_printer` / `embedded_process` from
      `printer_settings_id` / `print_settings_id` (string or first non-empty list entry),
      `build_volume` from `printable_area` spans + `printable_height` (256 defaults when only
      one side is stated, `null` without either; carried into the early-minimal no-plate
      shape), `design_overrides` from `different_settings_to_system[0]` sorted by key with
      `printer_coupled`/`preset_defining` classification and raw values, per-slot
      `design_filament_setting_overrides` for temperature/flow/retraction/volumetric-speed keys
      (numeric string normalisation, ranges, `nil` skip, single-value-per-slot and dual-nozzle
      `filament_self_index` layouts, first usable value, empty object for empty slots; layout
      length guard disables both override lists); project-settings extras survive malformed
      `slice_info.config` aborts; simulator + `tests/test_simulator_plate_extras.py`.
- [x] **Phase 2c: queue bulk update** (`PATCH /api/v1/queue/bulk`, `docs/QUEUE.md`):
      ownership gate (`queue:update_all` / `queue:update_own`), full schema validation
      (item_ids, printer_id, scheduled_time, bools, tri-states, preheat, chamber temp 0..65,
      label, billing fields accepted), empty-ids / no-fields 400s, unique-id row fetch,
      pending + ownership + review-gate skips, clears_plate pre-check 403 before any write,
      printer rebind (incl. null) clearing target/resolved fields with cross-model mismatch
      skips and no-op same-printer case, transactional updates and upstream message/skip
      counts; simulator + `tests/test_simulator_queue_bulk.py`.
- [x] **Phase 2c: printer scope for library folder archive links + add-to-queue** (upstream
      #1727, `docs/LIBRARY.md`): folder archive links resolve only active, ownership-visible
      archives printed in the caller's printer scope (archive printer NULL/own or a run on an
      in-scope printer); hidden links read as null in folder/tree/by-project responses, linking
      an out-of-scope archive -> `404 Archive not found`, by-archive facade -> `[]`;
      add-to-queue `printer_id` scope `404 Printer not found` and restricted-API-key model rule
      `400 A caller limited to certain printers...`; simulator +
      `tests/test_simulator_printer_scope_library.py`.
- [x] **Host SPA build + simulator serving** (`scripts/build_spa.py`, `docs/SIMULATION.md`):
      builds the pinned upstream React/Vite SPA into `.upstream/bambuddy/static` (sparse-checkout
      `frontend/`, `npm ci`, `npm run build`, Safari-16 baseline check); the host simulator
      auto-serves it at `/` and deep routes (assets MIME/cache, traversal-safe file resolution,
      SPA history fallback, `--spa-dir`/`--no-spa`, built-in preview always at `/__preview__`);
      `scripts/apply_spa_branding.py` adds the BambuTagger logo with `Powered by` below the
      Bambuddy logo in sidebar/login/setup and points the sidebar GitHub links to
      `VID-PRO/BambuTagger-BamBuddy-P4`; simulator + `tests/test_simulator_spa.py`.
- [x] **Phase 2c: printer scope for projects** (upstream #1727, `docs/PROJECTS.md`):
      scoped archive previews (strict archive printer scope; stats stay unscoped), project
      archive lists (by-run visibility + scoped archive views), queue lists and file-progress
      queue counts (non-strict queue printer scope), timeline runs/legacy archives/queue
      items, BOM archive links (hidden/null + `400 Archive not found`) and batch
      add/remove-archives/add-queue editable-row scope for JWT users and API keys; simulator
      + `tests/test_simulator_printer_scope_projects.py`.
- [x] **Phase 2c: printer scope for archives** (upstream #1727, `docs/ARCHIVES.md`):
      by-run archive visibility on lists/search/tags/no-3MF-warning/export/backfill and
      detail/media 404s, scoped archive views (latest in-scope run, hidden finish
      photos/timelapse, run energy/wear), media hiding for photos/timelapse/runs, whole-archive
      `403` on non-file PATCH fields/delete/project-page/source/timelapse/F3D/print-file, new
      PATCH printer scope, run-printer scoping on stats/analysis/slim/prints and stats export,
      whole-archive scope for merge/recalculate-costs/upload-source, upload/upload-bulk printer
      scope; simulator + `tests/test_simulator_printer_scope_archives.py`.
- [x] **Phase 2c: filament scope policies** (upstream #3522, `docs/AUTH.md` +
      `docs/QUEUE.md`): group rule cleaning (material uppercase, case-insensitive dedupe),
      `UserResponse.filament_policies` for JWT `/auth/me`, `/users` list/get/create/update and
      API-key `/auth/me` (owner policies), admin/unrestricted -> null, allow/block/canonical
      material (PA-CF family) + filament-id matching, inactive user fail-closed (only
      unidentified filaments allowed); `POST /queue` requirement extraction from archive/library
      3MF files + variants with scheduler-equivalent override judging and 403 `Your group can't
      print with: ...`; simulator + `tests/test_simulator_filament_scope.py`.
- [x] **Phase 2c: printer scope filtering for WebSocket broadcasts** (upstream #1727,
      `docs/REALTIME.md`): per-client principal scope (JWT user or API-key ws token, fail-closed)
      re-resolved from the DB on every broadcast; events with numeric `printer_id` (top-level
      or `archive_created` `data.printer_id`) only reach clients whose scope allows that
      printer; unscoped/null-printer events fan out to all; live group/API-key scope changes
      affect open sockets; simulator +
      `tests/test_simulator_printer_scope_ws.py`.
- [x] **Phase 2c: printer scope for the print queue** (upstream #1727, `docs/QUEUE.md`):
      non-strict scope on list/history/history-clear/reorder/todo with NULL-printer rows kept,
      strict printer filter for todo printer groups, per-item `404 Queue item not found` on
      get/update/delete/cancel/start/start-now/stop, create/update/bulk printer `404 Printer
      not found`, model-target refusal for restricted API keys (`400 A caller limited to
      certain printers...`), archive printed-in-scope check (archive printer or a run on an
      in-scope printer), bulk/duplicate in-scope-only processing, scope-limited reorder/resume,
      batches list/get/update/ungroup/delete/dispatch scope (`404 Batch not found`), batch
      assignment and dispatch clone scope checks; simulator +
      `tests/test_simulator_printer_scope_queue.py`.
- [x] **Phase 2c: printer scope for print log, maintenance and assignments** (`docs/
      PRINT_LOG.md`, `docs/MAINTENANCE.md`, `docs/DOMAIN.md`): print log list/clear non-strict
      scope clauses (NULL-printer rows stay), single-entry patch/delete/thumbnail scope 404s,
      media-token caller scope; maintenance overview/summary/printer-item routes scoped,
      item/history 404s, strict scoped log CSV export + age cleanup, NULL-printer log entry
      hidden from restricted single-delete; AMS assignments list strict filter, create/delete
      scope 404s and scope-limited `move=true` vacancy; simulator +
      `tests/test_simulator_printer_scope_routes.py`.
- [x] **Phase 2c: printer scope core** (upstream #1727, `docs/AUTH.md` + `docs/DOMAIN.md`):
      group/API-key `printer_ids` validation against `printers` (`400 Invalid printers:
      <sorted missing>`) and persistence (`group_printers`, compact JSON); scope resolution
      (restricted groups = picked printers + granted locations, API keys = own list ∩ owner
      scope, fail-closed for deleted/disabled principals); `/api/v1/printers` list/get/update/
      delete filtering (`404` out of scope), grant-changing location move admin guard,
      printer-delete cleanup of API-key ids; `/api/v1/printer-locations` scoped list counts,
      mixed-location `403`, delete intersection, scoped assign; printer `access_code` only for
      auth-off/admin/JWT with `printers:update`; simulator + `tests/test_simulator_printer_scope.py`.
      Remaining route families, WebSocket scope filtering and filament policies were completed
      in later slices.
- [x] **Phase 2c: external library folders + scanning** (`POST
      /api/v1/library/folders/external`, `POST /api/v1/library/folders/{id}/scan`,
      `docs/LIBRARY.md`): allowlist/reserved-path validation + disabled default, shared
      external folder creation, recursive scan with nested external subfolders, extension
      whitelist, hidden filtering, 3MF/G-code/image thumbnails + metadata, fs mtimes,
      vanished-file/empty-subfolder cleanup and queue reference release; simulator +
      `tests/test_simulator_library_external_folders.py`; firmware keeps the upstream
      default-disabled create response (no host env allowlist on the P4).
- [x] **Phase 2c: finance wallet transactions & ledger** (`docs/FINANCE.md`):
  me/all/user transaction lists (running personal balances), deposits/withdrawals,
  manual print charges, transaction edit/void, `repair_wallet_ledger_internal`-equivalent
  rebuild, insufficient balance errors; simulator +
  `tests/test_simulator_finance_transactions.py`.
- [x] **Phase 2c: finance cost centers & wallets** (schema v24 / 42 tables adds
      `cost_centers`, `cost_center_members`, `user_wallets`, `wallet_transactions`,
      `budget_reservations`; `components/bam_finance/`, `docs/FINANCE.md`): per-user finance
      defaults (wallet + private cost center + membership), wallet/user balances with
      currency setting, my cost centers, admin cost-center list/get/create/update/budgets/
      members/delete, budget usage/reserved calculation (reservations + open queue
      estimates + monthly reset window), finance permission/admin gates and API-key rules;
      simulator + `tests/test_simulator_finance_cost_centers.py`.
- [x] **Phase 2c: project export/import** (`docs/PROJECTS.md`): JSON + ZIP export
      (project.json + linked library files/thumbnails, library read scopes), JSON import
      validation + BOM/folder linking, ZIP/JSON file import with file classification and
      path-traversal rejection; simulator + `tests/test_simulator_projects_export.py`.
- [x] **Phase 2c: project activity** (`docs/PROJECTS.md`): project archive/queue listings
      with owner-based scopes, file-progress run/queue resolution counters, timeline events
      (runs, legacy archives, queue items, ordering/limit/scope); simulator +
      `tests/test_simulator_projects_activity.py`.
- [x] **Phase 2c: project extras** (`docs/PROJECTS.md`): templates list/from-template/
      create-template with BOM copy, BOM endpoints with archive-name visibility, add/remove
      archives + add-queue with owner-based row scoping (API keys act with owner rights),
      cover image upload/serve(media token)/delete; simulator +
      `tests/test_simulator_projects_extras.py`.
- [x] **Phase 2c: projects core** (schema v23 / 37 tables adds `projects` +
      `project_bom_items`, `components/bam_projects/`, `docs/PROJECTS.md`): list with quick
      stats + scoped archive previews + status filter, create/get/PATCH/delete, priorities/
      statuses/URL validation, parent/descendant tree with cycle guard and subtree roll-up
      stats, print-log run/queue/BOM aggregates, delete reparent/unlink, `projects:*`
      permission and API-key scopes; simulator + `tests/test_simulator_projects.py`.
- [x] **Phase 2c: library ZIP extraction** (`POST /api/v1/library/files/extract-zip`):
      `.zip` upload, nested folder recreation (`preserve_structure`), ZIP-named folder
      (`create_folder_from_zip`, reusable), flat extraction, external-folder gates,
      `clears_plate` permission, per-file errors, per-file classifier/storage; simulator +
      `tests/test_simulator_library_extract_zip.py`.
- [x] **Phase 2c: non-3MF library uploads** (`POST /api/v1/library/files`): generic
      extension classification, raw storage/download, SHA-256 duplicates, `.gcode` embedded
      thumbnail extraction, small-image thumbnail copy, metadata null; simulator +
      `tests/test_simulator_library_non3mf.py`.
- [x] **Phase 2c: legacy print + printer static stubs** (`POST
      /library/files/{id}/print` 410 deprecation; `/printers/usb-cameras` empty cameras;
      `/printers/developer-mode-warnings` empty list): simulator +
      `tests/test_simulator_library_print_printers_stubs.py`.
- [x] **Phase 2c: library preview thumbnails** (`POST
      /api/v1/library/files/{id}/preview-thumbnail`): client-rendered PNG validation,
      `library/thumbnails/<32hex>.png` one-time storage, file-type/ownership gates; simulator +
      `tests/test_simulator_library_preview_thumbnail.py`.
- [x] **Phase 2c: cross-model queue variants** (`print_queue_variants`, schema v22 / 35
      tables): `POST /queue` `variants` parsing/validation/resolution, first-model mirror,
      per-candidate plate/AMS/nozzle/overrides/requirements/clears plate, quantity copies
      and auto-batch, response summaries; simulator +
      `tests/test_simulator_queue_variants.py`.
- [x] **Phase 2c: library file photos** (`POST/GET/DELETE
      /api/v1/library/files/{id}/photos*`): 8-hex named photos under
      `library/photos/<id>/`, 10 MB limit, `photos` list and `photo_count` in
      responses, media-token/ownership gates; simulator +
      `tests/test_simulator_library_photos.py`.
- [x] **Phase 2c: print batches** (`POST/GET /queue/batches*`, `PATCH/DELETE
      /queue/batches/{id}`, `POST /queue/batches/{id}/dispatch|ungroup`, schema v21 / 34
      tables adds `print_batches` + `print_batch_plates`): order targets, progress/cost
      roll-ups, status refresh, external link uniqueness, plate-clone dispatch, ungroup/cancel,
      queue `batch_id` binding and quantity auto-batching; simulator +
      `tests/test_simulator_queue_batches.py`.
- [x] **Phase 2c: queue todo** (`GET /queue/todo`, `docs/QUEUE.md`): grouped
      start_staged/restore_file/plate_changer_empty entries, archive/library/id names,
      static printer/model/location matching, scheduled/printing exclusion and
      permission/API-key dependent can_start (live-state kinds omitted); simulator +
      `tests/test_simulator_queue_todo.py`.
- [x] **Phase 2c: queue history** (`GET /queue/history`, `POST /queue/history/clear`,
      `docs/QUEUE.md`): history statuses, printer/status/location/label filters (escaped
      substring), date/name/printer sorting + reverse, paging, scoped locations list,
      filtered clear with batchless kept=0, ownership/API-key gates; simulator +
      `tests/test_simulator_queue_history.py`.
- [x] **Phase 2c: queue duplicate** (`POST /api/v1/queue/duplicate`, `docs/QUEUE.md`):
      `queue:create` gate, 1..500 integer ids deduped preserving order, visibility (queue
      read-all / read-own + ownership), duplicable statuses, active archive/library and
      read/reprint permission checks, clone via SQL SELECT copying file/target/printer/
      options/mappings/overrides/label with fresh pending run, cleared schedule/run fields,
      consecutive max(position)+1 placement, model-target clones dropping scheduler-picked
      printer/ams mapping/skip flag, held-job `manual_start` reset and review-related
      `manual_start` forcing; simulator + `tests/test_simulator_queue_duplicate.py`.
- [x] **Phase 2c: queue resume after failure** (`POST /api/v1/queue/printer/{id}/resume`,
      `POST /api/v1/queue/model/{model}/resume`, `docs/QUEUE.md`): `queue:update_all` gate,
      printer existence 404, `gate_acknowledged` ack of failed/aborted rows, exact
      previous-success skipped-to-pending restore (printer route only), URL-decoded normalized
      model lookup over active printers, `{acknowledged, restored}` / `{acknowledged, printers}`
      responses; simulator + `tests/test_simulator_queue_resume.py`.
- [x] **Phase 2c: archive delete-impact + named file download**
      (`GET /api/v1/archives/{id}/delete-impact`, `/archives/{id}/file/{filename}`,
      `docs/ARCHIVES.md`): related queue item / currently-printing counts, cosmetic URL filename
      serving stored 3MF bytes with archive filename disposition, ownership/read-scope gates
      and error paths; simulator + `tests/test_simulator_archive_impact_file.py`.
- [x] **Phase 2c: archive duplicates + similar** (`GET /api/v1/archives/{id}/duplicates`,
      `/archives/{id}/similar`, `docs/ARCHIVES.md`): exact content-hash duplicates plus
      name+hash similar duplicates, similar comparison by print name/hash/filament type with
      scores, ordering, limits/dedupe, visibility scoping; simulator +
      `tests/test_simulator_archive_similar.py`.
- [x] **Phase 2c: archive capabilities** (`GET /api/v1/archives/{id}/capabilities`,
      `docs/ARCHIVES.md`): mesh/gcode member detection, slice-info filament and mixed-slot color
      extraction with project-settings fallback, project-settings build volume (256 defaults),
      invalid ZIP/missing file and visibility/read-scope paths; simulator +
      `tests/test_simulator_archive_capabilities.py`.
- [x] **Phase 2c: archive no-3MF warning** (`GET /api/v1/archives/no-3mf-warning`,
      `docs/ARCHIVES.md`): 30-day active archive scan of `extra_data.no_3mf_available`
      with reason priority ranking and ownership/read scopes; simulator +
      `tests/test_simulator_archive_warning.py`.
- [x] **Phase 2c: archive source 3MF upload/download/delete**
      (`POST/GET/DELETE /api/v1/archives/{id}/source`, `/source/{filename}`,
      `docs/ARCHIVES.md`): multipart source upload with `.3mf`/ZIP-header validation,
      `source/` storage replacing old files, plain/named downloads with stored/URL filename
      dispositions, delete/clear, capabilities source precedence/fallback; simulator +
      `tests/test_simulator_archive_source.py`.
- [x] **Phase 2c: source slicer tokens + upload-source-by-name**
      (`POST /archives/{id}/source-slicer-token`, `GET /archives/{id}/source-dl/{token}/{filename}`,
      `POST /archives/upload-source`, `docs/ARCHIVES.md`): `source`-bound short-lived tokens
      and token-authenticated source downloads, name matching (exact/prefix/substring,
      `_source` derivation, newest active archive, `.3mf`/ZIP validation) with
      `archives:update_all`/API-key scope; simulator +
      `tests/test_simulator_archive_source_tokens.py`.
- [x] **Phase 2c: archive/library realtime events** (`archive_created`, `archive_updated`,
      `library_files_changed` via `/api/v1/ws`, `docs/REALTIME.md`): archive upload/patch/
      favorite/delete/source/F3D/upload-source and library mutation broadcasts; simulator +
      `tests/test_simulator_realtime_archive_library.py`.
- [x] **Phase 2c: queue manual start DB path** (`POST /queue/{id}/start`, `docs/QUEUE.md`):
      ownership/claim, review gate, pending-only check, `skip_filament_check` query/flag,
      `manual_start`/`filament_short` clear, updated item response; simulator +
      `tests/test_simulator_queue_start.py`.
- [x] **Phase 2c: queue start-now + stop DB paths** (`POST /queue/{id}/start-now`,
      `/stop`, `docs/QUEUE.md`): ownership/404/preheat 409, printing-only stop validation,
      offline cancellation queue/archive reconciliation + archive_updated event; simulator +
      `tests/test_simulator_queue_start_stop.py`.
- [x] **Phase 2c: archive alias resolution + print-file guard**
      (`GET /archives/{id}` resolves merged ids via `archive_aliases`; `POST
      /archives/{id}/print-file` ownership/visible 409 guard since P4 archives always
      have a print file): simulator + `tests/test_simulator_archive_alias_print_file.py`.
- [x] **Phase 2c: outcome confirmation links** (`GET/POST /archives/confirm/{token}/{verdict}`,
      schema v20 / 32 tables adds archive `user_verdict_at`, `confirm_requested`, `confirm_token`,
      `confirm_token_used_at`): unauthenticated capability tokens on runs/archives, HTML prompt
      and already-answered pages, tap/Unattended fetch self-submit gating, single-use token
      retirement, latest-run archive mirror, external_url link; simulator +
      `tests/test_simulator_archive_confirm.py`.
- [x] **Phase 2c: archive merge** (`GET /archives/merge-count`, `GET /archives/merge-preview`,
      `POST /archives/merge`, schema v19 / 32 tables adds `archive_aliases`): duplicate groups
      by hash/owner/project, busy (printing/recent/running/queued) and conflicting-file skips,
      run/queue/library-folder moves, photos merge, flattened aliases, soft-delete; simulator +
      `tests/test_simulator_archive_merge.py`.
- [x] **Phase 2c: archive plate preview** (`GET /archives/{id}/plate-preview`): slicer
      plate image heuristic with slice_info index, fallback candidates/any non-small plate,
      invalid ZIP/not-found/missing-file errors, media-token gate; simulator +
      `tests/test_simulator_archive_plate_preview.py`.
- [x] **Phase 2c: recalculate archive costs** (`POST /archives/recalculate-costs`):
      filament catalogue/default-rate pricing with half-up rounding, latest completed run
      cost mirror, Spoolman preserve mode, `archives:update_all` gate; simulator +
      `tests/test_simulator_archive_recalculate_costs.py`.
- [x] **Phase 2c: archive quick stats** (`GET /archives/stats`): counts, time/filament/cost/
      wear sums, filament/printer breakdowns + historic printer names, time accuracy with
      band filter, per-print vs total energy mode, date/user filters and stats gates;
      simulator + `tests/test_simulator_archive_stats.py`.
- [x] **Phase 2c: stats CSV export** (`GET /archives/stats/export`): failure-analysis CSV
      summary with reason/filament/printer/trend sections, days/filter params, `stats:read`
      and `stats:filter_by_user` gates, xlsx missing-openpyxl error; simulator +
      `tests/test_simulator_stats_export.py`.
- [x] **Phase 2c: failure analysis** (`GET /archives/analysis/failures`): failure/yield
      rates, rejects/failures by reason/filament/printer (historic name fallback), 24h
      histogram, recent failures, weekly trend, date/days/project/user filters and
      `stats:filter_by_user` gate; simulator + `tests/test_simulator_failure_analysis.py`.
- [x] **Phase 2c: archive slim events** (`GET /archives/slim`): per-run print-log events
      joined with archive time estimates, duration fallback, date/limit/offset/created_by
      filters + `stats:filter_by_user` gate and ownership pinning; simulator +
      `tests/test_simulator_archive_slim.py`.
- [x] **Phase 2c: archive prints calendar + run timelapse** (`GET /archives/prints`,
      `GET /archives/{id}/runs/{run_id}/timelapse`): UTC-day ended-run calendar ordered by
      run id with archive visibility, run-owned timelapse path safety/headers/media-token
      gate; simulator + `tests/test_simulator_archive_prints.py`.
- [x] **Phase 2c: print log API** (`/api/v1/print-log*`): list with search/printer/user/status/
      date filters, whitelisted sort + NULLs last, paging, deleted archive ids; PATCH
      failure_reason/status/notes with vocab validation + archive latest-run mirror; single
      delete, clear (running rows untouched), thumbnail serving with stale-path self-heal;
      simulator + `tests/test_simulator_print_log.py`.
- [x] **Phase 2c: print log table + archive runs** (`print_log_entries`, schema v18, 31
      tables; `GET /archives/{id}/runs`): full upstream entry column set, hidden `running`
      rows, newest-first ordering, archive-photo filtering, single-run estimate fallback;
      simulator + `tests/test_simulator_archive_runs.py`.
- [x] **Phase 2c: archive timelapse video** (`POST /archives/{id}/timelapse/upload`,
      `GET/DELETE /archives/{id}/timelapse`, `POST /archives/{id}/media-download-token`,
      `GET /archives/{id}/media/dl/{token}/{filename}`, schema v17 adds
      `print_archives.timelapse_path`; still 30 tables): `.mp4/.avi/.mkv` upload, media
      streaming headers/ETag, single-use download tokens with plain-text errors; simulator +
      `tests/test_simulator_archive_timelapse.py`.
- [x] **Phase 2c: archive result photos** (`POST/GET/DELETE /archives/{id}/photos*`, schema v16
      adds `print_archives.photos` column; still 30 tables): `.jpg/.jpeg/.png/.webp` upload,
      per-archive photo files, photos array in ArchiveResponse, media-token serving, delete
      prune/null when empty; simulator +
      `tests/test_simulator_archive_photos.py`.
- [x] **Phase 2c: archive comparison** (`GET /archives/compare`): 2-5 archive field
      comparison with formatted values/raw values/differences and success/failure correlation
      insights, read-own/read-all visibility and validation messages; simulator +
      `tests/test_simulator_archive_compare.py`.
- [x] **Phase 2c: archive bulk upload** (`POST /archives/upload-bulk`): multi-`files`
      multipart parsing, per-file `.3mf`/ZIP validation, mixed success/error index reports,
      prefer-filename/printer/owner handling and `archive_created` events; simulator +
      `tests/test_simulator_archive_upload_bulk.py`.
- [x] **Phase 2c: archive hash backfill** (`POST /archives/backfill-hashes`): SHA-256 for
      NULL `content_hash` rows with per-id File not found errors, idempotence, soft-deleted
      inclusion; simulator + `tests/test_simulator_archive_backfill_hashes.py`.
- [x] **Phase 2c: archive CSV export** (`GET /archives/export`): validated CSV field
      whitelist/labels/defaults, formulas safely quoted, search/printer/project/status/date
      filters, one row per active archive (no print-log runs), xlsx missing-openpyxl error;
      simulator + `tests/test_simulator_archive_export.py`.
- [x] **Phase 2c: archive last-per-printer** (`GET /archives/last-per-printer`, no print-log
      table required): one latest active archive card per printer ordered by
      `COALESCE(started_at, created_at) DESC, id DESC` within ownership scope; simulator +
      `tests/test_simulator_archive_last_per_printer.py`.
- [x] **Phase 2c: archive project page** (`GET/PATCH /archives/{id}/project-page`,
      `GET /archives/{id}/project-image/{path}`): mesh-skipping metadata parser with repeated
      HTML entity decoding, ZIP list images + verbatim media serving, metadata PATCH with
      HTML-escaped replacement and ZIP rewrite, media-token/ownership gates; simulator +
      `tests/test_simulator_archive_project_page.py`.
- [x] **Phase 2c: archive search fallback** (`GET /archives/search`, `POST /archives/search/rebuild-index`):
      LIKE search across print_name/filename/tags/notes/designer/filament_type with
      printer/project/status/limit/offset and ownership gates, index rebuild count message;
      simulator + `tests/test_simulator_archive_search.py`.
- [x] **Phase 2c: archive QR code** (`GET /archives/{id}/qrcode`): media-token/ownership
      gate, archive download URL, ECC-M QR PNG (box 10, border 2; default natural size,
      resized otherwise), RFC 6266 filename, size validation; simulator +
      `tests/test_simulator_archive_qrcode.py`.
- [x] **Phase 2c: archive reprint deprecation stub** (`POST /archives/{id}/reprint`):
      `queue:create` gate, required `printer_id` query validation, fixed `410` detail;
      simulator + `tests/test_simulator_archive_reprint.py`.
- [x] **Phase 2c: archive F3D attachment** (`POST/GET/DELETE /api/v1/archives/{id}/f3d`,
      `docs/ARCHIVES.md`): `.f3d` upload under `f3d/`, replacement and delete clearing
      `f3d_path`, download with octet-stream/stored disposition, ownership/API-key gates;
      simulator + `tests/test_simulator_archive_f3d.py`.
- [x] **Phase 2c: print queue core** (`components/bam_queue/`, `/api/v1/queue/*`, contract in
      `docs/QUEUE.md`): list with `printer_id` (`-1` unassigned + matching model jobs),
      `target_model`, comma-separated `status`; create from archives with `quantity`,
      `insert_at_top`/`insert_position` shifting, model normalization + active-printer check,
      cross-model G-code gate, review gate (`manual_start` forced without
      `queue:start_unreviewed`/`queue:update_all`), archive ownership + `archives:reprint_*`
      gates, tri-state print options, `ams_mapping`/`filament_overrides`, UTC `scheduled_time`;
      PATCH pending items (null clearing, effective mutual exclusion, G-code gate,
      `printers:clear_plate` for `clears_plate`, review gate for clearing `manual_start`),
      cancel, delete (`printing` blocked), reorder; ownership gates `queue:*_all|own`
      (GET hides others as 404, PATCH/DELETE/cancel 403 own-only messages); schema v11
      (`print_queue`, 25 tables), simulator + preview `Queue: N (M offen)` +
      `tests/test_simulator_queue.py`; dispatch/start/stop, scheduler, batches, variants,
      bulk/duplicate/history/todo/batches/cross-model variants implemented (variant rows clone on
duplicate; runtime variant dispatch deferred); queue WS events deferred.
- [x] **Phase 2c: library files core** (`components/bam_library/`, `/api/v1/library/files*`,
      contract in `docs/LIBRARY.md`): managed 3MF upload (filename validation, metadata +
      thumbnail extraction via `bam_threemf`, `print_name` stripped, SHA-256 duplicate
      detection, `clears_plate`), list filters, FileResponse get with duplicates, PUT
      (`filename`/notes/`external_url`/`clears_plate`; null ignored), soft delete to trash,
      download, media-token/header thumbnail; ownership `library:read|update|delete_all|own`
      + `library:upload`, preview `Library: N`; queue `library_file_id` sources (read_all/own
      gate, G-code gate from metadata, engine-field enrichment, inherited `clears_plate`);
      schema v12 added (`library_files`; now v15 / 30 tables), simulator +
      `tests/test_simulator_library.py`; tags/trash restore/non-3MF/slicer tokens
      deferred.
- [x] **Phase 2c: library folders** (`/api/v1/library/folders*`, schema v13 adds
      `library_folders`, `docs/LIBRARY.md`): nested tree with file counts and bubbled
      `latest_activity_at`, create/get/PUT/DELETE, parent moves with self/cycle checks,
      `project_id`/`archive_id` links (linkable-archive visibility), `shared` flag, ownership
      read_own visibility (own + shared + folders with own live files + ancestors),
      `can_write`/`can_rename`/`can_delete`, upload `?folder_id=` / file PUT `folder_id` with
      writable-folder gates, cascade delete removing files/thumbnails/rows and releasing queue
      references (pending rows cancelled), simulator + `tests/test_simulator_library_folders.py`;
      readme/by-project/by-archive lookups and external folders/scan implemented in later slices.
- [x] **Phase 2c: library trash + admin purge** (`/api/v1/library/trash*`,
      `/api/v1/library/purge*`, `docs/LIBRARY.md`): trash list (`limit`/`offset`,
      `retention_days`, `auto_purge_at`; delete_all sees all, delete_own own rows), restore,
      hard delete + empty trash with bytes/thumbnail unlink and queue reference release
      (pending/skipped rows cancelled with the file name in `error_message`), trash and
      auto-purge settings persisted in `settings`, purge preview + execute (moves active
      files older than the threshold to trash, idempotent); admin-only `library:purge`,
      simulator + `tests/test_simulator_library_trash.py`; background sweeper/auto-purge
      loop added in Phase 3 (`docs/NOTIFICATIONS.md`).
- [x] **Phase 2c: library tags** (`/api/v1/library/tags*`, schema v14 adds `library_tags` +
      `library_file_tags`, now 30 tables, `docs/LIBRARY.md`, #1268): catalog list (`file_count`
      filtered to own active files for read_own), create (201, 409 on case-insensitive
      duplicate), PATCH rename (409/404), DELETE tag (204, associations dropped), bulk-assign
      `add`/`remove`/`replace` scoped to caller-visible active files with idempotent counts,
      file list `tags: [{id, name}]`, cross-cutting `?tag_ids=` AND filter (repeated params,
      bypasses folder/root scoping); mutations require `library:update_all` (API keys
      `can_manage_library`), bulk by `library:update_all|own`; simulator + preview `Tags: N` +
      `tests/test_simulator_library_tags.py`; photos and queue-side variant matching deferred.
- [x] **Phase 2c: library variant groups** (`/api/v1/library/variant-groups*`, schema v15 adds
      `file_variant_groups`, 30 tables, `docs/LIBRARY.md`, #671/#2570): 3MF upload classifies
      `*.gcode`-bearing zips as `gcode.3mf`; create (201, >=2 sliced files with distinct
      normalized target models; explicit `target_model` persisted), by-file / by-id get,
      PATCH rename + exact-set reorder, add member (appended), remove member (204, dissolves
      below two live members), delete group (204, ungroups files); read_own sees own members
      only, masks group names and reports `another file`; ownership `library:update_all|own`
      (foreign-member 403); file list `variant_group_id`/`variant_count` always,
      `variant_group_name`/`variant_position`/`variant_group_editable`/`variant_elsewhere`
      and appended filtered-out members via `?with_variant_members=true`; simulator + preview
      `Varianten: N` + `tests/test_simulator_variants.py`; queue-side cross-model matching and
      photos deferred.
- [x] **Phase 2c: library stats + bulk operations** (`GET /api/v1/library/stats`, `POST
      /api/v1/library/files/move`, `POST /api/v1/library/bulk-delete`, `docs/LIBRARY.md`):
      read-scoped stats (active files/folders/size/by-type/prints + disk bytes), move with
      writable-folder checks, root moves and structured `skipped_reasons` for non-owned files
      (duplicates processed per occurrence), bulk delete (active files soft-deleted to trash;
      folders cascade-deleted with queue reference release and direct-active-file counting);
      ownership `library:update_all|own` / `delete_all|own`, simulator +
      `tests/test_simulator_library_bulk.py`; extract-zip/combine/plates deferred.
- [ ] Printer connectivity (Phase 2c): MQTT status/telemetry client (Bambu local protocol, TLS),
      FTPS file client for print jobs/timelapse, `/printers/{id}/status|connect|disconnect|files`,
      SSDP/ARP/mDNS discovery; assignment auto-configure (live `configured`, `printer_offline`,
      fingerprints, AMS labels).
- [x] 3MF parser (ROM miniz ZIP + XML/JSON metadata + thumbnail), queue core and library
      files/folders core (schema v13, `docs/ARCHIVES.md`, `docs/QUEUE.md`, `docs/LIBRARY.md`);
      remaining: slicer → server upload flow, library sweeper,
      colors catalog, filament presets, K-profiles, suppliers, spool usage history, queue
      scheduler/dispatch and `target_location` rename rewrite.
- [x] WebSocket `/api/v1/ws?token=` gate (ws-token verifier + `principal_may_connect`
      re-checks, domain broadcasts, `docs/REALTIME.md`) and archive thumbnails via `?token=`
      media tokens; remaining: media-serving routes for library/printer images/icons and
      queue/archive WS events.

## Phase 3 — Library, archives, queue, automation

- [x] **Notifications, message templates & background sweepers** (`docs/NOTIFICATIONS.md`):
      provider CRUD (all upstream provider types/flags, secret masking/merge with destination
      checks, printer scope), test-config/test-all/provider-test with email delivery through
      the shared SMTP client (+ simulator HTTP providers), logs list/stats/clear with scope
      filtering, app-message channels + 20/min send gate, 44 seeded templates from generated
      upstream defaults (variables/preview/update/reset), user email preferences, and the
      15-minute sweeper (auth token/rate-event/OTP pruning, library trash retention, throttled
      library/archive auto-purges) in firmware + simulator; schema v27 / 47 tables; tests
      `tests/test_simulator_notifications.py`, `tests/test_simulator_sweepers.py`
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

1. Flash and verify the Phase-2c-slice firmware on the board: SD mount (GPIO45), Ethernet IP101 link
   (address 1, reset 51), SQLite DB creation on SD (schema v28 / 50 tables), settings + auth
   persistence across reboot, PBKDF2 login/API-key/TOTP timing, permission gate with real JWTs,
   domain CRUD (printers/spools/filaments/assignments/printer locations), 3MF archive upload +
   thumbnail serving, queue create/PATCH/reorder over HTTP, library upload/list/PUT/trash and
   folder tree/CRUD/cascade delete, trash/restore/purge, tags/bulk-assign, variant
   groups/with_variant_members, SNTP sync and clock-floor restore.
2. Build the upstream React SPA (`npm ci && npm run build`), copy `dist/` to
   `/sdcard/bambuddy/static/` and verify serving/fallback + login/user/group admin + TOTP +
   printer/spool inventory flow on the device.
3. Phase 2c remaining hardware/companion work: MQTT/FTPS printer connectivity,
   status/telemetry endpoints, assignment auto-configure, live queue scheduler/dispatch/
   start/stop against real printers, camera/WLED/drying/plate detection, notification HTTP
   transports/live event dispatch, server-side slicing/geometry previews/STL/PDF thumbnails
   and remaining library/printer media routes; Phase 1e rest still open: LDAP/OIDC flows.
4. Add API conformance fixtures and CI artifact upload for the P4 firmware.
