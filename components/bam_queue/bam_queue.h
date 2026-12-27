#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bam_auth.h"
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
  bool via_jwt;
  bool has_user;
  bool is_admin;
  bool has_api_key;
  int64_t user_id;
  int64_t api_key_id;
  char username[100];
  bool can_archive_read_all;
  bool can_archive_reprint_all;
  bool can_archive_reprint_own;
  bool can_library_read_all;
  bool can_start_unreviewed;
  bool can_queue_update_all;
  bool can_queue_read_all;
  bool can_queue_read_own;
  bool can_clear_plate;
} bam_queue_actor_t;

esp_err_t bam_queue_init(const char *data_dir);

cJSON *bam_queue_list_json(bool has_printer_filter, int64_t printer_id, bool has_target_model_filter,
                           const char *target_model_filter, const char *status_csv, int64_t owner_user_id,
                           const bam_auth_caller_t *caller, int *status);
cJSON *bam_queue_get_json(int64_t item_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_queue_create_json(const cJSON *body, const bam_queue_actor_t *actor, int *status);
// POST /api/v1/library/files/add-to-queue: batch-add library files as pending
// queue items (sliced-file checks judged by content, gated owned/readable
// files, batch printer or target_model, per-file errors; 400 structured
// detail when nothing could be added). Schema unchanged.
cJSON *bam_queue_add_library_files_json(const cJSON *body, const bam_queue_actor_t *actor, int *status);
cJSON *bam_queue_update_json(int64_t item_id, const cJSON *body, const bam_queue_actor_t *actor, bool can_modify_all,
                             int *status);
// PATCH /api/v1/queue/bulk: apply the same field values to pending owned/shared
// rows (non-pending / not-owned / cross-model-mismatched rows are skipped,
// pre-checked clears_plate permission 403, printer_id null clears & drops
// printer-resolved values, manual_start false needs start permission).
cJSON *bam_queue_bulk_update_json(const cJSON *body, const bam_queue_actor_t *actor, bool can_modify_all, int *status);
// POST /api/v1/queue/duplicate (#3441): clone each visible, duplicable job at
// the end of the queue; returns {created_ids, skipped_count}.
cJSON *bam_queue_duplicate_json(const cJSON *body, const bam_queue_actor_t *actor, int *status);
// Resume after failure: acknowledge failed/aborted gate rows (and restore the
// exact previous-success skipped rows for one printer); model variant targets
// active printers of the normalized model and only acknowledges.
cJSON *bam_queue_resume_printer_json(int64_t printer_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_queue_resume_model_json(const char *model, const bam_auth_caller_t *caller, int *status);
cJSON *bam_queue_delete_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status);
cJSON *bam_queue_cancel_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status);
// POST /queue/{id}/start-now: ownership check then 409 This job is not preheating
// (no scheduler preheat stage exists on the P4).
cJSON *bam_queue_start_now_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status);
// POST /queue/{id}/stop: printing items only; printer offline in this slice ->
// queue cancelled with offline error, printing linked archive marked cancelled
// (closed_archive_id out for archive_updated broadcast).
cJSON *bam_queue_stop_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all,
                           int64_t *closed_archive_id, int *status);
// POST /queue/{id}/start: ownership (unowned claimable by own-only callers), review
// gate, pending-only check, clears manual_start/filament_short, persists
// skip_filament_check and claims created_by_id; returns the updated queue item.
cJSON *bam_queue_start_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all,
                            bool skip_filament_check, int *status);
cJSON *bam_queue_reorder_json(const cJSON *body, const bam_auth_caller_t *caller, int *status);
// GET /queue/history: finished/failed/skipped/cancelled queue items with
// printer_id (-1 unassigned), status, location, label filters, date/name/
// printer sorting + reverse, limit/offset paging and sorted distinct target
// locations. owner_user_id 0 = all rows, > 0 = rows created by that user,
// < 0 = own-only caller without a user (matches nothing).
cJSON *bam_queue_history_json(bool has_printer_filter, int64_t printer_id, const char *status_filter,
                              const char *location, const char *label, const char *sort_by, bool reverse,
                              int64_t limit, int64_t offset, int64_t owner_user_id,
                              const bam_auth_caller_t *caller, int *status);
// POST /queue/history/clear: delete the same filtered history rows (no batch
// orders exist on the P4, so nothing is kept as cancelled); returns
// {"cleared": N, "kept": 0}.
cJSON *bam_queue_history_clear_json(bool has_printer_filter, int64_t printer_id, const char *status_filter,
                                    const char *location, const char *label, int64_t owner_user_id,
                                    const bam_auth_caller_t *caller, int *status);
// GET /queue/todo: grouped pending-job to-do entries. Without live printer/
// scheduler/filament state the P4 emits start_staged, restore_file (trashed
// library file) and static plate_changer_empty entries; live-only kinds are
// omitted. owner_user_id 0 = all pending rows, > 0 = created_by filter, < 0 =
// none. can_start follows manual start + auth/update_all or
// update_own+start_unreviewed + own/ownerless ownership.
cJSON *bam_queue_todo_json(int64_t owner_user_id, bool auth_enabled, bool can_update_all, bool can_update_own,
                           bool can_start_unreviewed, int64_t actor_user_id,
                           const bam_auth_caller_t *caller, int *status);
// Print batches (schema v21: print_batches + print_batch_plates).
// owner_user_id 0 = all batches, > 0 = created_by filter, < 0 = none.
cJSON *bam_queue_batches_list_json(const char *status_filter, const char *external_source, const char *external_ref,
                                   int64_t owner_user_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_queue_batch_get_json(int64_t batch_id, int64_t owner_user_id, const bam_auth_caller_t *caller,
                                int *status);
cJSON *bam_queue_batch_create_json(const cJSON *body, const bam_queue_actor_t *actor, int *status);
cJSON *bam_queue_batch_update_json(int64_t batch_id, const cJSON *body, const bam_queue_actor_t *actor,
                                   int *status);
// DELETE /queue/batches/{id}: cancel pending items and mark batch cancelled.
cJSON *bam_queue_batch_delete_json(int64_t batch_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_queue_batch_ungroup_json(int64_t batch_id, const bam_queue_actor_t *actor, int *status);
cJSON *bam_queue_batch_dispatch_json(int64_t batch_id, const cJSON *body, const bam_queue_actor_t *actor,
                                     int *status);

#ifdef __cplusplus
}
// Compatibility overload for internal callers without a request caller.
inline cJSON *bam_queue_get_json(int64_t item_id, int *status) {
  return bam_queue_get_json(item_id, static_cast<const bam_auth_caller_t *>(nullptr), status);
}
#endif
