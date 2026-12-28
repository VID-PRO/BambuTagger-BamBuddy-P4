# Phase 2c - Projects

Subset of upstream `models/project.py`, `models/project_bom.py`,
`schemas/project.py` and `api/routes/projects.py` backed by schema **v23**
(`projects`, `project_bom_items`; the database is now 50 tables after finance v24,
auth v26, notifications v27 and OIDC/tokens v28, `docs/STORAGE.md`).
Firmware logic lives in `components/bam_projects/` (`bam_projects.cpp`);
simulator mirrors it in `tools/simulate_p4.py`; tests:
`tests/test_simulator_projects.py`.

Projects carry no per-row owner: read access is the `projects:read` gate,
mutations use `projects:create` / `projects:update` / `projects:delete` (API keys
`can_manage_projects`, reads `can_read_status`). Missing ids answer
`404 {"detail": "Project not found"}`.

## Endpoints

| Method | Path | Permission | Contract |
| --- | --- | --- | --- |
| `GET` | `/api/v1/projects` (and `/`) | `projects:read` | Array of `ProjectListResponse` ordered `updated_at DESC, id DESC`; optional `?status=` exact filter (empty = all). Quick stats per project from live archive runs (`print_log_entries` joined `print_archives`, soft-deleted archives excluded): `archive_count` (runs), `total_items` (run quantities), `completed_count` (quantities of completed runs whose `user_verdict != 'reject'`), `failed_count` (failed/aborted/cancelled/stopped runs), `queue_count` (pending+printing queue items), `progress_percent` (runs / `target_count`, 1 decimal, null without target), `parent_id`, `child_count`, up to 6 recent live archive previews (`id, print_name, thumbnail_path, status, filament_type, filament_color`) scoped to archive visibility (auth off / `archives:read_all` all; `archives:read_own` own `created_by_id`; otherwise `[]`). Counts/totals are not owner-scoped. |
| `POST` | `/api/v1/projects` (and `/`) | `projects:create` | Body `ProjectCreate`: required `name` string; optional nullable `description`, `color`, `notes`, `tags` strings; `target_count`, `target_parts_count`, `target_sets`, `parent_id` integers; `budget` number; `due_date` ISO datetime; `priority` default `normal` in `low/normal/high/urgent` (`400 Invalid priority`); `url` must be empty or `http(s)://` (trimmed, whitespace -> null, otherwise `422 Invalid request`). `parent_id=0` = null; missing parent -> `400 Parent project not found`. Returns `ProjectResponse` (200) with own `stats` and empty children/rollup. |
| `GET` | `/api/v1/projects/{id}` | `projects:read` | `ProjectResponse` with own stats, `parent_name`, direct `children` previews (sorted by name), `descendant_count`, and `rollup_stats` over itself + all descendants (null without sub-projects). |
| `PATCH` | `/api/v1/projects/{id}` | `projects:update` | Partial update. `name`/`status`/`priority` null = unchanged (`name` string, `status` in `active/completed/archived` -> `400 Invalid status`, `priority` valid -> `400 Invalid priority`); `description`/`color`/`notes`/`target_count`/`target_parts_count` only written when non-null; sent `target_sets`, `tags`, `due_date`, `budget`, `url` accept null to clear (`url` whitespace -> null). `parent_id`: null ignored, `0` clears, self -> `400 Project cannot be its own parent`, missing -> `400 Parent project not found`, descendant -> `400 Project cannot be moved under one of its own sub-projects`. Validation errors `422 Invalid request`. |
| `DELETE` | `/api/v1/projects/{id}` | `projects:delete` | Direct sub-projects move to the deleted project's parent; BOM items are deleted; linked archives, queue items and library folders get `project_id = NULL`; returns `200 {"message": "Project deleted"}`. |
| `GET` | `/api/v1/projects/templates` | `projects:read` | Templates (`is_template=1`) ordered by name as `ProjectListResponse`: `archive_count` counts live archive rows of the template, all run stats/queue_count = 0, `progress_percent=null`, `archives=[]`, `parent_id=null`, `child_count=0`. |
| `POST` | `/api/v1/projects/from-template/{template_id}?name=` | `projects:create` | `404 Template not found` / `400 Project is not a template`. Copies description, color, target counts/sets, notes, tags, priority, budget, url, and BOM items (reset `quantity_acquired=0`, drop archive links); new project is active, non-template, `template_source_id=template.id`, no due date/parent/cover. Default name strips every ` (Template)` from the template name. |
| `POST` | `/api/v1/projects/{id}/create-template` | `projects:create` | `404 Project not found`; creates an active template named `<name> (Template)` with `is_template=true`, `template_source_id=source.id`, copied settings + BOM items (acquired reset, archive links dropped), no due date/parent/cover. |
| `GET` | `/api/v1/projects/{id}/bom` | `projects:read` | `404 Project not found`; items ordered `sort_order, id` with `id, project_id, name, quantity_needed, quantity_acquired, unit_price, sourcing_url, archive_id, archive_name, stl_filename, remarks, sort_order, is_complete` (`quantity_acquired >= quantity_needed`), timestamps. Archive links are live and read-visible to the caller (`archives:read_all`, or own `created_by_id` for read_own; API keys act with their owner's rights); hidden/deleted archives read as `archive_id=null, archive_name=null`. |
| `POST` | `/api/v1/projects/{id}/bom` | `projects:update` | Body `name` required string, `quantity_needed` int default 1, optional nullable `unit_price` number, `sourcing_url`, `archive_id` int (`0` = null), `stl_filename`, `remarks`; invalid types `422`. `404 Project not found`; nonzero archive id must be live and read-visible -> `400 Archive not found`. `quantity_acquired=0`, `sort_order = max+1`, returns `BOMItemResponse`. |
| `PATCH` | `/api/v1/projects/{id}/bom/{item_id}` | `projects:update` | Item scoped to project (`404 BOM item not found`). Null values are ignored; `unit_price=0`, empty `sourcing_url`/`stl_filename`/`remarks` clear to null; `archive_id=0` clears, nonzero requires live read-visible archive (`400 Archive not found`). Type errors `422` before lookup. |
| `DELETE` | `/api/v1/projects/{id}/bom/{item_id}` | `projects:update` | `404 BOM item not found` when not in project; returns `{"status":"success","message":"BOM item deleted"}`. |
| `POST` | `/api/v1/projects/{id}/add-archives` | `projects:update` | Body `{"archive_ids": [int,...]}` (unique ints; invalid/missing -> `422` before project lookup). `404 Project not found`. Rows the caller may edit via archive ownership (`archives:update_all`, else `archives:update_own` own `created_by_id`; API keys use owner rights) get `project_id`; returns `{"message": "Added N archives to project", "count": N}`. |
| `POST` | `/api/v1/projects/{id}/remove-archives` | `projects:update` | Same editable scope; only rows currently in this project are unlinked; no project existence check (unknown project -> count 0); `{"message": "Removed N archives from project", "count": N}`. |
| `POST` | `/api/v1/projects/{id}/add-queue` | `projects:update` | Body `{"queue_item_ids": [int,...]}`; `404 Project not found`; editable via queue ownership (`queue:update_all` / `queue:update_own`); returns `{"message": "Added N queue items to project", "count": N}`. |
| `POST` | `/api/v1/projects/{id}/cover-image` | `projects:update` | Multipart `file`; extension in `.jpg/.jpeg/.png/.gif/.webp` else `400 Cover image must be one of ['.gif', '.jpeg', '.jpg', '.png', '.webp']`; up to 16 MiB (`413 File too large`); stores `projects/<id>/attachments/cover_<32hex><ext>`, deletes the previous cover, updates `cover_image_filename`; returns `{"status":"success","filename":..., "size":...}`. |
| `GET` | `/api/v1/projects/{id}/cover-image` | `projects:read` via media token (`?token=`) or header/API key | Auth off allows. Token flow: invalid/inactive -> `401 Valid media token required. Obtain one from POST /api/v1/auth/media-token`; missing permission -> `403 Missing required permissions: projects:read`. `404 Project not found`; `404 No cover image set`; missing file clears `cover_image_filename` and answers `404 Cover image file not found`; otherwise raw image bytes with content type. |
| `DELETE` | `/api/v1/projects/{id}/cover-image` | `projects:update` | `404 Project not found`; removes file when set, clears `cover_image_filename`, returns `{"status":"success"}` (also when none was set). |
| `GET` | `/api/v1/projects/{id}/archives?limit=&offset=` | `projects:read` | `limit` default 100, `offset` 0 (signed ints, invalid -> `422 Invalid request`). `404 Project not found`. Live archives (`deleted_at IS NULL`) in the caller's archive read scope (`archives:read_all`, else own `created_by_id` with `archives:read_own`; API keys use owner rights; otherwise `[]`), ordered `created_at DESC, id DESC`, paged with limit/offset and returned as `ArchiveResponse` objects. |
| `GET` | `/api/v1/projects/{id}/queue` | `projects:read` | `404 Project not found`; queue items in the caller's queue read scope (`queue:read_all` / own `queue:read_own`), ordered `position, id`, returned as full queue item responses (same shape as `GET /queue/{id}`). |
| `GET` | `/api/v1/projects/{id}/file-progress` | `projects:read` | `404 Project not found`. Active library files in folders linked to the project; counters are returned only for files with at least one non-zero count, sorted by `file_id`: `completed_count` / `failed_count` / `rejected_count` count runs of project archives (live archives, resolved by archive `library_file_id`, then content hash, then filename); `queued_count` / `printing_count` count pending/printing queue items of the project or pointing at a project file (resolved by item/archive library file id, library file hash/archive hash, then filename) inside the caller's queue read scope. Auth off sees all runs/queue rows; runs themselves are not owner-scoped. |
| `GET` | `/api/v1/projects/{id}/timeline?limit=` | `projects:read` | `limit` default 50 (signed int, invalid -> `422`); `404 Project not found`. Events: `project_created` (always); one `print_completed`/`print_failed` per live archive run with status `completed`/`failed` and verdict not `reject` (rejected runs omitted; `description` uses run print_name else archive print_name; metadata `{archive_id, print_time_hours, filament_grams}` for completed, `{archive_id}` for failed); live archives without any log entries with status completed/failed (`print_completed`/`print_failed` using archive times/estimates); visible queue items `printing` -> `print_started` (`started_at` or `created_at`) and `pending` -> `queued` (`created_at`) with resolved display name (live archive print_name/filename, library metadata print_name/filename, first variant library filename, else null) and metadata `{queue_item_id}`. Ordering is timestamp descending (stable ties), then truncated to `limit`. Archive events follow archive read scope; queue events follow queue read scope. |
| `GET` | `/api/v1/projects/{id}/export?format=zip\|json` | `projects:read` | `404 Project not found`. `format=json` returns `{name, description, color, status, target_count, target_parts_count, target_sets, notes, tags, due_date, priority, budget, bom_items, linked_folders}` (no ids/url; BOM ordered `sort_order, id` with `name, quantity_needed, quantity_acquired, unit_price, sourcing_url, stl_filename, remarks`; linked folders ordered by name with `{name, files: [{filename, file_type, notes}]}`). Any other format (default `zip`) returns an `application/zip` attachment `<safe name>_<YYYY-MM-DD>.zip` with `project.json` plus `files/<folder>/<filename>` and `files/<folder>/.thumbnails/<filename>.png` for files with readable storage. Folder/file visibility: auth off or `library:read_all` (effective permission) sees all linked folders and active files of the project; `library:read_own` sees visible folders (own/shared/ancestors of folders holding own active files) with only own active files; no library read permission yields `linked_folders=[]`. |
| `POST` | `/api/v1/projects/import` | `projects:create` | Body `ProjectImport`: required `name`; optional nullable strings `description/color/notes/tags`, `target_count/target_parts_count/target_sets` ints, `budget` number, `due_date` ISO datetime; `status` string invalid values map to `active`; `priority` invalid values map to `normal`; `bom_items` (default `[]`) each requires `name, quantity_needed, quantity_acquired, unit_price, sourcing_url, stl_filename, remarks` (nullable allowed); `linked_folders` (default `[]`) each requires `name`. Invalid types/shape -> `422 Invalid request`. BOM items inserted with `sort_order` = index (no archive links). For each non-empty folder name: safe path check (`400 Invalid path in upload` for absolute/`..`/NUL traversal); with `library:update_all` (or auth off) reuse the first top-level non-external folder with that name by setting its `project_id`, otherwise create a shared folder linked to the project. Returns `ProjectResponse`. |
| `POST` | `/api/v1/projects/import/file` | `projects:create` | Multipart `file` (`.zip` or `.json`). `.zip`: invalid zip -> `400 Invalid ZIP file`, missing `project.json` -> `400 ZIP must contain project.json`, invalid JSON -> `400 Invalid JSON file`; `.json`: invalid JSON -> `400 Invalid JSON file`; other extension -> `400 File must be .zip or .json`. Data is read leniently (`name` defaults to `Imported Project`, invalid status/priority map to active/normal, BOM defaults name `Unnamed`/quantities 1/0, sort_order by index). Linked folders are created/reused as above; ZIP members under `files/<folder>/` (excluding `/.thumbnails/`) are validated for traversal (`400 Invalid path in upload`) and stored as new `library_files` rows (`library/library_<32hex><suffix>`, filename = relative path, classified `3mf`/`gcode.3mf` by ZIP content / `gcode` / lower extension, no hash/metadata/thumbnail). Returns `ProjectResponse`. |

## Scoping notes

Ownership-scoped row reach for archives/queue (archive previews, BOM archive
links, add/remove links) mirrors upstream `owned_row_clauses`: auth off sees
all; an API key acts with its owner's permissions (a legacy key without an
owner sees all); a user with the `*_all` permission sees all rows, otherwise
`*_own` limits to rows whose `created_by_id` matches the user id (ownerless rows
stay out); no permission sees none. Archive links ignore soft-deleted archives
for read/BOM visibility; editable-row lookup does not filter deleted rows.

Printer scope (#1727) is enforced on the project routes:

- List archive previews use strict archive `printer_id` scope (NULL allowed, no run
  fallback); quick stats and rollup numbers stay unscoped.
- Project archive lists use by-run archive visibility (archive printer NULL/in scope or a
  run on an in-scope printer) and return scoped archive views (caller's latest in-scope
  run, hidden photos/timelapse, run energy/wear). Project queue lists use non-strict queue
  `printer_id` scope (NULL allowed); file-progress queue counts use the same, while run
  counts stay unscoped.
- Timeline runs require by-run archive visibility and non-strict run printer scope; legacy
  archives and queue items use their strict/non-strict printer scope respectively.
- BOM archive links (`archive_id`/`archive_name`) and create/update validation use strict
  archive printer scope; hidden links read as null and linking one answers
  `400 Archive not found`.
- Batch add/remove archives and add-queue only touch non-strict in-scope printer rows
  (`print_archives.printer_id` / `print_queue.printer_id` NULL or in scope) the caller
  owns or can update; out-of-scope ids are skipped like missing ones.

## Response shapes

`ProjectResponse` fields: `id, name, description, color, status, target_count,
target_parts_count, target_sets, notes, attachments, tags, due_date, priority,
budget, is_template, template_source_id, parent_id, parent_name, children,
descendant_count, created_at, updated_at, stats, rollup_stats, url,
cover_image_filename`.

`ProjectStats` fields: `total_archives, total_items, completed_prints,
failed_prints, queued_prints, in_progress_prints, total_print_time_hours
(duration seconds / 3600 rounded 2), total_filament_grams, progress_percent,
parts_progress_percent, estimated_cost (filament cost rounded 2),
total_energy_kwh (3), total_energy_cost (3), total_wear_cost (3),
remaining_prints, remaining_parts, bom_total_items, bom_completed_items,
bom_cost (2)`.

`ProjectChildPreview` fields: `id, name, color, status, progress_percent,
descendant_count, total_archives, completed_prints, total_print_time_hours,
total_filament_grams, total_cost` (estimated filament + energy + wear + BOM cost
rounded 2). Targets are summed across each branch; a zero/absent sum keeps
progress/remaining null. `attachments` is the stored JSON list or null (the
upload attachment routes are not part of this slice).

## Deferred

Project attachment lists and archive/queue `project_name` enrichment remain
follow-up slices.
