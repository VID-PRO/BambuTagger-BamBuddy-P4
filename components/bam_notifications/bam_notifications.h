#pragma once

#include <stdint.h>

#include "bam_auth.h"
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase 3: notification providers, logs, templates and per-user email
// preferences. Schema v27 adds notification_providers, notification_logs,
// notification_templates, user_email_preferences (mirrors upstream models/
// notification.py, notification_template.py, user_email_pref.py).
esp_err_t bam_notifications_init(const char *data_dir);

cJSON *bam_notifications_providers_list_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_notifications_provider_create_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);
cJSON *bam_notifications_provider_get_json(const bam_auth_caller_t *caller, int64_t provider_id, int *status);
cJSON *bam_notifications_provider_update_json(const bam_auth_caller_t *caller, int64_t provider_id,
                                              const cJSON *body, int *status);
cJSON *bam_notifications_provider_delete_json(const bam_auth_caller_t *caller, int64_t provider_id, int *status);
cJSON *bam_notifications_provider_test_json(const bam_auth_caller_t *caller, int64_t provider_id, int *status);
cJSON *bam_notifications_test_config_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);
cJSON *bam_notifications_test_all_json(const bam_auth_caller_t *caller, int *status);

// success_filter: -1 = any, 0 = failed only, 1 = success only.
cJSON *bam_notifications_logs_list_json(const bam_auth_caller_t *caller, int limit, int offset, bool has_provider,
                                        int64_t provider_id, const char *event_type, int success_filter, int days,
                                        int *status);
cJSON *bam_notifications_logs_stats_json(const bam_auth_caller_t *caller, int days, int *status);
cJSON *bam_notifications_logs_clear_json(const bam_auth_caller_t *caller, int older_than_days, int *status);
cJSON *bam_notifications_app_channels_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_notifications_app_message_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);

cJSON *bam_notifications_templates_list_json(int *status);
cJSON *bam_notifications_template_get_json(int64_t template_id, int *status);
cJSON *bam_notifications_template_update_json(int64_t template_id, const cJSON *body, int *status);
cJSON *bam_notifications_template_reset_json(int64_t template_id, int *status);
cJSON *bam_notifications_template_variables_json(int *status);
cJSON *bam_notifications_template_preview_json(const cJSON *body, int *status);

cJSON *bam_notifications_user_prefs_get_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_notifications_user_prefs_put_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);

#ifdef __cplusplus
}
#endif
