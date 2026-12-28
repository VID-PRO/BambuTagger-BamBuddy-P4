# Phase 2c - Print log API

Subset of upstream `api/routes/print_log.py` + `schemas/print_log.py` backed by the
`print_log_entries` table added in schema **v18** (31 tables); schema **v19** adds
`archive_aliases` and schema **v20** adds archive confirmation columns `user_verdict_at`,
`confirm_requested`, `confirm_token`, `confirm_token_used_at`; schema **v21** adds
`print_batches` + `print_batch_plates`, schema **v22** adds `print_queue_variants`, and
schema **v23** adds `projects` + `project_bom_items`, and schema **v24** adds the finance
tables `cost_centers`, `cost_center_members`, `user_wallets`, `wallet_transactions`,
`budget_reservations`, schema **v25** adds `library_files.fs_modified_at` for external
library file mtimes, schema **v26** adds `user_otp_codes` and schema **v27** adds the
notification provider/log/template/user-preference tables and schema **v28** adds OIDC
providers/links + long-lived tokens (50 tables, `docs/STORAGE.md`).
Firmware logic lives in `components/bam_archives/` (`bam_print_log_*` helpers) and
`main/http_api.cpp`; simulator functions mirror them in `tools/simulate_p4.py`.
Tests: `tests/test_simulator_print_log.py`.

Print rows are created by print start/end/dispatch code on the host; the P4 has no
MQTT/FTPS print runtime yet, so the API operates on rows present in
`print_log_entries` (for example inserted by tests or future print tracking).
The ORM open-run filter (`status != 'running'`) applies to every list/get/patch/delete
path here.

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/print-log` (and `/print-log/`) | `archives:read_all` / `archives:read_own` | Query: `search` (case-insensitive substring on `print_name` or `notes`), `printer_id` int, `created_by_username`, `status`, `date_from` / `date_to` ISO datetime against `created_at`, `limit` 1..500 (default 50), `offset` >= 0, `sort_by` default `date`, `sort_dir` `asc|desc` default `desc`. Returns `{"items": [PrintLogEntrySchema...], "total": N, "deleted_archive_ids": [ids of soft-deleted archives referenced on this page, sorted]}`. Sort keys: `date` (COALESCE(started_at, created_at)), `print_name`, `printer`, `user`, `status`, `duration`, `completed_at`, `filament`, `filament_used`, `cost`, `energy`, `energy_cost`, `wear_cost`; unknown key -> `400 Cannot sort by '<key>'`; invalid params/dir -> `422 Invalid request`. NULL sort values always last in both directions; ties break `id DESC`. Read-own restricts rows to `created_by_id` of the JWT user (API keys map through their scopes) |
| `PATCH` | `/api/v1/print-log/{id}` | `archives:update_all` / `archives:update_own` | Missing/running entry -> `404 Print log entry not found`; own-only caller not owning the row (or ownerless row) -> `403 You can only update your own print log entries`. JSON object body; known fields: `failure_reason` (string or null; `""`/null clears to SQL NULL; allowed values `adhesionFailure`, `spaghettiDetached`, `layerShift`, `cloggedNozzle`, `filamentRunout`, `warping`, `stringing`, `underExtrusion`, `powerFailure`, `userCancelled`, `noStatusUpdate`, `killSwitch`, `other`; unknown -> `400 Unknown failure_reason: '<value>'`), `status` (non-null string in `completed|failed|stopped|cancelled|skipped`, explicit null ignored; unknown -> `400 Unknown status: '<value>'`), `notes` (string/null; trimmed, empty -> NULL). Wrong JSON types -> `422 Invalid request`, malformed JSON -> `400 Invalid JSON body`, empty body -> `400 Invalid request body`, non-object -> `422`. Unknown keys are ignored. When the row has an `archive_id`, the archive's latest finished run is mirrored to `print_archives` (status, started_at, completed_at, failure_reason, printer_id when that printer still exists, verdict/source when owned), unless any run of the archive is still `running`. Returns the updated `PrintLogEntrySchema` |
| `DELETE` | `/api/v1/print-log/{id}` | `archives:delete_all` / `archives:delete_own` | Missing/running -> `404 Print log entry not found`; own-only mismatch/ownerless -> `403 You can only delete your own print log entries`. Deletes only the log row, returns `{"status": "deleted", "id": id}` |
| `DELETE` | `/api/v1/print-log` (and `/print-log/`) | `archives:delete_all` (direct; API keys `can_manage_archives`) | Deletes every finished log row (`status != 'running'`); running rows survive. Returns `{"deleted": N}`; archives/queue untouched |
| `GET` | `/api/v1/print-log/{id}/thumbnail` | media token (`?token=`) or `archives:read_all` / `archives:read_own` | Entry must exist, not be `running`, have a `thumbnail_path`, and be visible to read-own callers (`created_by_id` match, ownerless hidden), else `404 Thumbnail not found`. Missing file -> NULLs `thumbnail_path` (self-heal) and answers `404 Thumbnail file not found`. Serves bytes as `image/png` with `Cache-Control: public, max-age=86400` |

Printer scope (#1727, auth enabled): the list and the clear route apply the non-strict scope
filter `printer_id IS NULL OR printer_id IN (<scope>)`, so entries of deleted printers stay
visible/clearable; single-entry PATCH/DELETE and the thumbnail require
`scope.allows(entry.printer_id)` (an out-of-scope id answers the same
`404 Print log entry not found` / `404 Thumbnail not found` as a missing one; a NULL printer id
is allowed). Media-token thumbnail callers resolve the token user's scope; API keys intersect
their `printer_ids` with their owner's scope.

`PrintLogEntrySchema` fields: `id, archive_id, queue_item_id, print_name, plate_id,
printer_name, printer_id, status, started_at, completed_at, duration_seconds,
filament_type, filament_color, filament_used_grams, cost, energy_kwh, energy_cost,
wear_cost, failure_reason, user_verdict, user_verdict_source, confirm_requested,
duration_unmeasured, quantity, notes, photos, timelapse_path, thumbnail_path,
created_by_id, created_by_username, created_at`. Timestamps are SQLite text with the
space replaced by `T`; boolean columns accept 0/1/null.
