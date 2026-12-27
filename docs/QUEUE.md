# Phase 2c - Print queue (core)

Subset of upstream `models/print_queue.py` + `schemas/print_queue.py` +
`api/routes/print_queue.py`: queue items created from print archives, filtered listing,
PATCH for pending items, cancel, delete, favorite-free reordering. Schema **v11** adds
`print_queue` (30 tables total with `library_files`/`library_folders`/`library_tags`/`file_variant_groups` added in v12/v13/v14/v15). Firmware: `components/bam_queue/bam_queue.cpp` + routes in
`main/http_api.cpp`; simulator mirror + `tests/test_simulator_queue.py`.

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/queue` (and `/`) | `queue:read_all` or `queue:read_own` | Ordered `position, id`. `?printer_id=` (signed; `-1` = unassigned; otherwise pinned items plus unassigned model-targeted jobs whose `target_model` matches the printer's model or `?target_model=`), `?target_model=` (case-insensitive), `?status=` comma-separated (empty list -> `[]`). Own-only callers see rows with `created_by_id ==` their user id |
| `POST` | `/api/v1/queue` (and `/`) | `queue:create` (+ archive ownership/reprint gates) | JSON body; returns the first created item (`200`). `quantity` 1..100 creates N rows at consecutive positions (clamped to 1 below 1, `422` above 100); `insert_at_top=true` / `insert_position` shifts pending rows |
| `GET` | `/api/v1/queue/{id}` | `queue:read_all` / `queue:read_own` | Invisible rows answer `404 Queue item not found` (own-only mismatch or missing) |
| `PATCH` | `/api/v1/queue/{id}` | `queue:update_all` / `queue:update_own` | Pending items only (`400 Can only update pending items`); own-only mismatch `403 You can only update your own queue items` |
| `DELETE` | `/api/v1/queue/{id}` | `queue:delete_all` / `queue:delete_own` | Own-only mismatch `403 You can only delete your own queue items`; `status=printing` -> `400 Cannot delete item that is currently printing`; else deletes the row and returns `{"message": "Queue item deleted", "deleted": true}` |
| `POST` | `/api/v1/queue/{id}/cancel` | `queue:update_all` / `queue:update_own` | Only pending items (`400 Cannot cancel item with status '<status>'`); own-only mismatch `403 You can only cancel your own queue items`; sets `status=cancelled`, `completed_at`; returns `{"message": "Queue item cancelled"}` |
| `POST` | `/api/v1/queue/reorder` | `queue:update_all` | Body `{"items": [{"id": int, "position": int}, ...]}`; duplicate positions -> `422 Invalid request`; updates pending rows with the given ids (unknown ids ignored), returns `{"message": "Reordered N items"}` where N is the payload length |
| `POST` | `/api/v1/queue/{item_id}/start` | `queue:update_all` / `queue:update_own` | Query `skip_filament_check` bool (default false; invalid `422 Invalid request`). Missing item `404 Queue item not found`. Own-only caller cannot start another user's item -> `403 You can only start your own queue items`; unowned rows are claimable. Review gate (`queue:start_unreviewed` / `queue:update_all` / off / owned): `403 This job waits for review: someone who can manage all queue jobs has to start it`. Non-pending -> `400 Can only start pending items, current status: '<status>'`. Sets `manual_start=false`, `filament_short=false`, persists `skip_filament_check=true` when requested (never clears an existing true), claims `created_by_id` when null; returns updated queue item JSON. No live filament-deficit/tray checks or scheduler release on the P4 (no spool telemetry) |
| `POST` | `/api/v1/queue/{item_id}/start-now` | `queue:update_all` / `queue:update_own` | Owner-only mismatch (including ownerless rows) -> `403 You can only start your own queue items`; missing item `404 Queue item not found`; otherwise always `409 This job is not preheating` (no scheduler preheat stage exists on the P4) |
| `POST` | `/api/v1/queue/{item_id}/stop` | `queue:update_all` / `queue:update_own` | Owner-only mismatch -> `403 You can only stop your own queue items`; missing item `404 Queue item not found`; non-`printing` status -> `400 Can only stop items that are printing, current status: '<status>'`. Printing rows: queue set `status='cancelled'`, `completed_at=NOW`, `error_message='Stopped by user (printer was offline)'`; linked archive updated to `status='cancelled'`, `completed_at=NOW`, `failure_reason='userCancelled'` only when still `printing` (and emits `archive_updated`); returns `{"message": "Queue item cancelled (printer was offline)"}` (no MQTT stop command) |
| `POST` | `/api/v1/queue/printer/{printer_id}/resume` | `queue:update_all` | After-failure resume for one printer. Unknown/0/negative printer id -> `404 Printer not found`; malformed id -> `404 Not Found`. Sets `gate_acknowledged=true` on every `failed`/`aborted` item of the printer with `gate_acknowledged=0`; restores `skipped` items whose `error_message` is exactly `Previous print failed or was aborted` back to `pending` (clears `error_message` + `completed_at`). Returns `{acknowledged, restored}` (idempotent zero counts) |
| `POST` | `/api/v1/queue/model/{model}/resume` | `queue:update_all` | After-failure resume for a model: `{model}` is URL-decoded then normalized (`normalize_model_name`); selects active printers (`is_active=1`) whose `lower(model)` matches the normalized model (printer scope deferred). Acknowledges `failed`/`aborted` items with `gate_acknowledged=0` on those printers only; skipped items are not restored. Returns `{acknowledged, printers}` (`printers` = matching active printer count, empty -> `{0, 0}`) |
| `POST` | `/api/v1/queue/duplicate` | `queue:create` | Body `{"item_ids": [int, ...]}` required 1..500 ints (other fields ignored; invalid/missing/empty/>500/non-int -> `422 Invalid request`). Ids deduped preserving order; `skipped_count = len(unique_ids) - len(created_ids)` (unknown ids count as skipped). Per id: row must exist; visibility needs queue read-all or read-own + ownership (`401`/`403` permission gate); duplicable statuses `pending`, `printing`, `completed`, `failed`, `cancelled`, `skipped`; `cleanup_library_after_dispatch` without archive -> skipped; archive-backed rows require an active archive plus archive read (all or owner) and reprint permission (`archives:reprint_all` or owner + `archives:reprint_own`); library rows require an active file and library read (all or owner). Clone copies file/plate/target/printer/options/mappings/overrides/label/project fields and starts `pending` with cleared `started_at`/`completed_at`/`error_message`/`scheduled_time`/`waiting_reason`, new consecutive `position` = max(position)+1, `created_by_id` = caller user id (or null for ownerless/API-key? API key uses owner user id when present, else null). Model-targeted jobs (non-null `target_model`) do not keep the scheduler-picked `printer_id`/`ams_mapping` and copy `skip_filament_check=false`. `manual_start` is copied unless the source is held (`filament_short` or waiting reason) -> false, and forced true when the caller needs review (`queue:start_unreviewed` missing and not `queue:update_all`). Returns `{created_ids, skipped_count}`. Variant candidate rows are cloned with fresh attempt counts; batch assignment, runtime variant resolution, budget/announcements deferred |
| `PATCH` | `/api/v1/queue/bulk` | `queue:update_all` / `queue:update_own` | Ownership gate (own-only skips rows not created by caller). Body `{item_ids: [int, ...] required, printer_id?: int\|null, scheduled_time?: str\|null, require_previous_success?, auto_off_after?, manual_start?, bed_levelling?/flow_cali?/nozzle_offset_cali? (tri-state, legacy int/bool/string coercion), vibration_cali?, layer_inspect?, timelapse?, use_ams?, confirm_outcome?, clears_plate?, preheat_override? ("inherit"\|"on"\|"off"), preheat_chamber_target_override?: int 0..65\|null, gcode_injection?, cost_center_id?: int\|null, estimated_cost?: number\|null, label?: str<=100\|null}`. Schema validation first (`422 Invalid request` for bad types/ranges/missing or non-list `item_ids`); empty `item_ids` -> `400 No item IDs provided`; no update fields -> `400 No fields to update` (explicit null for NOT NULL columns is ignored; null for nullable `printer_id`/`scheduled_time`/`preheat_chamber_target_override`/`label`/`cost_center_id`/`estimated_cost` counts as a field and clears). Unknown fields (`position`, `target_model`, `plate_id`, `ams_mapping`, `filament_overrides`, ...) are ignored. `printer_id` non-null must exist else `400 Printer not found`. Rows fetched by unique ids (unknown ids ignored, duplicates deduped). Pre-check: setting `clears_plate=true` on any eligible pending row that does not already clear the plate without `printers:clear_plate` -> `403 Setting clears_plate requires printers:clear_plate` before any change. Per row: non-pending or non-owned -> skipped; pending `manual_start=true` cleared to `false` without start permission (update_all, auth off, or `queue:start_unreviewed`/owner) -> skipped; printer rebind (`printer_id` changed, incl. null) to a printer whose model cannot run the item's `sliced_for_model` -> mismatched skip; rebinding clears `target_model`, `target_location`, `ams_mapping`, `skip_filament_check`. Same `printer_id` is not a rebind (no mismatch check, resolved values kept). Applied fields update the row (`label` trimmed, empty/null clears; tri-state coerced); `cost_center_id`/`estimated_cost` are validated/accepted but remain null (billing deferred). Returns `{updated_count, skipped_count, message}` where `skipped_count = skipped + mismatched` and `message` is `Updated N items` + `, skipped S non-pending/not-owned` (if S) + `, skipped M sliced for a model <printer.model> can't run` (if M) |
| `POST` | `/api/v1/queue/batches` | `queue:create` | JSON object body; `name` required string, stripped/truncated 255, empty -> `400 Batch name is required`. Optional `archive_id`/`library_file_id` (0 treated as none; non-null must pass the queue source gates: active archive + archive read/reprint permission, active library file + library read permission -> `404 Archive not found` / `404 Library file not found` / `403 Permission archives:reprint_own or archives:reprint_all required`), `project_id` (non-null -> `404 Project not found`), `due_date` ISO datetime (`422` invalid), `notes`, `external_source` (1..32 chars `[a-z0-9_-]`) + `external_ref` (1..255, both or neither else `422`; duplicate pair -> `409 A batch for this external_source and external_ref already exists`), `item_ids` int list (assigns existing pending unbatched items; actor needs `queue:update_all` or ownership; skipped rows ignored), and `plates` target list (`plate_id` int|null, `plate_name` str|null, `quantity_target` int 0..999 default 1, `sort_order` int default 0; empty list -> `400 plates must contain at least one plate`, duplicate plate/whole-file -> `400 Duplicate plate in order: <id|whole file>`, all targets 0 -> `400 Order must request at least one print`). `quantity` = assigned item count if `item_ids` non-empty else max(1, sum targets) or 1. Schema v21 adds `print_batches` + `print_batch_plates` (34 tables) |
| `GET` | `/api/v1/queue/batches` | `queue:read_all` / `queue:read_own` | Query `status` (non-empty exact), `external_source`, `external_ref` (exact, optional). Only batches with at least one queue item or one plate target row are listed; own-only callers see batches they created; ordered `created_at DESC, id DESC`; returns `PrintBatchResponse[]` |
| `GET` | `/api/v1/queue/batches/{id}` | `queue:read_all` / `queue:read_own` | Missing or own-only invisible batch -> `404 Batch not found`; includes progress roll-up and plates |
| `PATCH` | `/api/v1/queue/batches/{id}` | `queue:update_own` (direct; API keys `can_queue`) | Optional `name` (trimmed, empty -> `400 Batch name is required`), `status` (`active`/`cancelled` only else `422`), `project_id` (non-null -> `404 Project not found`, null clears), `due_date` (ISO or null), `notes` (string|null), `plates` (replaces full target set; matching plate rows updated, `plate_name` kept when omitted/null, missing plates deleted, `quantity = max(1, sum targets)`). Ownership: non-owner needs `queue:update_all`, else `404 Batch not found`. Then runs batch status refresh (active->completed when targets fulfilled with no pending/printing; all-cancelled/failed grouping transitions; completed reopens when targets no longer met; cancelled never resurrected) and returns the updated batch response |
| `DELETE` | `/api/v1/queue/batches/{id}` | `queue:delete_all` (direct) | Missing -> `404 Batch not found`. Sets pending batch queue items to `cancelled` with `completed_at=NOW`, marks batch `status='cancelled'`, returns `{"message": "Batch cancelled, N pending items cancelled"}` |
| `POST` | `/api/v1/queue/batches/{id}/ungroup` | `queue:update_own` (direct) | Missing or (without `queue:update_all`) not owned batch -> `404 Batch not found`. Clears `batch_id` on owned items (all items with `queue:update_all`), counts skipped others; deletes the batch (and target rows) only when every member was ungrouped. Returns `{"ungrouped_count": N, "message": "Ungrouped N item(s)"}` |
| `POST` | `/api/v1/queue/batches/{id}/dispatch` | `queue:create` (direct) | Body optional `plate_id` int|null, `only_plate` bool (default false, selects that plate incl. null whole-file), `limit` int 1..999|null; invalid types/range `422`. Missing/not-owned batch (needs `queue:update_all` or owner) -> `404 Batch not found`; cancelled -> `400 Cannot dispatch a cancelled batch`. Re-validates every distinct archive/library source of the batch with the queue source gates. For each target plate with `remaining > 0` (ordered by target sort order) clones the newest queue item of that plate (`id DESC`, any status) into `remaining` pending items appended to the queue end (`position = MAX(pending.position)+1` sequentially, capped by `limit`): copies print configuration (printer/target/qty fields, AMS/slicer mapping, filament overrides, plate, time, print options, label, etc.), resets lifecycle fields (`status='pending'`, timestamps/error/scheduled_time null, cleanup_library_after_dispatch=0, dispatch_attempts=0), drops `ams_mapping`+`skip_filament_check` and clears `printer_id` when the source is model-targeted, sets `manual_start=true` for review-required callers, `created_by_id = dispatcher user id (API key owner) else source creator`. No source for any owing plate -> `400 <plate names> have|has no queued or finished run to copy settings from. Queue the plate once from the file, then dispatch the rest from here.` (transaction rolled back); otherwise refreshes batch status and returns the batch response. No live dispatch loop runs on the P4 (items stay pending) |
| `GET` | `/api/v1/queue/todo` | `queue:read_all` / `queue:read_own` | What the waiting queue needs a person for, grouped by pinned printer (`("p", id)`) or model target (`("m", normalized_model)`), ordered by first job position/index. Pending jobs only (queue order `position, id`, own-only callers see `created_by_id ==` their id, items scheduled in the future excluded). `can_start` is true only for `manual_start` jobs when auth is off, the caller has `queue:update_all`, or the caller has `queue:update_own` + `queue:start_unreviewed` and the job is unowned/their own. Entries: `restore_file` (job's `library_files` row is soft-deleted; detail/name = library filename; skips other entries), `start_staged` (`manual_start=true`), and `plate_changer_empty` (printer with non-null `plate_capacity` and null/<=0 `plates_remaining`, listing waiting untrashed jobs that could go there). Live printer/scheduler/filament state does not exist on the P4, so `plate_clear`, `no_sd_card`, `sensor_interlock`, `power_on_failed`, `last_print_failed` and `load_filament` entries are never emitted; model jobs only consider active printers (`is_active=1`) of the normalized target model and optional exact `target_location`; pinned jobs whose printer row is missing are skipped. Names follow archive live print_name/filename -> library metadata print_name/filename -> `File #<archive_or_library_id>` -> `#<item_id>`. Entry jobs are `{id, name, can_start}`; response `{"count": total_entries, "groups": [{printer_id, printer_name, target_model, printer_model, entries}]}` with entries ordered by kind, `entries[].printers` and `entries[].filaments` empty |
| `GET` | `/api/v1/queue/history` | `queue:read_all` / `queue:read_own` | Finished/failed/skipped/cancelled queue items (status `completed`, `failed`, `skipped`, `cancelled`). Query: `printer_id` signed int (`-1` = unassigned, exact printer only), `status` one of those four (missing or empty = all four; any other value matches nothing), `location` (matches `target_location` exactly, or rows with null/empty `target_location` whose printer's `location` equals it), `label` (trimmed non-empty case-insensitive substring, LIKE wildcards escaped), `sort_by` `date` (default; `COALESCE(completed_at, created_at)`) / `name` (live archive `print_name` or `filename`, else library filename, else empty, lowercased) / `printer` (printer name lowercased, unassigned empty), `reverse` bool (flips primary sort and tie-break id direction), `limit` 1..1,000,000 (default 50), `offset` >= 0 (default 0). Invalid query -> `422 Invalid request`. Own-only callers see only rows they created. Ties break by `id` (`DESC` default, `ASC` when reversed). Returns `{"items": [QueueItem...], "total": matching_count, "locations": sorted distinct non-empty target_location values from the caller's scoped history (ignoring filters)}`; no batch sibling rows exist on the P4 (batches deferred) |
| `POST` | `/api/v1/queue/history/clear` | `queue:delete_all` / `queue:delete_own` **and** `queue:read_all` / `queue:read_own` | Same filters as history (no sort/paging; invalid `printer_id` -> `422 Invalid request`). Delete gate is checked first, then read gate; if either is own-only, only rows created by the caller are touchable (own-only caller without a user id clears nothing). Deletes matching history rows and returns `{"cleared": N, "kept": 0}`; `kept` is always 0 because batch orders are not implemented on the P4 (no last-run-as-cancelled retention). Pending/printing rows are never matched |

Upstream standard permission error texts are used (`Missing required permissions: ...` for
`queue:create` / `queue:update_all` gates; `Missing permission: queue:<own> or queue:<all>`
for ownership gates). Own-only mismatch on PATCH/DELETE/cancel is `403` (the row is looked up
first, matching upstream); GET hides it as `404`.

### Create body

| Field | Rules |
| --- | --- |
| `archive_id` | source archive; required unless `library_file_id` is sent; both missing/0 -> `400 Either archive_id or library_file_id must be provided`; soft-deleted or unknown -> `404 Archive not found`; when both are sent the archive wins (`library_file_id` stays `null`) |
| `library_file_id` | source library file (see `docs/LIBRARY.md`); active row required (`404 Library file not found`); with auth enabled the caller needs `library:read_all` or ownership (API keys act as their owner) else `404 Library file not found`; no reprint permission needed; G-code gate uses `file_metadata.sliced_for_model`; `required_filament_types`, cached `print_time_seconds` and response engine fields come from the metadata; `clears_plate` inherits the file's flag unless sent explicitly |
| `printer_id` | optional int; must exist (`400 Printer not found`); `null` = unassigned |
| `target_model` | optional string <= 50, normalized like upstream (`"Bambu Lab X1 Carbon"` / codes -> `X1C`, `"Bambu Lab ..."` prefix stripped); must match an active printer's `model` case-insensitively (`400 No active printers for model: <normalized>`) and is stored in that printer's spelling; mutually exclusive with `printer_id` (`400 Cannot specify both printer_id and target_model`) |
| `target_location` | optional string <= 100 |
| `scheduled_time` | optional ISO datetime (`YYYY-MM-DD[T ]HH:MM:SS[.frac][Z|+-HH:MM]`, offsets converted); stored/returned as `...Z`; `null` = ASAP |
| `quantity` | int 1..100 (see above) |
| `insert_at_top`, `insert_position` | pending rows with `position >= insert_position` shift by `quantity`; target clamped to `1..max_pending+1`; otherwise appended at `max_pending+1` |
| `plate_id`, `ams_mapping`, `filament_overrides` | `plate_id` > 0 stored else `null`; `ams_mapping` list of ints (<= 128, `[]` -> `null`); `filament_overrides` list of <= 64 objects (validated `slot_id` >= 1 / string `type`,`color`) |
| `manual_start`, `require_previous_success`, `auto_off_after`, `skip_filament_check`, `gcode_injection`, `confirm_outcome`, `clears_plate` | booleans; `manual_start` is forced to `true` when the caller holds neither `queue:start_unreviewed` nor `queue:update_all` (review gate) |
| `bed_levelling`, `flow_cali`, `nozzle_offset_cali` | tri-state `auto` (default) / `on` / `off`; legacy coercion: bool -> on/off, int 0 -> off, 1 -> on, other int -> auto, strings `"true"/"1"` -> on, `"false"/"0"` -> off |
| `vibration_cali` (default `true`), `layer_inspect`, `timelapse`, `use_ams` (default `true`) | booleans |
| `preheat_override` | `inherit` (default) / `on` / `off`; `preheat_chamber_target_override` int 0..65 or `null` |
| `label` | string, trimmed, blank -> `null`, max 100 |
| `project_id` | non-null -> `404 Project not found` (projects out of scope) |
| `batch_id` | existing batch must be `active`/`failed` (failed reopens to active), else `404 Batch not found` / `400 Cannot add items to a non-active batch`; non-owner needs `queue:update_all`. Without `batch_id`, `quantity > 1` auto-creates a `<source name> ×<quantity>` batch |
| `variants` | Optional non-empty list of candidate files (`[{library_file_id, target_model?, plate_id?, ams_mapping?, nozzle_mapping?, nozzle_rack_choice?, filament_overrides?, clears_plate?}]`); cannot combine with truthy `printer_id` (`400 Cannot specify both printer_id and variants — pick a printer or offer alternatives`) or `archive_id`/`library_file_id` (`400 Cannot combine variants with archive_id or library_file_id — the variants are the files`). Duplicate file ids -> `400 The same file cannot be listed twice as a variant`; each file must be active and library-readable (own-only: creator) else `404 Library file not found: <id>`, have a model (explicit `target_model` or metadata `sliced_for_model`) else `400 <filename> does not say which printer it was sliced for — set its target model explicitly`, pass the model G-code compatibility gate (`400 <filename> was sliced for <sliced_for> and cannot be dispatched to <model> printers`), and target distinct models (`400 <file> and <other> are both for <model> — variants must target different printers`); at least one candidate must have an active printer (`400 No active printers for any of: <models>`). Item stores first candidate's canonical model as `target_model`, no archive/library source, `print_time_seconds` = min candidate estimates; per item quantity copy rows are written to `print_queue_variants` (schema v22 / 35 tables) with per-candidate plate/AMS/nozzle/overrides/required filament types (from the 3MF + overrides)/clears_plate |

Archive gates for queueing: the archive must be visible (caller holds `archives:read_all`, or
owns it via `created_by_id ==` caller user id; API keys act as their owner for `created_by_id`)
else `404 Archive not found`; the caller needs `archives:reprint_all` or (own archive and
`archives:reprint_own`), else `403 Permission archives:reprint_own or archives:reprint_all
required`. `clears_plate: true` requires `printers:clear_plate` (`403 Setting clears_plate
requires printers:clear_plate`). Cross-model G-code gate: an archive whose `sliced_for_model`
is incompatible with the printer model / target model (same normalized key or both in the
X1/P1 family) answers `400 File was sliced for <sliced> and cannot be dispatched to <target>
printers`.

For model-targeted jobs `required_filament_types` is the sorted unique list of the archive's
`filament_type` values plus override types (upstream parses the 3MF; the archive metadata is
used here). `filament_overrides` are stored only when a printer or target model is set.
`created_by_id` is the caller user id (JWT user, or API key owner; legacy ownerless API keys
and auth-off uploads -> `null`).

### PATCH body

Absent fields stay unchanged. `null` clears nullable columns (`printer_id`, `target_model`,
`target_location`, `scheduled_time`, `plate_id`, `ams_mapping`, `filament_overrides`, `label`,
`preheat_chamber_target_override`); `null` is ignored for non-nullable columns (`position`,
booleans, tri-states, `preheat_override`).

Supported: `printer_id` (exists; G-code gate), `target_model` (normalized; active printer;
G-code gate), `target_location`, `position`, `scheduled_time`, `manual_start`,
`require_previous_success`, `auto_off_after`, `skip_filament_check`, `ams_mapping`,
`filament_overrides`, `plate_id`, `bed_levelling`, `flow_cali`, `vibration_cali`,
`layer_inspect`, `timelapse`, `use_ams`, `nozzle_offset_cali`, `confirm_outcome`,
`clears_plate`, `preheat_override`, `preheat_chamber_target_override`, `label`,
`gcode_injection`.

Rules: mutual exclusion of printer and target model is evaluated on the effective values after
the edit (`400`); setting `manual_start` from `true` to `false` requires review authority
(`queue:update_all`, or the job is the caller's / ownerless and the caller holds
`queue:start_unreviewed` or `queue:update_all`), else `403 This job waits for review: someone
who can manage all queue jobs has to start it`; turning `clears_plate` on requires
`printers:clear_plate`; moving a printer-pinned job to a model target clears `ams_mapping` and
(unless sent explicitly) `skip_filament_check`. `position` is written as sent (no shift, like
upstream PATCH).

## Response shape (`PrintQueueItemResponse`-compatible subset)

`id, printer_id, target_model, target_location, required_filament_types, filament_overrides,
waiting_reason (null), gate_failed_models ([]), archive_id, library_file_id,
cost_center_id/cost_center_name/estimated_cost (null), position, scheduled_time,
require_previous_success, auto_off_after, manual_start, filament_short (false),
skip_filament_check, ams_mapping, plate_id, bed_levelling, flow_cali, vibration_cali,
layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, clears_plate,
preheat_override, preheat_chamber_target_override, preheat_note (null), label, status,
started_at (null), completed_at, error_message (null), created_at, archive_name,
archive_thumbnail, archive_deleted, library_file_name/library_file_thumbnail (null),
printer_name, print_time_seconds, filament_used_grams, filament_type, filament_color,
layer_height, nozzle_diameter, sliced_for_model, bed_type, archive_has_slicer_ams_mapping
(false), slicer_ams_mapping (null), created_by_id, created_by_username, batch_id/batch_name
(null), variants ([{library_file_id, filename, target_model, position, clears_plate,
required_filament_types, filament_overrides, plate_id}] from print_queue_variants ordered by
position/id), been_jumped, gcode_injection, cleanup_library_after_dispatch (false),
nozzle_mapping/nozzle_rack_choice/color_substitutions (null)`.

Queue timestamps (`scheduled_time`, `started_at`, `completed_at`, `created_at`) are serialized
ISO-8601 UTC with a trailing `Z`. Archive-derived fields (`archive_name` = print name or
filename, `archive_thumbnail`, `print_time_seconds`, `filament_*`, `layer_height`,
`nozzle_diameter`, `sliced_for_model`, `bed_type`) are suppressed (`null`) and
`archive_deleted=true` when the archive was soft-deleted while the queue row stays (upstream
behavior for soft-deleted archives); hard-deleting an archive (`?purge_stats=true`) cascades
to its queue rows via the `print_queue.archive_id` foreign key.

## Deviations / deferred

- **Dispatch/scheduler deferred**: the scheduler/dispatch loop itself;
  `/start`, `/start-now`, `/stop`, `/printer/{id}/resume` and `/model/{model}/resume` exist as
  DB-only endpoints above; no MQTT/FTPS upload, no print start, no
  status transitions beyond cancel, no `waiting_reason`/`filament_short` scheduler flags.
- **Cross-model variants / live to-do state**: queue-create `variants` storage/resolution,
  response summaries and quantity>1 per-item rows are implemented (cross-model dispatch/resolution
  at print time and variant-group auto-matching are deferred; duplicate clones variant rows and
  checks every candidate library file);
  `cleanup_library_after_dispatch` is deferred; batch endpoints, `/queue/history`,
  `/queue/history/clear` and `/queue/todo` are implemented above (no variant candidate
  cloning/matching; batch dispatch clones the newest item per plate and leaves clones pending
  because no scheduler runs; to-do omits live-state kinds `plate_clear`, `no_sd_card`,
  `sensor_interlock`, `power_on_failed`, `last_print_failed`, `load_filament` and derives
  `plate_changer_empty` from static printer columns); `PATCH /queue/bulk` and
  `POST /queue/duplicate` are implemented (see endpoint rows; billing/budget, batches,
  variants, printer-scope limits and job-added announcements deferred);
  `batch_id`/`batch_name` reflect the assigned batch (queue create accepts an existing active/failed
  `batch_id` and auto-creates a `<name> ×<quantity>` batch when `quantity > 1` without one);
  `cost_center_*`, `estimated_cost` stay `null`/empty. Printer scope (#1727) is enforced
  across queue list/get/history/todo/item routes, create/update/bulk/duplicate, batches and
  reorder/resume: list/history/todo/clear/reorder use the non-strict scope (NULL-printer items
  stay visible; out-of-scope ids look like missing rows -> `404 Queue item not found` /
  `404 Batch not found` / `404 Printer not found`); archive sources must be printed in scope
  (archive printer NULL or own, or a run on an in-scope printer) else `404 Archive not found`;
  restricted API keys cannot queue/start/duplicate model-target/variant/unassigned jobs
  (`400 A caller limited to certain printers must queue to a specific printer, not to any
  printer of a model`); todo lists only in-scope printers and reports `can_start=false` for
  model jobs of restricted API keys; batch list/get/update/ungroup/delete/dispatch answer
  `404 Batch not found` when any member is pinned to an out-of-scope printer; created batch
  dispatch clones are re-checked against the dispatcher's scope. **Filament scope (#3522):**
  `POST /queue` (including variants and archive/library sources) extracts the file's filament
  requirements from the 3MF, applies the job's `filament_overrides` like the scheduler and
  refuses filaments disallowed by the creator's restricted group policies with `403 Your group
  can't print with: <filaments>` (see `docs/AUTH.md`). Library-file
  queue sources (`library_file_id`) exist since the library-files slice (`docs/LIBRARY.md`);
  `library_file_name`/`library_file_thumbnail` and metadata engine fields are filled for them.
  Bulk `POST /api/v1/library/files/add-to-queue` creates pending items from many library files
  (default print options, confirm_outcome, plate_id and filament requirements from the 3MF;
  see `docs/LIBRARY.md`); queue job-added announcements remain deferred.
- **Review-required setting**: upstream gates `manual_start` per caller permissions
  (`queue:start_unreviewed`/`queue:update_all`), no global setting; mirrored.
- **No print defaults from settings**: absent print options default to `auto`/`true`/`false`
  (upstream may take them from Settings -> Print Queue).
- **No per-plate time re-extraction** on `plate_id` PATCH (cached archive time stays).
- Printer and filament scopes are enforced as described above.
- **Projects/cost centers/finance budgets** not implemented: `project_id` -> `404 Project not
  found`, `cost_center_id`/`estimated_cost` accepted but stored `null`; `batch_id` -> `404
  Batch not found`.
- **No realtime queue events yet** (`queue_item_*` toasts/broadcasts stay for the WS event
  slice, see `docs/REALTIME.md`).
