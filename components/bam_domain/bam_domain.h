#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bam_auth.h"
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase-2 core domain tables (subset of upstream models, schema v5):
// printers, inventory locations, spool inventory. HTTP glue + permission gate
// live in main/http_api.cpp; see docs/DOMAIN.md for the contract.

esp_err_t bam_domain_init(void);

// Phase 2c realtime events: optional application sink called after successful
// domain mutations (outside DB locks) with JSON text identical to upstream
// ws_manager broadcasts (`inventory_changed`, `spool_assignment_changed`,
// `printer_locations_changed`, `printer_plates_changed`). Pass NULL to disable.
typedef void (*bam_domain_event_cb_t)(const char *json_message);
void bam_domain_set_event_callback(bam_domain_event_cb_t callback);

// /api/v1/printers (gated by printers:*). `include_secrets` adds access_code;
// `caller` carries the printer scope (#1727): out-of-scope ids are 404.
cJSON *bam_printers_list_json(const bam_auth_caller_t *caller, bool include_secrets, int *status);
cJSON *bam_printers_get_json(int64_t printer_id, const bam_auth_caller_t *caller, bool include_secrets,
                             int *status);
cJSON *bam_printers_create_json(const cJSON *body, int *status);
cJSON *bam_printers_update_json(int64_t printer_id, const bam_auth_caller_t *caller, const cJSON *body,
                                int *status);
cJSON *bam_printers_delete_json(int64_t printer_id, const bam_auth_caller_t *caller, int *status);

// /api/v1/inventory/locations (gated by inventory:read / inventory:update)
cJSON *bam_locations_list_json(int *status);
cJSON *bam_locations_create_json(const cJSON *body, int *status);
cJSON *bam_locations_update_json(int64_t location_id, const cJSON *body, int *status);
cJSON *bam_locations_delete_json(int64_t location_id, int *status);

// /api/v1/inventory/spools (gated by inventory:read / inventory:update)
cJSON *bam_spools_list_json(bool include_archived, int *status);
cJSON *bam_spools_get_json(int64_t spool_id, int *status);
cJSON *bam_spools_create_json(const cJSON *body, int *status);
cJSON *bam_spools_update_json(int64_t spool_id, const cJSON *body, int *status);
cJSON *bam_spools_delete_json(int64_t spool_id, int *status);
cJSON *bam_spools_archive_json(int64_t spool_id, int *status);
cJSON *bam_spools_restore_json(int64_t spool_id, int *status);
cJSON *bam_spools_reset_consumed_json(int64_t spool_id, int *status);

// /api/v1/filament-catalog (Phase 2b, gated by filaments:*)
cJSON *bam_filaments_list_json(int *status);
cJSON *bam_filaments_get_json(int64_t filament_id, int *status);
cJSON *bam_filaments_create_json(const cJSON *body, int *status);
cJSON *bam_filaments_update_json(int64_t filament_id, const cJSON *body, int *status);
cJSON *bam_filaments_delete_json(int64_t filament_id, int *status);
cJSON *bam_filaments_by_type_json(const char *type_substr, int *status);
cJSON *bam_filaments_calculate_cost_json(int64_t filament_id, double weight_grams, int *status);
cJSON *bam_filaments_seed_defaults_json(int *status);

// /api/v1/inventory/assignments (Phase 2b, AMS slot assignments)
cJSON *bam_assignments_list_json(const bam_auth_caller_t *caller, bool has_printer_filter, int64_t printer_id,
                                 int *status);
cJSON *bam_assignments_create_json(const bam_auth_caller_t *caller, int64_t assigned_by_user_id, const cJSON *body,
                                   int *status);
cJSON *bam_assignments_delete_json(const bam_auth_caller_t *caller, int64_t printer_id, int64_t ams_id,
                                   int64_t tray_id, int *status);

// /api/v1/printer-locations (Phase 2b, upstream #2962; gated by printers:read/update)
cJSON *bam_printer_locations_list_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_printer_locations_create_json(const cJSON *body, int *status);
cJSON *bam_printer_locations_update_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);
cJSON *bam_printer_locations_delete_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);
cJSON *bam_printer_locations_assign_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);

// /api/v1/external-links (Phase 2c sidebar links core; permissions external_links:*)
cJSON *bam_external_links_list_json(int *status);
cJSON *bam_external_links_create_json(const cJSON *body, int *status);
cJSON *bam_external_links_get_json(int64_t link_id, int *status);
cJSON *bam_external_links_update_json(int64_t link_id, const cJSON *body, int *status);
cJSON *bam_external_links_delete_json(int64_t link_id, int *status);
cJSON *bam_external_links_reorder_json(const cJSON *body, int *status);

#ifdef __cplusplus
}
#endif
