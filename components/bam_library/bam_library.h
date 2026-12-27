#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
#include <string>
extern "C" {
#endif

// Phase 2c library core (schema v13, tables library_files + library_folders).
// Subset of upstream models/library.py + api/routes/library.py; see
// docs/LIBRARY.md. Folders, tags, trash restore, variants, external folders
// and non-3MF file types are deferred.

// Caller capabilities resolved by the HTTP layer (permission flags from the
// permission gate; `*_all`/`*_own` as answered by the catalog). auth_enabled
// false means auth is off (everything allowed, user_id 0, ownerless rows).
typedef struct {
  bool auth_enabled;
  bool via_api_key;
  bool via_jwt;
  bool has_user;
  bool is_admin;
  bool has_api_key;
  int64_t user_id;
  int64_t api_key_id;
  char username[100];
  bool read_all;     // library:read_all
  bool update_all;   // library:update_all
  bool update_own;   // library:update_own
  bool delete_all;   // library:delete_all
  bool delete_own;   // library:delete_own
  bool clear_plate;  // printers:clear_plate
} bam_library_actor_t;

esp_err_t bam_library_init(const char *data_dir);

// ---- files -----------------------------------------------------------------

// `tag_ids`/`tag_ids_count`: when non-null count > 0 the listing is restricted
// to active files carrying ALL listed tags (AND) and bypasses folder/root and
// internal/external scoping (upstream tag_ids semantics).
// `with_variant_members`: append visible members of groups represented in the
// result that the filters left out (flagged `variant_elsewhere`) and fill the
// `variant_group_name` / `variant_position` / `variant_group_editable` fields.
cJSON *bam_library_files_list_json(bool has_folder_filter, int64_t folder_id, bool include_root,
                                   bool internal_only, bool external_only, const int64_t *tag_ids,
                                   size_t tag_ids_count, bool with_variant_members,
                                   const bam_library_actor_t *actor, int *status);
cJSON *bam_library_file_get_json(int64_t file_id, int *status);
cJSON *bam_library_file_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename, bool clears_plate,
                                             int64_t folder_id, const bam_library_actor_t *actor, int *status);
// POST /library/files/extract-zip: extracts a ZIP into the library, creating
// nested folders when preserve_structure (default true) and a ZIP-named folder
// when create_folder_from_zip. `generate_stl_thumbnails` is accepted for API
// compatibility; STL rendering stays host-only on the P4.
cJSON *bam_library_extract_zip_json(const uint8_t *data, size_t len, const char *filename, int64_t folder_id,
                                    bool preserve_structure, bool create_folder_from_zip,
                                    bool generate_stl_thumbnails, bool clears_plate,
                                    const bam_library_actor_t *actor, int *status);
cJSON *bam_library_file_update_json(int64_t file_id, const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_file_delete_json(int64_t file_id, const bam_library_actor_t *actor, int *status);

// Reads the stored 3MF (thumbnail=false) or PNG thumbnail (thumbnail=true).
bool bam_library_file_read(int64_t file_id, bool thumbnail, std::string *bytes, std::string *filename,
                           std::string *content_type, int *status);

// Result photos of a library file stored under library/photos/<id>/ with the
// 8-hex+ext names listed in library_files.photos.
cJSON *bam_library_upload_photo_json(int64_t file_id, const uint8_t *data, size_t len, const char *filename,
                                     const bam_library_actor_t *actor, int *status);
bool bam_library_get_photo(int64_t file_id, const std::string &filename, std::string *bytes,
                           std::string *content_type, int *status);
cJSON *bam_library_delete_photo_json(int64_t file_id, const std::string &filename,
                                     const bam_library_actor_t *actor, int *status);
// POST /library/files/{id}/preview-thumbnail: client-rendered PNG preview for
// non-3MF file types (step/stp/pdf/csv/xlsx/ods) when no thumbnail exists yet.
cJSON *bam_library_upload_preview_thumbnail_json(int64_t file_id, const uint8_t *data, size_t len,
                                                 const bam_library_actor_t *actor, int *status);

// ---- folders ---------------------------------------------------------------

cJSON *bam_library_folders_tree_json(const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_get_json(int64_t folder_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_create_json(const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_update_json(int64_t folder_id, const cJSON *body, const bam_library_actor_t *actor,
                                      int *status);
cJSON *bam_library_folder_delete_json(int64_t folder_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_create_external_folder_json(const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_scan_external_folder_json(int64_t folder_id, const bam_library_actor_t *actor, int *status);
// Folder lookups + markdown readme (#3201 / #1268): arrays of FolderResponse
// sorted by name for folders linked to a project/archive that the caller may
// see (by-archive answers [] when the archive is missing/invisible/deleted);
// readme picks README/readme/description (case-insensitive), else the
// alphabetically first *.md among visible active files in the folder
// (512 KiB cap, UTF-8 with invalid bytes replaced) or 404.
cJSON *bam_library_folders_by_project_json(int64_t project_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folders_by_archive_json(int64_t archive_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_readme_json(int64_t folder_id, const bam_library_actor_t *actor, int *status);

// ---- trash + admin purge ---------------------------------------------------
// Trash list/restore/hard-delete/empty are gated by library:delete_all /
// delete_own (actor.delete_all decides the scope, else own rows only).
// Settings and purge endpoints are gated by library:purge (admin only).
cJSON *bam_library_trash_list_json(const bam_library_actor_t *actor, int limit, int offset, int *status);
cJSON *bam_library_trash_restore_json(int64_t file_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_trash_hard_delete_json(int64_t file_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_trash_empty_json(const bam_library_actor_t *actor, int *status);
cJSON *bam_library_trash_settings_get_json(int *status);
cJSON *bam_library_trash_settings_put_json(const cJSON *body, int *status);
cJSON *bam_library_purge_preview_json(int64_t older_than_days, bool include_never_printed, int *status);
cJSON *bam_library_purge_execute_json(const cJSON *body, int *status);
// Hard-deletes trashed files whose deleted_at is older than retention_days
// (background sweeper; mirrors LibraryTrashService._sweep).
cJSON *bam_library_trash_sweep_retention_json(int retention_days, int *status);

// ---- tags (#1268) ----------------------------------------------------------
// GET is gated by library:read_all/read_own (file_count filtered to own files
// for read_own callers); catalog mutations by library:update_all (admin or
// JWT group holding it; no API-key scope mapping); bulk-assign by
// library:update_all/update_own (own-only callers re-tag only own files).
cJSON *bam_library_tags_list_json(const bam_library_actor_t *actor, int *status);
cJSON *bam_library_tag_create_json(const cJSON *body, int *status);
cJSON *bam_library_tag_update_json(int64_t tag_id, const cJSON *body, int *status);
// On success sets *status = 204 and returns nullptr (empty body).
cJSON *bam_library_tag_delete_json(int64_t tag_id, int *status);
cJSON *bam_library_tags_bulk_assign_json(const cJSON *body, const bam_library_actor_t *actor, int *status);

// ---- variant groups (#671 / #2570) -----------------------------------------
// One job sliced for several printer models. Reads need library:read_all /
// read_own (own-only callers only see their own members; group names are
// masked when they would leak another user's file name); mutations need
// library:update_all / update_own (own-only callers may only change groups
// whose live members are all theirs). Creating returns 201; remove member and
// delete group return 204 (empty body, nullptr). A group that drops below two
// live members is dissolved on member removal.
cJSON *bam_library_variant_group_create_json(const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_variant_group_by_file_json(int64_t file_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_variant_group_get_json(int64_t group_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_variant_group_update_json(int64_t group_id, const cJSON *body, const bam_library_actor_t *actor,
                                             int *status);
cJSON *bam_library_variant_group_add_member_json(int64_t group_id, const cJSON *body,
                                                 const bam_library_actor_t *actor, int *status);
cJSON *bam_library_variant_group_remove_member_json(int64_t group_id, int64_t file_id,
                                                    const bam_library_actor_t *actor, int *status);
cJSON *bam_library_variant_group_delete_json(int64_t group_id, const bam_library_actor_t *actor, int *status);

// ---- bulk operations + stats ------------------------------------------------
// Stats are scoped like the file list (read_all: every active file/folder;
// read_own: own active files and visible folders). Move and bulk-delete are
// gated by library:update_all|own / delete_all|own; non-owned files are
// skipped (move reports structured reasons, bulk-delete only counts).
cJSON *bam_library_stats_json(const bam_library_actor_t *actor, int *status);
cJSON *bam_library_files_move_json(const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_bulk_delete_json(const cJSON *body, const bam_library_actor_t *actor, int *status);

#ifdef __cplusplus
}
#endif
