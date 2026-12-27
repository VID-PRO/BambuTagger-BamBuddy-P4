# Phase 2c — Maintenance tracking

Subset of upstream `models/maintenance.py` + `api/routes/maintenance.py`: maintenance types,
per-printer tasks with computed due status, resets (history + audit log), log management,
summary and the print-hours offset. Firmware: `components/bam_maintenance/` (schema v8, 21
tables total). Simulator: `tools/simulate_p4.py` (`maintenance_*` functions + routes), tests in
`tests/test_simulator_maintenance.py`. UI preview shows `Wartung: N fällig · M Warnung(en)` from
`GET /api/v1/maintenance/summary`.

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/maintenance/types` | `maintenance:read` | Seeds defaults, hides `is_deleted`, sorted `is_system DESC, name` |
| `POST` | `/api/v1/maintenance/types` | `maintenance:create` | Custom type (`is_system=false`) |
| `PATCH` | `/api/v1/maintenance/types/{id}` | `maintenance:update` | System types: name/description immutable (`400`) |
| `DELETE` | `/api/v1/maintenance/types/{id}` | `maintenance:delete` | System → `is_deleted=1`; custom → row delete; `{"status": "deleted"}` |
| `POST` | `/api/v1/maintenance/types/restore-defaults` | `maintenance:delete` | `{"restored": n}` deleted system types revived |
| `GET` | `/api/v1/maintenance/printers/{printer_id}` | `maintenance:read` | `PrinterMaintenanceOverview` (404 `Printer not found`) |
| `GET` | `/api/v1/maintenance/overview` | `maintenance:read` | Overviews of all `is_active` printers |
| `PATCH` | `/api/v1/maintenance/items/{item_id}` | `maintenance:update` | Custom interval/type (nullable = clear), `enabled` (null ignored) |
| `POST` | `/api/v1/maintenance/printers/{printer_id}/assign/{type_id}` | `maintenance:create` | Assign any type to a printer; duplicate → `400` |
| `DELETE` | `/api/v1/maintenance/items/{item_id}` | `maintenance:delete` | Custom types only (`400 Cannot remove system maintenance types`); `{"status": "removed"}` |
| `POST` | `/api/v1/maintenance/items/{item_id}/perform` | `maintenance:update` | Optional `{"notes": "..."}`; resets task, writes history + log, returns reset `MaintenanceStatus` |
| `GET` | `/api/v1/maintenance/items/{item_id}/history` | `maintenance:read` | Newest first; unknown item → `[]` |
| `GET` | `/api/v1/maintenance/printers/{printer_id}/log?limit=&offset=` | `maintenance:read` | `{"items": [...], "total": n}`, newest first; limit 1..500, offset ≥ 0 |
| `DELETE` | `/api/v1/maintenance/printers/{printer_id}/log?older_than_days=` | `maintenance:delete` | Requires `older_than_days` 1..36500; also deletes linked history rows; `{"deleted": n}` |
| `DELETE` | `/api/v1/maintenance/log?older_than_days=` | `maintenance:delete` | Fleet-wide, same age rule |
| `DELETE` | `/api/v1/maintenance/log/{entry_id}` | `maintenance:delete` | Also removes linked history row; `{"status": "deleted", "id": id}` |
| `GET` | `/api/v1/maintenance/summary` | `maintenance:read` | `{"total_due", "total_warning", "printers_with_issues": [{printer_id, printer_name, due_count, warning_count}]}` |
| `PATCH` | `/api/v1/maintenance/printers/{printer_id}/hours?total_hours=` | `maintenance:update` | Query parameter; `offset = max(0, total_hours - runtime_seconds/3600)`; `{printer_id, total_hours, runtime_hours, offset_hours}` |

API-key scopes: `maintenance:read` → `can_read_status`; `maintenance:create/update/delete` →
`can_manage_maintenance`.

## Semantics

- **Default types (9, `is_system=1`, `interval_type=hours`):** Clean Carbon Rods (100 h),
  Lubricate Steel Rods (50 h), Clean Steel Rods (100 h), Lubricate Linear Rails (50 h), Clean
  Linear Rails (100 h), Clean Nozzle/Hotend (100 h), Check Belt Tension (200 h), Clean Build
  Plate (25 h), Check PTFE Tube (500 h). `ensure_default_types` inserts missing ones on init
  and before type/overview/summary reads.
- **Type payload:** `name` 1..100, `description` ≤100000, `default_interval_hours` ≥ 1.0
  (default 100.0), `interval_type` ∈ `hours|days|prints|grams` (default `hours`), `icon`,
  `wiki_url`; response adds `id`, `is_system`, `created_at`. `PATCH` uses
  `IgnoresNullForRequiredColumns`: `null` ignored for name/default_interval_hours/interval_type;
  `description`/`icon`/`wiki_url` accept `null` to clear.
- **Print hours:** `runtime_seconds / 3600 + print_hours_offset` (upstream `get_printer_total_hours`).
- **Overview:** system types get a persisted `printer_maintenance` row on first read
  (`enabled=1`, `last_performed_hours=0`, `last_performed_prints=print_count`,
  `last_performed_grams=filament_grams_total`, `last_performed_at=NULL`); custom types only
  appear once assigned. Per item:
  - interval = `custom_interval_hours` (when set and non-zero) else `default_interval_hours`;
    interval type = `custom_interval_type` else the type's `interval_type`.
  - `hours`: `since = total_hours - last_performed_hours`, `until = interval - since`.
  - `days`: `since = (now - last_performed_at)/86400`, or `interval + 1` when never performed;
    `until = interval - since`; `hours_until_due = 0`.
  - `prints`: `since = print_count - last_performed_prints`; `grams`: `since =
    filament_grams_total - last_performed_grams`; `until = interval - since`;
    `hours_until_due = 0`.
  - `is_due = until <= 0`; `is_warning = until <= interval * 0.1 and not is_due`.
    `due_count`/`warning_count` only count `enabled` items.
- **Perform:** trims `notes` (blank → `null`, ≤ 10000 chars after trim), inserts
  `maintenance_history` (`hours_at_maintenance = current total hours`), inserts
  `maintenance_log_entries` (printer/type names snapshotted, `performed_by_id`/`_username`,
  `history_id`), updates the item (`last_performed_at = now`, `last_performed_hours = current
  hours`, `last_performed_prints`, `last_performed_grams`). Actor identity: JWT user →
  `(user_id, username)`; API key with owner → `(owner_id, owner_username)`; ownerless API key →
  `(NULL, "API key: <prefix>")`; auth disabled → `(NULL, NULL)`. Returns the reset
  `MaintenanceStatus` (`hours_since=0`, `is_due=false`, `is_warning=false`, `days_since=0`/
  `count_since=0` for those interval types).
- **Log cleanup:** deletes log entries older than `older_than_days` (computed from current UTC
  time) and their linked history rows first. Printer-scoped variant first requires an existing
  printer (`404 Printer not found`); fleet-wide covers all entries. `older_than_days` is a
  required query parameter validated to 1..36500 (`422 Invalid request`).
- Timestamps in JSON are ISO with `T` (UTC, no `Z` suffix), matching the other domain routes.
- **CSV exports:** UTF-8 BOM + `\r\n`, header `Performed at (UTC),Printer,Task,Performed by,Print hours,Comment`,
  newest first; ISO timestamps with `Z`; hours rounded to one decimal; cells starting with a
  formula character (`=` `+` `-` `@` after leading spaces, or tab/CR/LF) get a leading apostrophe
  (`_spreadsheet_text`); fields containing `,`/`"`/newlines are quoted with doubled quotes.

## Deviations / deferred

- **Model-specific defaults omitted:** upstream seeds H3C/AMS 3H model types and filters
  rod-type-specific system tasks per printer model; this port seeds only the 9 universal
  default types and applies all system types to every printer.
- No maintenance-due notifications / MQTT relay publish on perform (notification/MQTT services
  are later phases).
- **Printer scope (#1727, auth enabled):** `/maintenance/overview` and `/maintenance/summary`
  list/count only printers in the caller's scope; per-printer routes (`GET /printers/{id}`,
  `/printers/{id}/log`, `/printers/{id}/log/export`, `DELETE /printers/{id}/log`,
  `PATCH /printers/{id}/hours`, `POST /printers/{id}/assign/{type}`) answer `404 Printer not
  found` for out-of-scope ids; item routes (`PATCH`/`DELETE /items/{id}`, `POST .../perform`,
  `GET .../history`) answer `404 Maintenance item not found` when the item's printer is out of
  scope (`history` still `[]` for an unknown item); `GET /log/export` and
  `DELETE /log?older_than_days=` use the strict scope filter (entries of deleted printers /
  `printer_id NULL` are only visible/deletable to unrestricted callers, and every printer
  entry is filtered), while `DELETE /log/{entry_id}` hides out-of-scope and NULL-printer
  entries with `404 Maintenance log entry not found`.
- Ownerless API-key log attribution uses the key prefix (`API key: bb_…`) instead of the key's
  display name (the auth caller struct does not carry the name).
