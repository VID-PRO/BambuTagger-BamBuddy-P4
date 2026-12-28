# Phase 2 — Printers, locations, inventory, filament catalog and assignments

Phase-2 domain slice (2a + 2b): native CRUD for printers, inventory storage locations, spools,
the filament catalog, AMS slot assignments and printer locations (`components/bam_domain/` +
HTTP handlers in `main/http_api.cpp`), stored in the same SQLite database on microSD
(schema v7, see [STORAGE.md](STORAGE.md)). Everything is permission-gated by the Phase-1c gate
(`printers:*`, `inventory:*`, `filaments:*`, see [AUTH.md](AUTH.md)).

Upstream references (pinned revision in `upstream.lock.json`):

- `backend/app/api/routes/printers.py` — list/create/get/update/delete (subset)
- `backend/app/api/routes/inventory.py` — `/inventory/locations*`, `/inventory/spools*`,
  spool lifecycle (`/archive`, `/restore`, `/reset-consumed-counter`), `/inventory/assignments*`
- `backend/app/api/routes/filaments.py`, `schemas/filament.py`, `models/filament.py` —
  `/filament-catalog*`
- `backend/app/api/routes/printer_locations.py`, `schemas/printer_location.py`,
  `models/printer_location.py` — `/printer-locations*` (#2962, #1727)
- `backend/app/models/spool_assignment.py`, `services/slot_assignment.py` — AMS slot assignment
  response shape
- `backend/app/services/location_service.py` — location name key, storage-location resolution
- `backend/app/models/{printer,location,spool}.py` and `schemas/{printer,location,spool}.py`

## Endpoints

| Method | Path | Auth gate (auth enabled) | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/printers` (and `/`) | `printers:read` | Sorted by `name`, filtered to the caller's printer scope (#1727; restricted callers see only in-scope printers); `access_code` only for auth-off/admin/JWT with `printers:update`, never API keys |
| `POST` | `/api/v1/printers` | `printers:create` | `200` + `PrinterResponse` (upstream status code) |
| `GET` | `/api/v1/printers/usb-cameras` | `printers:read` | Static P4 stub: always `200 {"cameras": []}` (no V4L2 on the board) |
| `GET` | `/api/v1/printers/developer-mode-warnings` | `printers:read` | Static P4 stub: always `200 []` (no connected live printer state to warn about) |
| `GET` | `/api/v1/printers/{id}` | `printers:read` | `404 Printer not found` (also out of the caller's printer scope) |
| `PATCH` | `/api/v1/printers/{id}` | `printers:update` | Partial update; `null` = unchanged (except `location`: null/blank clears); out-of-scope id -> `404`; moving to/from a location granted to a group is admin-only (`403 Moving this printer to another location changes which groups can access it. Only an admin can do that.`) |
| `DELETE` | `/api/v1/printers/{id}` | `printers:delete` | `200 {"message": "Printer deleted successfully"}`; out-of-scope id -> `404`; removes assignments, `group_printers` rows and the printer id from API-key `printer_ids` lists (last id -> `[]`) |
| `GET` | `/api/v1/inventory/locations` (and `/`) | `inventory:read` | Case-insensitive name order, with `spool_count` |
| `POST` | `/api/v1/inventory/locations` | `inventory:update` | `201`, duplicate (case-insensitive) → `409` |
| `PATCH` | `/api/v1/inventory/locations/{id}` | `inventory:update` | Rename cascades to `spool.storage_location` |
| `DELETE` | `/api/v1/inventory/locations/{id}` | `inventory:update` | `409` while non-archived spools are assigned |
| `GET` | `/api/v1/inventory/spools` (and `/`) | `inventory:read` | `?include_archived=true` includes archived spools |
| `POST` | `/api/v1/inventory/spools` | `inventory:update` | `200` + `SpoolResponse` (upstream status code) |
| `GET` | `/api/v1/inventory/spools/{id}` | `inventory:read` | `404 Spool not found` |
| `PATCH` | `/api/v1/inventory/spools/{id}` | `inventory:update` | Partial update; `null` = unchanged |
| `DELETE` | `/api/v1/inventory/spools/{id}` | `inventory:update` | `200 {"status": "deleted"}`; removes its assignments |
| `POST` | `/api/v1/inventory/spools/{id}/archive` | `inventory:update` | Sets `archived_at`, releases AMS slots, returns `SpoolResponse` |
| `POST` | `/api/v1/inventory/spools/{id}/restore` | `inventory:update` | Clears `archived_at`, returns `SpoolResponse` |
| `POST` | `/api/v1/inventory/spools/{id}/reset-consumed-counter` | `inventory:update` | `weight_used_baseline = weight_used`, returns `SpoolResponse` |
| `GET` | `/api/v1/filament-catalog` (and `/`) | `filaments:read` | Ordered by `type, name, id` |
| `POST` | `/api/v1/filament-catalog` | `filaments:create` | `200` + `FilamentResponse` |
| `POST` | `/api/v1/filament-catalog/seed-defaults` | `filaments:create` | `200 {"created": n, "message": "Created n default filaments"}` |
| `POST` | `/api/v1/filament-catalog/calculate-cost?filament_id=&weight_grams=` | `filaments:read` | `200 {"filament_id", "filament_name", "weight_grams", "cost", "currency"}` |
| `GET` | `/api/v1/filament-catalog/by-type/{type}` | `filaments:read` | Case-insensitive substring match on `type`, ordered by `name, id` |
| `GET` | `/api/v1/filament-catalog/{id}` | `filaments:read` | `404 Filament not found` |
| `PATCH` | `/api/v1/filament-catalog/{id}` | `filaments:update` | Partial update; `null` clears optional fields only |
| `DELETE` | `/api/v1/filament-catalog/{id}` | `filaments:delete` | `200 {"status": "deleted"}` |
| `GET` | `/api/v1/inventory/assignments` (and `/`) | `inventory:view_assignments` | Optional `?printer_id=` filter; ordered by `id`; restricted callers only see assignments on in-scope printers (strict scope filter; combining with an out-of-scope `printer_id` answers `[]`) |
| `POST` | `/api/v1/inventory/assignments` | `inventory:update` | Assign a spool to an AMS slot (`SpoolAssignmentResponse`); out-of-scope `printer_id` -> `404 Printer not found`; `move=true` only vacates slots of the spool on in-scope printers (out-of-scope slots keep the spool) |
| `DELETE` | `/api/v1/inventory/assignments/{printer_id}/{ams_id}/{tray_id}` | `inventory:update` | `200 {"status": "deleted"}` / `404 Assignment not found`; out-of-scope `printer_id` -> `404 Printer not found` before looking at the slot |
| `GET` | `/api/v1/printer-locations` (and `/`) | `printers:read` | Union of rows and `printers.location`, natural sort, `printer_count`; restricted callers see only locations holding in-scope printers, counted over in-scope printers |
| `POST` | `/api/v1/printer-locations` | `printers:update` | `201` + `PrinterLocationResponse`; duplicate → `409` |
| `PATCH` | `/api/v1/printer-locations` | `printers:update` | Rename and/or restyle by `name`, optional `new_name`; `404 Location not found` (incl. no in-scope printer for restricted callers); location holding out-of-scope printers -> `403 This location also holds printers you can't access, so only someone who can see them all may change it.` |
| `POST` | `/api/v1/printer-locations/delete` | `printers:update` | `{"deleted": n, "printers_ungrouped": m}`; restricted callers silently drop names without in-scope printers; mixed location -> `403` (same message); deleting a granted location stays admin-only |
| `POST` | `/api/v1/printer-locations/assign` | `printers:update` | Move printers into/out of a location (`{"moved": n}`); out-of-scope or unknown ids -> `404 Printer not found: <sorted ids>`; granted source/target locations stay admin-only |

Error format is the usual `{"detail": "..."}`; validation failures answer `422 Invalid request`
(or a field-specific message); unknown ids `404`; database unavailable `503`.

API-key scope mapping follows upstream (`components/bam_auth/permissions.json`): read routes map
to `can_read_status`; `inventory:update` maps to `can_manage_inventory`; routes whose permission
is not in the upstream API-key map (`filaments:create/update/delete`, `printers:update`,
`printers:create/delete`) are admin-only for API keys.

### Printers

- Fields (subset of upstream `PrinterBase`/`PrinterUpdate`/`PrinterResponse`):
  - required on create: `name` (1..100), `serial_number` (1..50, unique), `ip_address` (1..253),
    `access_code` (1..20)
  - optional: `model` (≤50), `location` (normalized: trimmed, blank → `null`, ≤100; too long →
    `422`), `auto_archive=true`,
    `external_camera_url`/`external_camera_type`/`external_camera_snapshot_url` (≤500/20/500),
    `external_camera_enabled=false`, `camera_rotation=0`, `camera_light_auto=false`,
    `plate_detection_enabled=false`, `plate_capacity` (1..999), `plates_remaining` (0..999),
    `plate_changer_show_count=true`, `require_plate_clear` (nullable bool)
  - response also includes `id`, `is_active=true`, `nozzle_count=1`,
    `supports_nozzle_flow_type=true`, `print_hours_offset=0`, `wear_cost_per_hour` (≤100000),
    `dispatch_priority` (0..100000), `wled_config: null`, `plate_detection_roi: null`,
    `created_at`, `updated_at` (ISO with `T`).
- `PATCH` accepts the optional fields above (not `serial_number`), plus `is_active`,
  `print_hours_offset`, `wear_cost_per_hour`, `dispatch_priority`, `require_plate_clear`.
  `plates_remaining > plate_capacity` → `400 plates_remaining cannot exceed plate_capacity`;
  setting `plate_capacity` on a printer without a remaining count starts full
  (`plates_remaining = plate_capacity`). `location: null` or blank clears the stored location
  (upstream `normalize_location_name`); other nullable fields treat `null` as unchanged.
- **Connection test skipped:** upstream `POST /printers` first verifies an MQTT connection to
  the printer (`printer_manager.test_connection`); Phase 2 has no MQTT/FTPS client yet, so
  creation stores the printer without a connectivity check. `access_code` is returned only
  when auth is off, to admin JWTs, or to JWT users holding `printers:update` (upstream
  Admin/Operator/`_caller_can_view_printer_secrets`); API-key callers and read-only JWT users
  never receive it.
- **Printer scopes (#1727):** auth-off, admins and users in no `restrict_printers` group see
  all printers; a restricted user sees the union of their restricted groups' `group_printers`
  picks and printers whose location is granted in `group_locations`; an API key is limited to
  its own `printer_ids` list (null = all, `[]` = none) intersected with its owner's scope.
  Out-of-scope printer ids answer `404 Printer not found`; `/printer-locations` only lists and
  edits locations made of in-scope printers (see the endpoints table).
- `DELETE` removes the row, its `spool_assignment` rows and its `group_printers` scope rows.

### Inventory locations

- Payload: `name` (required, trimmed, 1..255, unique case-insensitively via `name_key`),
  `identifier` (optional ≤100). Response: `id, name, identifier, spool_count, created_at,
  updated_at`.
- Duplicate names (any case/whitespace) → `409 A location with this name already exists`.
- Renaming updates `spool.storage_location` for every spool linked via `location_id`.
- Deleting is refused with `409 Location has spools assigned and cannot be deleted` while at
  least one non-archived spool has `location_id` = the location.
- `name_key` uses ASCII lower-casing (`to_lower_ascii`), not full Unicode case folding.

### Spools

- Upstream table name `spool`, subset of columns: `material` (required 1..50), `subtype`,
  `color_name`, `rgba` (8 hex chars), `extra_colors` (comma-separated 6/8-hex stops, `#`
  stripped, lower-cased, max 8), `effect_type` (upstream allowed list, normalized:
  lower-case, `_`/space → `-`), `brand`, `label_weight=1000`, `core_weight=250`,
  `core_weight_catalog_id`, `weight_used=0` (≥0), `weight_used_baseline=0`,
  `weight_locked`, `last_scale_weight`, `last_weighed_at`, `slicer_filament`,
  `slicer_filament_name`, `nozzle_temp_min/max`, `note`, `added_full`, `category`,
  `low_stock_threshold_pct` (1..99), `material_number` (trimmed, blank → unset), `cost_per_kg`
  (≥0), `storage_location`, `location_id`, `last_used`, `last_dried_at`,
  `last_dried_temp`, `last_dried_hours`, `encode_time`, `tag_uid`, `tray_uuid`,
  `data_origin`, `tag_type`, `archived_at`, `created_at`, `updated_at`.
- Response order/fields mirror `SpoolResponse` and always end with `k_profiles: []` and
  `suppliers: []`.
- **Weight lock:** entering `weight_used > 0` on create (or sending `weight_used` on `PATCH`)
  without an explicit `weight_locked` sets `weight_locked=true` (mirrors upstream
  `_lock_entered_weight` / update rule). An explicit `weight_locked` wins.
- **Drying:** setting `last_dried_at` clears `last_dried_temp` and `last_dried_hours`.
- **Location resolution** (mirrors `resolve_spool_location_fields`):
  - `location_id` (in body) wins: `null` clears both fields; an unknown id → `400 Location <id>
    not found`; a valid id sets `location_id` and `storage_location = location.name`.
  - `storage_location` alone is resolved by case-insensitive name; if no `locations` row
    matches, a Location row is created from the trimmed free text (upstream
    `resolve_location_by_name(create=True)`), e.g. WLED shelf positions such as
    `Billy-01 Row 2 Col 5`. Empty/`null` clears both.
  - On `PATCH`, both keys are only touched when present in the body.
- Listing excludes `archived_at IS NOT NULL` unless `include_archived=true`, ordered by
  `material, brand, color_name, id`. Location `spool_count` also ignores archived spools.
- `PATCH` treats `null` as "unchanged" for all fields except `location_id` / `storage_location`
  (where `null` clears); upstream additionally allows clearing other nullable fields via null.

### Spool lifecycle

- `POST /inventory/spools/{id}/archive`: sets `archived_at = CURRENT_TIMESTAMP`, updates
  `updated_at`, deletes every `spool_assignment` row of the spool (archiving releases its AMS
  slots), returns the updated `SpoolResponse`. Archived spools stay visible with
  `?include_archived=true` and are hidden from the default list. Unknown id → `404 Spool not
  found`. Archiving an already archived spool simply refreshes `archived_at`.
- `POST /inventory/spools/{id}/restore`: sets `archived_at = NULL`, updates `updated_at`,
  returns the spool (does not restore previous assignments).
- `POST /inventory/spools/{id}/reset-consumed-counter`: sets
  `weight_used_baseline = weight_used` so consumed-weight calculations restart at 0; returns the
  spool. `weight_used` and `weight_locked` are unchanged.

### Filament catalog

- Upstream router prefix is `/filament-catalog` (not `/filaments`); model table `filaments`.
- Request fields (`FilamentBase`/`FilamentUpdate`):
  - required on create: `name` (1..100), `type` (1..50)
  - optional: `brand` (≤100), `color` (≤50), `color_hex` (`#[0-9A-Fa-f]{6}` exact),
    `cost_per_kg` (default `25.0`), `spool_weight_g` (default `1000.0`), `currency`
    (non-empty ≤8, default `USD`), `density`, `print_temp_min`, `print_temp_max`,
    `bed_temp_min`, `bed_temp_max` (integers).
  - response: `name, type, brand, color, color_hex, cost_per_kg, spool_weight_g, currency,
    density, print_temp_min, print_temp_max, bed_temp_min, bed_temp_max, id, created_at,
    updated_at` (ISO with `T`).
- Invalid types, empty name/type/currency, wrong-length/non-hex `color_hex`, wrong JSON types →
  `422 Invalid request`.
- `PATCH` mirrors `IgnoresNullForRequiredColumns`: `null` is ignored for `name`, `type`,
  `currency`, `cost_per_kg` and `spool_weight_g`; `null` clears `brand`, `color`, `color_hex`
  (must still be valid hex when non-null), `density` and the four temperature fields. Absent keys
  are unchanged.
- `GET /by-type/{type}` is a case-insensitive substring match on `type`
  (`instr(lower(type), lower(?)) > 0`), ordered by `name, id`.
- `POST /seed-defaults` inserts only defaults whose `(name, type)` pair is not present yet and is
  idempotent; the 9 built-ins are:

  | name | type | brand | cost_per_kg | print °C | bed °C | density |
  | --- | --- | --- | --- | --- | --- | --- |
  | Generic PLA | PLA | — | 20.0 | 190–220 | 50–60 | 1.24 |
  | Generic PETG | PETG | — | 25.0 | 230–250 | 70–80 | 1.27 |
  | Generic ABS | ABS | — | 22.0 | 230–260 | 90–110 | 1.04 |
  | Generic TPU | TPU | — | 35.0 | 220–250 | 40–60 | 1.21 |
  | Generic ASA | ASA | — | 28.0 | 240–260 | 90–110 | 1.07 |
  | Bambu PLA Basic | PLA | Bambu Lab | 20.0 | 190–220 | 35–55 | 1.24 |
  | Bambu PLA Matte | PLA | Bambu Lab | 25.0 | 190–220 | 35–55 | 1.24 |
  | Bambu PETG Basic | PETG | Bambu Lab | 25.0 | 250–270 | 70–80 | 1.27 |
  | Bambu ABS | ABS | Bambu Lab | 30.0 | 260–280 | 90–100 | 1.04 |

- `POST /calculate-cost?filament_id=<id>&weight_grams=<num>`: returns `filament_id`,
  `filament_name`, `weight_grams`, `cost = round(weight_grams / 1000 * cost_per_kg, 2)` and
  `currency`; unknown filament → `404 Filament not found`; missing/non-numeric params or
  non-finite weight → `422`.
- `DELETE` returns `200 {"status": "deleted"}`; unknown id → `404 Filament not found`.

### AMS slot assignments

- Table `spool_assignment`: `id, spool_id, printer_id, ams_id, tray_id, fingerprint_color,
  fingerprint_type, assigned_by_user_id, created_at`, unique `(printer_id, ams_id, tray_id)`.
- `POST /inventory/assignments`: body `spool_id`, `printer_id` (both > 0), `ams_id`, `tray_id`
  (integers ≥ 0), optional `move=false`.
  - Unknown printer → `404 Printer not found`; unknown spool → `404 Spool not found`; archived
    spool → `400 Cannot assign an archived spool`. Validation errors → `422 Invalid request`.
  - Without `move`, a spool may be assigned to several slots. Assigning to an occupied slot
    replaces the occupant (upsert on `(printer_id, ams_id, tray_id)`; the assignment row keeps
    its `id` and gets the new spool, cleared fingerprints, new `assigned_by_user_id` and fresh
    `created_at`).
  - `move=true` first removes every other assignment of that spool, then performs the upsert.
  - `assigned_by_user_id` is the JWT user id; `null` for API-key callers / auth disabled.
  - Response is `SpoolAssignmentResponse`: `id, spool_id, printer_id, printer_name, ams_id,
    tray_id, fingerprint_color, fingerprint_type, created_at, spool, configured,
    pending_config, printer_offline, ams_label, printer_model`. The nested `spool` is the full
    `SpoolResponse`.
  - **No MQTT auto-configure yet:** `configured=false`, `pending_config=false`,
    `printer_offline=true`, `fingerprint_color=null`, `fingerprint_type=null`,
    `ams_label=null`; `printer_model` is the printer's `model` (or `null`).
- `GET /inventory/assignments` lists all assignments (ordered by `id`); `?printer_id=<id>` filters
  by printer; a non-numeric / non-positive filter → `422 Invalid request`.
- `DELETE /inventory/assignments/{printer_id}/{ams_id}/{tray_id}` removes the slot assignment
  (`200 {"status": "deleted"}`) or answers `404 Assignment not found`.
- Deleting a printer or spool removes its assignments (`PRAGMA foreign_keys=ON` cascades plus
  explicit deletes). Archiving a spool also releases its slots (see above).

### Printer locations

Styled printer-location groups (#2962): the location name itself stays the free-text
`printers.location` column; `printer_locations` adds locations without printers and the
`icon`/`color` presentation.

- `GET /printer-locations`: union of `printer_locations` rows and distinct non-blank values in
  `printers.location`. Entry: `id` (`null` for a printer-only location), `name`, `icon`,
  `color`, `printer_count` (printers per exact `location`; blank locations are not listed).
  Sorted in natural order: digit runs compare numerically, text compares ASCII
  case-insensitively (`"Drybox 2"` before `"Drybox 10"`).
- `POST /printer-locations`: `name` required, trimmed, non-empty, ≤100; optional `icon`
  (`^[a-z0-9-]{1,50}$`) and `color` (`^#[0-9a-fA-F]{6}$`); `null`/blank style values become
  `null`, invalid patterns or wrong types → `422`. Returns `201` + `PrinterLocationResponse`.
  - `409 A location with this name already exists` when a row with that exact name exists, or
    when a different-case variant exists among rows **or** printer-held locations.
  - Creating a location that printers already use with the exact name (and no row yet) adopts
    it into a row (so it can carry an icon/colour); `printer_count` reflects those printers.
- `PATCH /printer-locations`: body `name` (trimmed, non-empty; required — `null`/missing → `422`;
  deliberately not length-capped so legacy longer stored names can still be renamed/deleted),
  optional `new_name` (trimmed non-empty ≤100; `null`/absent = no rename), optional `icon` and
  `color` (absent = keep, `null`/blank = clear, invalid → `422`).
  - `404 Location not found` when neither a row nor printers carry `name`.
  - Styling a printer-only location inserts its row (printers stay where they are).
  - Rename (`new_name != name`): `409` on case-insensitive conflict with another row or
    printer-held location; updates `printers.location` from old to new for all printers; renames
    the row (or inserts one for a printer-only location under `new_name`); carries
    `group_locations` grants along from old to new name (deduplicated); returns the updated
    location with a recomputed `printer_count`.
- `POST /printer-locations/delete`: body `names` = list of 1..500 unique trimmed non-empty
  strings (deduplicated preserving order). Deletes the rows, sets `printers.location = NULL`
  for printers in those locations, removes `group_locations` grants for them, and returns
  `{"deleted": n, "printers_ungrouped": m}` where `n` counts existing rows ∪ locations held by
  printers; unknown names are ignored.
- `POST /printer-locations/assign`: body `printer_ids` = non-empty list of 1..1000 integers
  (deduplicated preserving order) and optional `location` (trimmed, blank/`null` → no location,
  >100 chars or wrong type → `422`).
  - `409` when `location` would add a case variant of an existing location (a name that already
    exists exactly is never a conflict).
  - Missing printer ids → `404 Printer not found: 888, 999` (sorted, deduplicated); nothing is
    changed on error.
  - Updates `printers.location`/`updated_at` for every id in one transaction and returns
    `{"moved": n}` (also counts printers already at the target).
- **Group-grant protection (#1727, partial):** while auth is enabled, if any of the affected
  locations (the leaving location(s), a granted target when printers actually move, a granted
  `new_name` on rename, or any deleted name) is granted to a group via `group_locations`, only
  an admin JWT may perform the change; other callers get `403 This changes which printers the
  groups <names> can access through their locations. Only an admin can do that.` Grants follow
  renames and are removed together with the location.

- The firmware and simulator emit realtime domain events through the `bam_domain` hook when
  wired to `/api/v1/ws` (see [REALTIME.md](REALTIME.md)): `inventory_changed`,
  `spool_assignment_changed` (target/vacated/freed slots), `printer_locations_changed` and
  `printer_plates_changed`. Filament catalog writes intentionally emit nothing (like upstream).

## Not ported yet (Phase 2c+)

- Printer communication: MQTT status/telemetry, FTPS file/print jobs, `/printers/{id}/status`,
  connect/disconnect, discovery, diagnostics, camera, WLED, plate detection, maintenance.
- **SPA compatibility printer endpoints:** `GET /api/v1/printers/{id}/status` returns the
  `PrinterStatus` schema with MQTT-less defaults (`connected: false`, empty AMS/vt_tray/HMS,
  `tray_now: 255`, `awaiting_plate_clear: false`, ...); `/ams-labels`, `/slot-presets` and
  `/external-slots` return `{}`; `/inventory-remain` returns
  `{"inventory_remain_g": {}, "slot_materials": []}`; `POST /api/v1/printers/camera/stream-token`
  (permission `camera:view`) mints an opaque 60-minute `camera_stream` token. All are printer
  scope gated for the per-printer routes (out of scope -> 404 Printer not found).
- **Host live printer telemetry (simulator):** `tools/bambu_lan.py` speaks the Bambu LAN
  protocol with stdlib only: MQTT 3.1.1 over TLS 8883 (`bblp` + access code, subscribe
  `device/<serial>/report`, `pushall` on `device/<serial>/request`) and implicit-TLS FTPS 990
  (with TLS session reuse for `vsftpd`) for read-only file listings. Started with
  `python tools/simulate_p4.py --live-printers` (or `BAM_SIM_LIVE_PRINTERS=1`), the simulator's
  `GET /api/v1/printers/{id}/status` and `POST /api/v1/printers/{id}/refresh-status` fetch the
  real report for printers whose stored IP/serial/access code are present, map it onto
  `PrinterStatus` (state, subtask/gcode, percent/remaining minutes, layers, nozzle/bed/chamber
  temperatures, AMS units + trays with humidity/temp/drying fields, `vt_tray`, SD card, Wi-Fi
  signal, chamber light, speed, airduct mode), cache it for 3 seconds and fall back to the
  cached snapshot marked `connected=false` (or the offline stub) on LAN errors. Default mode
  stays the existing offline stub. The ESP32-P4 firmware live MQTT/FTPS client remains part of
  the hardware bring-up work.
- **Printer-scope filtering is enforced across the ported route families**: the core
  (groups/API-key validation + persistence, `/printers`, `/printer-locations`, secret
  visibility, delete cleanup), print log, maintenance, inventory AMS assignments, the print
  queue (see `docs/QUEUE.md`), WebSocket event delivery (see `docs/REALTIME.md`), library
  folder archive links + add-to-queue (see `docs/LIBRARY.md`), archives (see
  `docs/ARCHIVES.md`) and projects (see `docs/PROJECTS.md`).
  Filament rules scopes are enforced in `/auth/me` + user responses and `POST /queue`
  (`docs/AUTH.md`).
- Inventory color catalog/suppliers/SKU settings, filament presets, K-profiles, usage history,
  spool export/import, bulk operations.
- Queue scheduler/dispatch (queue item CRUD exists, see [QUEUE.md](QUEUE.md); location renames
  do not rewrite `print_queue.target_location` yet; library folders/tags/variant groups/trash,
  see [LIBRARY.md](LIBRARY.md)), projects, notifications, statistics/finance, WebSocket/SSE
  live updates.
- Email OTP 2FA, password reset, OIDC/LDAP, SMTP, ws/media tokens, long-lived tokens and the
  admin "disable 2FA for user" route (see [AUTH.md](AUTH.md)).
