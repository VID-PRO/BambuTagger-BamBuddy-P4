#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bam_auth.h"
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase 2c maintenance tracking (upstream models/maintenance.py +
// api/routes/maintenance.py subset, schema v8):
//   maintenance_types, printer_maintenance, maintenance_history,
//   maintenance_log_entries. See docs/MAINTENANCE.md for the contract.
esp_err_t bam_maintenance_init(void);

// /api/v1/maintenance/types (maintenance:read / create / update / delete)
cJSON *bam_maintenance_types_list_json(int *status);
cJSON *bam_maintenance_types_create_json(const cJSON *body, int *status);
cJSON *bam_maintenance_types_update_json(int64_t type_id, const cJSON *body, int *status);
cJSON *bam_maintenance_types_delete_json(int64_t type_id, int *status);
cJSON *bam_maintenance_types_restore_defaults_json(int *status);

// /api/v1/maintenance/printers/{id}, /overview, /items/*, /printers/{id}/assign/{type}
cJSON *bam_maintenance_printer_overview_json(int64_t printer_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_overview_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_item_update_json(int64_t item_id, const bam_auth_caller_t *caller, const cJSON *body,
                                        int *status);
cJSON *bam_maintenance_assign_json(int64_t printer_id, int64_t type_id, const bam_auth_caller_t *caller,
                                   int *status);
cJSON *bam_maintenance_item_remove_json(int64_t item_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_item_perform_json(int64_t item_id, const cJSON *body,
                                         const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_item_history_json(int64_t item_id, const bam_auth_caller_t *caller, int *status);

// /api/v1/maintenance/printers/{id}/log, /log*, /summary, /printers/{id}/hours
cJSON *bam_maintenance_printer_log_json(int64_t printer_id, int limit, int offset,
                                        const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_log_delete_older_json(bool has_printer, int64_t printer_id, int older_than_days,
                                             const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_log_delete_entry_json(int64_t entry_id, const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_summary_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_maintenance_printer_hours_set_json(int64_t printer_id, double total_hours,
                                              const bam_auth_caller_t *caller, int *status);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <string>
extern "C" {
// CSV export of the maintenance log (BOM + CRLF, spreadsheet-safe text,
// newest first); returns false on storage error / unknown printer (404).
bool bam_maintenance_log_export_csv(bool has_printer, int64_t printer_id, const bam_auth_caller_t *caller,
                                    std::string *csv, std::string *filename, int *status);
}
#endif
