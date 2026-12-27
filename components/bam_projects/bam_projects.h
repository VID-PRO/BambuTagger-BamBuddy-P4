#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase 2c projects core (schema v23: projects + project_bom_items). Subset of
// upstream models/project.py + models/project_bom.py + api/routes/projects.py;
// see docs/PROJECTS.md.

typedef struct {
  bool auth_enabled;
  int64_t user_id;
  bool archives_read_all;
  bool archives_read_own;
} bam_projects_actor_t;

esp_err_t bam_projects_init(const char *data_dir);

cJSON *bam_projects_list_json(const char *status_filter, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_create_json(const cJSON *body, int *status);
cJSON *bam_projects_get_json(int64_t project_id, int *status);
cJSON *bam_projects_update_json(int64_t project_id, const cJSON *body, int *status);
cJSON *bam_projects_delete_json(int64_t project_id, int *status);

#ifdef __cplusplus
}
#endif
