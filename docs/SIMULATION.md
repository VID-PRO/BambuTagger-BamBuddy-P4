# Web-UI simulation on the host

The Phase-2b firmware exposes `GET /api/health`, `GET/PUT/PATCH /api/v1/settings`, the auth
core (`/api/v1/auth/status|setup|login|me|logout|disable`), opaque token minters
(`POST /api/v1/auth/ws-token|media-token`), TOTP 2FA
(`/api/v1/auth/2fa/status|totp/setup|totp/enable|totp/disable|totp/regenerate-backup-codes|verify`),
the permission-gated admin API (`/api/v1/api-keys`, `/api/v1/users`, `/api/v1/groups`), the
Phase-2 domain API (`/api/v1/printers`, `/api/v1/inventory/locations`,
`/api/v1/inventory/spools`, `/api/v1/filament-catalog`, `/api/v1/inventory/assignments`,
`/api/v1/printer-locations`), the realtime WebSocket `GET /api/v1/ws?token=<ws-token>` and
static SPA hosting on port 8000. To try the HTTP/Web-UI access
without a flashed ESP32-P4-NANO-WIFI6-DB, a host simulator is included in `tools/`.

## Start

```powershell
python scripts/build_spa.py          # once per upstream frontend change (npm ci && npm run build)
python tools/simulate_p4.py
# -> http://127.0.0.1:8080            upstream Bambuddy SPA (admin / Admin123! in demo state)
# -> http://127.0.0.1:8080/__preview__?demo=1  built-in status preview with demo auto-login
```

Options:

| Option | Default | Meaning |
| --- | --- | --- |
| `--host` | `127.0.0.1` | Bind address (use `0.0.0.0` to reach it from the LAN) |
| `--port` | `8080` | HTTP port (the real firmware uses 8000) |
| `--ip` | `192.168.88.220` | Simulated Ethernet IPv4 reported by `/api/health` |
| `--no-sd` | off | Simulate an unmounted/missing microSD card (safe-mode display, API routes answer 503) |
| `--reset-sim-db` | off | Delete `.sim/bambuddy.db` before start (fresh install, `requires_setup: true`) |
| `--spa-dir` | auto | Directory holding a built upstream SPA (default: `.upstream/bambuddy/static` when `index.html` exists); missing directory falls back to the built-in preview |
| `--no-spa` | off | Force the built-in status preview at `/` instead of the upstream SPA |
| `--live-printers` | off (env `BAM_SIM_LIVE_PRINTERS=1`) | Fetch live Bambu LAN telemetry (MQTT/TLS 8883 via `tools/bambu_lan.py`) for configured printers and expose it through `/printers/{id}/status` + `/refresh-status`; cached 3 s, cached/stub fallback on LAN errors; read-only (`pushall`), FTPS file listing available in the helper |

## Upstream Bambuddy SPA (host build)

The real Bambuddy React SPA (React 19 + Vite) is built host-side and served by the simulator
when present:

```powershell
python scripts/build_spa.py                # sparse-checkout frontend, npm ci, npm run build
python scripts/build_spa.py --skip-install # rebuild only (node_modules already installed)
node scripts/spa_smoke.mjs --base http://127.0.0.1:8080  # headless Chrome route smoke test
python scripts/conformance_report.py --markdown docs/upstream/CONFORMANCE.md
```

- `scripts/apply_spa_branding.py` runs before every build: copies `Logo/klein.png` and
  `Logo/bambutagger.png` into the SPA (`/img/bambutagger_logo.png` / `/img/bambutagger_mark.png`),
  places the BambuTagger logo with a `Powered by` label below the Bambuddy logo in the sidebar
  and on the login/setup pages, points both sidebar-footer GitHub links to
  `https://github.com/VID-PRO/BambuTagger-BamBuddy-P4`, and adds the **BuddySearch** settings
  tab (directly below WLED) from `scripts/spa_overlay/BuddySearchSettings.tsx` plus its locale
  keys (`settings.tabs.buddysearch`, en/de strings).
- The upstream Vite config writes the bundle to `.upstream/bambuddy/static` (`outDir: '../static'`);
  Node >= 22.12 is required (checked by the frontend `engines` field). `.upstream/` stays
  git-ignored.
- With `.upstream/bambuddy/static/index.html` present, `GET /` and deep client routes
  (`/printers`, `/queue`, `/projects/12`, ...) serve the SPA with history fallback; hashed
  assets are served with their MIME types and `Cache-Control: public, max-age=300` (index and
  service-worker files use `no-store`). Requests are resolved inside the SPA directory only.
  Missing assets and traversal attempts answer `404`.
- `GET /__preview__` always serves the built-in status preview (`tools/sim_web/index.html`,
  `?demo=1` fills in the demo admin). `--no-spa` disables the SPA and serves the preview at `/`;
  `--spa-dir <dir>` points at another built SPA directory.
- The SPA login works against the simulator's API subset (`admin / Admin123!` in the demo state)
  and sidebars/cards for ported views such as printers, archives, queue, library, projects,
  maintenance and settings load from the simulated API. Pages that call unported upstream
  features (live MQTT telemetry, slicer jobs, cloud integrations, ...) show their normal empty/
  error states.
- For the ESP32-P4 copy the contents of `.upstream/bambuddy/static/` to
  `/sdcard/bambuddy/static/`; the firmware serves that tree with SPA history fallback and keeps
  its built-in placeholder when `index.html` is absent.

The simulator uses only the Python standard library (`http.server`, `sqlite3`, `hashlib`,
`hmac`, `struct`); no packages to install. It mirrors the firmware contract:

- `GET /api/health` — same JSON schema as `main/http_api.cpp` (`status`, `service`, `board`,
  `firmware_version`, `upstream_target`, `storage`, `database` incl. schema v28 / 50 tables,
  `network`, `uptime_ms`)
- `GET/PUT/PATCH /api/v1/settings` - SQLite-backed settings subset, **permission-gated when
  auth is enabled** (`settings:read` / `settings:update`). Without an SD card / auth storage
  the gated endpoints answer 503 like the firmware.
- **BuddySearch configuration** (Settings tab directly below WLED, details
  [BUDDYSEARCH.md](BUDDYSEARCH.md)): `GET /api/v1/buddysearch/config`,
  `PUT/PATCH/POST /api/v1/buddysearch/config` (up to 8 hosts, JSON array in `settings`
  key `buddysearch_urls`, default `http://bambutagger-buddysearch.local`, empty list
  disables), `POST /api/v1/buddysearch/scan` (mDNS `_http._tcp.local` + `/api/meta`
  verification with `"BuddySearch"` in `name`); `POST /api/v1/buddysearch/search`
  (`inventory:read`) receives the Filament page's active search (`query` + result
  `ids`, debounced in the SPA) and broadcasts `POST <target>/api/search` with
  coalescing (120 ms) and 1.5 s timeouts; empty search clears the highlight.
  **BuddySearch device settings** (Location-Format, LED, 4 shelves per device):
  `GET/PUT /api/v1/buddysearch/locations`, `POST /api/v1/buddysearch/locations/pull`
  (stored under `buddysearch_locations`; auto-pull `GET <url>/api/config`, push
  `PUT /api/config/bambuddy` + `PUT /api/config/led`); `.local` hosts resolve
  via mDNS (`_buddysearch_mdns_resolve_ipv4`, multicast on port 5353).
  Simulator mirrors validation, messages, mDNS probing/resolution, device
  settings and forwarding in stdlib (`tests/test_simulator_buddysearch.py`).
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
  response carries `qr_code_b64` as base64 of an 8-bit grayscale PNG (6 px/module, 2-module
  quiet zone, native byte-mode ECC-M QR versions 1..12) plus the extra `otpauth_uri` field;
  `qr_code_b64` is empty only when the URI exceeds 287 bytes.
- **OIDC providers, LDAP test & long-lived tokens** (Phase 1e rest): `GET/POST
  /api/v1/auth/oidc/providers`, `GET /auth/oidc/providers/all`, `PUT/DELETE
  /auth/oidc/providers/{id}`, `GET /auth/oidc/links`, `DELETE /auth/oidc/links/{provider_id}`,
  OIDC client_secret Fernet encryption + autologin status, LDAP settings keys in
  `/api/v1/settings` (bind password write-only) + `POST /auth/ldap/test` (real TCP probe),
  `/auth/ldap/search|provision` explicit `503` stubs, and long-lived tokens
  (`POST/GET /auth/tokens`, `/auth/tokens/all`, `DELETE /auth/tokens/{id}`,
  `verify_long_lived_token`); OIDC/LDAP login flows return `503`.
- **Notifications, templates & sweepers** (Phase 3, details [NOTIFICATIONS.md](NOTIFICATIONS.md)):
  `GET/POST /api/v1/notifications`, `GET/PATCH/DELETE /notifications/{id}`, `POST
  /notifications/test-config|test-all|{id}/test`, `GET/DELETE /notifications/logs`, `GET
  /notifications/logs/stats`, `POST /notifications/app-message`, `GET
  /notifications/app-message/channels`, `GET /notifications/photos/{name}` (404),
  `GET/PUT /notification-templates[...]` (44 seeded defaults), `GET/PUT
  /user-notifications/preferences`; `run_sweepers(now)` + daemon sweeper thread. Simulator
  email delivery uses `smtplib`; webhook/ntfy/discord/gotify/bark/telegram/pushover/callmebot/
  homeassistant delivery is implemented host-side with SSRF guards (same provider set in
  firmware via lwIP/mbedTLS HTTP(S)); only `notify` is unavailable on the device.
- **SMTP, password reset, email OTP & encryption** (Phase 1e rest) — `GET/POST
  /api/v1/auth/smtp`, `POST /api/v1/auth/smtp/test` (real `smtplib` delivery, e.g. to a local
  fake SMTP server), `POST /api/v1/auth/advanced-auth/enable|disable`, `POST
  /api/v1/auth/forgot-password`, `/forgot-password/confirm`, admin `/auth/reset-password`,
  `POST /api/v1/auth/2fa/email/enable|enable/confirm|disable|send` (+ `method=email` on
  `/2fa/verify`) and `GET /api/v1/auth/encryption-status`. TOTP secrets are Fernet-encrypted
  at rest using `.mfa_encryption_key` (or `MFA_ENCRYPTION_KEY` in the simulator), with legacy
  plaintext migration on `init_db()`; see [AUTH.md](AUTH.md).
- **Opaque ws/media tokens** (Phase 1e) — `POST /api/v1/auth/ws-token` (gate
  `websocket:connect`; API keys need `can_read_status`) and `POST /api/v1/auth/media-token`
  (any authenticated user/valid API key), both returning `{"token": "<32-char url-safe>"}`.
  Tokens live 60 minutes in `auth_ephemeral_tokens`, are reusable and type-isolated; API-key
  ws tokens are bound to the key id/prefix, JWT tokens are dated to the JWT `iat` second and
  expire when the session does (password change). The simulator also mirrors the verification
  helpers `verify_websocket_token_principal` / `verify_media_token` / `principal_may_connect`
  used by the `/api/v1/ws` endpoint below).
- **Maintenance tracking** (Phase 2c, details [MAINTENANCE.md](MAINTENANCE.md)):
  `GET/POST/PATCH/DELETE /api/v1/maintenance/types` (+ `restore-defaults`), `GET
  /maintenance/printers/{id}`, `GET /maintenance/overview|summary`, `PATCH/DELETE
  /maintenance/items/{id}`, `POST /maintenance/items/{id}/perform`, `GET
  /maintenance/items/{id}/history`, `POST /maintenance/printers/{id}/assign/{type_id}`, `GET/DELETE
  /maintenance/printers/{id}/log`, `DELETE /maintenance/log[/{entry}]`, `PATCH
  /maintenance/printers/{id}/hours?total_hours=`; gates `maintenance:read` / `create` / `update` /
  `delete` (API keys: `can_read_status` / `can_manage_maintenance`).
- **Print archives** (Phase 2c, details [ARCHIVES.md](ARCHIVES.md)): `GET/POST
  /api/v1/archives`, `POST /api/v1/archives/upload` (multipart 3MF `file`, `?printer_id=`,
  `?prefer_filename_for_name=`), `GET/PATCH/DELETE /api/v1/archives/{id}` (`?purge_stats=true`),
  `POST /{id}/favorite`, `GET /{id}/download` (`?inline=`), `GET /{id}/thumbnail` (media token
  `?token=` or header ownership, ETag); gates `archives:read|update|delete|create_*` with
  own/all ownership (API keys: `can_read_status` / `can_manage_archives`), delete queue guard
  (`409` while related queue items print) + queue cascade; files in `.sim/archives/`.
- **Archive tags + admin purge** (Phase 2c, details [ARCHIVES.md](ARCHIVES.md)): `GET
  /api/v1/archives/tags` (CSV tag counts scoped by ownership), `PUT/DELETE
  /api/v1/archives/tags/{tag_name}` (rename/remove token across active archives, URL-decoded
  path, `archives:update_all`), `GET /api/v1/archives/purge/preview` + `POST
  /api/v1/archives/purge` (last activity cutoff, favourites kept, printing queue rows skip,
  soft vs `purge_stats=true` hard delete), `GET/PUT /api/v1/archives/purge/settings`
  (`archive_auto_purge_*` keys, admin-only `archives:purge`); host disk usage reported by
  library stats.
- **G-code + slicer tokens** (Phase 2c, details [ARCHIVES.md](ARCHIVES.md) +
  [LIBRARY.md](LIBRARY.md)): `GET /api/v1/archives/{id}/gcode` (`Metadata/*.gcode` only) and
  `GET /api/v1/library/files/{id}/gcode` (any `*.gcode`), `?plate=N` / lowest numbered
  `plate_<n>.gcode` default, `text/plain` responses + 16 MiB cap; `POST .../slicer-token`
  mints a 5-minute `slicer_download` row bound to `archive:<id>` / `library:<id>`; `GET
  .../dl/{token}/{filename}` serves the stored bytes without auth headers (multi-use within
  TTL, wrong resource/expired -> 403).
- **Library bulk add-to-queue** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `POST
  /api/v1/library/files/add-to-queue` (`queue:create`, API keys `can_queue`): batch
  `printer_id` / `target_model` targeting, ownership-scoped visibility, per-file errors
  (missing, unsliced/corrupt 3MF, missing disk, G-code mismatch), inferred target from
  `variant_target_model`/metadata, multi-plate `plate_id`, per-plate used-filament
  requirements, settings-driven print defaults + `confirm_outcome`, review-gated
  `manual_start`, `clears_plate` inheritance, max-position append, structured 400 when nothing
  was added.
- **Print queue** (Phase 2c, details [QUEUE.md](QUEUE.md)): `GET/POST /api/v1/queue` (filters
  `printer_id` incl. `-1`, `target_model`, `status`), `GET/PATCH/DELETE /api/v1/queue/{id}`,
  `POST /{id}/cancel`, `POST /queue/reorder`; create from archives with `quantity`,
  `insert_at_top`/`insert_position`, model normalization + G-code gate, review gate and
  ownership (`queue:*_all|own`, API keys `can_queue`/`can_read_status`). Dispatch/start/stop,
  batches, variants, history/todo/bulk/duplicate are deferred; library-file sources exist.
- **Library files** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `GET/POST /api/v1/library/files`
  (multipart 3MF `file`, `?clears_plate=`, `?folder_id=`), `GET/PUT/DELETE /api/v1/library/files/{id}`,
  `GET /{id}/download`, `GET /{id}/thumbnail` (media token or header ownership); gates
  `library:upload`, `library:read|update|delete_all|own` (API keys `can_manage_library` /
  `can_read_status`); 3MF uploads carrying `*.gcode` classify as `file_type: "gcode.3mf"`;
  files in `.sim/library/`.
- **Library folders** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `GET/POST
  /api/v1/library/folders` (nested tree with file counts/latest activity), `GET/PUT/DELETE
  /api/v1/library/folders/{id}` (rename, parent moves with cycle checks, shared flag, archive
  links, cascade delete that cancels pending queue rows and clears `library_file_id`),
  ownership/shared visibility (`can_write`/`can_rename`/`can_delete`), `?folder_id=` on upload
  and `folder_id` on file PUT; lookups `GET /folders/by-project/{id}` and `/by-archive/{id}`
  (visible `FolderResponse` arrays, `[]` for missing/deleted/invisible archives) and
  `GET /folders/{id}/readme` (README/description/alphabetical active `*.md`, 512 KiB cap,
  UTF-8 replacement).
- **Library trash + admin purge** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `GET/DELETE
  /api/v1/library/trash` (list with `limit`/`offset`, `retention_days`, `auto_purge_at`; empty
  trash in caller scope), `POST /api/v1/library/trash/{id}/restore`, `DELETE
  /api/v1/library/trash/{id}` (hard delete + queue cleanup), `GET/PUT
  /api/v1/library/trash/settings` and `GET /api/v1/library/purge/preview` + `POST
  /api/v1/library/purge` (admin-only `library:purge`); delete_all sees all trashed rows,
  delete_own only own.
- **Library tags** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `GET/POST
  /api/v1/library/tags`, `PATCH/DELETE /api/v1/library/tags/{id}`, `POST
  /api/v1/library/tags/bulk-assign` (`add`/`remove`/`replace`, own-only file scope), file list
  `tags` projection and `?tag_ids=` AND filter; mutations need `library:update_all` (API keys
  `can_manage_library`).
- **Library variant groups** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `POST
  /api/v1/library/variant-groups` (201, >=2 sliced files with distinct normalized target
  models, default name), `GET /variant-groups/{id}` and `/by-file/{file_id}`, `PATCH /{id}`
  (rename / exact-set reorder), `POST /{id}/members`, `DELETE /{id}/members/{file_id}` (204,
  dissolves below two live members), `DELETE /{id}` (204, ungroups files); read_own sees own
  members only + masked names, own-scoped `library:update_all|own` gates; file list
  `variant_group_id`/`variant_count` always plus `variant_group_name`/`variant_position`/
  `variant_group_editable`/`variant_elsewhere` and appended extras with
  `?with_variant_members=true`.
- **Library stats + bulk operations** (Phase 2c, details [LIBRARY.md](LIBRARY.md)): `GET
  /api/v1/library/stats` (active files/folders/size/by-type/prints in caller scope + host
  disk bytes), `POST /api/v1/library/files/move` (`file_ids`, `folder_id` null = root,
  writable-folder checks, own-scope skips non-owned with `skipped_reasons`), `POST
  /api/v1/library/bulk-delete` (files to trash, folders cascade-deleted with direct active
  file counting and queue reference release); `library:update_all|own` /
  `library:delete_all|own`. External folders/non-3MF types and a background sweeper/auto-purge
  loop are deferred.
- **WebSocket `/api/v1/ws?token=<ws-token>`** (Phase 2c-first-slice, details
  [REALTIME.md](REALTIME.md)): RFC 6455 upgrade; with auth enabled the handshake validates the
  ws token and `websocket:connect` (HTTP 403 on refusal, firmware closes before upgrade),
  auth-off accepts anonymous clients. Messages: `{"type":"ping"}` → `{"type":"pong"}`;
  `get_status` is accepted silently (no live MQTT state). Broadcasts mirror upstream:
  `inventory_changed`, `spool_assignment_changed` (target/vacated/freed slots),
  `printer_locations_changed`, `printer_plates_changed`; clients are re-validated on each
  broadcast and dropped with Close 4401 when token/permission/key dies; auth
  setup/disable closes clients.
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
- **Phase 2b domain** (details [DOMAIN.md](DOMAIN.md)):
  - Filament catalog: `GET/POST /api/v1/filament-catalog`, `GET/PATCH/DELETE
    /api/v1/filament-catalog/{id}`, `POST /api/v1/filament-catalog/seed-defaults`,
    `POST /api/v1/filament-catalog/calculate-cost?filament_id=&weight_grams=`,
    `GET /api/v1/filament-catalog/by-type/{type}`; gates `filaments:*` (`filaments:read` maps to
    `can_read_status` for keys, writes are admin-only for keys).
  - Spool lifecycle: `POST /api/v1/inventory/spools/{id}/archive|restore|reset-consumed-counter`.
  - AMS slots: `GET/POST /api/v1/inventory/assignments` (`?printer_id=`),
    `DELETE /api/v1/inventory/assignments/{printer_id}/{ams_id}/{tray_id}`; gates
    `inventory:view_assignments` / `inventory:update`; `configured=false`,
    `pending_config=false`, `printer_offline=true` (no MQTT auto-configure yet).
  - Printer locations: `GET/POST/PATCH /api/v1/printer-locations`, `POST
    /api/v1/printer-locations/delete`, `POST /api/v1/printer-locations/assign`; union of rows
    and `printers.location` in natural order, gates `printers:read` / `printers:update`; group
    grants (`group_locations`) make grant-changing writes admin-only.
- `GET /` — built upstream Bambuddy SPA when `.upstream/bambuddy/static` (or `--spa-dir`)
  exists, with SPA history fallback for extensionless client routes. Otherwise (or with
  `--no-spa`) the built-in status preview (`tools/sim_web/index.html`) is served there and
  always at `/__preview__`: BambuTagger logo from `Logo/`, live `/api/health` and
  `/api/v1/auth/status` data, SQLite status, SD layout preview, raw API response, login form
  and (after login or with `?demo=1`) the admin card (users, groups, API keys) and the Phase-2
  card (printers, storage locations, spools, filament catalog, AMS assignments and printer
  locations).

The simulator DB (`.sim/bambuddy.db`) uses the same schema v28 as the firmware (50 tables), the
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

# Phase 2b: filament catalog, assignments, spool lifecycle, printer locations
Invoke-RestMethod http://127.0.0.1:8080/api/v1/filament-catalog/seed-defaults -Method Post -Headers $h -Body '{}'
$fil = Invoke-RestMethod http://127.0.0.1:8080/api/v1/filament-catalog -Method Post -Headers $h -ContentType 'application/json' `
  -Body '{"name":"Prusament PLA Galaxy","type":"PLA","color_hex":"#1B1B1F","cost_per_kg":29.99}'
Invoke-RestMethod "http://127.0.0.1:8080/api/v1/filament-catalog/calculate-cost?filament_id=$($fil.id)&weight_grams=250" -Method Post -Headers $h -Body '{}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/inventory/assignments -Headers $h
Invoke-RestMethod http://127.0.0.1:8080/api/v1/inventory/spools/1/archive -Method Post -Headers $h -Body '{}'
Invoke-RestMethod http://127.0.0.1:8080/api/v1/printer-locations -Headers $h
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
  replay guard, backup-code consumption/regeneration, cookie binding, 2FA rate limit, QR
  encoder reference vectors and PNG pixel layout
- `tests/test_simulator_oidc_ldap_tokens.py` - OIDC provider CRUD/validation/encrypted
  client_secret/autologin uniqueness/links, LDAP settings masking + TCP connection test +
  deferred search/provision, long-lived token lifecycle (201 plaintext once, hashed DB, scopes,
  list permissions, expiry, revoke, verify helper)
- `tests/test_simulator_notifications.py` - provider CRUD/secret masking+merge/new-type
  handling/printer binding, validation, template list/get/update/reset/preview/variables,
  email test delivery via local fake SMTP, test-all/logs filters/stats/clear, app-message
  channels/rate limit/API-key gate, user email preferences
- `tests/test_simulator_sweepers.py` - auth token/rate-event/OTP pruning, trash retention
  hard-delete, library/archive auto-purge with 24 h throttle, favorites/external/never-printed
  rules, archive purge_stats hard delete
- `tests/test_simulator_live_printer.py` - `tools/bambu_lan.py` report -> `PrinterStatus`
  mapping (AMS/trays/vt_tray/temps/lights), `/status` live fetch + 3 s cache,
  `/refresh-status` bypass/fallback on LAN failure, offline default and permissions
- `tests/test_simulator_auth_email.py` - SMTP settings/validation/password retention and
  test delivery against a local fake SMTP server, advanced-auth admin gate, forgot/reset
  password link flow (single-use, expiry, LDAP exclusion, rate limits), email OTP
  enable/login/verify/disable + attempt/send limits, admin 2FA reset, TOTP Fernet encryption
  + legacy migration + `decryption_broken`, `/auth/encryption-status`
- `tests/test_simulator_tokens.py` — ws/media token minting (auth off, JWT, API key), 60-minute
  expiry/reuse/type isolation, permission gates, API-key prefix binding, outlived sessions,
  password-change token drops and `principal_may_connect` rechecks
- `tests/test_simulator_websocket.py` — real `/api/v1/ws` server + stdlib RFC 6455 client:
  token/permission handshake gate, ping/pong, every domain broadcast payload/order, fan-out,
  re-validation/expiry/revocation closes and auth-toggle closure
- `tests/test_simulator_external_links.py` — sidebar links CRUD, validation, reorder, delete message, permissions
- `tests/test_simulator_maintenance.py` — maintenance types (defaults, CRUD, system protection,
  soft delete/restore), overview/status math (hours/days/prints/grams, due/warning/disabled),
  assign/remove/perform + history + audit log, log paging/cleanup, summary, print-hours offset,
  permissions and HTTP routes
- `tests/test_simulator_archives.py` — 3MF metadata/thumbnail extraction, multipart upload,
  list/get/PATCH validation + null clearing, favorite, soft/hard delete, download, thumbnail
  media-token/ETag gate, own-vs-all ownership, API keys, auth-disabled and SD-missing paths
- `tests/test_simulator_queue.py` - model/G-code/scheduled/tri-state helpers, queue create/list/
  filter/PATCH/cancel/delete/reorder HTTP flow with archive enrichment and insert positioning,
  validation and semantic errors, own-vs-all ownership + review/clears_plate/reprint gates,
  API keys, auth-disabled and SD-missing paths
- `tests/test_simulator_library.py` - library upload/list/get/PUT/trash/download/thumbnail HTTP
  flow (filename/3MF validation, duplicates, filters, metadata), ownership + API-key +
  media-token permissions, queue `library_file_id` integration (G-code gate, enrichment,
  inherited clears_plate, auth gates) and SD-missing paths
- `tests/test_simulator_library_folders.py` - folder CRUD/tree/file assignment/cascade delete
  with file+queue cleanup, upload/PUT folder gates, read_own visibility and `can_*` fields,
  shared folders, delete blockers, API keys and SD-missing paths
- `tests/test_simulator_library_trash.py` - trash list/restore/hard-delete/empty, queue
  cleanup (`error_message`, statuses), trash/auto-purge settings + validation, purge
  preview/execute idempotency, delete_all vs delete_own scopes, admin-only `library:purge`,
  API keys and SD-missing paths
- `tests/test_simulator_library_tags.py` - tag catalog CRUD/validation/duplicates, bulk-assign
  add/remove/replace counts and idempotency, `tags` projection, `tag_ids` AND/browse-bypass
  filter, trash/restore/hard-delete association handling, read_own `file_count` + bulk scope,
  API keys and SD-missing paths
- `tests/test_simulator_variants.py` - 3MF `gcode.3mf` classification, variant group
  create/validation/default names/persisted target models, by-file/by-id get, PATCH
  reorder/rename, member add/remove + dissolve, delete group, soft/hard delete and folder
  cascade interactions, list `with_variant_members` extras/counts/editable, read_own masking
  and "another file" messages, ownership/API-key gates and SD-missing paths
- `tests/test_simulator_library_bulk.py` - stats scoping/counts/size/by-type/prints/disk,
  move validation + folder checks + skipped reasons + root moves, bulk-delete files to trash
  and folder cascades with direct-active counting and queue cleanup, read_own folder
  visibility/stats, ownership + API-key gates and SD-missing paths
- `tests/test_simulator_archives_tags_purge.py` - archive tag counts/ordering, URL-encoded
  rename/dedupe/delete across active archives, read_own scoping + update_all permission, delete
  queue 409 guard + cascade, purge preview/execute (last activity, favourites, soft-deleted
  inclusion in stats mode, printing skip, idempotency), purge settings persistence/defaults/
  validation, API-key scopes and SD-missing paths
- `tests/test_simulator_gcode_slicer.py` - multi-plate gcode selection (`plate_N`, zero-padded,
  unnumbered fallback, Metadata-only vs any-member, corrupt/oversize/missing-file errors),
  slicer token TTL/row shape/resource binding/reuse/expiry/prune/single-use helper, archive
  and library downloads, ownership/API-key permissions and SD-missing paths
- `tests/test_simulator_library_add_to_queue.py` - batch validation/targeting errors, inferred
  vs explicit target models, multi-plate `plate_id` + per-plate filament types (used flags,
  sorted), variant override, print-option/confirm settings, review gate, ownership/API-key
  scopes, partial vs all-failed structured 400, duplicate ids/position append and SD-missing
  paths
- `tests/test_simulator_library_folder_lookups.py` - by-archive/by-project folder lists
  (ordering, archive links/renames, deleted/unknown archives, visibility), readme selection
  priority, 512 KiB truncation, invalid UTF-8 replacement, missing disk/trashed rows,
  ownership/API-key scopes and SD-missing paths
- `tests/test_simulator_queue_resume.py` - printer/model resume gate acknowledgement and
  exact skipped-item restoration, inactive/other-model printers untouched, URL-encoded model
  lookup and normalization, malformed/unknown printer paths, permission/API-key gates and
  SD-missing paths
- `tests/test_simulator_queue_duplicate.py` - `POST /api/v1/queue/duplicate` validation
  (missing/empty/>500/non-int/extra fields), dedupe + unknown ids, duplicable statuses and
  cleanup-without-archive skip, consecutive positions at queue end, full field copy with
  cleared run/schedule fields, model-target clone dropping scheduler printer/mapping/skip flag,
  deleted archive skip, ownership/read-all/own visibility, archive/library permission gates,
  review-gate forced `manual_start`, held-job clearing, API-key `can_queue` scope and
  SD-missing paths
- `tests/test_simulator_queue_variants.py` - cross-model queue variants validation/resolution,
  per-candidate summaries/requirements, quantity copies + auto-batch, duplicate variant
  cloning + candidate-file read gates, library-read ownership
- `tests/test_simulator_spa.py` - built upstream SPA serving: index/assets MIME and cache
  headers, history fallback for deep routes, HEAD, missing assets and traversal rejection,
  `/__preview__` and `--no-spa` fallback
- `tests/test_simulator_spa_api_compat.py` - SPA compatibility endpoints (advanced-auth/LDAP/
  OIDC defaults, printer status/subresources/camera stream token, scope gates, archive list
  limit 10000)
- `tests/test_simulator_spa_smoke.py` - headless-Chrome smoke test of all 17 main SPA routes
  via `scripts/spa_smoke.mjs` (no API >= 400, no JS errors, non-empty render)
- `tests/test_conformance_fixtures.py` - fixture conformance harness replaying
  `tests/fixtures/conformance/api_fixtures.json` against a fresh simulator and validating
  upstream route mappings with `scripts/conformance_report.py` (report:
  `docs/upstream/CONFORMANCE.md`)
- `tests/test_simulator_printer_scope_library.py` - library folder archive-link visibility
  (incl. run-visible archives) and add-to-queue printer/model scope
- `tests/test_simulator_printer_scope_projects.py` - project scope: archive previews, project
  archives/queue lists, scoped archive view, file-progress queue counts, timeline, BOM and
  add/remove links with restricted JWT users and API keys
- `tests/test_simulator_printer_scope_archives.py` - archive scope: by-run visibility, scoped
  views, last-per-printer/search/compare/export/tags/no-3MF-warning, stats/slim/prints/
  analysis/merge/recalc/backfill/duplicates, whole-archive 403s, media hiding and upload scope
- `tests/test_simulator_filament_scope.py` - filament scope policies in user/API-key
  responses and `POST /api/v1/queue` requirement checks (block/allow, material families,
  filament ids, overrides, allow-mode)
- `tests/test_simulator_printer_scope_ws.py` - WebSocket event printer-scope filtering
  (restricted JWT/API-key clients, null-printer/unscoped fan-out, live scope changes)
- `tests/test_simulator_printer_scope_queue.py` - printer scope on the queue (list/history/
  todo/items, create/update/bulk/duplicate, archive/run scope, model-target API-key rule,
  reorder/resume, batches list/get/update/ungroup/delete/dispatch/create)
- `tests/test_simulator_printer_scope_routes.py` - printer scope on print log (non-strict
  list/clear, patch/delete/thumbnail 404s, API-key scope), maintenance (overview/summary/
  printer/item/log cleanup/export) and inventory AMS assignments (list/create/delete,
  scope-limited move)
- `tests/test_simulator_printer_scope.py` - printer scopes: group/API-key printer id
  validation + persistence, restricted group union (picks + locations), API-key ∩ owner
  intersection, `/printers` and `/printer-locations` scope enforcement, location access-change
  admin guard, secret visibility, printer-delete cleanup
- `tests/test_simulator_library_external_folders.py` - external folder create validation
  (allowlist env monkeypatch, reserved roots, duplicate, auth), scan add/remove, metadata/
  thumbnails, hidden filtering, empty subfolder cleanup, queue reference release
- `tests/test_simulator_finance_transactions.py` - wallet deposit/withdraw/manual charge,
  me/all/user transaction listings with personal running balances, transaction edit/void,
  ledger rebuild, insufficient-balance errors and permission gates
- `tests/test_simulator_finance_cost_centers.py` - finance auth/permission/admin/API-key
  gates, user defaults (wallet/private center/membership), balances + currency, cost-center
  CRUD/budgets/members, budget usage/reserved/window math, delete guards
- `tests/test_simulator_projects_export.py` - project JSON/ZIP export with linked folder/file
  visibility scopes, JSON import validation and folder linking, ZIP/JSON file import, path
  traversal rejection, auth gates
- `tests/test_simulator_projects_activity.py` - project archive/queue listings with owner
  scopes, file-progress run/queue counters and scope rules, timeline events (runs, legacy
  archives, queue items, ordering/limit, scope)
- `tests/test_simulator_projects_extras.py` - project templates/from-template copies, BOM
  CRUD/validation + archive link owner visibility, add/remove archives + add-queue row
  ownership (incl. API-key owner semantics), cover image upload/serve/delete + media token
- `tests/test_simulator_projects.py` - project CRUD/validation, hierarchy + roll-up/subtree
  stats (print-log runs, queue, BOM), list previews, delete reparent/unlink, projects
  permission and API-key scope gates, archive preview scoping (read_own/read_all)
- `tests/test_simulator_library_extract_zip.py` - ZIP extraction (nested folders,
  preserve_structure/create_folder_from_zip, flattening, folder reuse, external-folder
  gates, per-file corrupt 3MF errors, clears_plate and API-key/ownership gates)
- `tests/test_simulator_library_non3mf.py` - non-3MF uploads (STL/STEP/PDF/PNG/gcode/
  no-extension/zip) with file_type classification, raw download, hash duplicates, gcode
  embedded thumbnail extraction and small-image thumbnail copy, 3MF validation unchanged
- `tests/test_simulator_library_print_printers_stubs.py` - legacy library print 410
  stub (printer_id validation, queue:create/API-key gates), static usb-cameras and
  developer-mode-warnings stubs + auth gates
- `tests/test_simulator_library_preview_thumbnail.py` - client preview thumbnail PNG
  validation/dimensions/size, one-time storage under library/thumbnails, updated flags,
  file-type and permission gates
- `tests/test_simulator_library_photos.py` - library photo upload/GET/DELETE, extension and
  10 MB limits, stored paths, response photos/photo_count, media-token and ownership gates
- `tests/test_simulator_queue_batches.py` - batch create/list/get/patch/delete/ungroup/dispatch,
  plate targets + progress/costs/status refresh, clone semantics, external link conflicts,
  queue batch binding/auto-batching, ownership/permissions/API keys
- `tests/test_simulator_queue_todo.py` - grouped todo entries (start_staged, restore_file,
  plate_changer_empty), name fallbacks, future/printing/missing-printer exclusion,
  model/location candidate matching, permission-dependent can_start and API-key scopes
- `tests/test_simulator_queue_history.py` - history filters/sorting/reverse/paging/locations,
  wildcard-escaped label search, filtered clear + batchless kept=0, ownership/API-key gates
- `tests/test_simulator_queue_bulk.py` - `PATCH /api/v1/queue/bulk` schema/empty/no-field
  validation, nullable clears vs NOT NULL null-drop, field coercion/application, duplicate and
  unknown ids, non-pending/ownership skips, printer rebind/mismatch/same-printer/null-printer
  resolution clearing, message composition, review-gate and clears_plate pre-check permissions,
  own-only/update-all/API-key gates and SD-missing paths
- `tests/test_simulator_queue_start.py` - queue start flag/query parsing, pending clearing
  skip persistence, status errors, review gate, own-only/unowned claim/ownership, API-key
  scopes and SD-missing paths
- `tests/test_simulator_queue_start_stop.py` - start-now not-preheating 409/ownership/404,
  stop pending/status errors, printing cancellation offline error message + archive
  reconcile/archive_updated event, non-printing archive untouched, own-only/update-all/API-key
  gates and SD-missing paths
- `tests/test_simulator_archive_alias_print_file.py` - merged-id alias resolution on
  `GET /archives/{id}` only (ownership/deleted target), print-file 409 guard, gates
- `tests/test_simulator_archive_confirm.py` - one-tap outcome prompt/already-answered
  HTML pages, tap/Unattended fetch gating, run/archive verdict recording + token retirement,
  non-latest run scope, HTML escaping, external_url link, storage 503
- `tests/test_simulator_archive_merge.py` - merge grouping/count/preview, busy and
  conflicting-file skips, run/queue/photo moves, aliases, request validation, gates/events
- `tests/test_simulator_archive_plate_preview.py` - plate preview selection order,
  slice_info index parsing/fallbacks, invalid/missing ZIP/file errors, media-token gates
- `tests/test_simulator_archive_recalculate_costs.py` - filament/default-rate repricing,
  half-up rounding, latest completed run mirror, Spoolman preserve mode, permission gates
- `tests/test_simulator_archive_stats.py` - `/archives/stats` counts/time/filament/cost/
  wear/accuracy, energy modes, date/created_by filters and stats:read/filter permission gates
- `tests/test_simulator_stats_export.py` - stats CSV export rows/filter/format errors,
  xlsx stub, stats:read + stats:filter_by_user gates and API-key mapping
- `tests/test_simulator_failure_analysis.py` - failure analysis counts/rates/breakdowns/recent/
  weekly trend, deleted-printer names, project soft-delete + user filters, auth/API keys
- `tests/test_simulator_archive_slim.py` - `/archives/slim` per-run events, archive estimate join,
  trusted duration 0, date/limit/created_by filters + stats:filter_by_user gate
- `tests/test_simulator_archive_prints.py` - run timelapse media-token serving + safety checks,
  `/archives/prints` calendar bounds/visibility/paging/API-key gates
- `tests/test_simulator_print_log.py` - `/print-log` list/filter/sort/paging, PATCH
  classification + archive latest-run mirror, DELETE/clear, thumbnail serving/self-heal and
  ownership/media-token/API-key gates
- `tests/test_simulator_archive_runs.py` - archive runs list from print_log_entries, ordering,
  hidden running rows, photos filtering, single-run estimates, ownership + API-key gates
- `tests/test_simulator_archive_timelapse.py` - timelapse upload/get/delete, media types/headers,
  single-use media-download tokens + plain-text errors, media-token/ownership/API-key gates
- `tests/test_simulator_archive_photos.py` - archive photo upload/get/delete lifecycle,
  extension/multipart validation, photos JSON column, media-token and ownership gates
- `tests/test_simulator_archive_compare.py` - archive comparison fields/labels/time
  formatting/differences, success-vs-failure correlation insights, validation, ownership and
  API-key gates
- `tests/test_simulator_archive_upload_bulk.py` - multi-file bulk upload validation/results/
  errors index mapping, prefer filename/printer handling, archive_created events, ownership
  and API-key gates
- `tests/test_simulator_archive_backfill_hashes.py` - SHA-256 backfill for NULL hashes,
  per-id missing-file errors, soft-deleted/empty-path rows, idempotence and permission gates
- `tests/test_simulator_archive_export.py` - CSV export default/custom columns, formula-safe
  cells, filters/search/date bounds, errors, xlsx stub message, ownership + API-key gates
- `tests/test_simulator_archive_last_per_printer.py` - latest active archive per printer,
  started_at precedence/ties/soft-delete fallback, ownership and API-key gates
- `tests/test_simulator_archive_project_page.py` - project-page metadata/entity/mesh parsing,
  image list URLs/bytes/types, PATCH ZIP rewrite/escaping/errors, media-token/ownership gates
- `tests/test_simulator_archive_search.py` - archive LIKE search across all six fields,
  filters/order/paging, validation, ownership/API-key gates; rebuild-index count/messages
- `tests/test_simulator_archive_qrcode.py` - archive QR PNG (default natural size, resized,
  Host header URL, RFC 6266 filename/unicode, 422/500 size errors, media-token/ownership gates)
- `tests/test_simulator_archive_reprint.py` - legacy reprint stub query validation, 410 detail,
  malformed id 404, `queue:create` permission and API-key `can_queue` gates
- `tests/test_simulator_realtime_archive_library.py` - WebSocket delivery of archive_created
  (printer/null), archive_updated on PATCH/favorite/source/F3D/upload-source/delete, and
  library_files_changed for file/folder/trash mutations plus JWT ws-token connection; GETs
  and settings PUTs stay silent
- `tests/test_simulator_archive_f3d.py` - F3D attachment upload/download/delete lifecycle
  (extension validation, path sanitizing, replacement, missing disk/archive, clear errors),
  read/update/delete ownership and API-key scopes, SD-missing paths
- `tests/test_simulator_archive_source_tokens.py` - source slicer tokens (mint errors,
  download filename/suffix/content, resource/archive binding, missing disk/deleted archive),
  upload-source by name (exact, `_source` suffix, URL-encoded query, filename prefix and
  case-insensitive print-name substring fallbacks, newest ordering, deleted skip, validation)
  and permissions/API-key scopes
- `tests/test_simulator_archive_source.py` - source 3MF upload validation/replacement/path
  sanitizing, plain and named source downloads (bytes, content type, dispositions), source
  delete/clear/missing disk, capabilities source precedence/fallback, update/delete/read
  ownership and API-key scopes, SD-missing paths
- `tests/test_simulator_archive_warning.py` - no-3mf fallback warning truthiness, reason
  priority chain, malformed/null extra_data, 30-day window, soft-deleted rows, own-only/read-all
  visibility, API-key scopes and SD-missing paths
- `tests/test_simulator_archive_capabilities.py` - archive capabilities mesh/gcode detection,
  slice filament/mixed color extraction (used_g filter, tool overwrite, #00AE42 gaps), project
  color fallback, build volume default/custom, malformed config/XML, invalid ZIP/missing disk,
  visibility/API-key scopes and SD-missing paths
- `tests/test_simulator_archive_similar.py` - archive duplicates (exact hash ordering, name+hash
  similar, soft-deleted exclusion, empty reference) and similar (name/hash/filament score order,
  dedupe, limits including 0/negative/invalid, metadata shapes), visibility scoping for
  read_own/read_all, API-key scopes and SD-missing paths
- `tests/test_simulator_archive_impact_file.py` - archive delete-impact queue counts/printing
  count, soft-deleted/unknown/malformed archives, named file downloads (cosmetic URL names,
  stored filename disposition/content type/bytes, missing disk/segment/archive), ownership and
  API-key read scopes, SD-missing paths
- `tests/test_simulator_filament_requirements.py` - slice_info filament requirements (all-plate
  document order, plate filter, used flags/sorting/rounding, mixed slots + recipes), full_slots
  widening/unused rows/leftover slots, project_settings fallback and project-only mixes,
  variable layer height profile, non-3MF library shortcut, invalid ZIP / malformed XML /
  invalid UTF-8 / bad filament id / bad used_m partial rows, query validation, ownership +
  API-key scopes, SD-missing, plates `mixed_filaments`/`has_mixed_filaments` for sliced,
  unsliced, malformed and no-mix files
- `tests/test_simulator_plate_extras.py` - embedded preset names (string/list/fallback/invalid),
  build volume rules (areas, decimals/negative corners, height defaults, invalid/NaN/bool,
  early-minimal shape carrying computed build volume), project-settings design overrides
  (layout mismatch, missing `filament_settings_id`, classification edge cases), per-slot
  filament setting overrides (validation matrix, integer/float/string/bool/nil/number inputs,
  slot layouts, dual-nozzle `filament_self_index` + `filament_extruder_variant`, first usable
  value), malformed `slice_info` keeping extras, invalid ZIP defaults and non-3MF library shape
- `tests/test_simulator_plates.py` - archive + library multi-plate responses (gcode discovery,
  JSON/PNG fallback, `model_settings`/`slice_info`/`plate_*.json` name/object precedence,
  filaments sorting/rounding/used flags, thumbnails, archive-only `bed_type`/`has_gcode`),
  early-minimal no-plate shape, non-3MF library shortcut, invalid ZIP / malformed
  `slice_info` / bad filament id or `used_m` full-shape empty plates, malformed optional configs
  skipped, signed plate-thumbnail indices (0/negative/missing/non-numeric), missing disk/row,
  media-token/ownership/API-key permissions and SD-missing paths
- `tests/test_simulator_buddysearch.py` - BuddySearch config persistence/normalization,
  validation errors, mDNS scan messages + real `/api/meta` HTTP probe, DNS packet parsing,
  permissions/API keys and missing-SD 503
- `tests/test_simulator_domain.py` - printers, locations (rename cascade/delete guard), spools
  (defaults, validation, weight lock, location resolution, archived filter)
- `tests/test_simulator_catalog.py` — filament catalog (seed defaults, CRUD, validation,
  by-type, calculate-cost, permissions), spool lifecycle (archive/restore/reset consumed, slot
  release), AMS assignments (upsert, move, validation, permissions), printer locations (union
  with `printers.location`, natural sort, case conflicts, style patching, rename cascade, delete
  ungrouping, assign, grant-based admin protection)
- `tests/test_import_upstream.py` — upstream import/report/inventory tooling

## What is simulated vs. real

| Simulated | Real implementation |
| --- | --- |
| `/api/health`, `/api/v1/settings`, `/api/v1/buddysearch/*` (config/scan/search forwarding), `/api/v1/auth/*`, `/api/v1/2fa/*`, `/api/v1/api-keys|users|groups`, `/api/v1/printers`, `/api/v1/inventory/*`, `/api/v1/filament-catalog`, `/api/v1/printer-locations`, `/api/v1/maintenance/*`, `/api/v1/external-links*`, `/api/v1/archives/*` (incl. `plates`, `plate-thumbnail`, `gcode`, `dl`), `/api/v1/queue/*`, `/api/v1/library/files*` (incl. `move`, `gcode`, `plates`, `plate-thumbnail`, `slicer-token`, `dl`, `add-to-queue`), `/api/v1/library/folders*` (incl. `by-project`, `by-archive`, `readme`), `/api/v1/library/tags*`, `/api/v1/library/variant-groups*`, `/api/v1/library/stats`, `/api/v1/library/bulk-delete`, `/api/v1/ws` | `main/http_api.cpp` + `components/bam_storage` + `components/bam_auth` + `components/bam_domain` + `components/bam_maintenance` + `components/bam_archives` + `components/bam_queue` + `components/bam_library` + `main/ws_hub.cpp` on ESP32-P4 |
| Host SQLite file `.sim/bambuddy.db` (Python `sqlite3`, schema v28) | SQLite 3.54.1 on microSD via `esp_sqlite3` (`/sdcard/bambuddy/bambuddy.db`) |
| `.sim/.jwt_secret`, `.sim/.mfa_encryption_key`, real wall clock | `/sdcard/bambuddy/.jwt_secret`, `/sdcard/bambuddy/.mfa_encryption_key`, persisted clock floor + SNTP on the board |
| Python PBKDF2/HMAC/TOTP (`hashlib`/`hmac`) | mbedTLS PBKDF2/HMAC-SHA256/SHA1 with ESP32-P4 hardware acceleration |
| Upstream Bambuddy React SPA branded by `scripts/apply_spa_branding.py` and built by `scripts/build_spa.py` (`/` + history fallback; `--spa-dir`/`--no-spa`) | Copy `.upstream/bambuddy/static/*` to `/sdcard/bambuddy/static/` on the P4 (built-in placeholder otherwise) |
| Built-in status preview (`/__preview__`, `?demo=1` fills in the demo admin) | Built-in placeholder page when the SPA is not installed |
| SD layout list (demo data) | Data directories created on microSD at boot |
| TOTP QR PNG (`qr_code_b64`) | `components/bam_auth/bam_qr.cpp` (pure C++ byte-mode ECC-M encoder) + ROM miniz PNG writer, base64; simulator has the identical encoder |
| Fernet-compatible TOTP/OIDC secret encryption (`cryptography.fernet`) | `components/bam_auth/bam_auth_crypto.cpp` (mbedTLS AES-128-CBC + HMAC-SHA256, `.mfa_encryption_key`) |
| `smtplib` SMTP delivery | `components/bam_auth/bam_auth_email.cpp` lwIP sockets + mbedTLS STARTTLS/SSL + ESP-IDF cert bundle |
| Printers without MQTT/FTPS connection test; assignment responses report `configured=false` / `printer_offline=true` | Phase 2c adds the MQTT/FTPS client and live slot configuration |

The simulator intentionally does **not** fake every upstream route; it verifies all ported
Phase-2 APIs while the native port grows. Pages of the real SPA that need unported host/hardware
features (MQTT/FTPS live telemetry, slicer jobs, cloud integrations, live notification event
dispatch, ...) show their empty/error states. LDAP/OIDC login flows, long-lived camera-stream
tokens, server-side slicing/geometry previews and queue toasts are not implemented yet (see
[AUTH.md](AUTH.md), [NOTIFICATIONS.md](NOTIFICATIONS.md), [DOMAIN.md](DOMAIN.md) and
[REALTIME.md](REALTIME.md)). Notification providers/templates/logs, SMTP email OTP + password
reset, and background sweepers are implemented in the simulator and firmware.

## Screenshots

The images in `docs/screenshots/` show the built-in status preview (`/__preview__?demo=1`),
captured from this simulator (headless Chrome, 1280 px viewport):

- `simulation-overview.png` — dashboard viewport (board, storage, network, auth card with 2FA
  endpoints) — 1280×1120
- `simulation-full.png` — full page including the admin card (users/groups/API keys), the
  Phase-2 card (printers/locations/spools plus filament catalog, AMS assignments and printer
  locations), API response, SD layout and roadmap — 1280×2775

Regenerate after UI changes:

```powershell
# Demo state used for the screenshots:
#   simulate_p4.py --reset-sim-db; setup admin/Admin123!; user "mara" in Operators; API key
#   "SpoolBuddy Kiosk" (read+queue, inventory/library manage off); locations "Drybox 10"
#   (identifier "Regal 1", renamed later to "Shelf 1") + "Lab Shelf"; printers "X1C Werkstatt"
#   (X1 Carbon, Werkstatt, plates_remaining 3, wear 0.35, require_plate_clear) + "A1 mini Regal"
#   (A1 mini, Regal); spools PLA Jade White (120.5 g, Shelf 1), PETG Schwarz (340 g, Lab Shelf),
#   ABS Grau (55 g, Shelf 1), TPU Blau (0 g); filament catalog seeded (9 defaults) + custom
#   "Prusament PLA Galaxy" (EUR 29.99, #1B1B1F); printer locations "Werkstatt" (printer-3d,
#   #1E88E5), "Regal" (home, #43A047), "Lager 2" (box, #8E24AA); assignments PLA/PETG/ABS on
#   X1C AMS 0 trays 0/1/2; maintenance: X1C print hours set to 30 (Clean Build Plate due); print
#   archives: two uploaded 3MF files ("3DBenchy" on X1C, "Kalibrierung Wuerfel" via
#   prefer_filename_for_name) with PNG thumbnails, so the preview shows `Archiv: 2`; print queue:
#   three pending jobs on the X1C (`3DBenchy` labeled "Order 42" with timelapse/ams_mapping,
#   `Kalibrierung Wuerfel` scheduled 2026-12-28T07:00:00Z, `Library Trinket.3mf` from the library),
#   so the preview shows `Queue: 3 (3 offen)`; library: folder `Modelle` holding three uploaded
#   3MF files - `Library Trinket.3mf` tagged "Werkstatt" and two sliced uploads (`Trinket X1C.3mf`,
#   `Trinket A1M.3mf`, both `gcode.3mf`) grouped as variant group "Trinket Varianten"
#   (X1C -> A1 Mini) - so the preview shows `Library: 3`, `Ordner: 1`, `Tags: 1`, `Varianten: 1`.
#   The 2FA flow was exercised via HTTP and TOTP disabled again before the screenshots (demo
#   auto-login uses password only).
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,1120 `
  --virtual-time-budget=7000 --screenshot=docs/screenshots/simulation-overview.png 'http://127.0.0.1:8080/__preview__?demo=1'
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,2775 `
  --virtual-time-budget=7000 --screenshot=docs/screenshots/simulation-full.png 'http://127.0.0.1:8080/__preview__?demo=1'
```

The HTTP smoke scripts used during verification live outside the repository (temporary helper
scripts) and have been run against this simulator for Phase 1d, 2a and 2b routes.
