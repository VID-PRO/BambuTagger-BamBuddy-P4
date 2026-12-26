#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase-2 core domain tables (subset of upstream models, schema v5):
// printers, inventory locations, spool inventory. HTTP glue + permission gate
// live in main/http_api.cpp; see docs/DOMAIN.md for the contract.

esp_err_t bam_domain_init(void);

// /api/v1/printers (gated by printers:*). `include_secrets` adds access_code.
cJSON *bam_printers_list_json(bool include_secrets, int *status);
cJSON *bam_printers_get_json(int64_t printer_id, bool include_secrets, int *status);
cJSON *bam_printers_create_json(const cJSON *body, int *status);
cJSON *bam_printers_update_json(int64_t printer_id, const cJSON *body, int *status);
cJSON *bam_printers_delete_json(int64_t printer_id, int *status);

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

#ifdef __cplusplus
}
#endif
