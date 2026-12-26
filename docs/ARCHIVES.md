# Phase 2c - Print archives (3MF ingestion, core)

Subset of upstream `models/archive.py` + `schemas/archive.py` + `api/routes/archives.py`
(print archive core) and `utils/threemf_tools.py` (3MF metadata). Schema **v10** adds
`print_archives` (24 tables total). Firmware: `components/bam_archives/` (`bam_archives.cpp`,
`bam_threemf.cpp` for the ZIP/XML/JSON extraction) + routes in `main/http_api.cpp`; files under
`/sdcard/bambuddy/archives/`. Simulator mirror + `tests/test_simulator_archives.py`.

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/archives` (and `/`) | `archives:read_all` or `archives:read_own` | `?printer_id=` (positive), `?limit=` 1..500 (default 50), `?offset=` >= 0; ordered `created_at DESC, id DESC`; soft-deleted rows hidden. Own-only callers see rows with `created_by_id ==` their user id only |
| `POST` | `/api/v1/archives/upload` | `archives:create` | `multipart/form-data` part `file` (file name must end `.3mf`, case-insensitive); `?printer_id=` optional (unknown printer -> `400 Printer not found`); `?prefer_filename_for_name=` bool (`true/1/yes/on`, `false/0/no/off`) |
| `GET` | `/api/v1/archives/{id}` | `archives:read_all` / `archives:read_own` | Invisible rows answer `404 Archive not found` (no existence leak) |
| `PATCH` | `/api/v1/archives/{id}` | `archives:update_all` / `archives:update_own` | JSON object <= 16 KiB; fields below; invisible rows `404 Archive not found` |
| `POST` | `/api/v1/archives/{id}/favorite` | `archives:update_all` / `archives:update_own` | Toggles `is_favorite`, returns the updated archive |
| `DELETE` | `/api/v1/archives/{id}` | `archives:delete_all` / `archives:delete_own` | Default soft delete (`deleted_at`, files removed); `?purge_stats=true` hard-deletes the row. Returns `{"status": "deleted", "purged_from_stats": bool}`. Own-only caller deleting someone else's row: `403 You can only delete your own archives`; missing/already deleted: `404 Archive not found` |
| `GET` | `/api/v1/archives/{id}/download` | `archives:read_all` / `archives:read_own` | Stored 3MF bytes, `Content-Type: application/vnd.ms-package.3dmanufacturing-3dmodel+xml`, `Content-Disposition: attachment` (or `inline` with `?inline=true`). Missing file on disk: `404 File not found` |
| `GET` | `/api/v1/archives/{id}/thumbnail` | media token (`?token=`) or header ownership | Auth disabled: anonymous allowed. Auth enabled: `?token=` must be a media token resolved to an active local user holding `archives:read_all` (all) or `archives:read_own` (owner check); missing/invalid/API-key-minted/deactivated -> `401 Valid media token required. Obtain one from POST /api/v1/auth/media-token`; neither permission -> `403 Missing permission: archives:read_own or archives:read_all`. No `?token=`: normal header ownership gate. Response `image/png`, `Cache-Control: no-cache, must-revalidate`, `ETag: "<mtime>"`; `404 Thumbnail not found` / `404 Thumbnail file not found`; invisible rows `404 Archive not found` |

Ownership gate details: `*_all` is tried first (admin, auth off, API keys whose scope flag maps
the permission), then `*_own` with the per-row `created_by_id == caller.user_id` check. Only a
permission failure (403) falls through to the own check; 401/503 responses are forwarded.
Without either permission: `403 Missing permission: <own> or <all>`. API-key scope map:
`archives:read*` -> `can_read_status`; `archives:create/update_*/delete_*` ->
`can_manage_archives` (both the `_all` and `_own` names map to the same flag, so a key with that
flag always gets `*_all`; legacy/ownerless keys can modify all rows). API-key uploads create
rows with `created_by_id = null` (like upstream's `RequirePermissionIfAuthEnabled` returning no
user for keys); JWT uploads record the user id.

## 3MF ingestion (`bam_threemf.cpp` in memory, stdlib `zipfile` in the simulator)

- ZIP container parsed via end-of-central-directory + central directory + local headers; only
  methods 0 (stored) and 8 (deflate, ROM miniz `tinfl_decompress_mem_to_mem`) are supported.
  XML/JSON entries capped at 4 MiB, thumbnail at 2 MiB; corrupt entries are skipped. A buffer
  without a readable non-empty ZIP -> `400 Failed to archive file`.
- `Metadata/slice_info.config`: every `<plate>` contributes
  - `print_time_seconds`: sum of positive integer `<metadata key="prediction" value="...">`;
  - `filament_used_grams`: per plate the `weight` metadata when present (>= 0), otherwise the sum
    of positive `<filament used_g="...">`; plates summed;
  - `filament_type` / `filament_color`: unique values in document order, comma-joined, XML
    entities unescaped;
  - `bed_type`: first non-empty `bed_type` or `curr_bed_type` metadata value.
- `Metadata/project_settings.config` (JSON object): `printer_model` -> `sliced_for_model`
  (non-empty string); `title` -> `print_name` (control chars removed, leading/trailing spaces and
  tabs stripped); `layer_height` and `nozzle_diameter` -> first positive number (plain number,
  numeric string, or first array element).
- `print_name`: cleaned embedded `title` unless `prefer_filename_for_name=true` or the title is
  missing/empty, in which case the cleaned filename stem is used; empty result -> `Untitled`
  (max 255 chars).
- Thumbnail: `Metadata/plate_1.png`, else `Metadata/thumbnail.png` (>= 8 bytes, PNG signature
  `\x89PNG` required), stored as-is.
- `filename`: basename after `/` or `\`, control chars removed, leading spaces/dots stripped,
  max 200 chars. Stored files: `archives/archive_<16 hex>.3mf` and `.png` next to it (relative to
  the data dir); `file_size` and SHA-256 hex `content_hash` are recorded.
- Request body limit: 16 MiB (`413 File too large`; missing/zero-length/wrong multipart ->
  `400 Invalid request body`); `file` must be the part name.

## PATCH fields

`ArchiveUpdate` subset. Unknown fields are ignored. For nullable columns (`print_name`, `tags`,
`notes`, `failure_reason`, `user_verdict`, `user_verdict_source`, `cost`, `filament_used_grams`,
`printer_id`) an explicit `null` clears the column; `null` is ignored for non-nullable columns
(`status`, `quantity`, `is_favorite`, `project_id`).

| Field | Rules |
| --- | --- |
| `print_name` | string <= 4000 (control chars removed, spaces/tabs trimmed); `null`/`""` stored as empty/`NULL` |
| `tags`, `notes` | strings <= 100000 (`""` allowed) |
| `failure_reason` | string <= 100 |
| `external_url` | string <= 500; empty string stores `NULL` (no URL format check, matching upstream schema) |
| `status` | `completed`, `failed`, `aborted`, `cancelled` |
| `user_verdict` | `good`, `reject` |
| `user_verdict_source` | `dialog`, `printer_card`, `api` |
| `cost` | number 0..1000000 |
| `filament_used_grams` | number 0..100000 |
| `quantity` | integer 0..10000 |
| `printer_id` | integer >= 1; must exist (`400 Printer not found`); `null` clears |
| `is_favorite` | boolean |
| `project_id` | integer >= 1; validated but not stored (projects are out of scope) |

Validation failures answer `422 Invalid request`; malformed JSON `400 Invalid JSON body`;
non-object JSON `422 Invalid request`; body > 16 KiB `400 Invalid request body`.

## Response shape (`ArchiveResponse`-compatible subset)

`id, printer_id, project_id (null), project_name (null), filename, file_path, file_size,
content_hash, thumbnail_path, timelapse_path (null), source_3mf_path (null), f3d_path (null),
duplicates (null), duplicate_count (0), duplicate_sequence (0), original_archive_id (null),
object_count (null), print_name, plate_id (null), print_time_seconds, actual_time_seconds (null),
time_accuracy (null), time_estimate_seconds (null), filament_used_grams, filament_type,
filament_color, layer_height, total_layers (null), nozzle_diameter, bed_temperature (null),
bed_type, nozzle_temperature (null), sliced_for_model, status, started_at (null),
completed_at (null), extra_data (null), makerworld_url (null), designer (null), external_url,
is_favorite, tags, notes, cost, photos (null), failure_reason, quantity, user_verdict,
user_verdict_source, user_verdict_at (null), confirm_requested (false), clears_plate (false),
run_id (null), latest_run_id (null), timelapse_count (0), energy_kwh/energy_cost/wear_cost
(null), created_at, created_by_id, created_by_username (null), run_count (0), last_run_at (null),
total_filament_actual_grams (null), successful_run_count (0), failed_run_count (0),
total_cost/total_energy_kwh/total_energy_cost/total_wear_cost (null)`.

Nullable metadata columns (`print_time_seconds`, `filament_used_grams`, `filament_type`,
`filament_color`, `layer_height`, `nozzle_diameter`, `bed_type`, `sliced_for_model`) are `null`
when absent from the 3MF; `created_at` is ISO with `T`.

## Deferred (upstream routes not in this slice)

`/archives/upload-bulk`, `/merge*`, `/last-per-printer`, `/no-3mf-warning`, `/slim`, `/prints`,
`/search*`, `/analysis/failures`, `/compare`, `/export*`, `/stats*`, `/tags` (and tag delete),
`/{id}/plates`, `/{id}/plate-thumbnail/{i}`, `/{id}/runs*`, `/{id}/timelapse*`, `/similar`,
`/{id}/duplicates`, `/{id}/delete-impact`, `/{id}/file/{name}`, `/slicer-token`,
`/{id}/dl/{token}/{name}`, `/{id}/printer-media`, `/{id}/media*`, `/recalculate-costs`,
`/backfill-hashes`, queue cascade guards (there is no queue table yet), per-printer scope
filtering, full `extra_data` parsing/`object_count`/duplicate detection. Archive writes emit no
realtime WebSocket event yet (upstream `archive_created`/`archive_updated` stay for the WS event
slice). `created_by_username`, `project_name`, run/cost aggregates remain `null`/default.
