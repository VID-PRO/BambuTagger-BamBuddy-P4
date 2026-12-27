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
  bool via_api_key;
  bool via_jwt;
  bool has_user;
  bool is_admin;
  bool has_api_key;
  int64_t user_id;
  int64_t api_key_id;
  char username[100];
  bool archives_read_all;
  bool archives_read_own;
  bool archives_update_all;
  bool archives_update_own;
  bool queue_update_all;
  bool queue_update_own;
  bool queue_read_all;
  bool queue_read_own;
  bool library_read_all;
  bool library_read_own;
  bool library_update_all;
} bam_projects_actor_t;

esp_err_t bam_projects_init(const char *data_dir);

cJSON *bam_projects_list_json(const char *status_filter, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_create_json(const cJSON *body, int *status);
cJSON *bam_projects_get_json(int64_t project_id, int *status);
cJSON *bam_projects_update_json(int64_t project_id, const cJSON *body, int *status);
cJSON *bam_projects_delete_json(int64_t project_id, int *status);

// Templates + BOM + project links + cover image.
cJSON *bam_projects_templates_json(int *status);
cJSON *bam_projects_from_template_json(int64_t template_id, const char *name, int *status);
cJSON *bam_projects_create_template_json(int64_t project_id, int *status);
cJSON *bam_projects_bom_list_json(int64_t project_id, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_bom_create_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                    int *status);
cJSON *bam_projects_bom_update_json(int64_t project_id, int64_t item_id, const cJSON *body,
                                    const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_bom_delete_json(int64_t project_id, int64_t item_id, int *status);
cJSON *bam_projects_add_archives_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                      int *status);
cJSON *bam_projects_remove_archives_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                         int *status);
cJSON *bam_projects_add_queue_json(int64_t project_id, const cJSON *body, const bam_projects_actor_t *actor,
                                   int *status);
cJSON *bam_projects_upload_cover_json(int64_t project_id, const uint8_t *data, size_t len, const char *filename,
                                      int *status);
cJSON *bam_projects_delete_cover_json(int64_t project_id, int *status);
cJSON *bam_projects_archives_json(int64_t project_id, int64_t limit, int64_t offset,
                                  const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_queue_json(int64_t project_id, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_file_progress_json(int64_t project_id, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_timeline_json(int64_t project_id, int64_t limit, const bam_projects_actor_t *actor,
                                  int *status);
cJSON *bam_projects_export_json(int64_t project_id, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_import_json(const cJSON *body, const bam_projects_actor_t *actor, int *status);
cJSON *bam_projects_import_file_json(const uint8_t *data, size_t len, const char *filename,
                                     const bam_projects_actor_t *actor, int *status);

#ifdef __cplusplus
}
#include <string>
cJSON *bam_projects_get_cover(int64_t project_id, std::string *bytes, std::string *content_type, int *status);
cJSON *bam_projects_export_zip_json(int64_t project_id, const bam_projects_actor_t *actor, std::string *zip_bytes,
                                    std::string *filename, int *status);
#endif
