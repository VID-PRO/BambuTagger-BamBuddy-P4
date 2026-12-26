#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Mutable runtime state shared between main (network/storage bring-up) and
// the HTTP server. The pointer passed to bam_http_start() must stay valid.
typedef struct {
  const char *board;
  const char *firmware_version;
  const char *upstream_version;
  bool sd_mounted;
  const char *sd_mount;
  const char *sd_data_dir;
  const char *sd_db_path;
  bool eth_started;
  bool eth_has_ip;
  char eth_ip[16];
} bam_runtime_info_t;

esp_err_t bam_http_start(bam_runtime_info_t *runtime);

#ifdef __cplusplus
}
#endif
