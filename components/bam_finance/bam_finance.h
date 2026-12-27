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

cJSON *bam_finance_my_transactions_json(int64_t user_id, int64_t limit, int64_t offset, int *status);
cJSON *bam_finance_all_transactions_json(int64_t limit, int64_t offset, bool has_user_id, int64_t user_id,
                                         int *status);
cJSON *bam_finance_user_transactions_json(int64_t user_id, int64_t limit, int64_t offset, int *status);
cJSON *bam_finance_update_transaction_json(int64_t transaction_id, const cJSON *body, int *status);
cJSON *bam_finance_manual_print_json(const cJSON *body, int64_t actor_user_id, int *status);
cJSON *bam_finance_adjust_balance_json(int64_t target_user_id, int64_t actor_user_id, bool withdraw,
                                       const cJSON *body, int *status);
cJSON *bam_finance_delete_transaction_json(int64_t transaction_id, int *status);
cJSON *bam_finance_rebuild_ledger_json(int *status);

#ifdef __cplusplus
}
#endif
