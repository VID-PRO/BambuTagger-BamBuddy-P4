#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase 2c finance core (schema v24: cost_centers, cost_center_members,
// user_wallets, wallet_transactions, budget_reservations). Subset of upstream
// models/finance.py + routes/finance.py; see docs/FINANCE.md.

esp_err_t bam_finance_init(const char *data_dir);

cJSON *bam_finance_me_balance_json(int64_t user_id, int *status);
cJSON *bam_finance_user_balance_json(int64_t target_user_id, int *status);
cJSON *bam_finance_my_cost_centers_json(int64_t user_id, int *status);
cJSON *bam_finance_cost_centers_list_json(bool include_inactive, int *status);
cJSON *bam_finance_cost_center_create_json(const cJSON *body, int *status);
cJSON *bam_finance_cost_center_get_json(int64_t cost_center_id, int *status);
cJSON *bam_finance_cost_center_update_json(int64_t cost_center_id, const cJSON *body, int *status);
cJSON *bam_finance_cost_center_budgets_json(int64_t cost_center_id, const cJSON *body, int *status);
cJSON *bam_finance_cost_center_member_upsert_json(int64_t cost_center_id, const cJSON *body, int *status);
cJSON *bam_finance_cost_center_delete_json(int64_t cost_center_id, int *status);
cJSON *bam_finance_cost_center_member_remove_json(int64_t cost_center_id, int64_t user_id, int *status);

#ifdef __cplusplus
}
#endif
