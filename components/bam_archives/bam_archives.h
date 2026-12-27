#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bam_auth.h"
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase 2c print archives core: print_archives table (schema v10), 3MF upload
// with metadata/thumbnail extraction, list/get/patch/delete/favorite and raw
// download/thumbnail readers. Files live under <data_dir>/archives/.
esp_err_t bam_archives_init(const char *data_dir);

cJSON *bam_archives_list_json(bool has_printer_filter, int64_t printer_id, int64_t owner_user_id, int limit,
                              int offset, const bam_auth_caller_t *caller, int *status);
cJSON *bam_archives_get_json(int64_t archive_id, int *status);
// Printer-scoped archive detail (#1727): 404 when the archive is missing or
// only printed on printers outside the caller's scope; scoped JSON otherwise.
cJSON *bam_archives_get_scoped_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status);
// GET /archives/{id}: resolves archive_aliases only for a missing/soft-deleted
// id; an active out-of-scope archive stays 404.
cJSON *bam_archives_get_with_alias_scoped_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status);
// Whether the caller's printer scope sees every printer of the active archive
// (true when unrestricted; false for missing/out-of-scope archives).
bool bam_archives_whole_scope_allows(int64_t archive_id, const bam_auth_caller_t *caller);
// Whether caller's printer scope allows printer_id (NULL always allowed).
bool bam_archives_caller_printer_allowed(const bam_auth_caller_t *caller, bool has_printer, int64_t printer_id);
// GET /archives/search: LIKE fallback across print_name/filename/tags/notes/designer/
// filament_type (case-insensitive substring; schema has no FTS5 table on the P4).
// owner_user_id 0 = all owners, -1 = own-only caller without a user (no rows).
cJSON *bam_archives_search_json(const char *q, bool has_printer_filter, int64_t printer_id, bool has_project_filter,
                                int64_t project_id, const char *status_filter, int64_t owner_user_id, int limit,
                                int offset, const bam_auth_caller_t *caller, int *status);
// POST /archives/search/rebuild-index: no FTS table exists, returns the upstream
// message with the print_archives row count.
cJSON *bam_archives_rebuild_search_index_json(int *status);
// POST /archives/backfill-hashes: computes SHA-256 for rows with content_hash
// IS NULL (all rows, soft-deleted included) and stores it; returns
// {"updated": N, "errors": [{"id", "error": "File not found"|"Failed to compute hash"}]}.
cJSON *bam_archives_backfill_hashes_json(const bam_auth_caller_t *caller, int *status);
// GET/PATCH /archives/{id}/project-page and GET /archives/{id}/project-image/{path}:
// reads the stored 3MF, parses 3D/3dmodel.model metadata / Auxiliaries images,
// and (PATCH) rewrites the 3MF ZIP with escaped metadata replacements.
cJSON *bam_archives_last_per_printer_json(int64_t owner_user_id, const bam_auth_caller_t *caller, int *status);
// GET /archives/compare?archive_ids=... : side-by-side numeric/string field
// comparison plus success/failure correlation (no print-log dependency).
cJSON *bam_archives_compare_json(const int64_t *ids, size_t count, int64_t owner_user_id,
                                 const bam_auth_caller_t *caller, int *status);
cJSON *bam_archives_project_page_json(int64_t archive_id, int *status);
cJSON *bam_archives_update_project_page_json(int64_t archive_id, const cJSON *body, int *status);
cJSON *bam_archives_update_json(int64_t archive_id, const cJSON *body, const bam_auth_caller_t *caller,
                                int *status);
cJSON *bam_archives_delete_json(int64_t archive_id, bool purge_stats, int *status);
cJSON *bam_archives_favorite_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status);

// Archive tags (CSV `print_archives.tags`). List returns [{name, count}] sorted
// by count desc then lower(name); owner_filter 0 = all active archives, > 0 =
// rows created by that user, < 0 = none (own-only caller without a user id).
cJSON *bam_archives_tags_list_json(int64_t owner_filter, const bam_auth_caller_t *caller, int *status);
cJSON *bam_archives_tags_rename_json(const char *old_tag, const char *new_name, const bam_auth_caller_t *caller,
                                     int *status);
cJSON *bam_archives_tags_delete_json(const char *tag_name, const bam_auth_caller_t *caller, int *status);

// Archive auto-purge (#1008 follow-up). Preview/execute use last activity
// COALESCE(completed_at, started_at, created_at) < now - days, skip favourites
// and printing queue items; settings persist in `settings` (admin archives:purge).
cJSON *bam_archives_purge_preview_json(int older_than_days, bool purge_stats, int *status);
cJSON *bam_archives_purge_execute_json(const cJSON *body, int *status);
cJSON *bam_archives_purge_settings_get_json(int *status);
cJSON *bam_archives_purge_settings_put_json(const cJSON *body, int *status);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <string>
extern "C" {
// GET /archives/{id}/project-image/{path}: reads one ZIP member from the stored
// 3MF; status 200 ok, 503 storage, 404 Archive not found / image not found,
// 410 stored archive file missing.
bool bam_archives_project_image(int64_t archive_id, const std::string &image_path, std::string *bytes,
                                std::string *content_type, int *status);
// Archive result photos stored under <data_dir>/archives/<id>/photos and listed
// in print_archives.photos (schema v16). Upload validates .jpg/.jpeg/.png/.webp,
// appends an 8-hex + lowercase extension filename; GET only serves listed
// photos; DELETE unlinks and sets photos NULL when the last one is removed.
cJSON *bam_archives_upload_photo_json(int64_t archive_id, const uint8_t *data, size_t len, const char *filename,
                                      const bam_auth_caller_t *caller, int *status);
bool bam_archives_get_photo(int64_t archive_id, const std::string &filename, const bam_auth_caller_t *caller,
                            std::string *bytes, std::string *content_type, int *status);
cJSON *bam_archives_delete_photo_json(int64_t archive_id, const std::string &filename,
                                      const bam_auth_caller_t *caller, int *status);
// Archive timelapse video (schema v17: print_archives.timelapse_path), stored
// under archives/<id>/timelapse/<safe filename>. Upload accepts exact lowercase
// .mp4/.avi/.mkv; GET returns bytes/type/download filename (404 no attached
// timelapse, 410 file missing/503); available() checks metadata without reading.
cJSON *bam_archives_upload_timelapse_json(int64_t archive_id, const uint8_t *data, size_t len,
                                          const char *filename, int *status);
bool bam_archives_timelapse_available(int64_t archive_id, std::string *stored_filename, int64_t *mtime_out,
                                      const bam_auth_caller_t *caller, int *status);
bool bam_archives_get_timelapse(int64_t archive_id, std::string *bytes, std::string *content_type,
                                std::string *download_filename, int64_t *mtime_out,
                                const bam_auth_caller_t *caller, int *status);
cJSON *bam_archives_delete_timelapse_json(int64_t archive_id, int *status);
// GET /archives/{id}/runs: PrintLogResponse rows for this archive, newest
// started_at first, open status='running' rows hidden; photos filtered against
// archive.photos; a single run inherits archive print_time_seconds /
// filament_used_grams as estimate_* (no per-plate estimate table on the P4).
cJSON *bam_archives_runs_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status);
// /api/v1/print-log: list/filter/sort/paginate PrintLogEntry rows (running
// hidden), PATCH classification edits (+ latest-run mirror to archive), DELETE
// single/clear (open runs untouched), thumbnail bytes with stale-path self-heal.
cJSON *bam_print_log_list_json(const char *search, bool has_printer, int64_t printer_id,
                               const char *created_by_username, const char *status_filter, const char *date_from,
                               const char *date_to, int limit, int offset, const char *sort_by,
                               const char *sort_dir, int64_t owner_user_id, const bam_auth_caller_t *caller,
                               int *status);
cJSON *bam_print_log_patch_json(int64_t entry_id, const cJSON *body, bool can_modify_all, int64_t user_id,
                                const bam_auth_caller_t *caller, int *status);
cJSON *bam_print_log_delete_json(int64_t entry_id, bool can_modify_all, int64_t user_id,
                                 const bam_auth_caller_t *caller, int *status);
cJSON *bam_print_log_clear_json(const bam_auth_caller_t *caller, int *status);
bool bam_print_log_thumbnail(int64_t entry_id, bool read_all, int64_t user_id, const bam_auth_caller_t *caller,
                             std::string *bytes, int *status);
// GET /archives/{id}/runs/{run_id}/timelapse: the run's own timelapse
// (print_log_entries.timelapse_path) with archive print name filename;
// status 404 Run not found / 411 Timelapse not found / 410 Timelapse file not found.
bool bam_archives_run_timelapse(int64_t archive_id, int64_t run_id, std::string *bytes, std::string *content_type,
                                std::string *download_filename, int64_t *mtime_out, const bam_auth_caller_t *caller,
                                int *status);
// GET /archives/prints: PrintLogResponse of runs whose visible active archive
// ended (COALESCE(completed_at, created_at)) inside [date_from, date_to]
// (UTC day bounds), ordered by run id ASC; owner_user_id 0 = all owners.
cJSON *bam_archives_prints_json(const char *date_from, const char *date_to, bool has_printer, int64_t printer_id,
                                int limit, int offset, int64_t owner_user_id, const bam_auth_caller_t *caller,
                                int *status);
// GET /archives/slim: per-run dashboard events (print_log_entries joined with
// archive print_time_seconds; plate_estimates fallback to the file figure).
cJSON *bam_archives_slim_json(const char *date_from, const char *date_to, bool has_created_by,
                              int64_t created_by_id, int limit, int offset, const bam_auth_caller_t *caller,
                              int *status);
// GET /archives/analysis/failures: FailureAnalysisService over print_log_entries
// (counts, rates, rejects, breakdowns, recent failures, weekly trend).
cJSON *bam_archives_failure_analysis_json(bool has_days, int64_t days, const char *date_from, const char *date_to,
                                          bool has_printer, int64_t printer_id, bool has_project,
                                          int64_t project_id, bool has_created_by, int64_t created_by_id,
                                          const bam_auth_caller_t *caller, int *status);
// GET /archives/stats/export: CSV summary generated from failure analysis
// (xlsx -> missing openpyxl error); returns error JSON when *status != 200.
cJSON *bam_archives_stats_export_csv_json(const char *format, int64_t days, bool has_printer, int64_t printer_id,
                                          bool has_project, int64_t project_id, bool has_created_by,
                                          int64_t created_by_id, const bam_auth_caller_t *caller,
                                          std::string *csv_out, std::string *filename_out, int *status);
// GET /archives/stats: Quick Stats aggregated over print_log_entries (per-print
// energy mode; total mode has no smart plugs on the P4 -> 0 kWh/cost).
cJSON *bam_archives_stats_json(bool has_from, const char *date_from, bool has_to, const char *date_to,
                               bool has_created_by, int64_t created_by_id, const bam_auth_caller_t *caller,
                               int *status);
// POST /archives/recalculate-costs: reprices every archive from filament_used_grams
// and the primary filament type's filaments.cost_per_kg (else default_filament_cost
// setting or 25.0); mirrors newest completed run cost; spoolman_enabled preserves
// already-priced archives.
cJSON *bam_archives_recalculate_costs_json(const bam_auth_caller_t *caller, int *status);
// Archive merge: duplicate active archives grouped by (content_hash, created_by_id,
// project_id); preview reports busy/conflicting_files skips; merge moves runs,
// queue items, library folders, photos and extras, soft-deletes merged rows and
// stores flattened archive_aliases (schema v19).
cJSON *bam_archives_merge_count_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_archives_merge_preview_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_archives_merge_json(const cJSON *body, const bam_auth_caller_t *caller, int *status);
// GET /archives/export?format=csv|xlsx: one row per active archive (no print-log
// runs on the P4; run_id/plate_id/project_name/energy_* fields stay null) with
// upstream field whitelist/labels, formula-safe CSV and order created_at DESC.
// Returns an error JSON when *status != 200; on CSV success returns nullptr and
// fills csv_out + filename_out.
cJSON *bam_archives_export_csv_json(const char *format, const char *fields_csv, bool has_printer, int64_t printer_id,
                                    bool has_project, int64_t project_id, const char *status_filter,
                                    const char *date_from, const char *date_to, const char *search,
                                    int64_t owner_user_id, const bam_auth_caller_t *caller, std::string *csv_out,
                                    std::string *filename_out, int *status);
// Creates an archive row + stored file from raw 3MF bytes. Returns the
// ArchiveResponse JSON (status 200) or an error body (400/422/500).
cJSON *bam_archives_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename,
                                         bool has_printer_id, int64_t printer_id, bool prefer_filename_for_name,
                                         int64_t created_by_id, int *status);
// Reads the stored 3MF (thumbnail=false) or thumbnail PNG bytes; on success
// sets the file modification time (for the thumbnail ETag).
bool bam_archives_read_file(int64_t archive_id, bool thumbnail, std::string *bytes, std::string *filename,
                            std::string *content_type, int64_t *mtime_out, int *status);
// GET /archives/{id}/delete-impact: {
// related_queue_items, currently_printing } for related print_queue rows.
cJSON *bam_archives_delete_impact_json(int64_t archive_id, int *status);
// GET /archives/{id}/duplicates and /similar; owner_user_id 0 = all visible rows.
cJSON *bam_archives_duplicates_json(int64_t archive_id, int64_t owner_user_id, const bam_auth_caller_t *caller,
                                    int *status);
cJSON *bam_archives_similar_json(int64_t archive_id, int64_t owner_user_id, int64_t limit,
                                 const bam_auth_caller_t *caller, int *status);
// GET /archives/no-3mf-warning: any active archive in the last 30 days (owner 0 = all) whose
// extra_data JSON has a truthy no_3mf_available, with most-specific reason priority.
cJSON *bam_archives_no_3mf_warning_json(int64_t owner_user_id, const bam_auth_caller_t *caller, int *status);
// Source 3MF: read stored source (200 ok / 503 storage / 404 Archive not found /
// 404 no source attached / 410 file missing on disk), upload (multipart bytes,
// validates .3mf suffix + PK header) and delete.
bool bam_archives_read_source_file(int64_t archive_id, std::string *bytes, std::string *filename, int *status);
cJSON *bam_archives_upload_source_json(int64_t archive_id, const uint8_t *data, size_t len, const char *filename,
                                       int *status);
cJSON *bam_archives_delete_source_json(int64_t archive_id, int *status);
// POST /archives/upload-source?print_name=...: upload a source 3MF and attach it
// to the newest active archive matching the name (exact print_name, filename
// prefix, then print_name substring, case-insensitive).
cJSON *bam_archives_upload_source_by_name_json(const uint8_t *data, size_t len, const char *filename,
                                               const char *print_name, const bam_auth_caller_t *caller,
                                               int *status);
// Fusion 360 design (.f3d) attachment: upload (basename .f3d, stored under
// <archive dir>/f3d/), read (404 no attached / 410 missing bytes) and delete.
bool bam_archives_read_f3d_file(int64_t archive_id, std::string *bytes, std::string *filename, int *status);
cJSON *bam_archives_upload_f3d_json(int64_t archive_id, const uint8_t *data, size_t len, const char *filename,
                                    int *status);
cJSON *bam_archives_delete_f3d_json(int64_t archive_id, int *status);
}

struct BamConfirmResponse {
  int status = 400;
  bool html = false;
  std::string body;
};

// One-tap post-print outcome confirmation: GET/POST
// /api/v1/archives/confirm/{token}/{verdict}. The token is the credential; GET
// renders the prompt / already-answered HTML page without writing, POST records
// the verdict (source 'link') on the run it asks about and mirrors it to the
// archive for the latest finished run while retiring the spent token.
BamConfirmResponse bam_archives_confirm_handle(const std::string &token, const std::string &verdict, bool is_post,
                                               bool tap, bool unattended);
// Resolves a merged archive id through archive_aliases to its survivor id, or
// returns 0 when the id has no alias row.
int64_t bam_archives_alias_target(int64_t merged_archive_id);
#endif
