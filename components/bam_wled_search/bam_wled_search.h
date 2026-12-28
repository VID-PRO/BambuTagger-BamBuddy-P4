#pragma once

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// WLED spool search (Filament/Inventory search highlights matching spools on
// WLED shelf strips), ported from Bambuddy's wled_spool_search feature.
// Configuration is persisted in the settings table under
// `wled_spool_search_config` (no schema change).

// Load the stored configuration into the highlight manager (call after
// bam_storage_init succeeded).
void bam_wled_spool_init(void);

// GET /api/v1/inventory/wled-search/config -> normalized configuration.
cJSON *bam_wled_spool_config_get_json(int *status);

// PUT /api/v1/inventory/wled-search/config -> validates, stores and applies.
cJSON *bam_wled_spool_config_update_json(const cJSON *body, int *status);

// POST /api/v1/inventory/wled-search/highlight -> highlight spools matching the
// Filament search ({spools:[{id,storage_location,rgba}]} or {spool_ids:[...]});
// an empty list clears the highlight. Returns {active, matched_spools,
// located_spools, shelves}.
cJSON *bam_wled_spool_highlight_json(const cJSON *body, int *status);

// POST /api/v1/inventory/wled-search/clear -> clear highlight and unfreeze.
cJSON *bam_wled_spool_clear_json(int *status);

// POST /api/v1/inventory/wled-search/test-connection -> GET <url>/json/info,
// returns {name, version, leds, max_segments}; 422 invalid URL, 502 WLED error.
cJSON *bam_wled_spool_test_connection_json(const cJSON *body, int *status);

#ifdef __cplusplus
}
#endif
