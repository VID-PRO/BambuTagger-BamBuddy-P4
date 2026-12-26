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
  bool has_user;
  int64_t user_id;
  bool read_all;     // library:read_all
  bool update_all;   // library:update_all
  bool update_own;   // library:update_own
  bool delete_all;   // library:delete_all
  bool delete_own;   // library:delete_own
  bool clear_plate;  // printers:clear_plate
} bam_library_actor_t;

esp_err_t bam_library_init(const char *data_dir);

// ---- files -----------------------------------------------------------------

cJSON *bam_library_files_list_json(bool has_folder_filter, int64_t folder_id, bool include_root,
                                   bool internal_only, bool external_only, const bam_library_actor_t *actor,
                                   int *status);
cJSON *bam_library_file_get_json(int64_t file_id, int *status);
cJSON *bam_library_file_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename, bool clears_plate,
                                             int64_t folder_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_file_update_json(int64_t file_id, const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_file_delete_json(int64_t file_id, const bam_library_actor_t *actor, int *status);

// Reads the stored 3MF (thumbnail=false) or PNG thumbnail (thumbnail=true).
bool bam_library_file_read(int64_t file_id, bool thumbnail, std::string *bytes, std::string *filename,
                           std::string *content_type, int *status);

// ---- folders ---------------------------------------------------------------

cJSON *bam_library_folders_tree_json(const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_get_json(int64_t folder_id, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_create_json(const cJSON *body, const bam_library_actor_t *actor, int *status);
cJSON *bam_library_folder_update_json(int64_t folder_id, const cJSON *body, const bam_library_actor_t *actor,
                                      int *status);
cJSON *bam_library_folder_delete_json(int64_t folder_id, const bam_library_actor_t *actor, int *status);

#ifdef __cplusplus
}
#endif
