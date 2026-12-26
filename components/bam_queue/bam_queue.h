#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase 2c print queue core (schema v11, table print_queue). Subset of upstream
// models/print_queue.py + api/routes/print_queue.py; see docs/QUEUE.md.
// Dispatch (MQTT/FTPS start/stop), batches, variants, library files and the
// scheduler are out of scope for this slice.

typedef struct {
  bool auth_enabled;
  bool via_api_key;
  bool has_user;
  int64_t user_id;
  bool can_archive_read_all;
  bool can_archive_reprint_all;
  bool can_archive_reprint_own;
  bool can_library_read_all;
  bool can_start_unreviewed;
  bool can_queue_update_all;
  bool can_clear_plate;
} bam_queue_actor_t;

esp_err_t bam_queue_init(void);

cJSON *bam_queue_list_json(bool has_printer_filter, int64_t printer_id, bool has_target_model_filter,
                           const char *target_model_filter, const char *status_csv, int64_t owner_user_id,
                           int *status);
cJSON *bam_queue_get_json(int64_t item_id, int *status);
cJSON *bam_queue_create_json(const cJSON *body, const bam_queue_actor_t *actor, int *status);
cJSON *bam_queue_update_json(int64_t item_id, const cJSON *body, const bam_queue_actor_t *actor, bool can_modify_all,
                             int *status);
cJSON *bam_queue_delete_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status);
cJSON *bam_queue_cancel_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status);
cJSON *bam_queue_reorder_json(const cJSON *body, int *status);

#ifdef __cplusplus
}
#endif
