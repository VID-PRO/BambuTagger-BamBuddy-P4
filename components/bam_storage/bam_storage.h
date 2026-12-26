#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase-1 storage foundation: SQLite database on microSD (/sdcard/bambuddy/bambuddy.db)
// and the settings key/value subset mirrored from upstream Bambuddy.
typedef struct {
  bool ready;
  char path[128];
  char sqlite_version[16];
  char journal_mode[16];
  int schema_version;
  int table_count;
  uint64_t size_bytes;
  int64_t memory_used;
  char error[128];
} bam_storage_status_t;

// Open/create the SQLite database. Must be called after the SD card is mounted.
esp_err_t bam_storage_init(const char *db_path);
bool bam_storage_ready();
void bam_storage_status(bam_storage_status_t *out);

// Settings subset (settings table compatible with upstream: id, key, value,
// created_at, updated_at). Returns a new cJSON object (caller deletes it).
// Falls back to schema defaults when the DB is not ready.
cJSON *bam_settings_get_json(void);

// Apply a partial JSON object (PUT/PATCH /api/v1/settings). Unknown keys are
// ignored (upstream AppSettings has 176 fields; this is a growing subset).
// Returns false and fills `error` on type/range/DB errors.
bool bam_settings_apply_json(const cJSON *patch, char *error, size_t error_len);

#ifdef __cplusplus
}
#endif
