# Phase 2c - Projects

Subset of upstream `models/project.py`, `models/project_bom.py`,
`schemas/project.py` and `api/routes/projects.py` backed by schema **v23**
(`projects`, `project_bom_items`; 37 tables total, `docs/STORAGE.md`).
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

Templates (`/projects/templates`, `/from-template/{id}`,
`/create-template`), cover-image upload/serve/delete, BOM endpoints
(`/projects/{id}/bom*`; the table and its stats columns are already live),
project archive/queue link/unlink, `/file-progress`, `/timeline`,
`/export` + `/import`, and archive/queue `project_name` enrichment remain
follow-up slices. Printer-scope filtering follows the printer scope work.
