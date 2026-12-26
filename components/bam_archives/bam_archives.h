#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
                              int offset, int *status);
cJSON *bam_archives_get_json(int64_t archive_id, int *status);
cJSON *bam_archives_update_json(int64_t archive_id, const cJSON *body, int *status);
cJSON *bam_archives_delete_json(int64_t archive_id, bool purge_stats, int *status);
cJSON *bam_archives_favorite_json(int64_t archive_id, int *status);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <string>
extern "C" {
// Creates an archive row + stored file from raw 3MF bytes. Returns the
// ArchiveResponse JSON (status 200) or an error body (400/422/500).
cJSON *bam_archives_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename,
                                         bool has_printer_id, int64_t printer_id, bool prefer_filename_for_name,
                                         int64_t created_by_id, int *status);
// Reads the stored 3MF (thumbnail=false) or thumbnail PNG bytes; on success
// sets the file modification time (for the thumbnail ETag).
bool bam_archives_read_file(int64_t archive_id, bool thumbnail, std::string *bytes, std::string *filename,
                            std::string *content_type, int64_t *mtime_out, int *status);
}
#endif
