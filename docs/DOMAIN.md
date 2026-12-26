# Phase 2a — Printers, storage locations and spool inventory

First Phase-2 slice: native CRUD for printers, inventory storage locations and spools
(`components/bam_domain/` + HTTP handlers in `main/http_api.cpp`), stored in the same
SQLite database on microSD. Everything is permission-gated by the Phase-1c gate
(`printers:*`, `inventory:*`, see [AUTH.md](AUTH.md)).

Upstream references (pinned revision in `upstream.lock.json`):

- `backend/app/api/routes/printers.py` — list/create/get/update/delete (subset)
- `backend/app/api/routes/inventory.py` — `/inventory/locations*`, `/inventory/spools*` (subset)
- `backend/app/services/location_service.py` — location name key, storage-location resolution
- `backend/app/models/{printer,location,spool}.py` and `schemas/{printer,location,spool}.py`

## Endpoints

| Method | Path | Auth gate (auth enabled) | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/printers` (and `/`) | `printers:read` | Sorted by `name`; `access_code` omitted for API-key callers |
| `POST` | `/api/v1/printers` | `printers:create` | `200` + `PrinterResponse` (upstream status code) |
| `GET` | `/api/v1/printers/{id}` | `printers:read` | `404 Printer not found` |
| `PATCH` | `/api/v1/printers/{id}` | `printers:update` | Partial update; `null` = unchanged |
| `DELETE` | `/api/v1/printers/{id}` | `printers:delete` | `200 {"message": "Printer deleted successfully"}` |
| `GET` | `/api/v1/inventory/locations` (and `/`) | `inventory:read` | Case-insensitive name order, with `spool_count` |
| `POST` | `/api/v1/inventory/locations` | `inventory:update` | `201`, duplicate (case-insensitive) → `409` |
| `PATCH` | `/api/v1/inventory/locations/{id}` | `inventory:update` | Rename cascades to `spool.storage_location` |
| `DELETE` | `/api/v1/inventory/locations/{id}` | `inventory:update` | `409` while non-archived spools are assigned |
| `GET` | `/api/v1/inventory/spools` (and `/`) | `inventory:read` | `?include_archived=true` includes archived spools |
| `POST` | `/api/v1/inventory/spools` | `inventory:update` | `200` + `SpoolResponse` (upstream status code) |
| `GET` | `/api/v1/inventory/spools/{id}` | `inventory:read` | `404 Spool not found` |
| `PATCH` | `/api/v1/inventory/spools/{id}` | `inventory:update` | Partial update; `null` = unchanged |
| `DELETE` | `/api/v1/inventory/spools/{id}` | `inventory:update` | `200 {"status": "deleted"}` |

Error format is the usual `{"detail": "..."}`; validation failures answer `422 Invalid request`
(or a field-specific message); unknown ids `404`; database unavailable `503`.

### Printers

- Fields (subset of upstream `PrinterBase`/`PrinterUpdate`/`PrinterResponse`):
  - required on create: `name` (1..100), `serial_number` (1..50, unique), `ip_address` (1..253),
    `access_code` (1..20)
  - optional: `model` (≤50), `location` (≤100), `auto_archive=true`,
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
  (`plates_remaining = plate_capacity`).
- **Connection test skipped:** upstream `POST /printers` first verifies an MQTT connection to
  the printer (`printer_manager.test_connection`); Phase 2a has no MQTT/FTPS client yet, so
  creation stores the printer without a connectivity check. `access_code` is returned to JWT
  callers (upstream narrows it to Admin/Operator); API-key callers never receive it.
- `DELETE` removes the row and its `group_printers` scope rows (no archives/maintenance tables
  yet).

### Locations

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
    matches, both fields become empty/NULL (free text is not kept). Empty/`null` clears both.
  - On `PATCH`, both keys are only touched when present in the body.
- Listing excludes `archived_at IS NOT NULL` unless `include_archived=true`, ordered by
  `material, brand, color_name, id`. Location `spool_count` also ignores archived spools.
- `PATCH` treats `null` as "unchanged" for all fields except `location_id` / `storage_location`
  (where `null` clears); upstream additionally allows clearing other nullable fields via null.

## Not ported yet (Phase 2b+)

- Printer communication: MQTT status/telemetry, FTPS file/print jobs, `/printers/{id}/status`,
  connect/disconnect, discovery, diagnostics, camera, WLED, plate detection, maintenance.
- Filament catalog (`/filaments`), inventory color catalog/suppliers/SKU settings, spool
  assignments/usage-history/K-profiles/filament-presets/export-import, archive/restore/reset
  endpoints, bulk operations.
- 3MF archive ingestion/metadata, queue/scheduler, library, projects, notifications,
  statistics/finance, WebSocket/SSE live updates.
- Printer/filament scope enforcement for restricted groups and API keys (`printer_ids` on API
  keys and group scopes are stored but not enforced; `printer_ids` lists still fail with
  `400 Invalid printers: ...` because of the empty validation helper).
- Email OTP 2FA, password reset, OIDC/LDAP, SMTP, ws/media tokens, long-lived tokens and the
  admin "disable 2FA for user" route (see [AUTH.md](AUTH.md)).
