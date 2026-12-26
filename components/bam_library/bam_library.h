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

// Phase 2c library files core (schema v12, table library_files). Subset of
// upstream models/library.py + api/routes/library.py (managed 3MF uploads);
// see docs/LIBRARY.md. Folders, tags, trash restore, variants, external
// folders and non-3MF file types are deferred. `data_dir` is the SD data root
// (/sdcard/bambuddy); uploaded files live under <data_dir>/library/.
esp_err_t bam_library_init(const char *data_dir);

cJSON *bam_library_files_list_json(bool has_folder_filter, int64_t folder_id, bool include_root,
                                   bool internal_only, bool external_only, int64_t owner_user_id, int *status);
cJSON *bam_library_file_get_json(int64_t file_id, int *status);
cJSON *bam_library_file_update_json(int64_t file_id, const cJSON *body, int64_t owner_user_id, bool can_modify_all,
                                    bool auth_enabled, bool can_clear_plate, int *status);
cJSON *bam_library_file_delete_json(int64_t file_id, int64_t owner_user_id, bool can_modify_all, int *status);

// Upload path: validates filename/.3mf/ZIP, extracts metadata + thumbnail via
// bam_threemf, stores files under <data_dir>/library/ and returns the
// FileUploadResponse. `data_dir` is captured by bam_library_init.
cJSON *bam_library_file_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename, bool clears_plate,
                                             bool auth_enabled, bool can_clear_plate, int64_t created_by_id,
                                             int *status);
// Reads the stored 3MF (thumbnail=false) or PNG thumbnail (thumbnail=true).
bool bam_library_file_read(int64_t file_id, bool thumbnail, std::string *bytes, std::string *filename,
                           std::string *content_type, int *status);

#ifdef __cplusplus
}
#endif
