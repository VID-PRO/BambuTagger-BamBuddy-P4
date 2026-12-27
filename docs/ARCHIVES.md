# Phase 2c - Print archives (3MF ingestion, core)

Subset of upstream `models/archive.py` + `schemas/archive.py` + `api/routes/archives.py`
(print archive core, tags), `api/routes/archive_purge.py` + `services/archive_purge.py` (admin
purge), `utils/threemf_tools.py` (3MF metadata) and the archive plate list / plate thumbnail
routes. Schema **v10** adds `print_archives`
(30 tables total with later Phase-2c slices). Firmware: `components/bam_archives/`
(`bam_archives.cpp`, `bam_threemf.cpp` for the ZIP/XML/JSON and G-code extraction) + routes in
`main/http_api.cpp`; files under `/sdcard/bambuddy/archives/`. Simulator mirror +
`tests/test_simulator_archives.py`, `tests/test_simulator_archives_tags_purge.py` and
`tests/test_simulator_plates.py`.

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/archives` (and `/`) | `archives:read_all` or `archives:read_own` | `?printer_id=` (positive), `?limit=` 1..500 (default 50), `?offset=` >= 0; ordered `created_at DESC, id DESC`; soft-deleted rows hidden. Own-only callers see rows with `created_by_id ==` their user id only |
| `POST` | `/api/v1/archives/upload` | `archives:create` | `multipart/form-data` part `file` (file name must end `.3mf`, case-insensitive); `?printer_id=` optional (unknown printer -> `400 Printer not found`); `?prefer_filename_for_name=` bool (`true/1/yes/on`, `false/0/no/off`) |
| `GET` | `/api/v1/archives/{id}` | `archives:read_all` / `archives:read_own` | Invisible rows answer `404 Archive not found` (no existence leak) |
| `PATCH` | `/api/v1/archives/{id}` | `archives:update_all` / `archives:update_own` | JSON object <= 16 KiB; fields below; invisible rows `404 Archive not found` |
| `POST` | `/api/v1/archives/{id}/favorite` | `archives:update_all` / `archives:update_own` | Toggles `is_favorite`, returns the updated archive |
| `DELETE` | `/api/v1/archives/{id}` | `archives:delete_all` / `archives:delete_own` | Default soft delete (`deleted_at`, files removed); `?purge_stats=true` hard-deletes the row. Both paths first delete every related `print_queue` row (`archive_id = id`) and answer `409 Cannot delete archive - <N> related queue item(s) are currently printing. Stop the print first, then retry.` when any related queue item has status `printing` (nothing changes). Returns `{"status": "deleted", "purged_from_stats": bool}`. Own-only caller deleting someone else's row: `403 You can only delete your own archives`; missing/already deleted: `404 Archive not found` |
| `GET` | `/api/v1/archives/tags` | `archives:read_all` / `archives:read_own` | Unique tokens from the CSV `tags` column of active (`deleted_at IS NULL`) archives in caller scope (read_own: `created_by_id ==` caller user id; auth off: all), trimmed, empty tokens ignored. Returns `[{name, count}]` sorted by `count` descending, then `lower(name)` ascending (ties keep archive scan order). Deleted archives are never listed |
| `PUT` | `/api/v1/archives/tags/{tag_name}` | `archives:update_all` | `{tag_name}` is URL-decoded. JSON object body `{"new_name": str}`; missing/non-string/empty-after-trim -> `400 new_name is required`; malformed JSON `400 Invalid JSON body`; non-object `422 Invalid request`. Renames the exact trimmed token across every active archive (all owners; soft-deleted archives untouched); `new_name` is trimmed, tokens are re-joined with `", "` and deduplicated preserving order. Same name or unknown tag -> `{"affected": 0}`; returns `{"affected": N}` (archives changed) |
| `DELETE` | `/api/v1/archives/tags/{tag_name}` | `archives:update_all` | Removes the exact trimmed token from every active archive; re-joins remaining tokens with `", "`, or sets `tags = NULL` when none remain. Returns `{"affected": N}` |
| `GET` | `/api/v1/archives/purge/preview` | `archives:purge` | Query `older_than_days` required int 1..3650; `purge_stats` bool (default false; `true/1/yes/on` / `false/0/no/off`, anything else -> `422 Invalid request`). Last activity = `COALESCE(completed_at, started_at, created_at)`. Eligible = last activity older than `now - older_than_days` (UTC SQLite time) AND not favourite (`COALESCE(is_favorite, 0) = 0`); `purge_stats=false` additionally requires `deleted_at IS NULL` (fresh soft-deletions only), `purge_stats=true` includes already-soft-deleted rows (eligible for hard-delete). Returns `{"count", "total_bytes", "sample_filenames" (first 5 by last activity, then id), "older_than_days", "favorites_kept"}`; `favorites_kept` counts old favourites (same `deleted_at` filter) |
| `POST` | `/api/v1/archives/purge` | `archives:purge` | JSON object body `{"older_than_days": int 1..3650 (required), "purge_stats": bool = false}`; invalid types/range -> `422 Invalid request`, malformed JSON `400 Invalid JSON body`. Re-evaluates eligible archives; for each id in ascending order: skips when any related `print_queue` row is `printing`; deletes all related queue rows; `purge_stats=true` hard-deletes the archive row, false sets `deleted_at = now` (already soft-deleted rows only eligible in stats mode). Stored 3MF + thumbnail files are unlinked after commit. Returns `{"deleted": N, "purge_stats": bool}`; repeated soft runs are idempotent |
| `GET` | `/api/v1/archives/purge/settings` | `archives:purge` | `{"enabled": bool, "days": int, "purge_stats": bool}` from `settings` keys `archive_auto_purge_enabled`, `archive_auto_purge_days`, `archive_auto_purge_stats`. Defaults `false / 365 / false`; unparsable days fall back to 365, parsed days clamp to 7..3650; booleans are true only when the stored value is `true` (case-insensitive) |
| `PUT` | `/api/v1/archives/purge/settings` | `archives:purge` | JSON object with optional `enabled` bool (default false), `days` int 7..3650 (default 365), `purge_stats` bool (default false); omitted fields reset to defaults; wrong types/range -> `422 Invalid request` (the upstream explicit `400 days must be between...` is shadowed by the Pydantic field bounds). Persists the three settings keys and returns the saved object. **No automatic sweeper/auto-purge loop runs on the P4** |
| `GET` | `/api/v1/archives/{id}/gcode` | `archives:read_all` / `archives:read_own` | Query `plate` optional signed int (invalid -> `422 Invalid request`). Visible active archive (`404 Archive not found`) and stored file on disk (`404 File not found`) are checked first. `plate < 1` -> `400 Plate index must be >= 1`. Reads `Metadata/*.gcode` members from the ZIP (non-Metadata members ignored): no explicit plate returns the lowest numbered `Metadata/plate_<n>.gcode` (zero-padded numbers match), else the first `.gcode` member; `?plate=N` requires an exact plate number (`404 Plate N not found in this archive`). No members -> `404 No G-code found. This file hasn't been sliced yet - G-code is only available after slicing in Bambu Studio.`; unreadable ZIP -> `400 Invalid 3MF file`; entry > 16 MiB -> `413 G-code too large`. Success: raw G-code `Content-Type: text/plain; charset=utf-8`, `Cache-Control: no-store` |
| `POST` | `/api/v1/archives/{id}/slicer-token` | `archives:read_all` / `archives:read_own` | Visible active archive (`404 Archive not found`); returns `{"token": "<32-char urlsafe>"}`. Token row in `auth_ephemeral_tokens` (`token_type='slicer_download'`, `nonce='archive:<id>'`, TTL 300 s); expired slicer tokens are pruned opportunistically when minting |
| `GET` | `/api/v1/archives/{id}/dl/{token}/{filename}` | slicer token only (no auth headers) | Verifies the token is unexpired and bound to `archive:<id>` (multi-use within TTL, `single_use=false`), else `403 Invalid or expired download token` (checked before archive lookup). Active archive missing -> `404 Archive not found`; stored file missing -> `404 File not found`. Serves the 3MF bytes with `Content-Type: application/vnd.ms-package.3dmanufacturing-3dmodel+xml`, `Content-Disposition: attachment; filename="<archive.filename>"`, `Cache-Control: no-store`; the URL `{filename}` segment is cosmetic |
| `POST` | `/api/v1/archives/{id}/source` | `archives:update_all` / `archives:update_own` | Multipart `file` part; filename basename must end `.3mf` else `400 File must be a .3mf file`; bytes must start `PK\x03\x04` else `400 This .3mf file isn't a valid ZIP container...` (same detail as library); body cap 16 MiB (`413 File too large`), empty/wrong multipart `400 Invalid request body`. Stores under `<archive file dir>/source/<basename>` (replacing/unlinking any previous source file), updates `print_archives.source_3mf_path`; returns `{"status": "uploaded", "source_3mf_path": "<relative>", "filename": "<basename>"}` |
| `POST` | `/api/v1/archives/{id}/reprint` | `queue:create` | Legacy deprecation stub (upstream): requires query `printer_id` signed int (missing/invalid -> `422 Invalid request`), does not look up the archive, always `410 Direct archive reprint has been removed. Create a print queue item with POST /queue/.` |
| `POST` | `/api/v1/archives/{id}/f3d` | `archives:update_all` / `archives:update_own` | Multipart `file` part; basename (stripped of directory components; case-sensitive) must end `.f3d` else `400 File must be a .f3d file`; bytes stored verbatim (no header validation); 16 MiB cap (`413 File too large`), empty/bad multipart `400 Invalid request body`. Stores under `<archive file dir>/f3d/<basename>` (replacing/unlinking old file), updates `print_archives.f3d_path`; returns `{"status": "uploaded", "f3d_path": "<relative>", "filename": "<basename>"}` |
| `GET` | `/api/v1/archives/{id}/f3d` | `archives:read_all` / `archives:read_own` | Invisible/deleted archive -> `404 Archive not found`; no attached path -> `404 No F3D file attached to this archive`; missing bytes -> `404 F3D file not found on disk`. Serves bytes `application/octet-stream`, `Content-Disposition: attachment; filename="<stored basename>"`, `Cache-Control: no-store` |
| `DELETE` | `/api/v1/archives/{id}/f3d` | `archives:delete_all` / `archives:delete_own` | Invisible/deleted archive -> `404 Archive not found`; no attached file -> `404 No F3D file attached to this archive`. Unlinks the stored file if present and clears `f3d_path`; returns `{"status": "deleted"}` |
| `POST` | `/api/v1/archives/{id}/source-slicer-token` | `archives:read_all` / `archives:read_own` | Visible active archive (`404 Archive not found`); no attached `source_3mf_path` -> `404 No source 3MF attached to this archive` (path non-empty is enough even if the file is missing on disk). Mints a 300 s download token bound to resource type `source` + archive id (`nonce='source:<id>'`); returns `{"token": "<32-char>"}` |
| `GET` | `/api/v1/archives/{id}/source-dl/{token}/{filename}` | source slicer token only (no auth headers) | Verifies unexpired token bound to `source:<id>` (multi-use within TTL), else `403 Invalid or expired download token` (before archive lookup; archive/library tokens are rejected). Missing archive -> `404 Archive not found`; no attached source -> `404 No source 3MF attached to this archive`; missing bytes -> `404 Source 3MF file not found on disk`. Serves source bytes `application/vnd.ms-package.3dmanufacturing-3dmodel+xml`, `Content-Disposition: attachment; filename="<url filename, .3mf appended when absent>"`, `Cache-Control: no-store` |
| `POST` | `/api/v1/archives/upload-source` | `archives:update_all` (API keys `can_manage_archives`, no ownership fallback) | Multipart `file` part; basename must end `.3mf` (`400 File must be a .3mf file`) and start `PK\x03\x04` (`400 <library invalid ZIP detail>`); 16 MiB cap (`413 File too large`), empty/bad multipart `400 Invalid request body`. `?print_name=` optional (URL-decoded; default = basename minus `.3mf`, trailing `_source` stripped). Matches newest active (`deleted_at IS NULL`) archive by: exact `print_name`, then `filename LIKE '<name>%'`, then `print_name LIKE '%<name>%'` (case-insensitive); no match -> `404 No archive found matching '<name>'`. Saves/replaces under the matched archive's `source/` dir and returns `{"status": "uploaded", "archive_id", "archive_name", "source_3mf_path", "filename"}` |
| `GET` | `/api/v1/archives/{id}/source` (and `/source/{filename}`) | `archives:read_all` / `archives:read_own` | Invisible/deleted archive -> `404 Archive not found`; no attached path -> `404 No source 3MF attached to this archive`; missing bytes -> `404 Source 3MF file not found on disk`. Serves source bytes with `Content-Type: application/vnd.ms-package.3dmanufacturing-3dmodel+xml`, `Content-Disposition: attachment`; plain route uses the stored basename, `/{filename}` uses the URL-decoded segment (appending `.3mf` if absent); `Cache-Control: no-store` |
| `DELETE` | `/api/v1/archives/{id}/source` | `archives:delete_all` / `archives:delete_own` | Invisible/deleted archive -> `404 Archive not found`; no attached source -> `404 No source 3MF attached to this archive`. Unlinks the stored source file if present and clears `source_3mf_path`; returns `{"status": "deleted"}` |
| `GET` | `/api/v1/archives/no-3mf-warning` | `archives:read_all` / `archives:read_own` | Active archives created within the last 30 days (`created_at >= datetime('now','-30 days')`, `deleted_at IS NULL`, `extra_data` non-null; own-only: `created_by_id = caller`) whose `extra_data` JSON object has a truthy `no_3mf_available`. Returns `{"has_fallback": bool, "reason": str\|null}`; when any fallback row exists, `reason` is the highest-priority `no_3mf_reason` present: `ftps_cooloff` > `ftp_transfer_failed` > `internal_storage` > `no_external_storage` > `internal_history`, else `null`. Malformed JSON / non-object / falsy flags are ignored; the P4 has no archive fallback path setting `extra_data` yet, so it normally answers `{"has_fallback": false, "reason": null}` |
| `GET` | `/api/v1/archives/{id}/capabilities` | `archives:read_all` / `archives:read_own` | Invisible/deleted archive -> `404 Archive not found`; missing bytes -> `404 File not found`; unreadable ZIP -> `400 Invalid 3MF file`. Returns `{has_model, has_gcode, has_source, build_volume, filament_colors}`: `has_model` when the source or archive `*.model` member contains `<mesh` or `<vertex`; `has_gcode` when any member ends `.gcode`; `has_source` when an attached source 3MF exists on disk (its mesh/colors/build-volume take precedence when non-default, archive values fill missing parts); `build_volume` from `project_settings.config` `printable_area`/`printable_height` with 256 defaults per missing side (object `{x:256,y:256,z:256}` when neither); `filament_colors` from `slice_info.config` used filaments (`used_g > 0`, `id - 1` tool index, later entries overwrite), mixed-slot colors (`mixed_filament id` defaulting missing tool indices to `#00AE42`), else `project_settings.config` `filament_colour` non-empty string list |
| `GET` | `/api/v1/archives/{id}/duplicates` | `archives:read_all` / `archives:read_own` | Invisible/deleted/missing reference -> `404 Archive not found`. Active archives visible in caller scope (`created_by_id = caller` for own-only; soft-deleted excluded, reference itself excluded): exact matches share non-empty `content_hash` (`match_type: "exact"`, newest `created_at` first, max 10), then similar matches (reference `print_name` matched case-insensitively by `LIKE` plus equal `content_hash` when the reference has one, else name alone; `match_type: "similar"`, skip ids already exact, max 10). Entries `{id, print_name, created_at (ISO with T), match_type}`; returns `{duplicates, count}` |
| `GET` | `/api/v1/archives/{id}/similar` | `archives:read_all` / `archives:read_own` | `limit` optional signed int (default 10, invalid -> `422 Invalid request`). Visible active archives excluding the reference and soft-deleted rows: same `print_name` (`score 100`, `Same print name`, exact equality), then same non-empty `content_hash` (`95`, `Same file content`), then same non-empty `filament_type` (`50`, `Same filament type (<type>)`), each group newest `created_at` first, deduplicated by id, limited overall to `limit` (`limit=0` -> `[]`; negative drops trailing entries). Entries `{archive: {id, print_name (print name or filename), status, created_at}, match_reason, match_score}` sorted score desc |
| `GET` | `/api/v1/archives/{id}/delete-impact` | `archives:read_all` / `archives:read_own` | Invisible/deleted/missing archive -> `404 Archive not found`. Counts all related `print_queue` rows (`archive_id = id`, every status) and how many have `status = 'printing'`: returns `{"related_queue_items": int, "currently_printing": int}` |
| `GET` | `/api/v1/archives/{id}/file/{filename}` | `archives:read_all` / `archives:read_own` | Same visibility/gate as `/download`; `{filename}` is cosmetic (ignored for lookup). Serves the stored 3MF bytes with `Content-Type: application/vnd.ms-package.3dmanufacturing-3dmodel+xml`, `Content-Disposition: attachment; filename="<archive.filename>"`, `Cache-Control: no-store`; missing row `404 Archive not found`, missing bytes `404 File not found`, malformed/missing filename segment `404 Not Found` |
| `GET` | `/api/v1/archives/{id}/download` | `archives:read_all` / `archives:read_own` | Stored 3MF bytes, `Content-Type: application/vnd.ms-package.3dmanufacturing-3dmodel+xml`, `Content-Disposition: attachment` (or `inline` with `?inline=true`). Missing file on disk: `404 File not found` |
| `GET` | `/api/v1/archives/{id}/thumbnail` | media token (`?token=`) or header ownership | Auth disabled: anonymous allowed. Auth enabled: `?token=` must be a media token resolved to an active local user holding `archives:read_all` (all) or `archives:read_own` (owner check); missing/invalid/API-key-minted/deactivated -> `401 Valid media token required. Obtain one from POST /api/v1/auth/media-token`; neither permission -> `403 Missing permission: archives:read_own or archives:read_all`. No `?token=`: normal header ownership gate. Response `image/png`, `Cache-Control: no-cache, must-revalidate`, `ETag: "<mtime>"`; `404 Thumbnail not found` / `404 Thumbnail file not found`; invisible rows `404 Archive not found` |
| `GET` | `/api/v1/archives/{id}/plates` | `archives:read_all` / `archives:read_own` | Visible active archive (`404 Archive not found`), stored file on disk (`404 Archive file not found`; missing SD -> `503 Archive storage not ready`). Plate indices come from numeric `Metadata/plate_<n>.gcode` members; only when the ZIP holds no `Metadata/plate_*.gcode` at all fall back to `Metadata/plate_<n>.json` / `.png` (non-numeric names ignored). Returns `{archive_id, filename, plates, is_multi_plate, has_mixed_filaments, has_gcode, embedded_printer, embedded_process, design_overrides, design_filament_setting_overrides, build_volume}`. Each plate: `{index, name, objects, object_count, has_thumbnail, thumbnail_url, print_time_seconds, filament_used_grams, filaments: [{slot_id, type, color, tray_info_idx, used_grams, used_meters}], mixed_filaments, bed_type}`. Name precedence: `model_settings.config` `plater_name` (trimmed non-empty) -> first `slice_info.config` object -> first fallback object (`plate_<n>.json` `bbox_objects[].name`, else `model_settings.config` plate `object_id`s mapped through object `name` or `Object <id>`) -> `null`. Filaments: `used_g > 0` or a `directly_used`/`used_for_object`/`used_for_support` attribute equal to `true` (case/whitespace-insensitive), sorted by `slot_id`, `used_grams` rounded to 1 decimal, `used_m` (0 when empty/absent). A readable ZIP with no plate metadata at all returns the early-minimal shape `{archive_id, filename, plates: [], is_multi_plate: false, build_volume}` (the project-settings build volume object or `null`); unreadable ZIP returns the full shape with `plates: []`. Decode/XML-parse errors in `slice_info.config`, or non-numeric used filament `id` / non-numeric non-empty `used_m`, abort the plates payload to the full shape with `plates: []` (`has_gcode` still reflects gcode members, and the project-settings extras below are kept); malformed `model_settings.config` / `plate_<n>.json` are skipped. Extras from `Metadata/project_settings.config`: `embedded_printer` = `printer_settings_id`, `embedded_process` = `print_settings_id` (string trimmed, or first non-empty string in a list, else `null`); `build_volume` = `{x, y, z}` in mm from `printable_area` corner strings (`"XxY"`, max-min spans, default 256 per side without usable area/height) and `printable_height` (number/string or first list entry, > 0, default 256), `null` when neither an area nor a positive height is stated; `design_overrides` = process settings from `different_settings_to_system[0]` (`;`-separated trimmed keys present in the config, sorted by key) as `{key, value (raw config value), printer_coupled, preset_defining}` (printer-coupled = exact keys `default_acceleration`, `independent_support_layer_height`, `precise_z_height`, `travel_acceleration`, `enable_wrapping_detection` or lower-case substrings `prime_tower`, `_speed`, `speed_`, `acceleration`, `_accel`, `jerk`, `fan_speed`, `_temperature`, `temperature_`; preset-defining = `layer_height`, `initial_layer_print_height`); `design_filament_setting_overrides` = per filament slot one object of carryable changed values from `different_settings_to_system[1..N]` for keys `nozzle_temperature` / `nozzle_temperature_initial_layer` (integer 165..360), `filament_flow_ratio` (> 0 .. 2), `filament_retraction_length` (0..20), `filament_max_volumetric_speed` (> 0 .. 200), normalised to numeric strings (integral floats as ints for integer keys, plain decimal strings/numbers only, `nil`/out-of-range/invalid skipped); per-slot arrays are either one value per filament slot or a dual-nozzle `filament_self_index` + `filament_extruder_variant` layout (first usable value per slot; empty object for slots without values). With `filament_settings_id` a list, a `different_settings_to_system` length other than `len(filament_settings_id) + 2` disables both override lists (without a list `design_overrides` still reads index 0; `design_filament_setting_overrides` stays `[]`). `mixed_filaments` per plate / `has_mixed_filaments`: see below |
| `GET` | `/api/v1/archives/{id}/plate-thumbnail/{plate_index}` | media token (`?token=`) or header ownership | Same media-token/ownership gate as `/thumbnail` (`401 Valid media token required...` for bad/absent-invalid token, `403 Missing permission: archives:read_own or archives:read_all`, `404 Archive not found` for invisible rows). `plate_index` is any signed integer (0/negative -> `404 Thumbnail for plate <n> not found`, non-integer path -> `404 Not Found`). Reads `Metadata/plate_<n>.png` verbatim as `image/png`; missing entry, invalid ZIP or non-PNG member -> `404 Thumbnail for plate <n> not found`; missing file on disk -> `404 Archive file not found` |
| `GET` | `/api/v1/archives/{id}/filament-requirements` | `archives:read_all` / `archives:read_own` | Visible active archive (`404 Archive not found`), stored file on disk (`404 Archive file not found`; missing SD -> `503 Archive storage not ready`). Query: `plate_id` optional signed int (invalid -> `422 Invalid request`), `full_slots` bool (`true/1/yes/on` / `false/0/no/off`, invalid -> `422 Invalid request`), `request_id` ignored. Returns `{archive_id, filename, plate_id, filaments, mixed_filaments, variable_layer_height}`. `mixed_filaments`: `extract_mixed_filaments_from_3mf` — `<mixed_filament id type color components>` entries from `Metadata/slice_info.config` plates matching `plate_id` (or every plate without a filter, first occurrence per slot wins across plates, sorted by `slot_id`), `{slot_id, type, color, components: [int 1-based physical slots], ratios: [float] (project_settings `filament_mixed_sublayer_ratios` for that slot when length matches components, else []), gradient: {start, end} (from `filament_mixed_gradient == "1"` + two-value `filament_mixed_gradient_range`) or null}`. `variable_layer_height`: `Metadata/layer_heights_profile.txt` exists and has non-whitespace bytes. `filaments`: with `plate_id`, the first `<plate>` whose first `index` metadata parses to it, its direct `<filament>` children; without, every `<filament>` descendant in document order (duplicates across plates kept). A filament is included when `id` is non-empty and (`used_g > 0` or `directly_used`/`used_for_object`/`used_for_support` == `true`, case/whitespace-insensitive): `{slot_id, type, color, used_grams (rounded 1 decimal), used_meters (0 when empty/absent), tray_info_idx, used_in_plate: true}`, sorted by `slot_id`. `full_slots=true` widens a non-empty list to one row per physical project slot from `Metadata/project_settings.config` (`filament_type` / `filament_colour`, mixed slots skipped): used rows kept whole with `used_in_plate: true`, missing project slots added as `{slot_id, type, color, used_grams: 0, used_meters: 0, used_in_plate: false}` (no `tray_info_idx`), used slots beyond the project list appended with `used_in_plate: true`. When no slice_info filaments remain, falls back to project physical slots (same rows with `used_in_plate: true`) and project mixes (`filament_is_mixed` + `filament_mixed_components`, all mixes because plate geometry/sidecar preview is not evaluated on the P4). Malformed `slice_info.config` / invalid UTF-8, non-numeric used filament id or non-numeric non-empty `used_m` abort slice parsing: rows collected so far are returned unsorted (no project fallback, no `full_slots`), while `mixed_filaments` and `variable_layer_height` keep their independently computed values. Unreadable ZIP / missing metadata -> empty defaults |

Ownership gate details: `*_all` is tried first (admin, auth off, API keys whose scope flag maps
the permission), then `*_own` with the per-row `created_by_id == caller.user_id` check. Only a
permission failure (403) falls through to the own check; 401/503 responses are forwarded.
Without either permission: `403 Missing permission: <own> or <all>`. API-key scope map:
`archives:read*` -> `can_read_status`; `archives:create/update_*/delete_*` ->
`can_manage_archives` (both the `_all` and `_own` names map to the same flag, so a key with that
flag always gets `*_all`; legacy/ownerless keys can modify all rows). API-key uploads create
rows with `created_by_id = null` (like upstream's `RequirePermissionIfAuthEnabled` returning no
user for keys); JWT uploads record the user id. Tag mutations require `archives:update_all`
directly (no ownership fallback): JWT users without it get
`403 Missing required permissions: archives:update_all`, API keys without `can_manage_archives`
get `403 API key does not have 'can_manage_archives' permission`. The purge routes require
`archives:purge`, which has no API-key scope mapping: API keys answer `403 API keys cannot be
used for administrative operations`, JWT users without the permission
`403 Missing required permissions: archives:purge` (Administrators pass via the permission
grant).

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

`/archives/upload-bulk`, `/merge*`, `/last-per-printer`, `/slim`, `/prints`,
`/search*`, `/analysis/failures`, `/compare`, `/export*`, `/stats*` (depends on the print-log
table), `/{id}/runs*`, `/{id}/timelapse*`,
`/{id}/printer-media`, `/{id}/media*`, `/recalculate-costs`,
`/backfill-hashes`, background auto-purge sweeper (settings persist only), per-printer scope
filtering, full `extra_data` parsing/`object_count`/MakerWorld-id duplicate detection, print-log row cleanup
for `purge_stats=true` (no print-log table yet). Archive writes emit no realtime WebSocket event
yet (upstream `archive_created`/`archive_updated` stay for the WS event slice).
`created_by_username`, `project_name`, `started_at`/`completed_at` in responses, run/cost
aggregates remain `null`/default.

Plate `mixed_filaments` / `has_mixed_filaments` are computed: `has_mixed_filaments` is true when
`project_settings.config` `filament_is_mixed` marks any slot as `"1"`; per plate, sliced files
read that plate's `<mixed_filament>` entries from `slice_info.config` with recipes from
`project_settings.config` (`filament_mixed_sublayer_ratios`, `filament_mixed_gradient`,
`filament_mixed_gradient_range`); unsliced projects (no `Metadata/plate_*.gcode`) fall back to
all project mixes on every plate because the 3MF solid `paint_color` geometry scoping is not
parsed. Filament-requirements does not use the slicer sidecar preview or 3MF geometry slot
sets: its project fallback marks every project physical slot used and returns all project
mixes; `nozzle_id` / rack `group_id`/`group` annotations are deferred.
