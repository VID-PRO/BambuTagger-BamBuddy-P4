// HTTP server: health contract, SQLite-backed settings subset, auth core
// (/api/v1/auth/* from components/bam_auth) and static-file serving of the
// upstream Bambuddy SPA from /sdcard/bambuddy/static (with SPA fallback).

#include "http_api.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "bam_archives.h"
#include "bam_library.h"
#include "bam_projects.h"
#include "bam_finance.h"
#include "bam_queue.h"
#include "bam_threemf.h"
#include "bam_auth.h"
#include "bam_buddysearch.h"
#include "bam_notifications.h"
#include "bam_auth_internal.h"
#include "bam_qr.h"
#include "bam_domain.h"
#include "bam_maintenance.h"
#include "bam_storage.h"
#include "board_config.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "ws_hub.h"

namespace {

constexpr const char *TAG = "bam_http";
bam_runtime_info_t *s_runtime = nullptr;
httpd_handle_t s_httpd = nullptr;

esp_err_t send_json_obj(httpd_req_t *req, cJSON *root, int code = 200) {
  if (root == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    return ESP_ERR_NO_MEM;
  }
  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (body == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    return ESP_ERR_NO_MEM;
  }
  switch (code) {
    case 200: httpd_resp_set_status(req, "200 OK"); break;
    case 201: httpd_resp_set_status(req, "201 Created"); break;
    case 400: httpd_resp_set_status(req, "400 Bad Request"); break;
    case 401: httpd_resp_set_status(req, "401 Unauthorized"); break;
    case 403: httpd_resp_set_status(req, "403 Forbidden"); break;
    case 404: httpd_resp_set_status(req, "404 Not Found"); break;
    case 405: httpd_resp_set_status(req, "405 Method Not Allowed"); break;
    case 422: httpd_resp_set_status(req, "422 Unprocessable Entity"); break;
    case 413: httpd_resp_set_status(req, "413 Payload Too Large"); break;
    case 429: httpd_resp_set_status(req, "429 Too Many Requests"); break;
    case 503: httpd_resp_set_status(req, "503 Service Unavailable"); break;
    default: httpd_resp_set_status(req, "500 Internal Server Error"); break;
  }
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  const esp_err_t err = httpd_resp_sendstr(req, body);
  cJSON_free(body);
  return err;
}

esp_err_t send_error_json(httpd_req_t *req, int code, const char *detail) {
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    return ESP_ERR_NO_MEM;
  }
  cJSON_AddStringToObject(root, "detail", detail != nullptr ? detail : "error");
  return send_json_obj(req, root, code);
}

bool read_request_body(httpd_req_t *req, std::string &out) {
  constexpr size_t kMaxBody = 16384;
  if (req->content_len > kMaxBody) return false;
  out.resize(req->content_len);
  size_t received = 0;
  while (received < req->content_len) {
    const int n = httpd_req_recv(req, &out[received], req->content_len - received);
    if (n <= 0) {
      if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
      return false;
    }
    received += static_cast<size_t>(n);
  }
  return true;
}

// ---- auth gate + response helpers (Phase 1b/1c) ---------------------------

std::string get_header(httpd_req_t *req, const char *name) {
  char buf[2049];
  const size_t len = httpd_req_get_hdr_value_len(req, name);
  if (len == 0 || len >= sizeof(buf)) return "";
  if (httpd_req_get_hdr_value_str(req, name, buf, sizeof(buf)) != ESP_OK) return "";
  return std::string(buf, len);
}

esp_err_t send_auth_failure(httpd_req_t *req, int status, const char *detail, bool www_auth) {
  cJSON *body = cJSON_CreateObject();
  if (body == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    return ESP_ERR_NO_MEM;
  }
  cJSON_AddStringToObject(body, "detail", detail != nullptr ? detail : "error");
  if (www_auth) httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
  return send_json_obj(req, body, status);
}

// Sends an endpoint result: 204 -> empty body, otherwise JSON (+ optional challenge).
esp_err_t send_api_result(httpd_req_t *req, cJSON *body, int status, bool www_auth) {
  if (status == 204) {
    if (body != nullptr) cJSON_Delete(body);
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, nullptr, 0);
  }
  if (www_auth) httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
  return send_json_obj(req, body, status);
}

esp_err_t send_auth_result(httpd_req_t *req, cJSON *body, int status, bool www_auth) {
  return send_api_result(req, body, status, www_auth);
}

void ws_archive_event_from_json(bool created, const cJSON *doc, int status) {
  if (doc == nullptr || status != 200) return;
  const cJSON *pid = cJSON_GetObjectItemCaseSensitive(doc, "printer_id");
  const bool has = cJSON_IsNumber(pid);
  const int64_t value = has ? static_cast<int64_t>(pid->valuedouble) : 0;
  if (created) bam_ws_broadcast_archive_created(has, value);
  else bam_ws_broadcast_archive_updated(has, value);
}

void ws_archive_updated_by_id(int64_t archive_id) {
  int st = 500;
  cJSON *row = bam_archives_get_json(archive_id, &st);
  ws_archive_event_from_json(false, row, st);
  cJSON_Delete(row);
}

// Runs the Phase-1c permission gate. On denial the error response is sent and
// *send_err holds its result; returns true when the handler may proceed.
bool gate_or_respond(httpd_req_t *req, const char *const *perms, size_t perm_count, bool require_any,
                     bool require_admin, bam_auth_caller_t *caller, esp_err_t *send_err) {
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  int status = 500;
  bool www = false;
  char detail[256] = "";
  bam_auth_caller_t local = {};
  if (bam_auth_authorize(authorization.c_str(), api_key.c_str(), perms, perm_count, require_any, require_admin, &local,
                         &status, &www, detail, sizeof(detail))) {
    if (caller != nullptr) *caller = local;
    return true;
  }
  *send_err = send_auth_failure(req, status, detail[0] != '\0' ? detail : "Forbidden", www);
  return false;
}

// Parses a JSON object body; sends the 400/422 error itself on failure.
bool read_json_object(httpd_req_t *req, cJSON **doc_out, esp_err_t *send_err) {
  std::string body;
  if (!read_request_body(req, body)) {
    *send_err = send_error_json(req, 400, "Invalid request body");
    return false;
  }
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) {
    *send_err = send_error_json(req, 400, "Invalid JSON body");
    return false;
  }
  if (!cJSON_IsObject(doc)) {
    cJSON_Delete(doc);
    *send_err = send_error_json(req, 422, "Invalid request");
    return false;
  }
  *doc_out = doc;
  return true;
}

std::string request_path(httpd_req_t *req) {
  std::string uri(req->uri);
  const size_t q = uri.find('?');
  if (q != std::string::npos) uri.resize(q);
  return uri;  // admin routes only carry numeric ids; no percent-decoding needed
}

std::vector<std::string> path_segments_after(const std::string &path, const char *prefix) {
  std::vector<std::string> parts;
  const std::string p(prefix);
  if (path.rfind(p, 0) != 0) return parts;
  const std::string rest = path.substr(p.size());
  size_t start = 0;
  while (start <= rest.size()) {
    const size_t slash = rest.find('/', start);
    const std::string part = slash == std::string::npos ? rest.substr(start) : rest.substr(start, slash - start);
    if (!part.empty()) parts.push_back(part);
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return parts;
}

bool parse_positive_id(const std::string &s, int64_t *out) {
  if (s.empty() || s.size() > 18) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  const long long v = strtoll(s.c_str(), nullptr, 10);
  if (v <= 0) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

// Signed 64-bit integer strictly from decimal digits with an optional leading '-'.
bool parse_signed_int_str(const std::string &s, int64_t *out) {
  if (s.empty() || s.size() > 18) return false;
  size_t i = 0;
  if (s[0] == '-') {
    if (s.size() == 1) return false;
    i = 1;
  }
  for (size_t k = i; k < s.size(); k++) {
    if (s[k] < '0' || s[k] > '9') return false;
  }
  const long long v = strtoll(s.c_str(), nullptr, 10);
  *out = static_cast<int64_t>(v);
  return true;
}

// ---- /api/health -----------------------------------------------------------

esp_err_t health_get_handler(httpd_req_t *req) {
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return send_json_obj(req, nullptr, 500);
  cJSON_AddStringToObject(root, "status", "ok");
  cJSON_AddStringToObject(root, "service", "bambuddy-p4");
  cJSON_AddStringToObject(root, "board", s_runtime->board ? s_runtime->board : BAM_BOARD_NAME);
  cJSON_AddStringToObject(root, "firmware_version",
                          s_runtime->firmware_version ? s_runtime->firmware_version : BAM_FIRMWARE_VERSION);
  cJSON_AddStringToObject(root, "upstream_target",
                          s_runtime->upstream_version ? s_runtime->upstream_version : BAM_UPSTREAM_VERSION);

  cJSON *storage = cJSON_AddObjectToObject(root, "storage");
  cJSON_AddBoolToObject(storage, "sdcard_mounted", s_runtime->sd_mounted);
  cJSON_AddStringToObject(storage, "mount", s_runtime->sd_mount ? s_runtime->sd_mount : BAM_SD_MOUNT_POINT);
  cJSON_AddStringToObject(storage, "data_dir", s_runtime->sd_data_dir ? s_runtime->sd_data_dir : BAM_SD_DATA_DIR);
  cJSON_AddStringToObject(storage, "database", s_runtime->sd_db_path ? s_runtime->sd_db_path : BAM_SD_DB_PATH);

  bam_storage_status_t st = {};
  bam_storage_status(&st);
  cJSON *db = cJSON_AddObjectToObject(root, "database");
  cJSON_AddBoolToObject(db, "ready", st.ready);
  cJSON_AddStringToObject(db, "path", st.path);
  cJSON_AddStringToObject(db, "sqlite_version", st.sqlite_version);
  cJSON_AddStringToObject(db, "journal_mode", st.journal_mode);
  cJSON_AddNumberToObject(db, "schema_version", st.schema_version);
  cJSON_AddNumberToObject(db, "table_count", st.table_count);
  cJSON_AddNumberToObject(db, "size_bytes", static_cast<double>(st.size_bytes));
  cJSON_AddNumberToObject(db, "memory_used", static_cast<double>(st.memory_used));
  cJSON_AddStringToObject(db, "error", st.error);

  cJSON *net = cJSON_AddObjectToObject(root, "network");
  cJSON_AddBoolToObject(net, "ethernet_started", s_runtime->eth_started);
  cJSON_AddBoolToObject(net, "ethernet_has_ip", s_runtime->eth_has_ip);
  cJSON_AddStringToObject(net, "ethernet_ip", s_runtime->eth_ip);
  cJSON_AddStringToObject(net, "wifi", "ESP32-C5 via ESP-Hosted (not started in Phase 1)");

  cJSON_AddNumberToObject(root, "uptime_ms", static_cast<double>(esp_log_timestamp()));
  return send_json_obj(req, root);
}

// ---- /api/v1/settings (Phase-1 subset, permission-gated when auth is on) ---

esp_err_t settings_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  return send_json_obj(req, bam_settings_get_json());
}

esp_err_t settings_update_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  std::string body;
  if (!read_request_body(req, body)) return send_error_json(req, 400, "Invalid request body");
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) return send_error_json(req, 400, "Invalid JSON body");
  if (!cJSON_IsObject(doc)) {
    cJSON_Delete(doc);
    return send_error_json(req, 422, "Settings update must be a JSON object");
  }
  char err[192] = "";
  const bool ok = bam_settings_apply_json(doc, err, sizeof(err));
  cJSON_Delete(doc);
  if (!ok) return send_error_json(req, 422, err[0] ? err : "Invalid settings");
  return send_json_obj(req, bam_settings_get_json());
}

// ---- /api/v1/buddysearch/* (Settings -> BuddySearch configuration) ---------

esp_err_t buddysearch_config_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_buddysearch_config_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t buddysearch_config_update_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_buddysearch_config_update_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t buddysearch_scan_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_buddysearch_scan_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t buddysearch_search_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  std::string body;
  if (!read_request_body(req, body)) return send_error_json(req, 400, "Invalid request body");
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) return send_error_json(req, 400, "Invalid JSON body");
  int status = 500;
  cJSON *resp = bam_buddysearch_search_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t buddysearch_locations_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_buddysearch_locations_get_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t buddysearch_locations_update_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  std::string body;
  if (!read_request_body(req, body)) return send_error_json(req, 400, "Invalid request body");
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) return send_error_json(req, 400, "Invalid JSON body");
  int status = 500;
  cJSON *resp = bam_buddysearch_locations_update_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t buddysearch_locations_pull_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  std::string body;
  if (!read_request_body(req, body)) return send_error_json(req, 400, "Invalid request body");
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) return send_error_json(req, 400, "Invalid JSON body");
  int status = 500;
  cJSON *resp = bam_buddysearch_locations_pull_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/auth/* (auth core, see components/bam_auth) --------------------

std::string peer_ip(httpd_req_t *req) {
  const int fd = httpd_req_to_sockfd(req);
  if (fd < 0) return "unknown";
  struct sockaddr_in addr = {};
  socklen_t len = sizeof(addr);
  if (getpeername(fd, reinterpret_cast<struct sockaddr *>(&addr), &len) != 0) return "unknown";
  char buf[32] = "";
  inet_ntoa_r(addr.sin_addr, buf, sizeof(buf));
  return buf[0] != '\0' ? std::string(buf) : std::string("unknown");
}

esp_err_t auth_status_get_handler(httpd_req_t *req) {
  return send_json_obj(req, bam_auth_status_json());
}

esp_err_t auth_advanced_status_get_handler(httpd_req_t *req) {
  cJSON *obj = bam_auth_advanced_status_json();
  if (obj == nullptr) return send_error_json(req, 500, "out of memory");
  return send_json_obj(req, obj, 200);
}

esp_err_t auth_ldap_status_get_handler(httpd_req_t *req) {
  cJSON *obj = bam_auth_ldap_status_json();
  if (obj == nullptr) return send_error_json(req, 500, "out of memory");
  return send_json_obj(req, obj, 200);
}

esp_err_t auth_oidc_public_providers_get_handler(httpd_req_t *req) {
  int status = 500;
  cJSON *resp = bam_auth_oidc_public_providers_json(&status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_oidc_all_providers_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_oidc_all_providers_json(&status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_setup_post_handler(httpd_req_t *req) {
  std::string body;
  if (!read_request_body(req, body)) return send_error_json(req, 400, "Invalid request body");
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) return send_error_json(req, 400, "Invalid JSON body");
  int status = 500;
  cJSON *resp = bam_auth_setup_json(doc, &status);
  cJSON_Delete(doc);
  if (status == 200) bam_ws_close_all(4401);  // auth turned on: anonymous sockets must go
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_login_post_handler(httpd_req_t *req) {
  std::string body;
  if (!read_request_body(req, body)) return send_error_json(req, 400, "Invalid request body");
  cJSON *doc = cJSON_ParseWithLength(body.c_str(), body.size());
  if (doc == nullptr) return send_error_json(req, 400, "Invalid JSON body");
  int status = 500;
  bool www_auth = false;
  char challenge[96] = "";
  const std::string ip = peer_ip(req);
  cJSON *resp = bam_auth_login_2fa_json(doc, ip.c_str(), &status, &www_auth, challenge, sizeof(challenge));
  cJSON_Delete(doc);
  if (www_auth) httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
  if (challenge[0] != '\0') {
    char cookie[192];
    snprintf(cookie, sizeof(cookie),
             "2fa_challenge=%s; HttpOnly; Path=/api/v1/auth/2fa; Max-Age=300; SameSite=Lax", challenge);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
  }
  return send_json_obj(req, resp, status);
}

// ---- /api/v1/auth/2fa/* (TOTP subset, Phase 1d) ----------------------------

esp_err_t auth_2fa_status_get_handler(httpd_req_t *req) {
  int status = 500;
  bool www = false;
  const std::string auth = get_header(req, "Authorization");
  cJSON *resp = bam_auth_2fa_status_json(auth.c_str(), &status, &www);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_totp_setup_post_handler(httpd_req_t *req) {
  const std::string auth = get_header(req, "Authorization");
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (req->content_len == 0) {
    doc = cJSON_CreateObject();
    if (doc == nullptr) return send_error_json(req, 500, "out of memory");
  } else if (!read_json_object(req, &doc, &send_err)) {
    return send_err;
  }
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_totp_setup_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_totp_enable_post_handler(httpd_req_t *req) {
  const std::string auth = get_header(req, "Authorization");
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_totp_enable_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_totp_disable_post_handler(httpd_req_t *req) {
  const std::string auth = get_header(req, "Authorization");
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_totp_disable_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_totp_regenerate_post_handler(httpd_req_t *req) {
  const std::string auth = get_header(req, "Authorization");
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_totp_regenerate_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_admin_disable_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/auth/2fa/admin");
  int64_t user_id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &user_id))) return send_error_json(req, 404, "Not Found");
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (req->content_len > 0) {
    if (!read_json_object(req, &doc, &send_err)) return send_err;
  }
  int status = 500;
  bool www = false;
  const std::string auth = get_header(req, "Authorization");
  cJSON *resp = bam_auth_2fa_admin_disable_json(auth.c_str(), user_id, doc, &status, &www);
  if (doc != nullptr) cJSON_Delete(doc);
  if (status == 200) bam_ws_close_all(4401);  // client list has no per-user ids yet: reconnect everyone
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_verify_post_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const std::string cookie_header = get_header(req, "Cookie");
  const std::string challenge = bamauth::cookie_value(cookie_header.c_str(), "2fa_challenge");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_verify_json(doc, challenge.c_str(), &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

// ---- Phase-1e rest: SMTP, password reset, email OTP ------------------------

esp_err_t auth_smtp_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_smtp_get_json(&status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_encryption_status_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_encryption_status_json(&status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_smtp_set_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_smtp_set_json(doc, &status);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_smtp_test_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_smtp_test_json(doc, &status);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_advanced_auth_post_handler(httpd_req_t *req) {
  const std::string path = request_path(req);
  const bool enable = path.size() >= 7 && path.compare(path.size() - 7, 7, "/enable") == 0;
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_advanced_toggle_json(auth.c_str(), enable, &status, &www);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_forgot_password_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const std::string ip = peer_ip(req);
  int status = 500;
  cJSON *resp = bam_auth_forgot_password_json(doc, ip.c_str(), &status);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_forgot_password_confirm_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_forgot_password_confirm_json(doc, &status);
  cJSON_Delete(doc);
  if (status == 200) bam_ws_close_all(4401);  // password change ends open sessions
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_reset_password_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_reset_password_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_email_enable_post_handler(httpd_req_t *req) {
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_email_enable_json(auth.c_str(), &status, &www);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_email_enable_confirm_post_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_email_enable_confirm_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_email_disable_post_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_email_disable_json(auth.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_2fa_email_send_post_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const std::string cookie_header = get_header(req, "Cookie");
  const std::string challenge = bamauth::cookie_value(cookie_header.c_str(), "2fa_challenge");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_2fa_email_send_json(doc, challenge.c_str(), &status, &www);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_me_get_handler(httpd_req_t *req) {
  int status = 500;
  bool www_auth = false;
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  cJSON *resp = bam_auth_me_json(authorization.c_str(), api_key.c_str(), &status, &www_auth);
  return send_auth_result(req, resp, status, www_auth);
}

esp_err_t auth_logout_post_handler(httpd_req_t *req) {
  int status = 200;
  const std::string authorization = get_header(req, "Authorization");
  cJSON *resp = bam_auth_logout_json(authorization.c_str(), &status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_disable_post_handler(httpd_req_t *req) {
  int status = 500;
  bool www_auth = false;
  const std::string authorization = get_header(req, "Authorization");
  cJSON *resp = bam_auth_disable_json(authorization.c_str(), &status, &www_auth);
  if (status == 200) bam_ws_close_all(4401);  // auth state changed: make clients reconnect
  return send_auth_result(req, resp, status, www_auth);
}

// ---- /api/v1/auth/ws-token & /auth/media-token (Phase 1e) ------------------

esp_err_t auth_ws_token_post_handler(httpd_req_t *req) {
  int status = 500;
  bool www_auth = false;
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  cJSON *resp = bam_auth_ws_token_json(authorization.c_str(), api_key.c_str(), &status, &www_auth);
  return send_auth_result(req, resp, status, www_auth);
}

esp_err_t auth_media_token_post_handler(httpd_req_t *req) {
  int status = 500;
  bool www_auth = false;
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  cJSON *resp = bam_auth_media_token_json(authorization.c_str(), api_key.c_str(), &status, &www_auth);
  return send_auth_result(req, resp, status, www_auth);
}

// ---- Static SPA serving from /sdcard/bambuddy/static -----------------------

// RFC 6266 header used by upstream build_content_disposition: ASCII-only
// fallback in filename="..." plus percent-encoded UTF-8 in filename*=UTF-8''...
std::string content_disposition_header(const char *disposition, const std::string &filename) {
  std::string fallback;
  for (unsigned char c : filename) {
    if (c < 0x80 && c >= 0x20 && c != 0x7F && c != '"' && c != '\\') fallback += static_cast<char>(c);
  }
  size_t b = 0, e = fallback.size();
  while (b < e && (fallback[b] == ' ' || fallback[b] == '.' || fallback[b] == '_' || fallback[b] == '-')) b++;
  while (e > b && (fallback[e - 1] == ' ' || fallback[e - 1] == '.' || fallback[e - 1] == '_' || fallback[e - 1] == '-')) e--;
  fallback = fallback.substr(b, e - b);
  if (fallback.empty()) fallback = "download";
  std::string encoded;
  static const char *hex = "0123456789ABCDEF";
  for (unsigned char c : filename) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
        c == '_' || c == '~' || c == '/') {
      encoded += static_cast<char>(c);
    } else {
      encoded += '%';
      encoded += hex[c >> 4];
      encoded += hex[c & 0x0F];
    }
  }
  return std::string(disposition) + "; filename=\"" + fallback + "\"; filename*=UTF-8''" + encoded;
}

std::string url_decode(const std::string &in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
      const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return c - 'A' + 10;
      };
      out += static_cast<char>((hex(in[i + 1]) << 4) | hex(in[i + 2]));
      i += 2;
    } else {
      out += in[i];
    }
  }
  return out;
}

bool is_safe_rel_path(const std::string &rel) {
  if (rel.empty() || rel[0] == '/') return false;
  if (rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos) return false;
  if (rel.find('\0') != std::string::npos) return false;
  return true;
}

const char *mime_for_path(const std::string &path) {
  const size_t dot = path.rfind('.');
  const std::string ext = dot == std::string::npos ? "" : path.substr(dot);
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".json" || ext == ".map") return "application/json; charset=utf-8";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".gif") return "image/gif";
  if (ext == ".webp") return "image/webp";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".woff") return "font/woff";
  if (ext == ".woff2") return "font/woff2";
  if (ext == ".ttf") return "font/ttf";
  if (ext == ".wasm") return "application/wasm";
  if (ext == ".txt") return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

esp_err_t send_file(httpd_req_t *req, const char *path) {
  FILE *f = fopen(path, "rb");
  if (f == nullptr) return ESP_FAIL;
  httpd_resp_set_type(req, mime_for_path(path));
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    const esp_err_t err = httpd_resp_send_chunk(req, buf, static_cast<ssize_t>(n));
    if (err != ESP_OK) {
      fclose(f);
      return err;
    }
  }
  fclose(f);
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t send_placeholder_page(httpd_req_t *req) {
  static const char kHtml[] = R"HTML(<!doctype html>
<html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>BambuTagger · BamBuddy P4</title>
<style>body{margin:0;background:#111312;color:#f2f5f2;font:15px/1.6 system-ui,sans-serif;display:grid;place-items:center;min-height:100vh}
main{max-width:680px;padding:28px;border:1px solid #343a35;border-radius:18px;background:#1b1e1c}
h1{margin:0 0 4px;font-size:22px}.sub{color:#7d8a80;font-size:12px;letter-spacing:1.2px;text-transform:uppercase;margin-bottom:16px}
code{font-family:ui-monospace,Consolas,monospace;color:#b8f5cf}a{color:#00c64d}
.badge{display:inline-block;padding:3px 9px;border-radius:99px;background:rgba(0,198,77,.12);color:#00c64d;font-size:12px;margin-bottom:12px}
li{margin:4px 0}</style></head><body><main>
<span class="badge">ESP32-P4 · Phase 1c</span>
<h1>BambuTagger <span style="color:#00c64d">·</span> BamBuddy P4</h1>
<div class="sub">Waveshare ESP32-P4-NANO-WIFI6-DB</div>
<p>Der native Server läuft. Die Upstream-Bambuddy-Web-UI (React-SPA) wurde noch nicht auf die
SD-Karte kopiert.</p>
<p><strong>SPA installieren:</strong> Upstream-Frontend bauen (<code>npm ci &amp;&amp; npm run build</code>) und
<code>dist/</code> nach <code>/sdcard/bambuddy/static/</code> kopieren. Danach wird sie hier automatisch
ausgeliefert (History-Fallback auf <code>index.html</code>).</p>
<ul>
  <li><a href="/api/health">GET /api/health</a> – System-, SD-, SQLite- und Netzwerkstatus</li>
  <li><a href="/api/v1/settings">GET /api/v1/settings</a> – Settings-Teilmenge aus der SQLite-DB</li>
  <li><a href="/api/v1/auth/status">GET /api/v1/auth/status</a> – Auth-Status (Setup/Login/JWT)</li>
  <li><code>POST /api/v1/auth/setup</code>, <code>/login</code>, <code>/logout</code>, <code>/disable</code> · <code>GET /api/v1/auth/me</code></li>
  <li><code>/api/v1/api-keys</code>, <code>/api/v1/users</code>, <code>/api/v1/groups</code> (CRUD, ab Phase 1c; Auth muss aktiv sein)</li>
</ul>
<p style="color:#7d8a80;font-size:12.5px">Datenbank: <code>/sdcard/bambuddy/bambuddy.db</code> · Static:
<code>/sdcard/bambuddy/static</code></p>
</main></body></html>)HTML";
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, kHtml);
}

esp_err_t static_fallback_handler(httpd_req_t *req) {
  std::string uri(req->uri);
  const size_t q = uri.find('?');
  if (q != std::string::npos) uri.resize(q);
  uri = url_decode(uri);
  if (uri.rfind("/api/", 0) == 0) return send_error_json(req, 404, "Not Found");

  std::string rel = uri == "/" ? std::string("index.html") : uri.substr(1);
  if (!is_safe_rel_path(rel)) return send_error_json(req, 404, "Not Found");

  const std::string static_dir = std::string(s_runtime->sd_data_dir ? s_runtime->sd_data_dir : BAM_SD_DATA_DIR) +
                                 "/static/";
  const std::string full = static_dir + rel;
  if (s_runtime->sd_mounted) {
    if (send_file(req, full.c_str()) == ESP_OK) return ESP_OK;
    // History fallback for client-side SPA routes (no file extension).
    if (rel.find('.') == std::string::npos) {
      const std::string index = static_dir + "index.html";
      if (send_file(req, index.c_str()) == ESP_OK) return ESP_OK;
      return send_placeholder_page(req);
    }
  }
  // Missing asset or no SD/static tree: only show the placeholder for navigation
  // requests (or when the index is simply not installed yet).
  if (rel == "index.html" || rel.find('.') == std::string::npos) return send_placeholder_page(req);
  return send_error_json(req, 404, "Not Found");
}

// ---- /api/v1/api-keys ------------------------------------------------------

esp_err_t api_keys_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"api_keys:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_api_keys_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t api_keys_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"api_keys:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_api_keys_create_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

bool api_key_id_from_request(httpd_req_t *req, int64_t *id, esp_err_t *send_err) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/api-keys");
  if (segs.size() == 1 && parse_positive_id(segs[0], id)) return true;
  *send_err = send_error_json(req, 404, "Not Found");
  return false;
}

esp_err_t api_keys_get_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!api_key_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"api_keys:read"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_api_keys_get_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t api_keys_patch_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!api_key_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"api_keys:update"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_api_keys_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t api_keys_delete_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!api_key_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"api_keys:delete"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_api_keys_delete_json(id, &status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/users ---------------------------------------------------------

bool user_id_from_request(httpd_req_t *req, int64_t *id, esp_err_t *send_err) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/users");
  if (segs.size() == 1 && parse_positive_id(segs[0], id)) return true;
  *send_err = send_error_json(req, 404, "Not Found");
  return false;
}

esp_err_t users_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"users:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_users_list_json(false, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t users_slim_handler(httpd_req_t *req) {
  static const char *const perms[] = {"users:read_slim", "users:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 2, true, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_users_list_json(true, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t users_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"users:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_users_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t users_get_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!user_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"users:read"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_users_get_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t users_patch_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!user_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"users:update"};
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_users_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t users_delete_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!user_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"users:delete"};
  bam_auth_caller_t caller = {};
  if (!gate_or_respond(req, perms, 1, false, true, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_users_delete_json(&caller, id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t users_change_password_handler(httpd_req_t *req) {
  cJSON *doc = nullptr;
  esp_err_t send_err = ESP_OK;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  bool www = false;
  const std::string authorization = get_header(req, "Authorization");
  cJSON *resp = bam_users_change_password_json(authorization.c_str(), doc, &status, &www);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, www);
}

// ---- /api/v1/groups --------------------------------------------------------

esp_err_t groups_permissions_handler(httpd_req_t *req) {
  static const char *const perms[] = {"groups:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_permissions_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t groups_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"groups:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t groups_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"groups:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

bool group_id_from_request(httpd_req_t *req, int64_t *id, esp_err_t *send_err) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/groups");
  if (segs.size() == 1 && parse_positive_id(segs[0], id)) return true;
  *send_err = send_error_json(req, 404, "Not Found");
  return false;
}

esp_err_t groups_get_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!group_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"groups:read"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_get_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t groups_patch_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!group_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"groups:update"};
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t groups_delete_handler(httpd_req_t *req) {
  // DELETE /api/v1/groups/{id} (groups:delete) and
  // DELETE /api/v1/groups/{id}/users/{user_id} (groups:update) share this
  // wildcard route.
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/groups");
  int64_t group_id = 0, user_id = 0;
  esp_err_t send_err = ESP_OK;
  if (segs.size() == 3 && segs[1] == "users" && parse_positive_id(segs[0], &group_id) &&
      parse_positive_id(segs[2], &user_id)) {
    static const char *const member_perms[] = {"groups:update"};
    if (!gate_or_respond(req, member_perms, 1, false, true, nullptr, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_groups_remove_user_json(group_id, user_id, &status);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &group_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"groups:delete"};
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_delete_json(group_id, &status);
  return send_api_result(req, resp, status, false);
}

bool group_member_ids_from_request(httpd_req_t *req, int64_t *group_id, int64_t *user_id, esp_err_t *send_err) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/groups");
  if (segs.size() == 3 && segs[1] == "users" && parse_positive_id(segs[0], group_id) &&
      parse_positive_id(segs[2], user_id)) {
    return true;
  }
  *send_err = send_error_json(req, 404, "Not Found");
  return false;
}

esp_err_t groups_add_member_handler(httpd_req_t *req) {
  int64_t group_id = 0, user_id = 0;
  esp_err_t send_err = ESP_OK;
  if (!group_member_ids_from_request(req, &group_id, &user_id, &send_err)) return send_err;
  static const char *const perms[] = {"groups:update"};
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_groups_add_user_json(group_id, user_id, &status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/printers (Phase 2) --------------------------------------------

bool printer_id_from_request(httpd_req_t *req, int64_t *id, esp_err_t *send_err) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/printers");
  if (segs.size() == 1 && parse_positive_id(segs[0], id)) return true;
  *send_err = send_error_json(req, 404, "Not Found");
  return false;
}

bool caller_sees_printer_secrets(const bam_auth_caller_t &caller) {
  if (!caller.auth_enabled) return true;
  return bam_auth_caller_has_permission(&caller, "printers:update");
}

esp_err_t printers_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printers_list_json(&caller, caller_sees_printer_secrets(caller), &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t printers_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printers_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

cJSON *printer_status_stub_json(const cJSON *printer) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  const cJSON *id = cJSON_GetObjectItemCaseSensitive(printer, "id");
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(printer, "name");
  cJSON_AddNumberToObject(o, "id", cJSON_IsNumber(id) ? id->valuedouble : 0);
  cJSON_AddStringToObject(o, "name", cJSON_IsString(name) ? name->valuestring : "");
  cJSON_AddBoolToObject(o, "connected", false);
  cJSON_AddNullToObject(o, "state");
  cJSON_AddNullToObject(o, "current_print");
  cJSON_AddNullToObject(o, "subtask_name");
  cJSON_AddNullToObject(o, "gcode_file");
  cJSON_AddNullToObject(o, "progress");
  cJSON_AddNullToObject(o, "remaining_time");
  cJSON_AddNullToObject(o, "layer_num");
  cJSON_AddNullToObject(o, "total_layers");
  cJSON_AddNullToObject(o, "temperatures");
  cJSON_AddNullToObject(o, "cover_url");
  cJSON_AddItemToObject(o, "hms_errors", cJSON_CreateArray());
  cJSON_AddItemToObject(o, "ams", cJSON_CreateArray());
  cJSON_AddBoolToObject(o, "ams_exists", false);
  cJSON_AddItemToObject(o, "vt_tray", cJSON_CreateArray());
  cJSON_AddBoolToObject(o, "sdcard", false);
  cJSON_AddBoolToObject(o, "store_to_sdcard", false);
  cJSON_AddBoolToObject(o, "timelapse", false);
  cJSON_AddBoolToObject(o, "ipcam", false);
  cJSON_AddNullToObject(o, "wifi_signal");
  cJSON_AddBoolToObject(o, "wired_network", false);
  cJSON_AddBoolToObject(o, "door_open", false);
  cJSON_AddItemToObject(o, "nozzles", cJSON_CreateArray());
  cJSON_AddItemToObject(o, "nozzle_rack", cJSON_CreateArray());
  cJSON_AddNullToObject(o, "print_options");
  cJSON_AddNumberToObject(o, "stg_cur", -1);
  cJSON_AddNullToObject(o, "stg_cur_name");
  cJSON_AddItemToObject(o, "stg", cJSON_CreateArray());
  cJSON_AddNumberToObject(o, "airduct_mode", 0);
  cJSON_AddNumberToObject(o, "speed_level", 2);
  cJSON_AddBoolToObject(o, "chamber_light", false);
  cJSON_AddNumberToObject(o, "active_extruder", 0);
  cJSON_AddItemToObject(o, "ams_mapping", cJSON_CreateArray());
  cJSON_AddItemToObject(o, "ams_extruder_map", cJSON_CreateObject());
  cJSON_AddNullToObject(o, "fila_switch");
  cJSON_AddItemToObject(o, "ams_switch_inlet", cJSON_CreateObject());
  cJSON_AddItemToObject(o, "extruder_slots", cJSON_CreateObject());
  cJSON_AddNumberToObject(o, "tray_now", 255);
  cJSON_AddItemToObject(o, "tray_change_log", cJSON_CreateArray());
  cJSON_AddNullToObject(o, "expected_tray");
  cJSON_AddNullToObject(o, "previous_tray");
  cJSON_AddNumberToObject(o, "ams_status_main", 0);
  cJSON_AddNumberToObject(o, "ams_status_sub", 0);
  cJSON_AddNumberToObject(o, "mc_print_sub_stage", 0);
  cJSON_AddNumberToObject(o, "last_ams_update", 0.0);
  cJSON_AddNumberToObject(o, "printable_objects_count", 0);
  cJSON_AddNullToObject(o, "next_pause");
  cJSON_AddNullToObject(o, "cooling_fan_speed");
  cJSON_AddNullToObject(o, "big_fan1_speed");
  cJSON_AddNullToObject(o, "big_fan2_speed");
  cJSON_AddNullToObject(o, "heatbreak_fan_speed");
  cJSON_AddNullToObject(o, "left_aux_fan_speed");
  cJSON_AddBoolToObject(o, "exhaust_fan_present", false);
  cJSON_AddNullToObject(o, "firmware_version");
  cJSON_AddNullToObject(o, "developer_mode");
  cJSON_AddNullToObject(o, "ams_filament_backup");
  cJSON_AddBoolToObject(o, "awaiting_plate_clear", false);
  cJSON_AddNullToObject(o, "queue_preheat");
  cJSON_AddBoolToObject(o, "supports_drying", false);
  cJSON_AddBoolToObject(o, "supports_drying_while_printing", false);
  cJSON_AddBoolToObject(o, "drying_screen_only", false);
  cJSON_AddBoolToObject(o, "supports_chamber_heater", false);
  cJSON_AddNullToObject(o, "current_archive_id");
  cJSON_AddNullToObject(o, "current_plate_id");
  cJSON_AddNullToObject(o, "panda_breath");
  return o;
}

esp_err_t printer_camera_stream_token_post_handler(httpd_req_t *req) {
  static const char *const perms[] = {"camera:view"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  char token[128] = "";
  if (!bam_auth_create_camera_stream_token(token, sizeof(token))) {
    return send_error_json(req, 500, "Failed to create camera stream token");
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return send_error_json(req, 500, "out of memory");
  cJSON_AddStringToObject(o, "token", token);
  return send_json_obj(req, o, 200);
}

esp_err_t printers_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/printers");
  if (segs.size() == 1 && (segs[0] == "usb-cameras" || segs[0] == "developer-mode-warnings")) {
    static const char *const perms[] = {"printers:read"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    if (segs[0] == "usb-cameras") {
      cJSON *o = cJSON_CreateObject();
      if (o == nullptr) return send_error_json(req, 500, "out of memory");
      cJSON_AddItemToObject(o, "cameras", cJSON_CreateArray());
      return send_json_obj(req, o, 200);
    }
    return send_json_obj(req, cJSON_CreateArray(), 200);
  }
  const bool subresource = segs.size() == 2 &&
      (segs[1] == "status" || segs[1] == "ams-labels" || segs[1] == "slot-presets" ||
       segs[1] == "external-slots" || segs[1] == "inventory-remain");
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (subresource) {
    if (!parse_positive_id(segs[0], &id)) return send_error_json(req, 404, "Not Found");
  } else if (!printer_id_from_request(req, &id, &send_err)) {
    return send_err;
  }
  static const char *const perms[] = {"printers:read"};
  bam_auth_caller_t caller = {};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printers_get_json(id, &caller, subresource ? false : caller_sees_printer_secrets(caller),
                                      &status);
  if (status != 200 || !subresource) return send_api_result(req, resp, status, false);
  if (segs[1] == "status") {
    cJSON *out = printer_status_stub_json(resp);
    cJSON_Delete(resp);
    if (out == nullptr) return send_error_json(req, 500, "out of memory");
    return send_json_obj(req, out, 200);
  }
  cJSON_Delete(resp);
  cJSON *out = nullptr;
  if (segs[1] == "inventory-remain") {
    out = cJSON_CreateObject();
    if (out == nullptr) return send_error_json(req, 500, "out of memory");
    cJSON_AddItemToObject(out, "inventory_remain_g", cJSON_CreateObject());
    cJSON_AddItemToObject(out, "slot_materials", cJSON_CreateArray());
  } else {
    out = cJSON_CreateObject();
  }
  if (out == nullptr) return send_error_json(req, 500, "out of memory");
  return send_json_obj(req, out, 200);
}

esp_err_t printers_patch_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!printer_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"printers:update"};
  bam_auth_caller_t caller = {};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printers_update_json(id, &caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t printers_delete_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!printer_id_from_request(req, &id, &send_err)) return send_err;
  static const char *const perms[] = {"printers:delete"};
  bam_auth_caller_t caller = {};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printers_delete_json(id, &caller, &status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/inventory (Phase 2: locations + spools) -----------------------

bool inventory_id_from_request(httpd_req_t *req, const char *prefix, int64_t *id, esp_err_t *send_err) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), prefix);
  if (segs.size() == 1 && parse_positive_id(segs[0], id)) return true;
  *send_err = send_error_json(req, 404, "Not Found");
  return false;
}

bool query_flag(httpd_req_t *req, const char *name) {
  const std::string raw = request_path(req);
  (void) raw;
  std::string uri(req->uri);
  const size_t q = uri.find('?');
  if (q == std::string::npos) return false;
  const std::string needle = std::string(name) + "=";
  size_t pos = q + 1;
  while (pos < uri.size()) {
    size_t end = uri.find('&', pos);
    if (end == std::string::npos) end = uri.size();
    if (end - pos >= needle.size() && uri.compare(pos, needle.size(), needle) == 0) {
      const std::string value = uri.substr(pos + needle.size(), end - pos - needle.size());
      return value == "true" || value == "True" || value == "1";
    }
    pos = end + 1;
  }
  return false;
}

esp_err_t locations_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_locations_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t locations_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_locations_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t locations_patch_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!inventory_id_from_request(req, "/api/v1/inventory/locations", &id, &send_err)) return send_err;
  static const char *const perms[] = {"inventory:update"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_locations_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t locations_delete_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!inventory_id_from_request(req, "/api/v1/inventory/locations", &id, &send_err)) return send_err;
  static const char *const perms[] = {"inventory:update"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_locations_delete_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t spools_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_spools_list_json(query_flag(req, "include_archived"), &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t spools_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_spools_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t spools_get_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!inventory_id_from_request(req, "/api/v1/inventory/spools", &id, &send_err)) return send_err;
  static const char *const perms[] = {"inventory:read"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_spools_get_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t spools_patch_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!inventory_id_from_request(req, "/api/v1/inventory/spools", &id, &send_err)) return send_err;
  static const char *const perms[] = {"inventory:update"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_spools_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t spools_delete_handler(httpd_req_t *req) {
  int64_t id = 0;
  esp_err_t send_err = ESP_OK;
  if (!inventory_id_from_request(req, "/api/v1/inventory/spools", &id, &send_err)) return send_err;
  static const char *const perms[] = {"inventory:update"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_spools_delete_json(id, &status);
  return send_api_result(req, resp, status, false);
}

bool parse_nonneg_id(const std::string &s, int64_t *out) {
  if (s.empty() || s.size() > 18) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  *out = static_cast<int64_t>(strtoll(s.c_str(), nullptr, 10));
  return true;
}

bool query_value(httpd_req_t *req, const char *name, std::string &out) {
  char query[384];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return false;
  char value[128];
  if (httpd_query_key_value(query, name, value, sizeof(value)) != ESP_OK) return false;
  out = value;
  return true;
}

// ---- /api/v1/filament-catalog (Phase 2b) ------------------------------------

esp_err_t filaments_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"filaments:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_filaments_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t filaments_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"filaments:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_filaments_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t filaments_seed_defaults_handler(httpd_req_t *req) {
  static const char *const perms[] = {"filaments:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_filaments_seed_defaults_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t filaments_calculate_cost_handler(httpd_req_t *req) {
  static const char *const perms[] = {"filaments:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  std::string id_s, weight_s;
  int64_t filament_id = 0;
  if (!query_value(req, "filament_id", id_s) || !parse_positive_id(id_s, &filament_id) ||
      !query_value(req, "weight_grams", weight_s)) {
    return send_error_json(req, 422, "Invalid request");
  }
  char *end = nullptr;
  const double weight = strtod(weight_s.c_str(), &end);
  if (end == weight_s.c_str() || *end != '\0') return send_error_json(req, 422, "Invalid request");
  int status = 500;
  cJSON *resp = bam_filaments_calculate_cost_json(filament_id, weight, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t filaments_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/filament-catalog");
  static const char *const perms[] = {"filaments:read"};
  esp_err_t send_err = ESP_OK;
  int status = 500;
  cJSON *resp = nullptr;
  if (segs.size() == 2 && segs[0] == "by-type") {
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    const std::string type_name = url_decode(segs[1]);
    resp = bam_filaments_by_type_json(type_name.c_str(), &status);
    return send_api_result(req, resp, status, false);
  }
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  resp = bam_filaments_get_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t filaments_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/filament-catalog");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"filaments:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_filaments_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t filaments_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/filament-catalog");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"filaments:delete"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_filaments_delete_json(id, &status);
  return send_api_result(req, resp, status, false);
}

// ---- spool lifecycle actions + AMS slot assignments ------------------------

esp_err_t spools_action_post_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/inventory/spools");
  int64_t id = 0;
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  const std::string &action = segs[1];
  if (action != "archive" && action != "restore" && action != "reset-consumed-counter") {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"inventory:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (action == "archive") {
    resp = bam_spools_archive_json(id, &status);
  } else if (action == "restore") {
    resp = bam_spools_restore_json(id, &status);
  } else {
    resp = bam_spools_reset_consumed_json(id, &status);
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t assignments_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:view_assignments"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  bool has_filter = false;
  int64_t printer_id = 0;
  std::string pid_s;
  if (query_value(req, "printer_id", pid_s)) {
    if (!parse_positive_id(pid_s, &printer_id)) return send_error_json(req, 422, "Invalid request");
    has_filter = true;
  }
  int status = 500;
  cJSON *resp = bam_assignments_list_json(&caller, has_filter, printer_id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t assignments_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"inventory:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_assignments_create_json(&caller, caller.has_user ? caller.user_id : 0, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t assignments_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/inventory/assignments");
  int64_t printer_id = 0, ams_id = 0, tray_id = 0;
  if (!(segs.size() == 3 && parse_positive_id(segs[0], &printer_id) && parse_nonneg_id(segs[1], &ams_id) &&
        parse_nonneg_id(segs[2], &tray_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"inventory:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_assignments_delete_json(&caller, printer_id, ams_id, tray_id, &status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/printer-locations (Phase 2b) ----------------------------------

esp_err_t printer_locations_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printer_locations_list_json(&caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t printer_locations_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printer_locations_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t printer_locations_update_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printer_locations_update_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t printer_locations_delete_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printer_locations_delete_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t printer_locations_assign_handler(httpd_req_t *req) {
  static const char *const perms[] = {"printers:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_printer_locations_assign_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/maintenance (Phase 2c) ----------------------------------------

bool parse_double_query(httpd_req_t *req, const char *name, double *out) {
  std::string value;
  if (!query_value(req, name, value) || value.empty()) return false;
  char *end = nullptr;
  const double v = strtod(value.c_str(), &end);
  if (end == value.c_str() || *end != '\0' || !std::isfinite(v)) return false;
  *out = v;
  return true;
}

esp_err_t maintenance_types_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"maintenance:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_types_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_types_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"maintenance:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_types_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_types_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance/types");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"maintenance:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_types_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_types_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance/types");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"maintenance:delete"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_types_delete_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_restore_defaults_handler(httpd_req_t *req) {
  static const char *const perms[] = {"maintenance:delete"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_types_restore_defaults_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_overview_handler(httpd_req_t *req) {
  static const char *const perms[] = {"maintenance:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_overview_json(&caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_log_export_handler(httpd_req_t *req) {
  static const char *const perms[] = {"maintenance:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  std::string csv, filename;
  if (!bam_maintenance_log_export_csv(false, 0, &caller, &csv, &filename, &status)) {
    if (status == 404) return send_error_json(req, 404, "Printer not found");
    return send_error_json(req, 500, "Failed to export maintenance log");
  }
  httpd_resp_set_type(req, "text/csv; charset=utf-8");
  char disp[512];
  snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"; filename*=UTF-8''%s", filename.c_str(), filename.c_str());
  httpd_resp_set_hdr(req, "Content-Disposition", disp);
  return httpd_resp_send(req, csv.data(), csv.size());
}

esp_err_t maintenance_summary_handler(httpd_req_t *req) {
  static const char *const perms[] = {"maintenance:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_summary_json(&caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_printers_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t printer_id = 0;
  if (segs.size() < 2 || segs[0] != "printers" || !parse_positive_id(segs[1], &printer_id)) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (segs.size() == 4 && segs[2] == "log" && segs[3] == "export") {
    std::string csv, filename;
    if (!bam_maintenance_log_export_csv(true, printer_id, &caller, &csv, &filename, &status)) {
      return send_error_json(req, status == 404 ? 404 : 500, status == 404 ? "Printer not found" : "Failed to export maintenance log");
    }
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    char disp[512];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"; filename*=UTF-8''%s", filename.c_str(), filename.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    return httpd_resp_send(req, csv.data(), csv.size());
  }
  if (segs.size() == 2) {
    resp = bam_maintenance_printer_overview_json(printer_id, &caller, &status);
  } else if (segs.size() == 3 && segs[2] == "log") {
    int limit = 50, offset = 0;
    std::string v;
    if (query_value(req, "limit", v)) {
      char *end = nullptr;
      const long parsed = strtol(v.c_str(), &end, 10);
      if (end == v.c_str() || *end != '\0' || parsed < 1 || parsed > 500) {
        return send_error_json(req, 422, "Invalid request");
      }
      limit = static_cast<int>(parsed);
    }
    if (query_value(req, "offset", v)) {
      char *end = nullptr;
      const long parsed = strtol(v.c_str(), &end, 10);
      if (end == v.c_str() || *end != '\0' || parsed < 0) return send_error_json(req, 422, "Invalid request");
      offset = static_cast<int>(parsed);
    }
    resp = bam_maintenance_printer_log_json(printer_id, limit, offset, &caller, &status);
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_printers_post_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t printer_id = 0, type_id = 0;
  if (!(segs.size() == 4 && segs[0] == "printers" && parse_positive_id(segs[1], &printer_id) &&
        segs[2] == "assign" && parse_positive_id(segs[3], &type_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_assign_json(printer_id, type_id, &caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_printers_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t printer_id = 0;
  if (!(segs.size() == 3 && segs[0] == "printers" && parse_positive_id(segs[1], &printer_id) &&
        segs[2] == "hours")) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  double total_hours = 0.0;
  if (!parse_double_query(req, "total_hours", &total_hours)) return send_error_json(req, 422, "Invalid request");
  int status = 500;
  cJSON *resp = bam_maintenance_printer_hours_set_json(printer_id, total_hours, &caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_items_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t item_id = 0;
  if (!(segs.size() == 3 && segs[0] == "items" && parse_positive_id(segs[1], &item_id) && segs[2] == "history")) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_item_history_json(item_id, &caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_items_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t item_id = 0;
  if (!(segs.size() == 2 && segs[0] == "items" && parse_positive_id(segs[1], &item_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_item_update_json(item_id, &caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_items_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t item_id = 0;
  if (!(segs.size() == 2 && segs[0] == "items" && parse_positive_id(segs[1], &item_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:delete"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_maintenance_item_remove_json(item_id, &caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_items_post_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t item_id = 0;
  if (!(segs.size() == 3 && segs[0] == "items" && parse_positive_id(segs[1], &item_id) && segs[2] == "perform")) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"maintenance:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (req->content_len > 0) {
    if (!read_json_object(req, &doc, &send_err)) return send_err;
  }
  int status = 500;
  cJSON *resp = bam_maintenance_item_perform_json(item_id, doc, &caller, &status);
  if (doc != nullptr) cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t maintenance_log_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/maintenance");
  int64_t printer_id = 0, entry_id = 0;
  const bool printer_cleanup = segs.size() == 4 && segs[0] == "printers" && parse_positive_id(segs[1], &printer_id) &&
                               segs[2] == "log";
  const bool entry_delete = segs.size() == 2 && segs[0] == "log" && parse_positive_id(segs[1], &entry_id);
  const bool all_cleanup = segs.size() == 1 && segs[0] == "log";
  if (!printer_cleanup && !entry_delete && !all_cleanup) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"maintenance:delete"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  if (entry_delete) {
    cJSON *resp = bam_maintenance_log_delete_entry_json(entry_id, &caller, &status);
    return send_api_result(req, resp, status, false);
  }
  std::string days_s;
  if (!query_value(req, "older_than_days", days_s)) return send_error_json(req, 422, "Invalid request");
  char *end = nullptr;
  const long days = strtol(days_s.c_str(), &end, 10);
  if (end == days_s.c_str() || *end != '\0' || days < 1 || days > 36500) {
    return send_error_json(req, 422, "Invalid request");
  }
  cJSON *resp = bam_maintenance_log_delete_older_json(printer_cleanup, printer_id, static_cast<int>(days), &caller,
                                                      &status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/external-links (Phase 2c core) --------------------------------

esp_err_t external_links_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"external_links:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_external_links_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t external_links_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"external_links:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_external_links_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t external_links_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/external-links");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"external_links:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_external_links_get_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t external_links_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/external-links");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"external_links:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_external_links_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t external_links_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/external-links");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"external_links:delete"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_external_links_delete_json(id, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t external_links_reorder_handler(httpd_req_t *req) {
  static const char *const perms[] = {"external_links:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_external_links_reorder_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/archives (Phase 2c: 3MF print archives) -----------------------

constexpr size_t kMaxArchiveUploadBytes = 16 * 1024 * 1024;
constexpr const char *kArchiveWholeDetail =
    "This archive was also printed on printers outside your access, so only someone who can see all of them can "
    "change or remove it";

struct OwnershipAccess {
  bool read_all = true;
  int64_t user_id = 0;
  bool auth_enabled = false;
  bool via_api_key = false;
  bam_auth_caller_t caller = {};
};

std::string archive_lower(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Ownership gate mirroring upstream require_ownership_permission(all, own):
// *_all first (admin, auth-off, API keys carrying the mapped flag), then
// *_own with per-row created_by_id ownership in the handler. Sends the
// 401/403 response itself on failure.
bool ownership_gate(httpd_req_t *req, const char *all_perm, const char *own_perm, OwnershipAccess *out,
                            esp_err_t *send_err) {
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  int status = 500;
  bool www = false;
  char detail[256] = "";
  bam_auth_caller_t caller = {};
  if (bam_auth_authorize(authorization.c_str(), api_key.c_str(), &all_perm, 1, false, false, &caller, &status, &www,
                         detail, sizeof(detail))) {
    out->read_all = true;
    out->user_id = caller.has_user ? caller.user_id : 0;
    out->auth_enabled = caller.auth_enabled;
    out->via_api_key = caller.via_api_key;
    out->caller = caller;
    return true;
  }
  // Only a permission failure falls through to the own-permission check;
  // authentication errors (401) and storage failures (503) are forwarded.
  if (status != 403) {
    *send_err = send_auth_failure(req, status, detail[0] != '\0' ? detail : "Forbidden", www);
    return false;
  }
  status = 500;
  www = false;
  detail[0] = '\0';
  bam_auth_caller_t own_caller = {};
  if (bam_auth_authorize(authorization.c_str(), api_key.c_str(), &own_perm, 1, false, false, &own_caller, &status,
                         &www, detail, sizeof(detail))) {
    out->read_all = false;
    out->user_id = own_caller.has_user ? own_caller.user_id : 0;
    out->auth_enabled = own_caller.auth_enabled;
    out->via_api_key = own_caller.via_api_key;
    out->caller = own_caller;
    return true;
  }
  if (status != 403) {
    *send_err = send_auth_failure(req, status, detail[0] != '\0' ? detail : "Forbidden", www);
    return false;
  }
  const std::string msg = std::string("Missing permission: ") + own_perm + " or " + all_perm;
  *send_err = send_error_json(req, 403, msg.c_str());
  return false;
}

bool archive_owned(const cJSON *archive, const OwnershipAccess &access) {
  if (archive == nullptr) return false;
  if (access.read_all) return true;
  const cJSON *creator = cJSON_GetObjectItemCaseSensitive(archive, "created_by_id");
  return access.user_id > 0 && cJSON_IsNumber(creator) &&
         static_cast<int64_t>(creator->valuedouble) == access.user_id;
}

// Fetches an archive and enforces owner visibility. Returns nullptr after
// sending the error (404 "Archive not found" for missing or invisible rows,
// mirroring upstream _ensure_archive_visible which never leaks existence).
cJSON *archive_get_visible(httpd_req_t *req, int64_t id, const OwnershipAccess &access, int *status_out,
                           esp_err_t *send_err) {
  int status = 500;
  cJSON *obj = bam_archives_get_scoped_json(id, &access.caller, &status);
  if (status != 200) {
    *send_err = send_api_result(req, obj, status, false);
    return nullptr;
  }
  if (!archive_owned(obj, access)) {
    cJSON_Delete(obj);
    *send_err = send_error_json(req, 404, "Archive not found");
    return nullptr;
  }
  if (status_out != nullptr) *status_out = status;
  return obj;
}

bool archive_require_whole(httpd_req_t *req, int64_t id, const OwnershipAccess &access, esp_err_t *send_err) {
  if (!bam_archives_whole_scope_allows(id, &access.caller)) {
    *send_err = send_error_json(req, 403, kArchiveWholeDetail);
    return false;
  }
  return true;
}

bool archive_get_visible_whole(httpd_req_t *req, int64_t id, const OwnershipAccess &access, esp_err_t *send_err) {
  cJSON *row = archive_get_visible(req, id, access, nullptr, send_err);
  if (row == nullptr) return false;
  cJSON_Delete(row);
  return archive_require_whole(req, id, access, send_err);
}

bool archive_payload_requires_whole(const cJSON *doc) {
  static const char *const kWholeFields[] = {
      "print_name",  "failure_reason", "external_url", "status",       "user_verdict",
      "user_verdict_source", "cost",   "filament_used_grams", "quantity", "printer_id"};
  if (doc == nullptr) return false;
  for (const char *name : kWholeFields) {
    if (cJSON_GetObjectItemCaseSensitive(doc, name) != nullptr) return true;
  }
  return false;
}

bool parse_bool_query_value(const std::string &v, bool *out) {
  const std::string l = archive_lower(v);
  if (l == "true" || l == "1" || l == "yes" || l == "on") {
    *out = true;
    return true;
  }
  if (l == "false" || l == "0" || l == "no" || l == "off") {
    *out = false;
    return true;
  }
  return false;
}

bool read_body_limit(httpd_req_t *req, size_t max_len, std::string &out) {
  if (req->content_len <= 0 || static_cast<size_t>(req->content_len) > max_len) return false;
  out.resize(static_cast<size_t>(req->content_len));
  size_t received = 0;
  while (received < out.size()) {
    const int n = httpd_req_recv(req, &out[received], out.size() - received);
    if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (n <= 0) return false;
    received += static_cast<size_t>(n);
  }
  return true;
}

// Finds `key=value` (optionally quoted) among the semicolon-separated
// parameters of a Content-Type / Content-Disposition header value.
bool header_param(const std::string &header, const char *key, std::string &out) {
  const std::string lower = archive_lower(header);
  const std::string lk = archive_lower(key);
  size_t pos = 0;
  while (pos < lower.size()) {
    const size_t eq = lower.find('=', pos);
    if (eq == std::string::npos) return false;
    size_t ks = eq;
    while (ks > pos && lower[ks - 1] != ';' && lower[ks - 1] != ' ' && lower[ks - 1] != '\t') ks--;
    const std::string found_key = lower.substr(ks, eq - ks);
    size_t vs = eq + 1;
    while (vs < header.size() && (header[vs] == ' ' || header[vs] == '\t')) vs++;
    std::string value;
    if (vs < header.size() && header[vs] == '"') {
      const size_t ve = header.find('"', vs + 1);
      if (ve == std::string::npos) return false;
      value = header.substr(vs + 1, ve - vs - 1);
      pos = ve + 1;
    } else {
      size_t ve = header.find(';', vs);
      if (ve == std::string::npos) ve = header.size();
      value = header.substr(vs, ve - vs);
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
      pos = ve + 1;
    }
    if (found_key == lk) {
      out = value;
      return true;
    }
  }
  return false;
}

struct MultipartFile {
  bool found = false;
  std::string filename;
  const char *data = nullptr;
  size_t size = 0;
};

// Extracts the `file` part from a multipart/form-data body.
bool parse_multipart_file(const std::string &content_type, const std::string &body, MultipartFile *out,
                          const char *field_name = "file") {
  std::string boundary;
  if (!header_param(content_type, "boundary", boundary) || boundary.empty()) return false;
  const std::string delim = "--" + boundary;
  size_t pos = body.find(delim);
  if (pos == std::string::npos) return false;
  for (;;) {
    size_t p = pos + delim.size();
    if (p + 1 < body.size() && body[p] == '-' && body[p + 1] == '-') break;  // closing delimiter
    if (p + 1 < body.size() && body[p] == '\r' && body[p + 1] == '\n') p += 2;
    else if (p < body.size() && body[p] == '\n') p += 1;
    else break;
    const size_t hdr_end = body.find("\r\n\r\n", p);
    if (hdr_end == std::string::npos) break;
    const size_t data_start = hdr_end + 4;
    const size_t next = body.find("\r\n" + delim, data_start);
    if (next == std::string::npos) break;
    const std::string headers = body.substr(p, hdr_end - p);
    const std::string lower_headers = archive_lower(headers);
    const size_t cd_pos = lower_headers.find("content-disposition:");
    if (cd_pos != std::string::npos) {
      size_t cd_end = headers.find("\r\n", cd_pos);
      if (cd_end == std::string::npos) cd_end = headers.size();
      const std::string disp = headers.substr(cd_pos, cd_end - cd_pos);
      std::string name, filename;
      if (header_param(disp, "name", name) && name == field_name && header_param(disp, "filename", filename)) {
        out->found = true;
        out->filename = filename;
        out->data = body.data() + data_start;
        out->size = next - data_start;
        return true;
      }
    }
    pos = next + 2;
  }
  return false;
}

// Thumbnail auth: auth-off allows anonymous; otherwise `?token=` is a media
// token resolved to an active user's ownership access, and header callers
// (JWT / API key) use the regular ownership gate.
bool archive_thumbnail_access(httpd_req_t *req, OwnershipAccess *out, esp_err_t *send_err) {
  if (!bam_auth_auth_enabled()) {
    *out = OwnershipAccess{};
    out->read_all = true;
    return true;
  }
  std::string token;
  if (query_value(req, "token", token) && !token.empty()) {
    int64_t uid = 0;
    bool read_all = false;
    const int rc = bam_auth_media_token_access(token.c_str(), "archives:read_all", "archives:read_own", &uid, &read_all);
    if (rc == 0) {
      *out = OwnershipAccess{};
      out->read_all = read_all;
      out->user_id = uid;
      out->auth_enabled = true;
      out->caller.auth_enabled = true;
      out->caller.via_jwt = true;
      out->caller.via_api_key = false;
      out->caller.has_user = true;
      out->caller.user_id = uid;
      out->caller.has_api_key = false;
      out->caller.api_key_id = 0;
      {
        bamauth::DbLock lock;
        bamauth::UserRow user;
        if (bamauth::load_user_by_id_locked(uid, user)) {
          std::snprintf(out->caller.username, sizeof(out->caller.username), "%.99s", user.username.c_str());
          out->caller.is_admin = user.is_admin();
        }
      }
      return true;
    }
    if (rc == 401) {
      *send_err = send_error_json(req, 401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token");
      return false;
    }
    *send_err = send_error_json(req, 403, "Missing permission: archives:read_own or archives:read_all");
    return false;
  }
  return ownership_gate(req, "archives:read_all", "archives:read_own", out, send_err);
}

esp_err_t archives_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/archives");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string v;
  if (query_value(req, "printer_id", v)) {
    if (!parse_positive_id(v, &printer_id)) return send_error_json(req, 422, "Invalid request");
    has_printer = true;
  }
  int limit = 50;
  int offset = 0;
  if (query_value(req, "limit", v)) {
    int64_t parsed = 0;
    if (!parse_positive_id(v, &parsed) || parsed > 500) return send_error_json(req, 422, "Invalid request");
    limit = static_cast<int>(parsed);
  }
  if (query_value(req, "offset", v)) {
    int64_t parsed = 0;
    if (!parse_nonneg_id(v, &parsed) || parsed > 1000000000) return send_error_json(req, 422, "Invalid request");
    offset = static_cast<int>(parsed);
  }
  int status = 500;
  cJSON *resp = bam_archives_list_json(has_printer, printer_id, access.read_all ? 0 : access.user_id, limit, offset,
                                       &access.caller, &status);
  return send_api_result(req, resp, status, false);
}

// Extracts every file part named `field_name` from a multipart/form-data body.
// Returns false only when the multipart structure itself is unreadable; an
// empty `out` means the structure parsed but carried no matching file part.
bool parse_multipart_named_files(const std::string &content_type, const std::string &body, const char *field_name,
                                 std::vector<MultipartFile> *out) {
  std::string boundary;
  if (!header_param(content_type, "boundary", boundary) || boundary.empty()) return false;
  const std::string delim = "--" + boundary;
  size_t pos = body.find(delim);
  if (pos == std::string::npos) return false;
  for (;;) {
    size_t p = pos + delim.size();
    if (p + 1 < body.size() && body[p] == '-' && body[p + 1] == '-') break;
    if (p + 1 < body.size() && body[p] == '\r' && body[p + 1] == '\n') p += 2;
    else if (p < body.size() && body[p] == '\n') p += 1;
    else break;
    const size_t hdr_end = body.find("\r\n\r\n", p);
    if (hdr_end == std::string::npos) return false;
    const size_t data_start = hdr_end + 4;
    const size_t next = body.find("\r\n" + delim, data_start);
    if (next == std::string::npos) return false;
    const std::string headers = body.substr(p, hdr_end - p);
    const std::string lower_headers = archive_lower(headers);
    const size_t cd_pos = lower_headers.find("content-disposition:");
    if (cd_pos != std::string::npos) {
      size_t cd_end = headers.find("\r\n", cd_pos);
      if (cd_end == std::string::npos) cd_end = headers.size();
      const std::string disp = headers.substr(cd_pos, cd_end - cd_pos);
      std::string name, filename;
      if (header_param(disp, "name", name) && name == field_name && header_param(disp, "filename", filename)) {
        MultipartFile part;
        part.found = true;
        part.filename = filename;
        part.data = body.data() + data_start;
        part.size = next - data_start;
        out->push_back(part);
      }
    }
    pos = next + 2;
  }
  return true;
}

esp_err_t archives_upload_handler(httpd_req_t *req) {
  static const char *const perms[] = {"archives:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string v;
  if (query_value(req, "printer_id", v)) {
    if (!parse_positive_id(v, &printer_id)) return send_error_json(req, 422, "Invalid request");
    has_printer = true;
  }
  bool prefer_filename = false;
  if (query_value(req, "prefer_filename_for_name", v)) {
    if (!parse_bool_query_value(v, &prefer_filename)) return send_error_json(req, 422, "Invalid request");
  }
  if (has_printer && !bam_archives_caller_printer_allowed(&caller, true, printer_id)) {
    return send_error_json(req, 404, "Printer not found");
  }
  if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
  if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
    return send_error_json(req, 413, "File too large");
  }
  std::string body;
  if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
  MultipartFile part;
  if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part)) {
    return send_error_json(req, 400, "Invalid request body");
  }
  int status = 500;
  cJSON *resp = bam_archives_create_from_3mf_json(reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                  part.filename.c_str(), has_printer, printer_id, prefer_filename,
                                                  caller.has_user ? caller.user_id : 0, &status);
  ws_archive_event_from_json(true, resp, status);
  return send_api_result(req, resp, status, false);
}

esp_err_t archives_upload_bulk_handler(httpd_req_t *req) {
  static const char *const perms[] = {"archives:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string v;
  if (query_value(req, "printer_id", v)) {
    if (!parse_positive_id(v, &printer_id)) return send_error_json(req, 422, "Invalid request");
    has_printer = true;
  }
  bool prefer_filename = false;
  if (query_value(req, "prefer_filename_for_name", v)) {
    if (!parse_bool_query_value(v, &prefer_filename)) return send_error_json(req, 422, "Invalid request");
  }
  if (has_printer && !bam_archives_caller_printer_allowed(&caller, true, printer_id)) {
    return send_error_json(req, 404, "Printer not found");
  }
  constexpr size_t kMaxBulkUploadBytes = 32 * 1024 * 1024;
  if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
  if (static_cast<size_t>(req->content_len) > kMaxBulkUploadBytes) {
    return send_error_json(req, 413, "File too large");
  }
  std::string body;
  if (!read_body_limit(req, kMaxBulkUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
  std::vector<MultipartFile> parts;
  if (!parse_multipart_named_files(get_header(req, "Content-Type"), body, "files", &parts)) {
    return send_error_json(req, 400, "Invalid request body");
  }
  if (parts.empty()) return send_error_json(req, 422, "Invalid request");
  static const char *const kInvalidZipDetail =
      "This .3mf file isn't a valid ZIP container. 3MF files are ZIP archives - either the file is corrupted or it's "
      "raw gcode renamed to .3mf. Re-export from your slicer using its 'Export Plate Sliced File' action.";
  cJSON *results = cJSON_CreateArray();
  cJSON *errors = cJSON_CreateArray();
  int uploaded = 0, failed = 0;
  auto add_error = [&errors, &failed](int index, const std::string &filename, const char *detail) {
    cJSON *e = cJSON_CreateObject();
    if (e != nullptr) {
      cJSON_AddNumberToObject(e, "index", index);
      cJSON_AddStringToObject(e, "filename", filename.c_str());
      cJSON_AddStringToObject(e, "error", detail);
      cJSON_AddItemToArray(errors, e);
    }
    failed++;
  };
  for (size_t i = 0; i < parts.size(); i++) {
    const MultipartFile &part = parts[i];
    const int index = static_cast<int>(i);
    const bool suffix_ok = part.filename.size() >= 4 &&
                           part.filename.compare(part.filename.size() - 4, 4, ".3mf") == 0;
    if (part.filename.empty() || !suffix_ok) {
      add_error(index, part.filename.empty() ? "unknown" : part.filename, "Not a .3mf file");
      continue;
    }
    if (part.size < 4 || std::memcmp(part.data, "PK\x03\x04", 4) != 0) {
      add_error(index, part.filename, kInvalidZipDetail);
      continue;
    }
    int status = 500;
    cJSON *created = bam_archives_create_from_3mf_json(reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                       part.filename.c_str(), has_printer, printer_id,
                                                       prefer_filename, caller.has_user ? caller.user_id : 0,
                                                       &status);
    const cJSON *cid = created != nullptr ? cJSON_GetObjectItemCaseSensitive(created, "id") : nullptr;
    if (status == 200 && cJSON_IsNumber(cid)) {
      cJSON *r = cJSON_CreateObject();
      if (r != nullptr) {
        cJSON_AddNumberToObject(r, "index", index);
        cJSON_AddStringToObject(r, "filename", part.filename.c_str());
        cJSON_AddNumberToObject(r, "id", cid->valuedouble);
        cJSON_AddStringToObject(r, "status", "success");
        cJSON_AddItemToArray(results, r);
      }
      uploaded++;
      ws_archive_event_from_json(true, created, 200);
    } else {
      add_error(index, part.filename, "Failed to process file");
    }
    if (created != nullptr) cJSON_Delete(created);
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    cJSON_Delete(results);
    cJSON_Delete(errors);
    return send_error_json(req, 500, "out of memory");
  }
  cJSON_AddNumberToObject(root, "uploaded", uploaded);
  cJSON_AddNumberToObject(root, "failed", failed);
  cJSON_AddItemToObject(root, "results", results);
  cJSON_AddItemToObject(root, "errors", errors);
  return send_api_result(req, root, 200, false);
}

int hex_digit_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decodes %XX escapes in one path segment (FastAPI path params are decoded).
std::string url_decode_path(const std::string &s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_digit_value(s[i + 1]);
      const int lo = hex_digit_value(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out += static_cast<char>((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    out += s[i];
  }
  return out;
}

bool parse_plate_query(httpd_req_t *req, int64_t *plate_out, bool *has_plate) {
  *plate_out = 0;
  *has_plate = false;
  std::string v;
  if (!query_value(req, "plate", v)) return true;
  if (v.empty() || v.size() > 18) return false;
  size_t i = 0;
  if (v[0] == '-') {
    if (v.size() == 1) return false;
    i = 1;
  }
  for (; i < v.size(); i++) {
    if (v[i] < '0' || v[i] > '9') return false;
  }
  *plate_out = strtoll(v.c_str(), nullptr, 10);
  *has_plate = true;
  return true;
}

cJSON *build_volume_json(bool has, double x, double y, double z) {
  if (!has) return nullptr;
  cJSON *bv = cJSON_CreateObject();
  if (bv == nullptr) return nullptr;
  cJSON_AddNumberToObject(bv, "x", x);
  cJSON_AddNumberToObject(bv, "y", y);
  cJSON_AddNumberToObject(bv, "z", z);
  return bv;
}

cJSON *plates_minimal_json(const char *id_key, int64_t id, const std::string &filename,
                           const bamthreemf::PlatesResult *pr) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, id_key, static_cast<double>(id));
  cJSON_AddStringToObject(o, "filename", filename.c_str());
  cJSON_AddItemToObject(o, "plates", cJSON_CreateArray());
  cJSON_AddBoolToObject(o, "is_multi_plate", false);
  cJSON *bv = pr != nullptr ? build_volume_json(pr->has_build_volume, pr->build_volume_x, pr->build_volume_y,
                                                pr->build_volume_z)
                            : nullptr;
  if (bv != nullptr) cJSON_AddItemToObject(o, "build_volume", bv);
  else cJSON_AddNullToObject(o, "build_volume");
  return o;
}

cJSON *mixed_filament_to_json(const bamthreemf::MixedFilament &m) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "slot_id", m.slot_id);
  cJSON_AddStringToObject(o, "type", m.type.c_str());
  cJSON_AddStringToObject(o, "color", m.color.c_str());
  cJSON *comps = cJSON_CreateArray();
  for (int c : m.components) cJSON_AddItemToArray(comps, cJSON_CreateNumber(c));
  cJSON_AddItemToObject(o, "components", comps);
  cJSON *ratios = cJSON_CreateArray();
  for (double r : m.ratios) cJSON_AddItemToArray(ratios, cJSON_CreateNumber(r));
  cJSON_AddItemToObject(o, "ratios", ratios);
  if (m.has_gradient) {
    cJSON *g = cJSON_CreateObject();
    cJSON_AddNumberToObject(g, "start", m.gradient_start);
    cJSON_AddNumberToObject(g, "end", m.gradient_end);
    cJSON_AddItemToObject(o, "gradient", g);
  } else {
    cJSON_AddNullToObject(o, "gradient");
  }
  return o;
}

cJSON *mixed_filaments_array_json(const std::vector<bamthreemf::MixedFilament> &items) {
  cJSON *arr = cJSON_CreateArray();
  for (const auto &m : items) {
    cJSON *o = mixed_filament_to_json(m);
    if (o != nullptr) cJSON_AddItemToArray(arr, o);
  }
  return arr;
}

cJSON *filament_req_to_json(const bamthreemf::FilamentReq &f) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "slot_id", f.slot_id);
  cJSON_AddStringToObject(o, "type", f.type.c_str());
  cJSON_AddStringToObject(o, "color", f.color.c_str());
  cJSON_AddNumberToObject(o, "used_grams", f.used_grams);
  cJSON_AddNumberToObject(o, "used_meters", f.used_meters);
  if (f.has_tray_info_idx) cJSON_AddStringToObject(o, "tray_info_idx", f.tray_info_idx.c_str());
  cJSON_AddBoolToObject(o, "used_in_plate", f.used_in_plate);
  return o;
}

cJSON *filament_requirements_to_json(const bamthreemf::FilamentRequirementsResult &r, const char *id_key,
                                     int64_t id, const std::string &filename, int64_t plate_id, bool has_plate) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, id_key, static_cast<double>(id));
  cJSON_AddStringToObject(o, "filename", filename.c_str());
  if (has_plate) cJSON_AddNumberToObject(o, "plate_id", static_cast<double>(plate_id));
  else cJSON_AddNullToObject(o, "plate_id");
  cJSON *filaments = cJSON_CreateArray();
  for (const auto &f : r.filaments) {
    cJSON *fo = filament_req_to_json(f);
    if (fo != nullptr) cJSON_AddItemToArray(filaments, fo);
  }
  cJSON_AddItemToObject(o, "filaments", filaments);
  cJSON_AddItemToObject(o, "mixed_filaments", mixed_filaments_array_json(r.mixed_filaments));
  cJSON_AddBoolToObject(o, "variable_layer_height", r.variable_layer_height);
  return o;
}

cJSON *plates_result_to_json(const bamthreemf::PlatesResult &pr, const char *id_key, int64_t id,
                             const std::string &filename, const std::string &thumb_prefix, bool archive_style) {
  if (pr.early_minimal) return plates_minimal_json(id_key, id, filename, &pr);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, id_key, static_cast<double>(id));
  cJSON_AddStringToObject(o, "filename", filename.c_str());
  cJSON *plates = cJSON_CreateArray();
  for (const auto &p : pr.plates) {
    cJSON *po = cJSON_CreateObject();
    cJSON_AddNumberToObject(po, "index", p.index);
    if (p.has_name) cJSON_AddStringToObject(po, "name", p.name.c_str());
    else cJSON_AddNullToObject(po, "name");
    cJSON *objects = cJSON_CreateArray();
    for (const auto &obj : p.objects) cJSON_AddItemToArray(objects, cJSON_CreateString(obj.c_str()));
    cJSON_AddItemToObject(po, "objects", objects);
    cJSON_AddNumberToObject(po, "object_count", static_cast<double>(p.objects.size()));
    cJSON_AddBoolToObject(po, "has_thumbnail", p.has_thumbnail);
    if (p.has_thumbnail) {
      const std::string url = thumb_prefix + "/plate-thumbnail/" + std::to_string(p.index);
      cJSON_AddStringToObject(po, "thumbnail_url", url.c_str());
    } else {
      cJSON_AddNullToObject(po, "thumbnail_url");
    }
    if (p.has_time) cJSON_AddNumberToObject(po, "print_time_seconds", static_cast<double>(p.print_time_seconds));
    else cJSON_AddNullToObject(po, "print_time_seconds");
    if (p.has_weight) cJSON_AddNumberToObject(po, "filament_used_grams", p.filament_used_grams);
    else cJSON_AddNullToObject(po, "filament_used_grams");
    cJSON *filaments = cJSON_CreateArray();
    for (const auto &pf : p.filaments) {
      cJSON *fo = cJSON_CreateObject();
      cJSON_AddNumberToObject(fo, "slot_id", pf.slot_id);
      cJSON_AddStringToObject(fo, "type", pf.type.c_str());
      cJSON_AddStringToObject(fo, "color", pf.color.c_str());
      cJSON_AddStringToObject(fo, "tray_info_idx", pf.tray_info_idx.c_str());
      cJSON_AddNumberToObject(fo, "used_grams", pf.used_grams);
      cJSON_AddNumberToObject(fo, "used_meters", pf.used_meters);
      cJSON_AddItemToArray(filaments, fo);
    }
    cJSON_AddItemToObject(po, "filaments", filaments);
    cJSON_AddItemToObject(po, "mixed_filaments", mixed_filaments_array_json(p.mixed_filaments));
    if (archive_style) {
      if (p.has_bed_type) cJSON_AddStringToObject(po, "bed_type", p.bed_type.c_str());
      else cJSON_AddNullToObject(po, "bed_type");
    }
    cJSON_AddItemToArray(plates, po);
  }
  cJSON_AddItemToObject(o, "plates", plates);
  cJSON_AddBoolToObject(o, "is_multi_plate", pr.plates.size() > 1);
  cJSON_AddBoolToObject(o, "has_mixed_filaments", pr.has_mixed_filaments);
  if (archive_style) cJSON_AddBoolToObject(o, "has_gcode", pr.has_gcode);
  if (pr.has_embedded_printer) cJSON_AddStringToObject(o, "embedded_printer", pr.embedded_printer.c_str());
  else cJSON_AddNullToObject(o, "embedded_printer");
  if (pr.has_embedded_process) cJSON_AddStringToObject(o, "embedded_process", pr.embedded_process.c_str());
  else cJSON_AddNullToObject(o, "embedded_process");
  cJSON *overrides = cJSON_CreateArray();
  for (const auto &d : pr.design_overrides) {
    cJSON *do_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(do_obj, "key", d.key.c_str());
    cJSON *val = cJSON_Parse(d.value_json.c_str());
    if (val != nullptr) cJSON_AddItemToObject(do_obj, "value", val);
    else cJSON_AddNullToObject(do_obj, "value");
    cJSON_AddBoolToObject(do_obj, "printer_coupled", d.printer_coupled);
    cJSON_AddBoolToObject(do_obj, "preset_defining", d.preset_defining);
    cJSON_AddItemToArray(overrides, do_obj);
  }
  cJSON_AddItemToObject(o, "design_overrides", overrides);
  cJSON *fil_overrides = cJSON_CreateArray();
  for (const auto &slot : pr.design_filament_setting_overrides) {
    cJSON *slot_obj = cJSON_CreateObject();
    for (const auto &kv : slot) cJSON_AddStringToObject(slot_obj, kv.first.c_str(), kv.second.c_str());
    cJSON_AddItemToArray(fil_overrides, slot_obj);
  }
  cJSON_AddItemToObject(o, "design_filament_setting_overrides", fil_overrides);
  cJSON *bv = build_volume_json(pr.has_build_volume, pr.build_volume_x, pr.build_volume_y, pr.build_volume_z);
  if (bv != nullptr) cJSON_AddItemToObject(o, "build_volume", bv);
  else cJSON_AddNullToObject(o, "build_volume");
  return o;
}

bool confirm_unattended_fetch(httpd_req_t *req) {
  static const char *const agents[] = {
      "bot", "crawler", "spider", "facebookexternalhit", "whatsapp", "skypeuripreview",
      "bingpreview", "safelinks", "urldefense", "proofpoint", "mimecast", "barracuda", "forcepoint"};
  const std::string ua = bamauth::to_lower_ascii(get_header(req, "User-Agent"));
  for (const char *agent : agents) {
    if (ua.find(agent) != std::string::npos) return true;
  }
  struct HeaderRule {
    const char *name;
    const char *marker1;
    const char *marker2;
  };
  static const HeaderRule rules[] = {
      {"Purpose", "prefetch", "preview"},
      {"X-Purpose", "prefetch", "preview"},
      {"X-Moz", "prefetch", nullptr},
      {"Sec-Purpose", "prefetch", nullptr},
  };
  for (const auto &rule : rules) {
    const std::string value = bamauth::to_lower_ascii(get_header(req, rule.name));
    if (value.empty()) continue;
    if (value.find(rule.marker1) != std::string::npos) return true;
    if (rule.marker2 != nullptr && value.find(rule.marker2) != std::string::npos) return true;
  }
  return false;
}

esp_err_t send_confirm_result(httpd_req_t *req, const BamConfirmResponse &result) {
  if (result.html) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, result.body.data(), result.body.size());
  }
  return send_error_json(req, result.status, result.body.c_str());
}

esp_err_t archives_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/archives");
  int64_t id = 0;
  int64_t run_id = 0;
  if (segs.size() == 3 && segs[0] == "confirm") {
    std::string tap_value;
    const bool tap = query_value(req, "tap", tap_value) && tap_value == "1";
    const BamConfirmResponse result =
        bam_archives_confirm_handle(segs[1], segs[2], false, tap, confirm_unattended_fetch(req));
    return send_confirm_result(req, result);
  }
  if (segs.size() == 5 && parse_positive_id(segs[0], &id) && segs[1] == "media" && segs[2] == "dl") {
    auto send_download_error = [&req](int code, const char *message) -> esp_err_t {
      httpd_resp_set_status(req, code == 403 ? "403 Forbidden" : "404 Not Found");
      httpd_resp_set_type(req, "text/plain; charset=utf-8");
      const std::string disp = content_disposition_header("attachment", "download-failed.txt");
      httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
      const std::string body = std::string(message) + "\n";
      return httpd_resp_send(req, body.data(), body.size());
    };
    if (!bam_auth_verify_slicer_token(segs[3].c_str(), "archive-timelapse", id, true)) {
      return send_download_error(403, "This download link has already been used or has expired.");
    }
    std::string stored_name;
    int avail_st = 404;
    if (!bam_archives_timelapse_available(id, &stored_name, nullptr, nullptr, &avail_st)) {
      if (avail_st == 410) return send_download_error(404, "The attached timelapse is no longer on disk.");
      return send_download_error(404, "This print has no attached timelapse.");
    }
    std::string bytes, content_type, download_name;
    int get_st = 404;
    if (!bam_archives_get_timelapse(id, &bytes, &content_type, &download_name, nullptr, nullptr, &get_st)) {
      if (get_st == 410) return send_download_error(404, "The attached timelapse is no longer on disk.");
      return send_download_error(404, "This print has no attached timelapse.");
    }
    std::string requested = url_decode_path(segs[4]);
    const size_t slash = requested.find_last_of("/\\");
    if (slash != std::string::npos) requested = requested.substr(slash + 1);
    std::string safe;
    for (unsigned char c : requested) {
      if (c < 0x20 || c == 0x7F) safe += '_';
      else safe += static_cast<char>(c);
    }
    while (!safe.empty() && (safe.front() == ' ' || safe.front() == '.')) safe.erase(safe.begin());
    while (!safe.empty() && (safe.back() == ' ' || safe.back() == '.')) safe.pop_back();
    if (safe.size() > 200) safe.resize(200);
    if (safe.empty()) safe = stored_name.empty() ? "timelapse.mp4" : stored_name;
    const std::string disp = content_disposition_header("attachment", safe);
    httpd_resp_set_type(req, content_type.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 1 && segs[0] == "tags") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
    int status = 500;
    cJSON *resp = bam_archives_tags_list_json(owner, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && segs[0] == "purge" && segs[1] == "preview") {
    static const char *const perms[] = {"archives:purge"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    std::string v;
    int64_t days = 0;
    if (!query_value(req, "older_than_days", v) || !parse_positive_id(v, &days) || days > 3650) {
      return send_error_json(req, 422, "Invalid request");
    }
    bool purge_stats = false;
    if (query_value(req, "purge_stats", v) && !parse_bool_query_value(v, &purge_stats)) {
      return send_error_json(req, 422, "Invalid request");
    }
    int status = 500;
    cJSON *resp = bam_archives_purge_preview_json(static_cast<int>(days), purge_stats, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && segs[0] == "purge" && segs[1] == "settings") {
    static const char *const perms[] = {"archives:purge"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_purge_settings_get_json(&status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 4 && parse_positive_id(segs[0], &id) && segs[1] == "dl") {
    if (!bam_auth_verify_slicer_token(segs[2].c_str(), "archive", id, false)) {
      return send_error_json(req, 403, "Invalid or expired download token");
    }
    int st = 500;
    cJSON *row = bam_archives_get_json(id, &st);
    if (st != 200) {
      cJSON_Delete(row);
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Archive not found");
    }
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(row, "filename");
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "archive.3mf";
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    std::string safe_name;
    for (unsigned char c : fname) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, "application/vnd.ms-package.3dmanufacturing-3dmodel+xml");
    char disp[400];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "gcode") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    int64_t plate = 0;
    bool has_plate = false;
    if (!parse_plate_query(req, &plate, &has_plate)) return send_error_json(req, 422, "Invalid request");
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    if (has_plate && plate < 1) return send_error_json(req, 400, "Plate index must be >= 1");
    const int plate_arg = !has_plate ? 0 : (plate <= 100000000 ? static_cast<int>(plate) : -1);
    if (plate_arg < 0) {
      const std::string detail = "Plate " + std::to_string(plate) + " not found in this archive";
      return send_error_json(req, 404, detail.c_str());
    }
    std::vector<uint8_t> gcode;
    const bamthreemf::GcodeResult res = bamthreemf::extract_gcode(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), plate_arg, true, &gcode);
    if (res == bamthreemf::GcodeResult::kZipError) return send_error_json(req, 400, "Invalid 3MF file");
    if (res == bamthreemf::GcodeResult::kNoGcode) {
      return send_error_json(req, 404,
                             "No G-code found. This file hasn't been sliced yet - G-code is only available after "
                             "slicing in Bambu Studio.");
    }
    if (res == bamthreemf::GcodeResult::kPlateNotFound) {
      const std::string detail = "Plate " + std::to_string(plate) + " not found in this archive";
      return send_error_json(req, 404, detail.c_str());
    }
    if (res == bamthreemf::GcodeResult::kTooLarge) return send_error_json(req, 413, "G-code too large");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, gcode.empty() ? nullptr : reinterpret_cast<const char *>(gcode.data()), gcode.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "plates") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(row, "filename");
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "";
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Archive file not found");
    }
    const bamthreemf::PlatesResult pr =
        bamthreemf::extract_plates(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
    cJSON *resp = plates_result_to_json(pr, "archive_id", id, fname, "/api/v1/archives/" + std::to_string(id), true);
    return send_api_result(req, resp, 200, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "filament-requirements") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    int64_t req_plate = 0;
    bool has_req_plate = false;
    bool full_slots = false;
    std::string v;
    if (query_value(req, "plate_id", v)) {
      if (!parse_signed_int_str(v, &req_plate)) return send_error_json(req, 422, "Invalid request");
      has_req_plate = true;
    }
    if (query_value(req, "full_slots", v) && !parse_bool_query_value(v, &full_slots)) {
      return send_error_json(req, 422, "Invalid request");
    }
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(row, "filename");
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "";
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Archive file not found");
    }
    int plate_arg = static_cast<int>(req_plate);
    if (req_plate > 2147483647LL) plate_arg = 2147483647;
    else if (req_plate < -2147483648LL) plate_arg = -2147483647 - 1;
    const bamthreemf::FilamentRequirementsResult fr = bamthreemf::extract_filament_requirements(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), plate_arg, has_req_plate, full_slots);
    cJSON *resp = filament_requirements_to_json(fr, "archive_id", id, fname, req_plate, has_req_plate);
    return send_api_result(req, resp, 200, false);
  }
  if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "plate-thumbnail") {
    int64_t plate_index = 0;
    if (!parse_signed_int_str(segs[2], &plate_index)) return send_error_json(req, 404, "Not Found");
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Archive file not found");
    }
    std::vector<uint8_t> thumb;
    if (!bamthreemf::extract_plate_thumbnail(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
                                             plate_index, &thumb)) {
      const std::string detail = "Thumbnail for plate " + std::to_string(plate_index) + " not found";
      return send_error_json(req, 404, detail.c_str());
    }
    httpd_resp_set_type(req, "image/png");
    return httpd_resp_send(req, thumb.empty() ? nullptr : reinterpret_cast<const char *>(thumb.data()), thumb.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "f3d") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename;
    int rst = 0;
    if (!bam_archives_read_f3d_file(id, &bytes, &filename, &rst)) {
      if (rst == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (rst == 410) return send_error_json(req, 404, "F3D file not found on disk");
      return send_error_json(req, 404, "No F3D file attached to this archive");
    }
    std::string safe_name;
    for (unsigned char c : filename) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, "application/octet-stream");
    char disp[400];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 4 && parse_positive_id(segs[0], &id) && segs[1] == "source-dl") {
    if (!bam_auth_verify_slicer_token(segs[2].c_str(), "source", id, false)) {
      return send_error_json(req, 403, "Invalid or expired download token");
    }
    int st = 500;
    cJSON *row = bam_archives_get_json(id, &st);
    if (st != 200) {
      cJSON_Delete(row);
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Archive not found");
    }
    cJSON_Delete(row);
    std::string bytes, stored_name;
    int rst = 0;
    if (!bam_archives_read_source_file(id, &bytes, &stored_name, &rst)) {
      if (rst == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (rst == 410) return send_error_json(req, 404, "Source 3MF file not found on disk");
      return send_error_json(req, 404, "No source 3MF attached to this archive");
    }
    std::string disp_name = url_decode_path(segs[3]);
    if (disp_name.size() < 4 || disp_name.compare(disp_name.size() - 4, 4, ".3mf") != 0) disp_name += ".3mf";
    std::string safe_name;
    for (unsigned char c : disp_name) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, "application/vnd.ms-package.3dmanufacturing-3dmodel+xml");
    char disp[400];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if ((segs.size() == 2 || segs.size() == 3) && parse_positive_id(segs[0], &id) && segs[1] == "source") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename;
    int st = 503;
    if (!bam_archives_read_source_file(id, &bytes, &filename, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (st == 410) return send_error_json(req, 404, "Source 3MF file not found on disk");
      return send_error_json(req, 404, "No source 3MF attached to this archive");
    }
    std::string disp_name = filename;
    if (segs.size() == 3) {
      disp_name = url_decode_path(segs[2]);
      if (disp_name.size() < 4 || disp_name.compare(disp_name.size() - 4, 4, ".3mf") != 0) disp_name += ".3mf";
    }
    std::string safe_name;
    for (unsigned char c : disp_name) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, "application/vnd.ms-package.3dmanufacturing-3dmodel+xml");
    char disp[400];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 1 && (segs[0] == "merge-count" || segs[0] == "merge-preview")) {
    static const char *const perms[] = {"archives:update_all", "archives:delete_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 2, true, false, &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = segs[0] == "merge-count" ? bam_archives_merge_count_json(&caller, &status)
                                           : bam_archives_merge_preview_json(&caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "compare") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    std::string raw_ids;
    if (!query_value(req, "archive_ids", raw_ids)) return send_error_json(req, 422, "Invalid request");
    const std::string decoded = url_decode_path(raw_ids);
    std::vector<int64_t> ids;
    bool format_ok = true;
    size_t pos = 0;
    while (pos <= decoded.size()) {
      const size_t comma = decoded.find(',', pos);
      const std::string part = bamauth::trim_copy(
          decoded.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
      std::string numeric = part;
      if (!numeric.empty() && numeric[0] == '+') numeric.erase(0, 1);
      int64_t id = 0;
      if (!parse_signed_int_str(numeric, &id)) {
        format_ok = false;
        break;
      }
      ids.push_back(id);
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
    if (!format_ok) return send_error_json(req, 400, "Invalid archive IDs format");
    if (ids.size() < 2) return send_error_json(req, 400, "At least 2 archives required for comparison");
    if (ids.size() > 5) return send_error_json(req, 400, "Maximum 5 archives can be compared at once");
    const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
    int status = 500;
    cJSON *resp = bam_archives_compare_json(ids.data(), ids.size(), owner, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "export") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    auto query_decoded = [&req](const char *name, bool *present) -> std::string {
      std::string raw;
      if (!query_value(req, name, raw)) {
        *present = false;
        return "";
      }
      *present = true;
      return url_decode_path(raw);
    };
    auto query_int = [&](const char *name, bool *present, int64_t *out) -> bool {
      std::string v;
      if (!query_value(req, name, v)) {
        *present = false;
        return true;
      }
      *present = true;
      v = bamauth::trim_copy(v);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      return parse_signed_int_str(v, out);
    };
    bool has_format = false, has_fields = false, has_printer = false, has_project = false, has_status = false;
    bool has_from = false, has_to = false, has_tz = false, has_search = false;
    const std::string fmt = query_decoded("format", &has_format);
    const std::string fields = query_decoded("fields", &has_fields);
    int64_t printer_id = 0, project_id = 0;
    if (!query_int("printer_id", &has_printer, &printer_id) ||
        !query_int("project_id", &has_project, &project_id)) {
      return send_error_json(req, 422, "Invalid request");
    }
    const std::string status = query_decoded("status", &has_status);
    const std::string date_from = query_decoded("date_from", &has_from);
    const std::string date_to = query_decoded("date_to", &has_to);
    const std::string tz = query_decoded("tz", &has_tz);
    if (has_tz && tz.size() > 64) return send_error_json(req, 422, "Invalid request");
    const std::string search = query_decoded("search", &has_search);
    const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
    std::string csv, filename;
    int status_code = 500;
    cJSON *err = bam_archives_export_csv_json(has_format ? fmt.c_str() : "csv",
                                              has_fields ? fields.c_str() : nullptr, has_printer, printer_id,
                                              has_project, project_id, has_status ? status.c_str() : nullptr,
                                              has_from ? date_from.c_str() : nullptr,
                                              has_to ? date_to.c_str() : nullptr,
                                              has_search ? search.c_str() : nullptr, owner, &access.caller, &csv,
                                              &filename, &status_code);
    if (status_code != 200) return send_api_result(req, err, status_code, false);
    const std::string disp = content_disposition_header("attachment", filename);
    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
    return httpd_resp_send(req, csv.data(), csv.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "plate-preview") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    std::vector<uint8_t> image;
    const bamthreemf::PlatePreviewResult pr =
        bamthreemf::extract_plate_preview(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), &image);
    if (pr == bamthreemf::PlatePreviewResult::kInvalidZip) return send_error_json(req, 400, "Invalid 3MF file");
    if (pr == bamthreemf::PlatePreviewResult::kNotFound) {
      return send_error_json(req, 404, "No plate preview found in 3MF file");
    }
    httpd_resp_set_type(req, "image/png");
    return httpd_resp_send(req, reinterpret_cast<const char *>(image.data()), image.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "timelapse") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, content_type, download_name;
    int64_t mtime = 0;
    int status = 404;
    if (!bam_archives_get_timelapse(id, &bytes, &content_type, &download_name, &mtime, &access.caller, &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (status == 410) return send_error_json(req, 404, "Timelapse file not found");
      return send_error_json(req, 404, "Timelapse not found");
    }
    const std::string disp = content_disposition_header("attachment", download_name);
    char etag[48];
    snprintf(etag, sizeof(etag), "\"%lld\"", static_cast<long long>(mtime));
    httpd_resp_set_type(req, content_type.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, must-revalidate");
    httpd_resp_set_hdr(req, "ETag", etag);
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "photos") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    const std::string photo_name = url_decode_path(segs[2]);
    std::string bytes, content_type;
    int status = 404;
    if (!bam_archives_get_photo(id, photo_name, &access.caller, &bytes, &content_type, &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Photo not found");
    }
    httpd_resp_set_type(req, content_type.c_str());
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 1 && segs[0] == "last-per-printer") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
    int status = 500;
    cJSON *resp = bam_archives_last_per_printer_json(owner, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 4 && parse_positive_id(segs[0], &id) && segs[1] == "runs" &&
      parse_positive_id(segs[2], &run_id) && segs[3] == "timelapse") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, content_type, download_name;
    int64_t mtime = 0;
    int status = 404;
    if (!bam_archives_run_timelapse(id, run_id, &bytes, &content_type, &download_name, &mtime, &access.caller,
                                    &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (status == 411) return send_error_json(req, 404, "Timelapse not found");
      if (status == 410) return send_error_json(req, 404, "Timelapse file not found");
      return send_error_json(req, 404, "Run not found");
    }
    const std::string disp = content_disposition_header("attachment", download_name);
    char etag[48];
    snprintf(etag, sizeof(etag), "\"%lld\"", static_cast<long long>(mtime));
    httpd_resp_set_type(req, content_type.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, must-revalidate");
    httpd_resp_set_hdr(req, "ETag", etag);
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 1 && segs[0] == "stats") {
    static const char *const perms[] = {"stats:read"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    std::string tz_raw;
    if (query_value(req, "tz", tz_raw) && url_decode_path(tz_raw).size() > 64) {
      return send_error_json(req, 422, "Invalid request");
    }
    bool has_cb = false;
    int64_t created_by_id = 0;
    std::string cb_raw;
    if (query_value(req, "created_by_id", cb_raw)) {
      has_cb = true;
      std::string v = bamauth::trim_copy(cb_raw);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      if (!parse_signed_int_str(v, &created_by_id)) return send_error_json(req, 422, "Invalid request");
    }
    if (has_cb) {
      const char *fperms[] = {"stats:filter_by_user"};
      bam_auth_caller_t filter_caller = {};
      int st = 0;
      bool www = false;
      char detail[128] = "";
      const std::string authz = get_header(req, "Authorization");
      const std::string api_key = get_header(req, "X-API-Key");
      if (!bam_auth_authorize(authz.c_str(), api_key.c_str(), fperms, 1, false, false, &filter_caller, &st, &www,
                              detail, sizeof(detail))) {
        if (st == 403) return send_error_json(req, 403, "Permission stats:filter_by_user required");
        return send_auth_failure(req, st, detail[0] != '\0' ? detail : "Forbidden", www);
      }
    }
    std::string df_raw, dt_raw;
    const bool has_df = query_value(req, "date_from", df_raw);
    const bool has_dt = query_value(req, "date_to", dt_raw);
    const std::string date_from = has_df ? url_decode_path(df_raw) : "";
    const std::string date_to = has_dt ? url_decode_path(dt_raw) : "";
    int status = 500;
    cJSON *resp = bam_archives_stats_json(has_df, date_from.c_str(), has_dt, date_to.c_str(), has_cb, created_by_id,
                                          &caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && segs[0] == "stats" && segs[1] == "export") {
    static const char *const perms[] = {"stats:read"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    auto query_int = [&req](const char *name, bool *present, int64_t *out) -> bool {
      std::string v;
      if (!query_value(req, name, v)) {
        *present = false;
        return true;
      }
      *present = true;
      v = bamauth::trim_copy(v);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      return parse_signed_int_str(v, out);
    };
    bool has_days = false, has_printer = false, has_project = false, has_cb = false;
    int64_t days = 30, printer_id = 0, project_id = 0, created_by_id = 0;
    if (!query_int("days", &has_days, &days) || !query_int("printer_id", &has_printer, &printer_id) ||
        !query_int("project_id", &has_project, &project_id) || !query_int("created_by_id", &has_cb, &created_by_id)) {
      return send_error_json(req, 422, "Invalid request");
    }
    if (has_cb) {
      const char *fperms[] = {"stats:filter_by_user"};
      bam_auth_caller_t filter_caller = {};
      int st = 0;
      bool www = false;
      char detail[128] = "";
      const std::string authz = get_header(req, "Authorization");
      const std::string api_key = get_header(req, "X-API-Key");
      if (!bam_auth_authorize(authz.c_str(), api_key.c_str(), fperms, 1, false, false, &filter_caller, &st, &www,
                              detail, sizeof(detail))) {
        if (st == 403) return send_error_json(req, 403, "Permission stats:filter_by_user required");
        return send_auth_failure(req, st, detail[0] != '\0' ? detail : "Forbidden", www);
      }
    }
    std::string fmt_raw;
    const bool has_fmt = query_value(req, "format", fmt_raw);
    const std::string fmt = has_fmt ? url_decode_path(fmt_raw) : "csv";
    (void)has_days;
    std::string csv, filename;
    int status = 500;
    cJSON *err = bam_archives_stats_export_csv_json(fmt.c_str(), days, has_printer, printer_id, has_project,
                                                    project_id, has_cb, created_by_id, &caller, &csv, &filename,
                                                    &status);
    if (status != 200) return send_api_result(req, err, status, false);
    const std::string disp = content_disposition_header("attachment", filename);
    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
    return httpd_resp_send(req, csv.data(), csv.size());
  }
  if (segs.size() == 2 && segs[0] == "analysis" && segs[1] == "failures") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    std::string tz_raw;
    if (query_value(req, "tz", tz_raw) && url_decode_path(tz_raw).size() > 64) {
      return send_error_json(req, 422, "Invalid request");
    }
    auto query_int = [&req](const char *name, bool *present, int64_t *out) -> bool {
      std::string v;
      if (!query_value(req, name, v)) {
        *present = false;
        return true;
      }
      *present = true;
      v = bamauth::trim_copy(v);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      return parse_signed_int_str(v, out);
    };
    bool has_days = false, has_printer = false, has_project = false, has_cb = false;
    int64_t days = 0, printer_id = 0, project_id = 0, created_by_id = 0;
    if (!query_int("days", &has_days, &days) || !query_int("printer_id", &has_printer, &printer_id) ||
        !query_int("project_id", &has_project, &project_id) || !query_int("created_by_id", &has_cb, &created_by_id)) {
      return send_error_json(req, 422, "Invalid request");
    }
    if (has_cb) {
      const char *perms[] = {"stats:filter_by_user"};
      bam_auth_caller_t caller = {};
      int st = 0;
      bool www = false;
      char detail[128] = "";
      const std::string authz = get_header(req, "Authorization");
      const std::string api_key = get_header(req, "X-API-Key");
      if (!bam_auth_authorize(authz.c_str(), api_key.c_str(), perms, 1, false, false, &caller, &st, &www, detail,
                              sizeof(detail))) {
        if (st == 403) return send_error_json(req, 403, "Permission stats:filter_by_user required");
        return send_auth_failure(req, st, detail[0] != '\0' ? detail : "Forbidden", www);
      }
    }
    if (!access.read_all) {
      has_cb = true;
      created_by_id = access.user_id > 0 ? access.user_id : -1;
    }
    std::string df_raw, dt_raw;
    const bool has_df = query_value(req, "date_from", df_raw);
    const bool has_dt = query_value(req, "date_to", dt_raw);
    const std::string date_from = has_df ? url_decode_path(df_raw) : "";
    const std::string date_to = has_dt ? url_decode_path(dt_raw) : "";
    int status = 500;
    cJSON *resp = bam_archives_failure_analysis_json(has_days, days, has_df ? date_from.c_str() : nullptr,
                                                     has_dt ? date_to.c_str() : nullptr, has_printer, printer_id,
                                                     has_project, project_id, has_cb, created_by_id, &access.caller,
                                                     &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "slim") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    std::string tz_raw;
    if (query_value(req, "tz", tz_raw) && url_decode_path(tz_raw).size() > 64) {
      return send_error_json(req, 422, "Invalid request");
    }
    auto query_decoded = [&req](const char *name, bool *present) -> std::string {
      std::string raw;
      if (!query_value(req, name, raw)) {
        *present = false;
        return "";
      }
      *present = true;
      return url_decode_path(raw);
    };
    auto query_int = [&req](const char *name, bool *present, int64_t *out) -> bool {
      std::string v;
      if (!query_value(req, name, v)) {
        *present = false;
        return true;
      }
      *present = true;
      v = bamauth::trim_copy(v);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      return parse_signed_int_str(v, out);
    };
    bool has_query_user = false, has_limit = false, has_offset = false, has_from = false, has_to = false;
    int64_t query_user = 0, limit64 = 10000, offset64 = 0;
    if (!query_int("created_by_id", &has_query_user, &query_user) ||
        !query_int("limit", &has_limit, &limit64) || !query_int("offset", &has_offset, &offset64)) {
      return send_error_json(req, 422, "Invalid request");
    }
    if (limit64 > 50000) return send_error_json(req, 422, "Invalid request");
    if (has_query_user) {
      const char *perms[] = {"stats:filter_by_user"};
      bam_auth_caller_t caller = {};
      int st = 0;
      bool www = false;
      char detail[128] = "";
      const std::string authz = get_header(req, "Authorization");
      const std::string api_key = get_header(req, "X-API-Key");
      if (!bam_auth_authorize(authz.c_str(), api_key.c_str(), perms, 1, false, false, &caller, &st, &www, detail,
                              sizeof(detail))) {
        if (st == 403) return send_error_json(req, 403, "Permission stats:filter_by_user required");
        return send_auth_failure(req, st, detail[0] != '\0' ? detail : "Forbidden", www);
      }
    }
    bool has_cb = false;
    int64_t cb_id = 0;
    if (!access.read_all) {
      has_cb = true;
      cb_id = access.user_id > 0 ? access.user_id : -1;
    } else if (has_query_user) {
      has_cb = true;
      cb_id = query_user;
    }
    const std::string date_from = query_decoded("date_from", &has_from);
    const std::string date_to = query_decoded("date_to", &has_to);
    const int limit = limit64 < 0 ? -1 : (limit64 > 2147483647 ? 2147483647 : static_cast<int>(limit64));
    const int offset = offset64 < 0 ? 0 : (offset64 > 2147483647 ? 2147483647 : static_cast<int>(offset64));
    int status = 500;
    cJSON *resp = bam_archives_slim_json(has_from ? date_from.c_str() : nullptr,
                                        has_to ? date_to.c_str() : nullptr, has_cb, cb_id, limit, offset,
                                        &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "prints") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    std::string raw_from, raw_to;
    if (!query_value(req, "date_from", raw_from) || !query_value(req, "date_to", raw_to)) {
      return send_error_json(req, 422, "Invalid request");
    }
    const std::string date_from = url_decode_path(raw_from);
    const std::string date_to = url_decode_path(raw_to);
    bool has_printer = false;
    int64_t printer_id = 0;
    int64_t limit64 = 500, offset64 = 0;
    auto parse_int_param = [&req](const char *name, bool *present, int64_t *out) -> bool {
      std::string v;
      if (!query_value(req, name, v)) {
        *present = false;
        return true;
      }
      *present = true;
      v = bamauth::trim_copy(v);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      return parse_signed_int_str(v, out);
    };
    bool has_limit = false, has_offset = false;
    if (!parse_int_param("printer_id", &has_printer, &printer_id) ||
        !parse_int_param("limit", &has_limit, &limit64) || !parse_int_param("offset", &has_offset, &offset64)) {
      return send_error_json(req, 422, "Invalid request");
    }
    if (limit64 < 1 || limit64 > 1000 || offset64 < 0) return send_error_json(req, 422, "Invalid request");
    const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
    int status = 500;
    cJSON *resp = bam_archives_prints_json(date_from.c_str(), date_to.c_str(), has_printer, printer_id,
                                           static_cast<int>(limit64), static_cast<int>(offset64), owner,
                                           &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "runs") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    int status = 500;
    cJSON *resp = bam_archives_runs_json(id, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "project-page") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    int status = 500;
    cJSON *resp = bam_archives_project_page_json(id, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() >= 2 && parse_positive_id(segs[0], &id) && segs[1] == "project-image") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    const std::string raw_path = request_path(req);
    const std::string prefix = "/api/v1/archives/" + segs[0] + "/project-image/";
    std::string image_path;
    if (raw_path.compare(0, prefix.size(), prefix) == 0) image_path = url_decode_path(raw_path.substr(prefix.size()));
    std::string bytes, content_type;
    int status = 500;
    if (!bam_archives_project_image(id, image_path, &bytes, &content_type, &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (status == 410) return send_error_json(req, 404, "Archive file not found");
      if (status == 404) return send_error_json(req, 404, "Image not found in 3MF file");
      return send_error_json(req, 500, "Failed to read project image");
    }
    httpd_resp_set_type(req, content_type.c_str());
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "qrcode") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    const cJSON *pn = cJSON_GetObjectItemCaseSensitive(row, "print_name");
    const std::string print_name =
        (cJSON_IsString(pn) && pn->valuestring != nullptr) ? std::string(pn->valuestring) : std::string();
    cJSON_Delete(row);
    int size = 200;
    std::string raw_size;
    if (query_value(req, "size", raw_size)) {
      const std::string trimmed = bamauth::trim_copy(raw_size);
      size_t pos = 0;
      bool neg = false;
      if (pos < trimmed.size() && (trimmed[pos] == '+' || trimmed[pos] == '-')) {
        neg = trimmed[pos] == '-';
        pos++;
      }
      bool digits_ok = pos < trimmed.size();
      int64_t parsed = 0;
      for (size_t i = pos; i < trimmed.size(); i++) {
        if (trimmed[i] < '0' || trimmed[i] > '9') {
          digits_ok = false;
          break;
        }
        if (parsed < 100000000) parsed = parsed * 10 + (trimmed[i] - '0');
      }
      if (!digits_ok) return send_error_json(req, 422, "Invalid request");
      if (neg) parsed = -parsed;
      if (parsed <= 0 || parsed > 1024) return send_error_json(req, 500, "Failed to generate QR code");
      size = static_cast<int>(parsed);
    }
    std::string host = get_header(req, "Host");
    if (host.empty()) {
      std::string ip = (s_runtime && s_runtime->eth_ip[0] != '\0') ? std::string(s_runtime->eth_ip) : "127.0.0.1";
      host = ip + ":80";
    }
    const std::string base_url = "http://" + host;
    const std::string archive_url = base_url + "/api/v1/archives/" + std::to_string(id) + "/download";
    std::vector<uint8_t> png;
    if (!bamqr::qr_png(archive_url, 10, 2, size == 200 ? 0 : size, &png)) {
      return send_error_json(req, 500, "Failed to generate QR code");
    }
    const std::string qr_filename =
        "qr_" + (print_name.empty() ? std::to_string(id) : print_name) + ".png";
    const std::string disp = content_disposition_header("inline", qr_filename);
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
    return httpd_resp_send(req, reinterpret_cast<const char *>(png.data()), png.size());
  }
  if (segs.size() == 1 && segs[0] == "search") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    std::string q_raw;
    if (!query_value(req, "q", q_raw)) return send_error_json(req, 422, "Invalid request");
    const std::string q = url_decode_path(q_raw);
    size_t chars = 0;
    for (unsigned char c : q) {
      if ((c & 0xC0) != 0x80) chars++;
    }
    if (chars < 2) return send_error_json(req, 422, "Invalid request");
    auto query_int = [&req](const char *name, bool *present, int64_t *out) -> bool {
      std::string v;
      if (!query_value(req, name, v)) {
        *present = false;
        return true;
      }
      *present = true;
      v = bamauth::trim_copy(v);
      if (!v.empty() && v[0] == '+') v.erase(0, 1);
      return parse_signed_int_str(v, out);
    };
    bool has_printer = false, has_project = false, has_limit = false, has_offset = false;
    int64_t printer_id = 0, project_id = 0, limit64 = 50, offset64 = 0;
    if (!query_int("printer_id", &has_printer, &printer_id) ||
        !query_int("project_id", &has_project, &project_id) ||
        !query_int("limit", &has_limit, &limit64) || !query_int("offset", &has_offset, &offset64)) {
      return send_error_json(req, 422, "Invalid request");
    }
    int limit = limit64 < 0 ? -1 : (limit64 > 2147483647 ? 2147483647 : static_cast<int>(limit64));
    int offset = offset64 < 0 ? 0 : (offset64 > 2147483647 ? 2147483647 : static_cast<int>(offset64));
    std::string status_raw;
    const bool has_status = query_value(req, "status", status_raw);
    const std::string status = has_status ? url_decode_path(status_raw) : std::string();
    const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
    int status_code = 500;
    cJSON *resp = bam_archives_search_json(q.c_str(), has_printer, printer_id, has_project, project_id,
                                           has_status ? status.c_str() : nullptr, owner, limit, offset,
                                           &access.caller, &status_code);
    return send_api_result(req, resp, status_code, false);
  }
  if (segs.size() == 1 && segs[0] == "no-3mf-warning") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_no_3mf_warning_json(access.read_all ? 0 : access.user_id, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "capabilities") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    const bamthreemf::ArchiveCapabilities caps =
        bamthreemf::extract_capabilities(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
    if (!caps.valid_zip) return send_error_json(req, 400, "Invalid 3MF file");
    bool has_model = caps.has_model, has_source = false;
    double bx = 256.0, by = 256.0, bz = 256.0;
    std::vector<std::string> colors;
    std::string src_bytes, src_name;
    int src_st = 0;
    if (bam_archives_read_source_file(id, &src_bytes, &src_name, &src_st)) {
      has_source = true;
      const bamthreemf::ArchiveCapabilities scaps =
          bamthreemf::extract_capabilities(reinterpret_cast<const uint8_t *>(src_bytes.data()), src_bytes.size());
      if (scaps.has_model) has_model = true;
      if (!scaps.filament_colors.empty()) colors = scaps.filament_colors;
      if (scaps.build_volume_x != 256.0 || scaps.build_volume_y != 256.0 || scaps.build_volume_z != 256.0) {
        bx = scaps.build_volume_x; by = scaps.build_volume_y; bz = scaps.build_volume_z;
      }
    }
    if (!has_model && caps.has_model) has_model = true;
    if (bx == 256.0 && by == 256.0 &&
        (caps.build_volume_x != 256.0 || caps.build_volume_y != 256.0 || caps.build_volume_z != 256.0)) {
      bx = caps.build_volume_x; by = caps.build_volume_y; bz = caps.build_volume_z;
    }
    if (colors.empty()) colors = caps.filament_colors;
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "has_model", has_model);
    cJSON_AddBoolToObject(resp, "has_gcode", caps.has_gcode);
    cJSON_AddBoolToObject(resp, "has_source", has_source);
    cJSON *bv = cJSON_CreateObject();
    cJSON_AddNumberToObject(bv, "x", bx);
    cJSON_AddNumberToObject(bv, "y", by);
    cJSON_AddNumberToObject(bv, "z", bz);
    cJSON_AddItemToObject(resp, "build_volume", bv);
    cJSON *colors_arr = cJSON_CreateArray();
    for (const auto &c : colors) cJSON_AddItemToArray(colors_arr, cJSON_CreateString(c.c_str()));
    cJSON_AddItemToObject(resp, "filament_colors", colors_arr);
    return send_api_result(req, resp, 200, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "duplicates") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    int status = 500;
    cJSON *resp = bam_archives_duplicates_json(id, access.read_all ? 0 : access.user_id, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "similar") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    int64_t limit = 10;
    std::string lv;
    if (query_value(req, "limit", lv) && !parse_signed_int_str(lv, &limit)) {
      return send_error_json(req, 422, "Invalid request");
    }
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    int status = 500;
    cJSON *resp = bam_archives_similar_json(id, access.read_all ? 0 : access.user_id, limit, &access.caller,
                                            &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "delete-impact") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    int status = 500;
    cJSON *resp = bam_archives_delete_impact_json(id, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "file") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    int status = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    std::string safe_name;
    for (unsigned char c : filename) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, "application/vnd.ms-package.3dmanufacturing-3dmodel+xml");
    char disp[400];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 1 && parse_positive_id(segs[0], &id)) {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_get_with_alias_scoped_json(id, &access.caller, &status);
    if (status != 200) return send_api_result(req, resp, status, false);
    if (!archive_owned(resp, access)) {
      cJSON_Delete(resp);
      return send_error_json(req, 404, "Archive not found");
    }
    return send_api_result(req, resp, 200, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "download") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    bool inline_disposition = false;
    std::string v;
    if (query_value(req, "inline", v) && !parse_bool_query_value(v, &inline_disposition)) {
      return send_error_json(req, 422, "Invalid request");
    }
    std::string bytes, filename, content_type;
    int status = 500;
    if (!bam_archives_read_file(id, false, &bytes, &filename, &content_type, nullptr, &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    std::string safe_name;
    for (unsigned char c : filename) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, content_type.c_str());
    char disp[400];
    snprintf(disp, sizeof(disp), "%s; filename=\"%s\"", inline_disposition ? "inline" : "attachment", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "thumbnail") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    const cJSON *thumb = cJSON_GetObjectItemCaseSensitive(row, "thumbnail_path");
    const bool has_thumb_path = cJSON_IsString(thumb) && thumb->valuestring != nullptr && thumb->valuestring[0] != '\0';
    cJSON_Delete(row);
    if (!has_thumb_path) return send_error_json(req, 404, "Thumbnail not found");
    std::string bytes, filename, content_type;
    int64_t mtime = 0;
    int status = 500;
    if (!bam_archives_read_file(id, true, &bytes, &filename, &content_type, &mtime, &status)) {
      if (status == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "Thumbnail file not found");
    }
    httpd_resp_set_type(req, content_type.c_str());
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, must-revalidate");
    char etag[48];
    snprintf(etag, sizeof(etag), "\"%lld\"", static_cast<long long>(mtime));
    httpd_resp_set_hdr(req, "ETag", etag);
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  return send_error_json(req, 404, "Not Found");
}

esp_err_t archives_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/archives");
  int64_t id = 0;
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "project-page") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_update_project_page_json(id, doc, &status);
    cJSON_Delete(doc);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
  cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
  if (row == nullptr) return send_err;
  cJSON_Delete(row);
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  if (archive_payload_requires_whole(doc) && !bam_archives_whole_scope_allows(id, &access.caller)) {
    cJSON_Delete(doc);
    return send_error_json(req, 403, kArchiveWholeDetail);
  }
  int status = 500;
  cJSON *resp = bam_archives_update_json(id, doc, &access.caller, &status);
  cJSON_Delete(doc);
  ws_archive_event_from_json(false, resp, status);
  return send_api_result(req, resp, status, false);
}

esp_err_t archives_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/archives");
  if (segs.size() == 2 && segs[0] == "tags") {
    static const char *const perms[] = {"archives:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    const std::string tag = url_decode_path(segs[1]);
    int status = 500;
    cJSON *resp = bam_archives_tags_delete_json(tag.c_str(), &caller, &status);
    return send_api_result(req, resp, status, false);
  }
  int64_t id = 0;
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "timelapse") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:delete_all", "archives:delete_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_delete_timelapse_json(id, &status);
    if (status == 200) ws_archive_updated_by_id(id);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "photos") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:delete_all", "archives:delete_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    const std::string photo_name = url_decode_path(segs[2]);
    int status = 500;
    cJSON *resp = bam_archives_delete_photo_json(id, photo_name, &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "f3d") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:delete_all", "archives:delete_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_delete_f3d_json(id, &status);
    if (status == 200) ws_archive_updated_by_id(id);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "source") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:delete_all", "archives:delete_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_delete_source_json(id, &status);
    if (status == 200) ws_archive_updated_by_id(id);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:delete_all", "archives:delete_own", &access, &send_err)) return send_err;
  bool purge = false;
  std::string v;
  if (query_value(req, "purge_stats", v) && !parse_bool_query_value(v, &purge)) {
    return send_error_json(req, 422, "Invalid request");
  }
  int vis_status = 500;
  cJSON *vis_row = bam_archives_get_scoped_json(id, &access.caller, &vis_status);
  if (vis_status != 200) return send_api_result(req, vis_row, vis_status, false);
  if (!bam_archives_whole_scope_allows(id, &access.caller)) {
    cJSON_Delete(vis_row);
    return send_error_json(req, 403, kArchiveWholeDetail);
  }
  if (!access.read_all && !archive_owned(vis_row, access)) {
    cJSON_Delete(vis_row);
    return send_error_json(req, 403, "You can only delete your own archives");
  }
  cJSON_Delete(vis_row);
  int ws_st = 500;
  cJSON *ws_row = bam_archives_get_json(id, &ws_st);
  int status = 500;
  cJSON *resp = bam_archives_delete_json(id, purge, &status);
  if (status == 200) ws_archive_event_from_json(false, ws_row, ws_st);
  cJSON_Delete(ws_row);
  return send_api_result(req, resp, status, false);
}

esp_err_t archives_post_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/archives");
  if (segs.size() == 3 && segs[0] == "confirm") {
    const BamConfirmResponse result = bam_archives_confirm_handle(segs[1], segs[2], true, false, true);
    return send_confirm_result(req, result);
  }
  int64_t id = 0;
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "print-file") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    // P4 archives always carry their uploaded file (file_path NOT NULL; no
    // no-3MF fallback archive path exists), so attachment is always a conflict.
    return send_error_json(req, 409, "This archive already has its print file");
  }
  if (segs.size() == 1 && segs[0] == "upload") return archives_upload_handler(req);
  if (segs.size() == 1 && segs[0] == "upload-bulk") return archives_upload_bulk_handler(req);
  if (segs.size() == 1 && segs[0] == "recalculate-costs") {
    static const char *const perms[] = {"archives:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_recalculate_costs_json(&caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "merge") {
    static const char *const perms[] = {"archives:update_all", "archives:delete_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 2, true, false, &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_merge_json(doc, &caller, &status);
    cJSON_Delete(doc);
    if (status == 200 && resp != nullptr) {
      const cJSON *merged = cJSON_GetObjectItemCaseSensitive(resp, "merged");
      const cJSON *g = nullptr;
      cJSON_ArrayForEach(g, merged) {
        const cJSON *sid = cJSON_GetObjectItemCaseSensitive(g, "survivor_id");
        if (cJSON_IsNumber(sid)) ws_archive_updated_by_id(static_cast<int64_t>(sid->valuedouble));
      }
    }
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "backfill-hashes") {
    static const char *const perms[] = {"archives:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_backfill_hashes_json(&caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && segs[0] == "search" && segs[1] == "rebuild-index") {
    static const char *const perms[] = {"archives:update_all"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_rebuild_search_index_json(&status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 1 && segs[0] == "purge") {
    static const char *const perms[] = {"archives:purge"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_archives_purge_execute_json(doc, &status);
    cJSON_Delete(doc);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "reprint") {
    static const char *const perms[] = {"queue:create"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    std::string v;
    int64_t printer_id = 0;
    if (!query_value(req, "printer_id", v) || !parse_signed_int_str(v, &printer_id)) {
      return send_error_json(req, 422, "Invalid request");
    }
    return send_error_json(req, 410,
                           "Direct archive reprint has been removed. Create a print queue item with POST /queue/.");
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "media-download-token") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string stored_name;
    int av_st = 404;
    if (!bam_archives_timelapse_available(id, &stored_name, nullptr, &access.caller, &av_st)) {
      if (av_st == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (av_st == 410) return send_error_json(req, 404, "Timelapse file not found");
      return send_error_json(req, 404, "Timelapse not found");
    }
    char token[128] = "";
    if (!bam_auth_create_slicer_token("archive-timelapse", id, token, sizeof(token))) {
      return send_error_json(req, 500, "Could not create token");
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) return send_error_json(req, 500, "out of memory");
    cJSON_AddStringToObject(o, "token", token);
    cJSON_AddStringToObject(o, "filename", stored_name.c_str());
    return send_api_result(req, o, 200, false);
  }
  if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "timelapse" && segs[2] == "upload") {
    static const char *const perms[] = {"archives:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    int vis_status = 500;
    cJSON *vis_row = bam_archives_get_scoped_json(id, &caller, &vis_status);
    if (vis_status != 200) return send_api_result(req, vis_row, vis_status, false);
    cJSON_Delete(vis_row);
    if (!bam_archives_whole_scope_allows(id, &caller)) {
      return send_error_json(req, 403, kArchiveWholeDetail);
    }
    constexpr size_t kMaxTimelapseBytes = 64 * 1024 * 1024;
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    if (static_cast<size_t>(req->content_len) > kMaxTimelapseBytes) {
      return send_error_json(req, 413, "File too large");
    }
    std::string body;
    if (!read_body_limit(req, kMaxTimelapseBytes, body)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    int status = 500;
    cJSON *resp = bam_archives_upload_timelapse_json(id, reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                     part.filename.c_str(), &status);
    if (status == 200) ws_archive_updated_by_id(id);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "photos") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
      return send_error_json(req, 413, "File too large");
    }
    std::string body;
    if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    int status = 500;
    cJSON *resp = bam_archives_upload_photo_json(id, reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                 part.filename.c_str(), &access.caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "f3d") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
      return send_error_json(req, 413, "File too large");
    }
    std::string body;
    if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    int status = 500;
    cJSON *resp = bam_archives_upload_f3d_json(id, reinterpret_cast<const uint8_t *>(part.data), part.size,
                                               part.filename.c_str(), &status);
    if (status == 200) ws_archive_updated_by_id(id);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "source-slicer-token") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    std::string dummy, forged;
    int rst = 0;
    const bool has_src = bam_archives_read_source_file(id, &dummy, &forged, &rst);
    if (!has_src && rst != 410) {
      if (rst == 503) return send_error_json(req, 503, "Archive storage not ready");
      return send_error_json(req, 404, "No source 3MF attached to this archive");
    }
    char token[128] = "";
    if (!bam_auth_create_slicer_token("source", id, token, sizeof(token))) {
      return send_error_json(req, 500, "Could not create token");
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) return send_error_json(req, 500, "out of memory");
    cJSON_AddStringToObject(o, "token", token);
    return send_api_result(req, o, 200, false);
  }
  if (segs.size() == 1 && segs[0] == "upload-source") {
    static const char *const perms[] = {"archives:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
      return send_error_json(req, 413, "File too large");
    }
    std::string body;
    if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    std::string pn;
    std::string pn_raw;
    if (query_value(req, "print_name", pn_raw)) pn = url_decode_path(pn_raw);
    int status = 500;
    cJSON *resp = bam_archives_upload_source_by_name_json(reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                          part.filename.c_str(), pn.c_str(), &caller, &status);
    if (status == 200 && resp != nullptr) {
      const cJSON *aid = cJSON_GetObjectItemCaseSensitive(resp, "archive_id");
      if (cJSON_IsNumber(aid)) ws_archive_updated_by_id(static_cast<int64_t>(aid->valuedouble));
    }
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "source") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
    if (!archive_get_visible_whole(req, id, access, &send_err)) return send_err;
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
      return send_error_json(req, 413, "File too large");
    }
    std::string body;
    if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    int status = 500;
    cJSON *resp = bam_archives_upload_source_json(id, reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                  part.filename.c_str(), &status);
    if (status == 200) ws_archive_updated_by_id(id);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "slicer-token") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
    cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
    if (row == nullptr) return send_err;
    cJSON_Delete(row);
    char token[128] = "";
    if (!bam_auth_create_slicer_token("archive", id, token, sizeof(token))) {
      return send_error_json(req, 500, "Could not create token");
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) return send_error_json(req, 500, "out of memory");
    cJSON_AddStringToObject(o, "token", token);
    return send_api_result(req, o, 200, false);
  }
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "favorite")) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
  cJSON *row = archive_get_visible(req, id, access, nullptr, &send_err);
  if (row == nullptr) return send_err;
  cJSON_Delete(row);
  int status = 500;
  cJSON *resp = bam_archives_favorite_json(id, &access.caller, &status);
  ws_archive_event_from_json(false, resp, status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/queue (Phase 2c: print queue core) ----------------------------

bool request_caller_can(const std::string &authorization, const std::string &api_key, const char *perm) {
  int status = 500;
  bool www = false;
  char detail[16] = "";
  bam_auth_caller_t c = {};
  return bam_auth_authorize(authorization.c_str(), api_key.c_str(), &perm, 1, false, false, &c, &status, &www, detail,
                            sizeof(detail));
}

void queue_actor_from(const std::string &authorization, const std::string &api_key, const bam_auth_caller_t &caller,
                      bam_queue_actor_t *actor) {
  *actor = {};
  actor->auth_enabled = caller.auth_enabled;
  actor->via_api_key = caller.via_api_key;
  actor->via_jwt = caller.via_jwt;
  actor->has_user = caller.has_user;
  actor->is_admin = caller.is_admin;
  actor->has_api_key = caller.has_api_key;
  actor->user_id = caller.user_id;
  actor->api_key_id = caller.api_key_id;
  std::snprintf(actor->username, sizeof(actor->username), "%.99s", caller.username);
  actor->can_archive_read_all = request_caller_can(authorization, api_key, "archives:read_all");
  actor->can_archive_reprint_all = request_caller_can(authorization, api_key, "archives:reprint_all");
  actor->can_archive_reprint_own = request_caller_can(authorization, api_key, "archives:reprint_own");
  actor->can_library_read_all = request_caller_can(authorization, api_key, "library:read_all");
  actor->can_start_unreviewed = request_caller_can(authorization, api_key, "queue:start_unreviewed");
  actor->can_queue_update_all = request_caller_can(authorization, api_key, "queue:update_all");
  actor->can_queue_read_all = request_caller_can(authorization, api_key, "queue:read_all");
  actor->can_queue_read_own = request_caller_can(authorization, api_key, "queue:read_own");
  actor->can_clear_plate = request_caller_can(authorization, api_key, "printers:clear_plate");
}

// Ownership-gate actor for PATCH/DELETE/cancel: identity + the two flags the
// update rules need (review gate, clears_plate permission).
void queue_actor_from_access(httpd_req_t *req, const OwnershipAccess &access, bam_queue_actor_t *actor) {
  *actor = {};
  const bam_auth_caller_t &caller = access.caller;
  actor->auth_enabled = access.auth_enabled;
  actor->via_api_key = access.via_api_key;
  actor->via_jwt = caller.via_jwt;
  actor->has_user = access.user_id > 0;
  actor->is_admin = caller.is_admin;
  actor->has_api_key = caller.has_api_key;
  actor->user_id = access.user_id;
  actor->api_key_id = caller.api_key_id;
  std::snprintf(actor->username, sizeof(actor->username), "%.99s", caller.username);
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  actor->can_start_unreviewed = request_caller_can(authorization, api_key, "queue:start_unreviewed");
  actor->can_queue_update_all = request_caller_can(authorization, api_key, "queue:update_all");
  actor->can_queue_read_all = request_caller_can(authorization, api_key, "queue:read_all");
  actor->can_queue_read_own = request_caller_can(authorization, api_key, "queue:read_own");
  actor->can_clear_plate = request_caller_can(authorization, api_key, "printers:clear_plate");
}

bool queue_owned(const cJSON *item, const OwnershipAccess &access) {
  if (item == nullptr) return false;
  if (access.read_all) return true;
  const cJSON *creator = cJSON_GetObjectItemCaseSensitive(item, "created_by_id");
  return access.user_id > 0 && cJSON_IsNumber(creator) &&
         static_cast<int64_t>(creator->valuedouble) == access.user_id;
}

bool parse_signed_int_query(const std::string &v, int64_t *out) {
  if (v.empty() || v.size() > 18) return false;
  size_t i = 0;
  if (v[0] == '-') {
    if (v.size() == 1) return false;
    i = 1;
  }
  for (; i < v.size(); i++) {
    if (v[i] < '0' || v[i] > '9') return false;
  }
  *out = strtoll(v.c_str(), nullptr, 10);
  return true;
}

bool parse_queue_uint_query(const std::string &v, int64_t *out) {
  if (v.empty() || v.size() > 18) return false;
  for (char c : v) {
    if (c < '0' || c > '9') return false;
  }
  *out = strtoll(v.c_str(), nullptr, 10);
  return true;
}

bool parse_queue_history_filters(httpd_req_t *req, bool *has_printer, int64_t *printer_id, std::string *status,
                                 std::string *location, std::string *label) {
  *has_printer = false;
  *printer_id = 0;
  status->clear();
  location->clear();
  label->clear();
  std::string v;
  if (query_value(req, "printer_id", v)) {
    if (!parse_signed_int_query(v, printer_id)) return false;
    *has_printer = true;
  }
  query_value(req, "status", *status);
  if (query_value(req, "location", v)) *location = url_decode_path(v);
  if (query_value(req, "label", v)) *label = url_decode_path(v);
  return true;
}

bool queue_permission_allowed(httpd_req_t *req, const char *perm) {
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  bam_auth_caller_t caller = {};
  int status = 500;
  bool www = false;
  char detail[256] = "";
  const char *const perms[] = {perm};
  return bam_auth_authorize(authorization.c_str(), api_key.c_str(), perms, 1, false, false, &caller, &status, &www,
                            detail, sizeof(detail));
}

esp_err_t queue_batches_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!(segs.size() == 1 && segs[0] == "batches")) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &access, &send_err)) return send_err;
  std::string status, ext_source, ext_ref, v;
  query_value(req, "status", status);
  const bool has_es = query_value(req, "external_source", v);
  if (has_es) ext_source = url_decode_path(v);
  const bool has_er = query_value(req, "external_ref", v);
  if (has_er) ext_ref = url_decode_path(v);
  const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
  int status_code = 500;
  cJSON *resp = bam_queue_batches_list_json(status.c_str(), has_es ? ext_source.c_str() : nullptr,
                                            has_er ? ext_ref.c_str() : nullptr, owner, &access.caller, &status_code);
  return send_api_result(req, resp, status_code, false);
}

esp_err_t queue_batch_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  int64_t batch_id = 0;
  if (!(segs.size() == 2 && segs[0] == "batches" && parse_positive_id(segs[1], &batch_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &access, &send_err)) return send_err;
  const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
  int status = 500;
  cJSON *resp = bam_queue_batch_get_json(batch_id, owner, &access.caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_batch_create_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!(segs.size() == 1 && segs[0] == "batches")) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"queue:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
  int status = 500;
  cJSON *resp = bam_queue_batch_create_json(doc, &actor, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_batch_update_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  int64_t batch_id = 0;
  if (!(segs.size() == 2 && segs[0] == "batches" && parse_positive_id(segs[1], &batch_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"queue:update_own"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
  int status = 500;
  cJSON *resp = bam_queue_batch_update_json(batch_id, doc, &actor, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_batch_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  int64_t batch_id = 0;
  if (!(segs.size() == 2 && segs[0] == "batches" && parse_positive_id(segs[1], &batch_id))) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"queue:delete_all"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_queue_batch_delete_json(batch_id, &caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_batch_action_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!(segs.size() == 3 && segs[0] == "batches") ||
      !(segs[2] == "dispatch" || segs[2] == "ungroup")) {
    return send_error_json(req, 404, "Not Found");
  }
  int64_t batch_id = 0;
  if (!parse_positive_id(segs[1], &batch_id)) return send_error_json(req, 404, "Not Found");
  if (segs[2] == "dispatch") {
    static const char *const perms[] = {"queue:create"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    bam_queue_actor_t actor = {};
    queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
    int status = 500;
    cJSON *resp = bam_queue_batch_dispatch_json(batch_id, doc, &actor, &status);
    cJSON_Delete(doc);
    return send_api_result(req, resp, status, false);
  }
  static const char *const perms[] = {"queue:update_own"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
  int status = 500;
  cJSON *resp = bam_queue_batch_ungroup_json(batch_id, &actor, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_todo_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!(segs.size() == 1 && segs[0] == "todo")) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &access, &send_err)) return send_err;
  const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
  const bool can_update_all = queue_permission_allowed(req, "queue:update_all");
  const bool can_update_own = queue_permission_allowed(req, "queue:update_own");
  const bool can_start_unreviewed = queue_permission_allowed(req, "queue:start_unreviewed");
  int status = 500;
  cJSON *resp = bam_queue_todo_json(owner, access.auth_enabled, can_update_all, can_update_own,
                                    can_start_unreviewed, access.user_id, &access.caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_history_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!(segs.size() == 1 && segs[0] == "history")) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &access, &send_err)) return send_err;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string status_filter, location, label;
  if (!parse_queue_history_filters(req, &has_printer, &printer_id, &status_filter, &location, &label)) {
    return send_error_json(req, 422, "Invalid request");
  }
  std::string sort_by = "date";
  std::string v;
  if (query_value(req, "sort_by", v)) sort_by = v;
  if (sort_by != "date" && sort_by != "name" && sort_by != "printer") {
    return send_error_json(req, 422, "Invalid request");
  }
  bool reverse = false;
  if (query_value(req, "reverse", v)) {
    if (!parse_bool_query_value(v, &reverse)) return send_error_json(req, 422, "Invalid request");
  }
  int64_t limit = 50;
  int64_t offset = 0;
  if (query_value(req, "limit", v)) {
    if (!parse_queue_uint_query(v, &limit) || limit < 1 || limit > 1000000) {
      return send_error_json(req, 422, "Invalid request");
    }
  }
  if (query_value(req, "offset", v)) {
    if (!parse_queue_uint_query(v, &offset)) return send_error_json(req, 422, "Invalid request");
  }
  const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
  int status = 500;
  cJSON *resp = bam_queue_history_json(has_printer, printer_id, status_filter.c_str(), location.c_str(),
                                       label.c_str(), sort_by.c_str(), reverse, limit, offset, owner, &access.caller,
                                       &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_history_clear_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!(segs.size() == 2 && segs[0] == "history" && segs[1] == "clear")) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess del_access = {};
  OwnershipAccess read_access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:delete_all", "queue:delete_own", &del_access, &send_err)) return send_err;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &read_access, &send_err)) return send_err;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string status_filter, location, label;
  if (!parse_queue_history_filters(req, &has_printer, &printer_id, &status_filter, &location, &label)) {
    return send_error_json(req, 422, "Invalid request");
  }
  int64_t owner = 0;
  if (!(del_access.read_all && read_access.read_all)) {
    const int64_t uid = del_access.user_id > 0 ? del_access.user_id : read_access.user_id;
    owner = uid > 0 ? uid : -1;
  }
  int status = 500;
  cJSON *resp = bam_queue_history_clear_json(has_printer, printer_id, status_filter.c_str(), location.c_str(),
                                             label.c_str(), owner, &read_access.caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &access, &send_err)) return send_err;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string v;
  if (query_value(req, "printer_id", v)) {
    if (!parse_signed_int_query(v, &printer_id)) return send_error_json(req, 422, "Invalid request");
    has_printer = true;
  }
  std::string target_model;
  const bool has_tm = query_value(req, "target_model", target_model);
  std::string status_csv;
  const bool has_status = query_value(req, "status", status_csv);
  int status = 500;
  cJSON *resp = bam_queue_list_json(has_printer, printer_id, has_tm, target_model.c_str(),
                                    has_status ? status_csv.c_str() : nullptr,
                                    access.read_all ? 0 : access.user_id, &access.caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"queue:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
  int status = 500;
  cJSON *resp = bam_queue_create_json(doc, &actor, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:read_all", "queue:read_own", &access, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_queue_get_json(id, &access.caller, &status);
  if (status == 200 && !queue_owned(resp, access)) {
    cJSON_Delete(resp);
    return send_error_json(req, 404, "Queue item not found");
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  const bool bulk = segs.size() == 1 && segs[0] == "bulk";
  int64_t id = 0;
  if (!bulk && !(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:update_all", "queue:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from_access(req, access, &actor);
  int status = 500;
  cJSON *resp = bulk ? bam_queue_bulk_update_json(doc, &actor, access.read_all, &status)
                     : bam_queue_update_json(id, doc, &actor, access.read_all, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:delete_all", "queue:delete_own", &access, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from_access(req, access, &actor);
  int status = 500;
  cJSON *resp = bam_queue_delete_json(id, &actor, access.read_all, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_duplicate_handler(httpd_req_t *req) {
  static const char *const perms[] = {"queue:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
  int status = 500;
  cJSON *resp = bam_queue_duplicate_json(doc, &actor, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_reorder_handler(httpd_req_t *req) {
  static const char *const perms[] = {"queue:update_all"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_queue_reorder_json(doc, &caller, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t queue_post_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/queue");
  if (segs.size() == 1 && segs[0] == "reorder") return queue_reorder_handler(req);
  if (segs.size() == 3 && segs[0] == "printer" && segs[2] == "resume") {
    int64_t printer_id = 0;
    if (!parse_signed_int_str(segs[1], &printer_id)) return send_error_json(req, 404, "Not Found");
    static const char *const perms[] = {"queue:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_queue_resume_printer_json(printer_id, &caller, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 3 && segs[0] == "model" && segs[2] == "resume") {
    static const char *const perms[] = {"queue:update_all"};
    bam_auth_caller_t caller = {};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    const std::string model = url_decode_path(segs[1]);
    int status = 500;
    cJSON *resp = bam_queue_resume_model_json(model.c_str(), &caller, &status);
    return send_api_result(req, resp, status, false);
  }
  int64_t id = 0;
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) &&
      (segs[1] == "start-now" || segs[1] == "stop" || segs[1] == "start")) {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "queue:update_all", "queue:update_own", &access, &send_err)) return send_err;
    bool skip_check = false;
    if (segs[1] == "start") {
      std::string v;
      if (query_value(req, "skip_filament_check", v) && !parse_bool_query_value(v, &skip_check)) {
        return send_error_json(req, 422, "Invalid request");
      }
    }
    bam_queue_actor_t actor = {};
    queue_actor_from_access(req, access, &actor);
    int status = 500;
    int64_t closed_archive = 0;
    cJSON *resp = nullptr;
    if (segs[1] == "start-now") resp = bam_queue_start_now_json(id, &actor, access.read_all, &status);
    else if (segs[1] == "stop") resp = bam_queue_stop_json(id, &actor, access.read_all, &closed_archive, &status);
    else resp = bam_queue_start_json(id, &actor, access.read_all, skip_check, &status);
    if (closed_archive > 0) ws_archive_updated_by_id(closed_archive);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "cancel")) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "queue:update_all", "queue:update_own", &access, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from_access(req, access, &actor);
  int status = 500;
  cJSON *resp = bam_queue_cancel_json(id, &actor, access.read_all, &status);
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/library/files (Phase 2c: library files core) ------------------

void library_actor_fill(httpd_req_t *req, const bam_auth_caller_t &caller, bam_library_actor_t *actor) {
  *actor = {};
  actor->auth_enabled = caller.auth_enabled;
  actor->via_api_key = caller.via_api_key;
  actor->via_jwt = caller.via_jwt;
  actor->has_user = caller.has_user;
  actor->is_admin = caller.is_admin;
  actor->has_api_key = caller.has_api_key;
  actor->user_id = caller.has_user ? caller.user_id : 0;
  actor->api_key_id = caller.api_key_id;
  std::snprintf(actor->username, sizeof(actor->username), "%.99s", caller.username);
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  actor->read_all = request_caller_can(authorization, api_key, "library:read_all");
  actor->update_all = request_caller_can(authorization, api_key, "library:update_all");
  actor->update_own = request_caller_can(authorization, api_key, "library:update_own");
  actor->delete_all = request_caller_can(authorization, api_key, "library:delete_all");
  actor->delete_own = request_caller_can(authorization, api_key, "library:delete_own");
  actor->clear_plate = request_caller_can(authorization, api_key, "printers:clear_plate");
}

bool library_owned(const cJSON *file, const OwnershipAccess &access) {
  if (file == nullptr) return false;
  if (access.read_all) return true;
  const cJSON *creator = cJSON_GetObjectItemCaseSensitive(file, "created_by_id");
  return access.user_id > 0 && cJSON_IsNumber(creator) &&
         static_cast<int64_t>(creator->valuedouble) == access.user_id;
}

// Media token (?token=) or header ownership gate for library thumbnails.
bool library_thumbnail_access(httpd_req_t *req, OwnershipAccess *out, esp_err_t *send_err) {
  if (!bam_auth_auth_enabled()) {
    *out = OwnershipAccess{};
    out->read_all = true;
    return true;
  }
  std::string token;
  if (query_value(req, "token", token) && !token.empty()) {
    int64_t uid = 0;
    bool read_all = false;
    const int rc = bam_auth_media_token_access(token.c_str(), "library:read_all", "library:read_own", &uid, &read_all);
    if (rc == 0) {
      *out = OwnershipAccess{};
      out->read_all = read_all;
      out->user_id = uid;
      out->auth_enabled = true;
      out->caller.auth_enabled = true;
      out->caller.via_jwt = true;
      out->caller.has_user = true;
      out->caller.user_id = uid;
      return true;
    }
    if (rc == 401) {
      *send_err = send_error_json(req, 401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token");
      return false;
    }
    *send_err = send_error_json(req, 403, "Missing permission: library:read_own or library:read_all");
    return false;
  }
  return ownership_gate(req, "library:read_all", "library:read_own", out, send_err);
}

cJSON *library_get_visible(httpd_req_t *req, int64_t id, const OwnershipAccess &access, esp_err_t *send_err) {
  int status = 500;
  cJSON *obj = bam_library_file_get_json(id, &status);
  if (status != 200) {
    *send_err = send_api_result(req, obj, status, false);
    return nullptr;
  }
  if (!library_owned(obj, access)) {
    cJSON_Delete(obj);
    *send_err = send_error_json(req, 404, "File not found");
    return nullptr;
  }
  return obj;
}

void query_values_all(httpd_req_t *req, const char *name, std::vector<std::string> &out) {
  out.clear();
  char query[512];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return;
  const std::string q(query);
  const std::string key(name);
  size_t pos = 0;
  while (pos <= q.size()) {
    const size_t amp = q.find('&', pos);
    const std::string pair = q.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
    const size_t eq = pair.find('=');
    if (eq != std::string::npos && pair.substr(0, eq) == key) out.push_back(pair.substr(eq + 1));
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
}

esp_err_t library_files_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  bool has_folder = false;
  int64_t folder_id = 0;
  std::string v;
  if (query_value(req, "folder_id", v)) {
    if (!parse_signed_int_query(v, &folder_id)) return send_error_json(req, 422, "Invalid request");
    has_folder = true;
  }
  bool include_root = true, internal_only = false, external_only = false;
  if (query_value(req, "include_root", v) && !parse_bool_query_value(v, &include_root)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (query_value(req, "internal_only", v) && !parse_bool_query_value(v, &internal_only)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (query_value(req, "external_only", v) && !parse_bool_query_value(v, &external_only)) {
    return send_error_json(req, 422, "Invalid request");
  }
  bool with_variant_members = false;
  if (query_value(req, "with_variant_members", v) && !parse_bool_query_value(v, &with_variant_members)) {
    return send_error_json(req, 422, "Invalid request");
  }
  std::vector<std::string> tag_raw;
  query_values_all(req, "tag_ids", tag_raw);
  std::vector<int64_t> tag_ids;
  for (const auto &s : tag_raw) {
    int64_t tid = 0;
    if (!parse_positive_id(s, &tid)) return send_error_json(req, 422, "Invalid request");
    tag_ids.push_back(tid);
  }
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_files_list_json(has_folder, folder_id, include_root, internal_only, external_only,
                                            tag_ids.empty() ? nullptr : tag_ids.data(), tag_ids.size(),
                                            with_variant_members, &actor, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_files_extract_zip_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:upload"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  std::string v;
  int64_t folder_id = 0;
  if (query_value(req, "folder_id", v)) {
    if (!parse_positive_id(v, &folder_id)) return send_error_json(req, 422, "Invalid request");
  }
  bool preserve_structure = true, create_folder_from_zip = false, generate_stl_thumbnails = true,
       clears_plate = false;
  if (query_value(req, "preserve_structure", v) && !parse_bool_query_value(v, &preserve_structure)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (query_value(req, "create_folder_from_zip", v) && !parse_bool_query_value(v, &create_folder_from_zip)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (query_value(req, "generate_stl_thumbnails", v) && !parse_bool_query_value(v, &generate_stl_thumbnails)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (query_value(req, "clears_plate", v) && !parse_bool_query_value(v, &clears_plate)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
  if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
    return send_error_json(req, 413, "File too large");
  }
  std::string body;
  if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
  MultipartFile part;
  if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part) || !part.found) {
    return send_error_json(req, 400, "Invalid request body");
  }
  bam_library_actor_t actor = {};
  library_actor_fill(req, caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_extract_zip_json(reinterpret_cast<const uint8_t *>(part.data), part.size,
                                             part.filename.c_str(), folder_id, preserve_structure,
                                             create_folder_from_zip, generate_stl_thumbnails, clears_plate,
                                             &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_files_upload_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:upload"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  std::string v;
  int64_t folder_id = 0;
  if (query_value(req, "folder_id", v)) {
    if (!parse_positive_id(v, &folder_id)) return send_error_json(req, 422, "Invalid request");
  }
  bool clears_plate = false;
  if (query_value(req, "clears_plate", v) && !parse_bool_query_value(v, &clears_plate)) {
    return send_error_json(req, 422, "Invalid request");
  }
  if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
  if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
    return send_error_json(req, 413, "File too large");
  }
  std::string body;
  if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) return send_error_json(req, 400, "Invalid request body");
  MultipartFile part;
  if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part) || !part.found) {
    return send_error_json(req, 400, "Invalid request body");
  }
  bam_library_actor_t actor = {};
  library_actor_fill(req, caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_file_create_from_3mf_json(
      reinterpret_cast<const uint8_t *>(part.data), part.size, part.filename.c_str(), clears_plate, folder_id, &actor,
      &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_files_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files");
  int64_t id = 0;
  const bool single = segs.size() == 1 && parse_positive_id(segs[0], &id);
  const bool download = segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "download";
  const bool thumbnail = segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "thumbnail";
  const bool gcode = segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "gcode";
  const bool dl = segs.size() == 4 && parse_positive_id(segs[0], &id) && segs[1] == "dl";
  const bool plates = segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "plates";
  const bool filament_req = segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "filament-requirements";
  int64_t plate_thumb_index = 0;
  const bool plate_thumb = segs.size() == 3 && parse_positive_id(segs[0], &id) &&
                           segs[1] == "plate-thumbnail" && parse_signed_int_str(segs[2], &plate_thumb_index);
  const bool photos = segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "photos";
  if (dl) {
    if (!bam_auth_verify_slicer_token(segs[2].c_str(), "library", id, false)) {
      return send_error_json(req, 403, "Invalid or expired download token");
    }
    int st = 500;
    cJSON *row = bam_library_file_get_json(id, &st);
    if (st != 200) {
      cJSON_Delete(row);
      if (st == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "File not found");
    }
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(row, "filename");
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "file.3mf";
    cJSON_Delete(row);
    std::string bytes, filename, content_type;
    if (!bam_library_file_read(id, false, &bytes, &filename, &content_type, &st)) {
      if (st == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "File not found on disk");
    }
    std::string safe_name;
    for (unsigned char c : fname) {
      if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
    }
    httpd_resp_set_type(req, "application/octet-stream");
    char disp[400];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (!single && !download && !thumbnail && !gcode && !plates && !plate_thumb && !filament_req && !photos) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (thumbnail || plate_thumb || photos) {
    if (!library_thumbnail_access(req, &access, &send_err)) return send_err;
  } else {
    if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  }
  if (single) {
    cJSON *resp = library_get_visible(req, id, access, &send_err);
    if (resp == nullptr) return send_err;
    return send_api_result(req, resp, 200, false);
  }
  if (photos) {
    cJSON *frow = library_get_visible(req, id, access, &send_err);
    if (frow == nullptr) return send_err;
    cJSON_Delete(frow);
    std::string photo_bytes, photo_type;
    int photo_status = 500;
    if (!bam_library_get_photo(id, url_decode_path(segs[2]), &photo_bytes, &photo_type, &photo_status)) {
      if (photo_status == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "Photo not found");
    }
    httpd_resp_set_type(req, photo_type.c_str());
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, photo_bytes.data(), photo_bytes.size());
  }
  if (gcode) {
    int64_t plate = 0;
    bool has_plate = false;
    if (!parse_plate_query(req, &plate, &has_plate)) return send_error_json(req, 422, "Invalid request");
    cJSON *grow = library_get_visible(req, id, access, &send_err);
    if (grow == nullptr) return send_err;
    const cJSON *ft_j = cJSON_GetObjectItemCaseSensitive(grow, "file_type");
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(grow, "filename");
    const std::string ftype = cJSON_IsString(ft_j) && ft_j->valuestring != nullptr ? ft_j->valuestring : "";
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "";
    cJSON_Delete(grow);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_library_file_read(id, false, &bytes, &filename, &content_type, &st)) {
      if (st == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "File not found on disk");
    }
    if (has_plate && plate < 1) return send_error_json(req, 400, "Plate index must be >= 1");
    const std::string lower_name = archive_lower(fname);
    const bool is_gcode_3mf = ftype == "3mf" || ftype == "gcode.3mf" ||
                              (lower_name.size() >= 9 &&
                               lower_name.compare(lower_name.size() - 9, 9, ".gcode.3mf") == 0);
    if (is_gcode_3mf) {
      const int plate_arg = !has_plate ? 0 : (plate <= 100000000 ? static_cast<int>(plate) : -1);
      if (plate_arg < 0) {
        const std::string detail = "Plate " + std::to_string(plate) + " not found in this file";
        return send_error_json(req, 404, detail.c_str());
      }
      std::vector<uint8_t> gcode;
      const bamthreemf::GcodeResult r = bamthreemf::extract_gcode(
          reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), plate_arg, false, &gcode);
      if (r == bamthreemf::GcodeResult::kZipError) return send_error_json(req, 400, "Invalid 3MF file");
      if (r == bamthreemf::GcodeResult::kNoGcode) return send_error_json(req, 404, "No gcode found in 3MF file");
      if (r == bamthreemf::GcodeResult::kPlateNotFound) {
        const std::string detail = "Plate " + std::to_string(plate) + " not found in this file";
        return send_error_json(req, 404, detail.c_str());
      }
      if (r == bamthreemf::GcodeResult::kTooLarge) return send_error_json(req, 413, "G-code too large");
      httpd_resp_set_type(req, "text/plain; charset=utf-8");
      httpd_resp_set_hdr(req, "Cache-Control", "no-store");
      return httpd_resp_send(req, gcode.empty() ? nullptr : reinterpret_cast<const char *>(gcode.data()), gcode.size());
    }
    if (ftype == "gcode") {
      httpd_resp_set_type(req, "text/plain; charset=utf-8");
      httpd_resp_set_hdr(req, "Cache-Control", "no-store");
      return httpd_resp_send(req, bytes.data(), bytes.size());
    }
    return send_error_json(req, 400, "Unsupported file type");
  }
  if (filament_req) {
    int64_t req_plate = 0;
    bool has_req_plate = false;
    bool full_slots = false;
    std::string v;
    if (query_value(req, "plate_id", v)) {
      if (!parse_signed_int_str(v, &req_plate)) return send_error_json(req, 422, "Invalid request");
      has_req_plate = true;
    }
    if (query_value(req, "full_slots", v) && !parse_bool_query_value(v, &full_slots)) {
      return send_error_json(req, 422, "Invalid request");
    }
    cJSON *frow = library_get_visible(req, id, access, &send_err);
    if (frow == nullptr) return send_err;
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(frow, "filename");
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "";
    cJSON_Delete(frow);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_library_file_read(id, false, &bytes, &filename, &content_type, &st)) {
      if (st == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "File not found on disk");
    }
    const std::string lower_name = archive_lower(fname);
    if (lower_name.size() < 4 || lower_name.compare(lower_name.size() - 4, 4, ".3mf") != 0) {
      const bamthreemf::FilamentRequirementsResult empty;
      cJSON *resp = filament_requirements_to_json(empty, "file_id", id, fname, req_plate, has_req_plate);
      return send_api_result(req, resp, 200, false);
    }
    int plate_arg = static_cast<int>(req_plate);
    if (req_plate > 2147483647LL) plate_arg = 2147483647;
    else if (req_plate < -2147483648LL) plate_arg = -2147483647 - 1;
    const bamthreemf::FilamentRequirementsResult fr = bamthreemf::extract_filament_requirements(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), plate_arg, has_req_plate, full_slots);
    cJSON *resp = filament_requirements_to_json(fr, "file_id", id, fname, req_plate, has_req_plate);
    return send_api_result(req, resp, 200, false);
  }
  if (plates || plate_thumb) {
    cJSON *prow = library_get_visible(req, id, access, &send_err);
    if (prow == nullptr) return send_err;
    const cJSON *fn_j = cJSON_GetObjectItemCaseSensitive(prow, "filename");
    const std::string fname = cJSON_IsString(fn_j) && fn_j->valuestring != nullptr ? fn_j->valuestring : "";
    cJSON_Delete(prow);
    std::string bytes, filename, content_type;
    int st = 500;
    if (!bam_library_file_read(id, false, &bytes, &filename, &content_type, &st)) {
      if (st == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "File not found on disk");
    }
    if (plate_thumb) {
      std::vector<uint8_t> thumb;
      if (!bamthreemf::extract_plate_thumbnail(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
                                               plate_thumb_index, &thumb)) {
        const std::string detail = "Thumbnail for plate " + std::to_string(plate_thumb_index) + " not found";
        return send_error_json(req, 404, detail.c_str());
      }
      httpd_resp_set_type(req, "image/png");
      return httpd_resp_send(req, thumb.empty() ? nullptr : reinterpret_cast<const char *>(thumb.data()), thumb.size());
    }
    const std::string lower_name = archive_lower(fname);
    if (lower_name.size() < 4 || lower_name.compare(lower_name.size() - 4, 4, ".3mf") != 0) {
      cJSON *resp = plates_minimal_json("file_id", id, fname, nullptr);
      return send_api_result(req, resp, 200, false);
    }
    const bamthreemf::PlatesResult pr =
        bamthreemf::extract_plates(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
    cJSON *resp =
        plates_result_to_json(pr, "file_id", id, fname, "/api/v1/library/files/" + std::to_string(id), false);
    return send_api_result(req, resp, 200, false);
  }
  cJSON *row = library_get_visible(req, id, access, &send_err);
  if (row == nullptr) return send_err;
  if (thumbnail) {
    const cJSON *thumb = cJSON_GetObjectItemCaseSensitive(row, "thumbnail_path");
    const bool has_thumb = cJSON_IsString(thumb) && thumb->valuestring != nullptr && thumb->valuestring[0] != '\0';
    cJSON_Delete(row);
    if (!has_thumb) return send_error_json(req, 404, "Thumbnail not found");
    std::string bytes, filename, content_type;
    int status = 500;
    if (!bam_library_file_read(id, true, &bytes, &filename, &content_type, &status)) {
      if (status == 503) return send_error_json(req, 503, "Library storage not ready");
      return send_error_json(req, 404, "Thumbnail not found");
    }
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, must-revalidate");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  cJSON_Delete(row);
  std::string bytes, filename, content_type;
  int status = 500;
  if (!bam_library_file_read(id, false, &bytes, &filename, &content_type, &status)) {
    if (status == 503) return send_error_json(req, 503, "Library storage not ready");
    return send_error_json(req, 404, "File not found on disk");
  }
  std::string safe_name;
  for (unsigned char c : filename) {
    if (c >= 0x20 && c != 0x7F && c != '"' && c != '\\') safe_name += static_cast<char>(c);
  }
  httpd_resp_set_type(req, "application/octet-stream");
  char disp[400];
  snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", safe_name.c_str());
  httpd_resp_set_hdr(req, "Content-Disposition", disp);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, bytes.data(), bytes.size());
}

esp_err_t library_files_put_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_file_update_json(id, doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_files_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files");
  int64_t id = 0;
  if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "photos") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
    bam_library_actor_t actor = {};
    library_actor_fill(req, access.caller, &actor);
    int status = 500;
    cJSON *resp = bam_library_delete_photo_json(id, url_decode_path(segs[2]), &actor, &status);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_file_delete_json(id, &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_folders_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/folders");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_folders_tree_json(&actor, &status);
  return send_api_result(req, resp, status, false);
}


esp_err_t library_folders_external_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_create_external_folder_json(doc, &actor, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_folders_scan_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/folders");
  int64_t id = 0;
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "scan")) {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"library:upload"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_scan_external_folder_json(id, &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_folders_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:upload"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_folder_create_json(doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_folders_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/folders");
  int64_t id = 0;
  int mode = 0;  // 0 get, 1 by-project, 2 by-archive, 3 readme
  if (segs.size() == 1 && parse_positive_id(segs[0], &id)) {
    mode = 0;
  } else if (segs.size() == 2 && segs[0] == "by-project" && parse_positive_id(segs[1], &id)) {
    mode = 1;
  } else if (segs.size() == 2 && segs[0] == "by-archive" && parse_positive_id(segs[1], &id)) {
    mode = 2;
  } else if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "readme") {
    mode = 3;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = nullptr;
  if (mode == 0) resp = bam_library_folder_get_json(id, &actor, &status);
  else if (mode == 1) resp = bam_library_folders_by_project_json(id, &actor, &status);
  else if (mode == 2) resp = bam_library_folders_by_archive_json(id, &actor, &status);
  else resp = bam_library_folder_readme_json(id, &actor, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_folders_put_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/folders");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_folder_update_json(id, doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_folders_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/folders");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_folder_delete_json(id, &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/library/trash + purge (Phase 2c) ------------------------------

esp_err_t library_trash_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/trash");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  int limit = 100, offset = 0;
  std::string v;
  if (query_value(req, "limit", v)) {
    int64_t parsed = 0;
    if (!parse_positive_id(v, &parsed) || parsed > 500) return send_error_json(req, 422, "Invalid request");
    limit = static_cast<int>(parsed);
  }
  if (query_value(req, "offset", v)) {
    int64_t parsed = 0;
    if (!parse_nonneg_id(v, &parsed) || parsed > 1000000000) return send_error_json(req, 422, "Invalid request");
    offset = static_cast<int>(parsed);
  }
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_trash_list_json(&actor, limit, offset, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_trash_restore_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/trash");
  int64_t id = 0;
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "restore")) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_trash_restore_json(id, &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_trash_hard_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/trash");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_trash_hard_delete_json(id, &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_trash_empty_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/trash");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_trash_empty_json(&actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_trash_settings_get_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:purge"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_library_trash_settings_get_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_trash_settings_put_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:purge"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_library_trash_settings_put_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_purge_preview_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:purge"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  std::string v;
  int64_t days = 0;
  if (!query_value(req, "older_than_days", v) || !parse_positive_id(v, &days) || days > 3650) {
    return send_error_json(req, 422, "Invalid request");
  }
  bool include_never = true;
  if (query_value(req, "include_never_printed", v) && !parse_bool_query_value(v, &include_never)) {
    return send_error_json(req, 422, "Invalid request");
  }
  int status = 500;
  cJSON *resp = bam_library_purge_preview_json(days, include_never, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_purge_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:purge"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_library_purge_execute_json(doc, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/library/tags (Phase 2c: cross-cutting file labels, #1268) -----

esp_err_t library_tags_list_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/tags");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_tags_list_json(&actor, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_tags_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"library:update_all"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_library_tag_create_json(doc, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_tags_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/tags");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"library:update_all"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_library_tag_update_json(id, doc, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_tags_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/tags");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"library:update_all"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_library_tag_delete_json(id, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_tags_bulk_assign_handler(httpd_req_t *req) {
  static const char *const segs_check[] = {"/api/v1/library/tags/bulk-assign"};
  (void)segs_check;
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/tags");
  if (!(segs.size() == 1 && segs[0] == "bulk-assign")) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_tags_bulk_assign_json(doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/library/variant-groups (Phase 2c: cross-model variants, #671) --

esp_err_t library_variant_groups_create_handler(httpd_req_t *req) {
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_variant_group_create_json(doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_variant_groups_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/variant-groups");
  int64_t group_id = 0, file_id = 0;
  bool by_file = false;
  if (segs.size() == 1 && parse_positive_id(segs[0], &group_id)) {
    by_file = false;
  } else if (segs.size() == 2 && segs[0] == "by-file" && parse_positive_id(segs[1], &file_id)) {
    by_file = true;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = by_file ? bam_library_variant_group_by_file_json(file_id, &actor, &status)
                        : bam_library_variant_group_get_json(group_id, &actor, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_variant_groups_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/variant-groups");
  int64_t group_id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &group_id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_variant_group_update_json(group_id, doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_variant_groups_add_member_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/variant-groups");
  int64_t group_id = 0;
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &group_id) && segs[1] == "members")) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_variant_group_add_member_json(group_id, doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_variant_groups_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/variant-groups");
  int64_t group_id = 0, file_id = 0;
  bool remove_member = false;
  if (segs.size() == 1 && parse_positive_id(segs[0], &group_id)) {
    remove_member = false;
  } else if (segs.size() == 3 && parse_positive_id(segs[0], &group_id) && segs[1] == "members" &&
             parse_positive_id(segs[2], &file_id)) {
    remove_member = true;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = remove_member ? bam_library_variant_group_remove_member_json(group_id, file_id, &actor, &status)
                              : bam_library_variant_group_delete_json(group_id, &actor, &status);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

// ---- /api/v1/library stats + bulk operations (Phase 2c) --------------------

esp_err_t library_stats_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/stats");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_stats_json(&actor, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_files_move_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files/move");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_files_move_json(doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

esp_err_t library_bulk_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/bulk-delete");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:delete_all", "library:delete_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_library_actor_t actor = {};
  library_actor_fill(req, access.caller, &actor);
  int status = 500;
  cJSON *resp = bam_library_bulk_delete_json(doc, &actor, &status);
  cJSON_Delete(doc);
  if (status >= 200 && status < 300) bam_ws_broadcast_library_files_changed();
  return send_api_result(req, resp, status, false);
}

// ---- archive tags + purge settings (PUT, Phase 2c) --------------------------

esp_err_t archives_tags_rename_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/archives/tags");
  if (segs.size() != 1 || segs[0].empty()) return send_error_json(req, 404, "Not Found");
  const std::string old_tag = url_decode_path(segs[0]);
  static const char *const perms[] = {"archives:update_all"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  const cJSON *nj = cJSON_GetObjectItemCaseSensitive(doc, "new_name");
  if (nj == nullptr || !cJSON_IsString(nj) || nj->valuestring == nullptr) {
    cJSON_Delete(doc);
    return send_error_json(req, 400, "new_name is required");
  }
  const std::string new_name = bamauth::trim_copy(nj->valuestring);
  cJSON_Delete(doc);
  if (new_name.empty()) return send_error_json(req, 400, "new_name is required");
  int status = 500;
  cJSON *resp = bam_archives_tags_rename_json(old_tag.c_str(), new_name.c_str(), &caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t archives_purge_settings_put_handler(httpd_req_t *req) {
  const std::vector<std::string> segs =
      path_segments_after(request_path(req), "/api/v1/archives/purge/settings");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"archives:purge"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_archives_purge_settings_put_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t library_files_slicer_token_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files");
  int64_t id = 0;
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "print") {
    static const char *const perms[] = {"queue:create"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    std::string v;
    int64_t printer_id = 0;
    if (!query_value(req, "printer_id", v) || !parse_signed_int_str(v, &printer_id)) {
      return send_error_json(req, 422, "Invalid request");
    }
    return send_error_json(req, 410, "Direct library-file print has been removed. Create a print queue item "
                                     "with POST /queue/.");
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "preview-thumbnail") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
    bam_library_actor_t actor = {};
    library_actor_fill(req, access.caller, &actor);
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    constexpr size_t kThumbMultipartCap = 3UL * 1024UL * 1024UL;
    if (static_cast<size_t>(req->content_len) > kThumbMultipartCap) {
      return send_error_json(req, 413, "Thumbnail too large");
    }
    std::string body;
    if (!read_body_limit(req, kThumbMultipartCap, body)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part, "thumbnail") || !part.found) {
      return send_error_json(req, 400, "Invalid request body");
    }
    int status = 500;
    cJSON *resp = bam_library_upload_preview_thumbnail_json(id, reinterpret_cast<const uint8_t *>(part.data),
                                                            part.size, &actor, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "photos") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!ownership_gate(req, "library:update_all", "library:update_own", &access, &send_err)) return send_err;
    bam_library_actor_t actor = {};
    library_actor_fill(req, access.caller, &actor);
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    constexpr size_t kPhotoMultipartCap = 12UL * 1024UL * 1024UL;
    if (static_cast<size_t>(req->content_len) > kPhotoMultipartCap) {
      return send_error_json(req, 413, "Photo too large (max 10 MB)");
    }
    std::string body;
    if (!read_body_limit(req, kPhotoMultipartCap, body)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part) || !part.found) {
      return send_error_json(req, 400, "Invalid request body");
    }
    int status = 500;
    cJSON *resp = bam_library_upload_photo_json(id, reinterpret_cast<const uint8_t *>(part.data), part.size,
                                                part.filename.c_str(), &actor, &status);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "slicer-token")) {
    return send_error_json(req, 404, "Not Found");
  }
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "library:read_all", "library:read_own", &access, &send_err)) return send_err;
  cJSON *row = library_get_visible(req, id, access, &send_err);
  if (row == nullptr) return send_err;
  cJSON_Delete(row);
  char token[128] = "";
  if (!bam_auth_create_slicer_token("library", id, token, sizeof(token))) {
    return send_error_json(req, 500, "Could not create token");
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return send_error_json(req, 500, "out of memory");
  cJSON_AddStringToObject(o, "token", token);
  return send_api_result(req, o, 200, false);
}

esp_err_t library_files_add_to_queue_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/library/files/add-to-queue");
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"queue:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  bam_queue_actor_t actor = {};
  queue_actor_from(get_header(req, "Authorization"), get_header(req, "X-API-Key"), caller, &actor);
  int status = 500;
  cJSON *resp = bam_queue_add_library_files_json(doc, &actor, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}


// ---- /api/v1/projects (Phase 2c: schema v23) --------------------------------

void projects_actor_fill(httpd_req_t *req, const bam_auth_caller_t &caller, bam_projects_actor_t *actor) {
  *actor = {};
  actor->auth_enabled = caller.auth_enabled;
  actor->via_api_key = caller.via_api_key;
  actor->via_jwt = caller.via_jwt;
  actor->has_user = caller.has_user;
  actor->is_admin = caller.is_admin;
  actor->has_api_key = caller.has_api_key;
  actor->user_id = caller.has_user ? caller.user_id : 0;
  actor->api_key_id = caller.api_key_id;
  std::snprintf(actor->username, sizeof(actor->username), "%.99s", caller.username);
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  actor->library_read_all = request_caller_can(authorization, api_key, "library:read_all");
  actor->library_read_own = request_caller_can(authorization, api_key, "library:read_own");
  actor->library_update_all = request_caller_can(authorization, api_key, "library:update_all");
  if (!caller.auth_enabled || !caller.has_user) {
    actor->archives_read_all = actor->archives_read_own = true;
    actor->archives_update_all = actor->archives_update_own = true;
    actor->queue_update_all = actor->queue_update_own = true;
    actor->queue_read_all = actor->queue_read_own = true;
    return;
  }
  bamauth::DbLock lock;
  bamauth::UserRow user;
  const bool ok = bamauth::load_user_by_id_locked(caller.user_id, user) && user.is_active;
  auto has = [&](const char *perm) { return ok && user.has_permission(perm); };
  actor->archives_read_all = has("archives:read_all");
  actor->archives_read_own = has("archives:read_own");
  actor->archives_update_all = has("archives:update_all");
  actor->archives_update_own = has("archives:update_own");
  actor->queue_update_all = has("queue:update_all");
  actor->queue_update_own = has("queue:update_own");
  actor->queue_read_all = has("queue:read_all");
  actor->queue_read_own = has("queue:read_own");
}

bool projects_cover_gate(httpd_req_t *req, esp_err_t *send_err) {
  if (!bam_auth_auth_enabled()) return true;
  std::string token;
  if (query_value(req, "token", token) && !token.empty()) {
    int64_t uid = 0;
    bool read_all = false;
    const int rc = bam_auth_media_token_access(token.c_str(), "projects:read", "projects:read", &uid, &read_all);
    if (rc == 0) return true;
    if (rc == 401) {
      *send_err = send_error_json(req, 401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token");
      return false;
    }
    *send_err = send_error_json(req, 403, "Missing required permissions: projects:read");
    return false;
  }
  static const char *const perms[] = {"projects:read"};
  return gate_or_respond(req, perms, 1, false, false, nullptr, send_err);
}

esp_err_t projects_read_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/projects");
  int64_t id = 0;
  int mode = 0;  // 0 list, 1 item, 2 templates, 3 bom, 4 cover-image
  if (segs.empty()) {
    mode = 0;
  } else if (segs.size() == 1 && parse_positive_id(segs[0], &id)) {
    mode = 1;
  } else if (segs.size() == 1 && segs[0] == "templates") {
    mode = 2;
  } else if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "bom") {
    mode = 3;
  } else if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "cover-image") {
    mode = 4;
  } else if (segs.size() == 2 && parse_positive_id(segs[0], &id) &&
             (segs[1] == "archives" || segs[1] == "queue" || segs[1] == "file-progress" ||
              segs[1] == "timeline" || segs[1] == "export")) {
    mode = segs[1] == "archives" ? 5
         : segs[1] == "queue" ? 6
         : segs[1] == "file-progress" ? 7
         : segs[1] == "timeline" ? 8
         : 9;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  esp_err_t send_err = ESP_OK;
  if (mode == 4) {
    if (!projects_cover_gate(req, &send_err)) return send_err;
    int status = 500;
    std::string bytes, content_type;
    cJSON *resp = bam_projects_get_cover(id, &bytes, &content_type, &status);
    if (status == 200 && resp == nullptr) {
      httpd_resp_set_type(req, content_type.c_str());
      httpd_resp_set_hdr(req, "Cache-Control", "no-store");
      return httpd_resp_send(req, bytes.empty() ? "" : bytes.data(), bytes.size());
    }
    return send_api_result(req, resp, status, false);
  }
  static const char *const perms[] = {"projects:read"};
  bam_auth_caller_t caller = {};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (mode == 0) {
    std::string status_filter;
    query_value(req, "status", status_filter);
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_list_json(status_filter.c_str(), &actor, &status);
  } else if (mode == 1) {
    resp = bam_projects_get_json(id, &status);
  } else if (mode == 2) {
    resp = bam_projects_templates_json(&status);
  } else if (mode == 3) {
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_bom_list_json(id, &actor, &status);
  } else if (mode == 5) {
    std::string lv, ov;
    int64_t limit = 100, offset = 0;
    if (query_value(req, "limit", lv) && !parse_signed_int_str(lv, &limit)) {
      return send_error_json(req, 422, "Invalid request");
    }
    if (query_value(req, "offset", ov) && !parse_signed_int_str(ov, &offset)) {
      return send_error_json(req, 422, "Invalid request");
    }
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_archives_json(id, limit, offset, &actor, &status);
  } else if (mode == 6) {
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_queue_json(id, &actor, &status);
  } else if (mode == 7) {
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_file_progress_json(id, &actor, &status);
  } else if (mode == 8) {
    std::string lv;
    int64_t limit = 50;
    if (query_value(req, "limit", lv) && !parse_signed_int_str(lv, &limit)) {
      return send_error_json(req, 422, "Invalid request");
    }
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_timeline_json(id, limit, &actor, &status);
  } else if (mode == 9) {
    std::string fmt = "zip";
    query_value(req, "format", fmt);
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    if (fmt == "json") {
      resp = bam_projects_export_json(id, &actor, &status);
    } else {
      std::string zip, filename;
      cJSON *err = bam_projects_export_zip_json(id, &actor, &zip, &filename, &status);
      if (err != nullptr) return send_api_result(req, err, status, false);
      const std::string disp = content_disposition_header("attachment", filename);
      httpd_resp_set_type(req, "application/zip");
      httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
      return httpd_resp_send(req, zip.empty() ? "" : zip.data(), zip.size());
    }
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t projects_create_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/projects");
  int64_t id = 0;
  int mode = 0;  // 0 create, 1 from-template, 2 create-template, 3 bom, 4 cover, 5 add-archives,
                 // 6 remove-archives, 7 add-queue
  int64_t template_id = 0;
  if (!segs.empty() && segs[0] == "import") {
    if (!(segs.size() == 1 || (segs.size() == 2 && segs[1] == "file"))) {
      return send_error_json(req, 404, "Not Found");
    }
    static const char *const import_perms[] = {"projects:create"};
    bam_auth_caller_t import_caller = {};
    esp_err_t import_err = ESP_OK;
    if (!gate_or_respond(req, import_perms, 1, false, false, &import_caller, &import_err)) return import_err;
    bam_projects_actor_t import_actor = {};
    projects_actor_fill(req, import_caller, &import_actor);
    int status = 500;
    cJSON *resp = nullptr;
    if (segs.size() == 1) {
      cJSON *doc = nullptr;
      if (!read_json_object(req, &doc, &import_err)) return import_err;
      resp = bam_projects_import_json(doc, &import_actor, &status);
      cJSON_Delete(doc);
    } else {
      if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
      if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
        return send_error_json(req, 413, "File too large");
      }
      std::string body;
      if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) {
        return send_error_json(req, 400, "Invalid request body");
      }
      MultipartFile part;
      if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part) || !part.found) {
        return send_error_json(req, 400, "Invalid request body");
      }
      resp = bam_projects_import_file_json(reinterpret_cast<const uint8_t *>(part.data), part.size,
                                           part.filename.c_str(), &import_actor, &status);
    }
    return send_api_result(req, resp, status, false);
  }
  if (segs.empty()) {
    mode = 0;
  } else if (segs.size() == 2 && segs[0] == "from-template" && parse_positive_id(segs[1], &template_id)) {
    mode = 1;
  } else if (segs.size() == 2 && parse_positive_id(segs[0], &id)) {
    if (segs[1] == "create-template") mode = 2;
    else if (segs[1] == "bom") mode = 3;
    else if (segs[1] == "cover-image") mode = 4;
    else if (segs[1] == "add-archives") mode = 5;
    else if (segs[1] == "remove-archives") mode = 6;
    else if (segs[1] == "add-queue") mode = 7;
    else return send_error_json(req, 404, "Not Found");
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  esp_err_t send_err = ESP_OK;
  bam_auth_caller_t caller = {};
  const char *perm = (mode == 0 || mode == 1 || mode == 2) ? "projects:create" : "projects:update";
  const char *perms[] = {perm};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (mode == 0) {
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_projects_create_json(doc, &status);
    cJSON_Delete(doc);
  } else if (mode == 1) {
    std::string name;
    query_value(req, "name", name);
    resp = bam_projects_from_template_json(template_id, name.c_str(), &status);
  } else if (mode == 2) {
    resp = bam_projects_create_template_json(id, &status);
  } else if (mode == 3) {
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_bom_create_json(id, doc, &actor, &status);
    cJSON_Delete(doc);
  } else if (mode == 4) {
    if (req->content_len <= 0) return send_error_json(req, 400, "Invalid request body");
    if (static_cast<size_t>(req->content_len) > kMaxArchiveUploadBytes) {
      return send_error_json(req, 413, "File too large");
    }
    std::string body;
    if (!read_body_limit(req, kMaxArchiveUploadBytes, body)) {
      return send_error_json(req, 400, "Invalid request body");
    }
    MultipartFile part;
    if (!parse_multipart_file(get_header(req, "Content-Type"), body, &part) || !part.found) {
      return send_error_json(req, 400, "Invalid request body");
    }
    resp = bam_projects_upload_cover_json(id, reinterpret_cast<const uint8_t *>(part.data), part.size,
                                          part.filename.c_str(), &status);
  } else {
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    if (mode == 5) resp = bam_projects_add_archives_json(id, doc, &actor, &status);
    else if (mode == 6) resp = bam_projects_remove_archives_json(id, doc, &actor, &status);
    else resp = bam_projects_add_queue_json(id, doc, &actor, &status);
    cJSON_Delete(doc);
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t projects_update_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/projects");
  int64_t id = 0, item_id = 0;
  bool bom_mode = false;
  if (segs.size() == 1 && parse_positive_id(segs[0], &id)) {
    bom_mode = false;
  } else if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "bom" &&
             parse_positive_id(segs[2], &item_id)) {
    bom_mode = true;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  static const char *const perms[] = {"projects:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (bom_mode) {
    bam_projects_actor_t actor = {};
    projects_actor_fill(req, caller, &actor);
    resp = bam_projects_bom_update_json(id, item_id, doc, &actor, &status);
  } else {
    resp = bam_projects_update_json(id, doc, &status);
  }
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t projects_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/projects");
  int64_t id = 0, item_id = 0;
  int mode = 0;  // 0 delete project, 1 delete BOM item, 2 delete cover
  if (segs.size() == 1 && parse_positive_id(segs[0], &id)) {
    mode = 0;
  } else if (segs.size() == 3 && parse_positive_id(segs[0], &id) && segs[1] == "bom" &&
             parse_positive_id(segs[2], &item_id)) {
    mode = 1;
  } else if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "cover-image") {
    mode = 2;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  const char *perm = mode == 0 ? "projects:delete" : "projects:update";
  const char *perms[] = {perm};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (mode == 0) resp = bam_projects_delete_json(id, &status);
  else if (mode == 1) resp = bam_projects_bom_delete_json(id, item_id, &status);
  else resp = bam_projects_delete_cover_json(id, &status);
  return send_api_result(req, resp, status, false);
}


// ---- /api/v1/finance (Phase 2c: schema v24) --------------------------------

bool finance_authenticated(httpd_req_t *req, const char *perm, bam_auth_caller_t *caller, esp_err_t *send_err) {
  static const char *const none[] = {nullptr};
  const char *perms[1] = {perm};
  if (!gate_or_respond(req, perm != nullptr ? perms : none, perm != nullptr ? 1 : 0, false, false, caller,
                       send_err)) {
    return false;
  }
  if (!caller->auth_enabled || !caller->via_jwt || !caller->has_user) {
    *send_err = send_error_json(req, 401, "Authentication required");
    return false;
  }
  return true;
}

bool finance_admin_gate(httpd_req_t *req, esp_err_t *send_err) {
  bam_auth_caller_t caller = {};
  if (!finance_authenticated(req, nullptr, &caller, send_err)) return false;
  bamauth::DbLock lock;
  bamauth::UserRow user;
  const bool ok = bamauth::load_user_by_id_locked(caller.user_id, user) && user.is_active;
  const bool allowed = ok && (user.has_permission("cost_centers:read_all") || user.has_permission("cost_centers:modify") ||
                              user.has_permission("cost_centers:create"));
  if (!allowed) {
    *send_err = send_error_json(req, 403, "Missing required permissions for cost center administration");
    return false;
  }
  return true;
}

bool finance_query_limits(httpd_req_t *req, int64_t *limit, int64_t *offset, esp_err_t *send_err) {
  *limit = 50;
  *offset = 0;
  std::string v;
  if (query_value(req, "limit", v)) {
    if (!parse_signed_int_str(v, limit) || *limit < 1 || *limit > 500) {
      *send_err = send_error_json(req, 422, "Invalid request");
      return false;
    }
  }
  if (query_value(req, "offset", v)) {
    if (!parse_signed_int_str(v, offset) || *offset < 0) {
      *send_err = send_error_json(req, 422, "Invalid request");
      return false;
    }
  }
  return true;
}

esp_err_t finance_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/finance");
  esp_err_t send_err = ESP_OK;
  int64_t id = 0;
  int status = 500;
  cJSON *resp = nullptr;
  if (segs.size() == 2 && segs[0] == "me" && segs[1] == "transactions") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:read_own", &caller, &send_err)) return send_err;
    int64_t limit = 50, offset = 0;
    if (!finance_query_limits(req, &limit, &offset, &send_err)) return send_err;
    resp = bam_finance_my_transactions_json(caller.user_id, limit, offset, &status);
  } else if (segs.size() == 1 && segs[0] == "transactions") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:read_all", &caller, &send_err)) return send_err;
    int64_t limit = 50, offset = 0;
    if (!finance_query_limits(req, &limit, &offset, &send_err)) return send_err;
    bool has_uid = false;
    int64_t uid = 0;
    std::string uv;
    if (query_value(req, "user_id", uv)) {
      if (!parse_signed_int_str(uv, &uid)) return send_error_json(req, 422, "Invalid request");
      has_uid = true;
    }
    resp = bam_finance_all_transactions_json(limit, offset, has_uid, uid, &status);
  } else if (segs.size() == 3 && segs[0] == "users" && parse_positive_id(segs[1], &id) &&
             segs[2] == "transactions") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:read_all", &caller, &send_err)) return send_err;
    int64_t limit = 50, offset = 0;
    if (!finance_query_limits(req, &limit, &offset, &send_err)) return send_err;
    resp = bam_finance_user_transactions_json(id, limit, offset, &status);
  } else if (segs.size() == 2 && segs[0] == "me" && segs[1] == "balance") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:read_own", &caller, &send_err)) return send_err;
    resp = bam_finance_me_balance_json(caller.user_id, &status);
  } else if (segs.size() == 3 && segs[0] == "users" && parse_positive_id(segs[1], &id) && segs[2] == "balance") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:read_all", &caller, &send_err)) return send_err;
    resp = bam_finance_user_balance_json(id, &status);
  } else if (segs.size() == 2 && segs[0] == "cost-centers" && segs[1] == "mine") {
    static const char *const none[] = {nullptr};
    bam_auth_caller_t caller = {};
    if (!gate_or_respond(req, none, 0, false, false, &caller, &send_err)) return send_err;
    if (!caller.auth_enabled) return send_error_json(req, 401, "Authentication required");
    if (caller.via_api_key) {
      const std::string authorization = get_header(req, "Authorization");
      const std::string api_key = get_header(req, "X-API-Key");
      if (!request_caller_can(authorization, api_key, "queue:create")) {
        return send_error_json(req, 403, "API key cannot queue prints");
      }
      if (!caller.has_user) {
        cJSON *arr = cJSON_CreateArray();
        return send_api_result(req, arr, 200, false);
      }
    }
    if (!caller.has_user) return send_error_json(req, 401, "Authentication required");
    resp = bam_finance_my_cost_centers_json(caller.user_id, &status);
  } else if (segs.size() == 1 && segs[0] == "cost-centers") {
    if (!finance_admin_gate(req, &send_err)) return send_err;
    bool include_inactive = false;
    std::string v;
    if (query_value(req, "include_inactive", v) && !parse_bool_query_value(v, &include_inactive)) {
      return send_error_json(req, 422, "Invalid request");
    }
    resp = bam_finance_cost_centers_list_json(include_inactive, &status);
  } else if (segs.size() == 2 && segs[0] == "cost-centers" && parse_positive_id(segs[1], &id)) {
    if (!finance_admin_gate(req, &send_err)) return send_err;
    resp = bam_finance_cost_center_get_json(id, &status);
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t finance_post_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/finance");
  esp_err_t send_err = ESP_OK;
  int64_t id = 0;
  int status = 500;
  cJSON *resp = nullptr;
  if (segs.size() == 2 && segs[0] == "transactions" && segs[1] == "manual") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_finance_manual_print_json(doc, caller.user_id, &status);
    cJSON_Delete(doc);
  } else if (segs.size() == 1 && segs[0] == "rebuild-balance-ledger") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
    resp = bam_finance_rebuild_ledger_json(&status);
  } else if (segs.size() == 3 && segs[0] == "users" && parse_positive_id(segs[1], &id) &&
             (segs[2] == "deposit" || segs[2] == "withdraw")) {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_finance_adjust_balance_json(id, caller.user_id, segs[2] == "withdraw", doc, &status);
    cJSON_Delete(doc);
  } else if (segs.size() == 1 && segs[0] == "cost-centers") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:create", &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_finance_cost_center_create_json(doc, &status);
    cJSON_Delete(doc);
  } else if (segs.size() == 3 && segs[0] == "cost-centers" && parse_positive_id(segs[1], &id) &&
             segs[2] == "members") {
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_finance_cost_center_member_upsert_json(id, doc, &status);
    cJSON_Delete(doc);
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t finance_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/finance");
  int64_t id = 0;
  if (segs.size() == 2 && segs[0] == "transactions" && parse_positive_id(segs[1], &id)) {
    esp_err_t send_err = ESP_OK;
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_finance_update_transaction_json(id, doc, &status);
    cJSON_Delete(doc);
    return send_api_result(req, resp, status, false);
  }
  if (!(segs.size() >= 2 && segs[0] == "cost-centers" && parse_positive_id(segs[1], &id))) {
    return send_error_json(req, 404, "Not Found");
  }
  bool budgets = segs.size() == 3 && segs[2] == "budgets";
  if (!(segs.size() == 2 || budgets)) return send_error_json(req, 404, "Not Found");
  esp_err_t send_err = ESP_OK;
  bam_auth_caller_t caller = {};
  if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = budgets ? bam_finance_cost_center_budgets_json(id, doc, &status)
                        : bam_finance_cost_center_update_json(id, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t finance_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/finance");
  int64_t id = 0, uid = 0;
  int mode = -1;
  if (segs.size() == 2 && segs[0] == "transactions" && parse_positive_id(segs[1], &id)) {
    esp_err_t send_err = ESP_OK;
    bam_auth_caller_t caller = {};
    if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_finance_delete_transaction_json(id, &status);
    return send_api_result(req, resp, status, false);
  }
  if (segs.size() == 2 && segs[0] == "cost-centers" && parse_positive_id(segs[1], &id)) {
    mode = 0;
  } else if (segs.size() == 4 && segs[0] == "cost-centers" && parse_positive_id(segs[1], &id) &&
             segs[2] == "members" && parse_positive_id(segs[3], &uid)) {
    mode = 1;
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  esp_err_t send_err = ESP_OK;
  bam_auth_caller_t caller = {};
  if (!finance_authenticated(req, "cost_centers:modify", &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = mode == 0 ? bam_finance_cost_center_delete_json(id, &status)
                          : bam_finance_cost_center_member_remove_json(id, uid, &status);
  return send_api_result(req, resp, status, false);
}

// ---- Phase 3: notifications, templates, user email preferences -------------

bool parse_query_int(const std::string &value, int *out) {
  if (value.empty() || out == nullptr) return false;
  char *end = nullptr;
  const long parsed = std::strtol(value.c_str(), &end, 10);
  if (end == value.c_str() || *end != '\0') return false;
  *out = static_cast<int>(parsed);
  return true;
}

bool notification_send_gate(httpd_req_t *req, bam_auth_caller_t *caller, esp_err_t *send_err) {
  const std::string authorization = get_header(req, "Authorization");
  const std::string api_key = get_header(req, "X-API-Key");
  int status = 500;
  bool www = false;
  char detail[256] = "";
  if (!bam_auth_authorize_notification_send(authorization.c_str(), api_key.c_str(), caller, &status, &www, detail,
                                            sizeof(detail))) {
    *send_err = send_auth_failure(req, status, detail[0] != '\0' ? detail : "Forbidden", www);
    return false;
  }
  return true;
}

esp_err_t notifications_providers_handler(httpd_req_t *req) {
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (req->method == HTTP_GET) {
    static const char *const perms[] = {"notifications:read"};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_notifications_providers_list_json(&caller, &status);
    return send_api_result(req, resp, status, false);
  }
  static const char *const perms[] = {"notifications:create"};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_provider_create_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_provider_item_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/notifications");
  int64_t provider_id = 0;
  const bool single = segs.size() == 1 && parse_positive_id(segs[0], &provider_id);
  const bool test = segs.size() == 2 && parse_positive_id(segs[0], &provider_id) && segs[1] == "test";
  if (!single && !test) return send_error_json(req, 404, "Not Found");
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  cJSON *resp = nullptr;
  int status = 500;
  if (test) {
    static const char *const perms[] = {"notifications:update"};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    resp = bam_notifications_provider_test_json(&caller, provider_id, &status);
  } else if (req->method == HTTP_GET) {
    static const char *const perms[] = {"notifications:read"};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    resp = bam_notifications_provider_get_json(&caller, provider_id, &status);
  } else if (req->method == HTTP_PATCH) {
    static const char *const perms[] = {"notifications:update"};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_notifications_provider_update_json(&caller, provider_id, doc, &status);
    cJSON_Delete(doc);
  } else {
    static const char *const perms[] = {"notifications:delete"};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    resp = bam_notifications_provider_delete_json(&caller, provider_id, &status);
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_test_config_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notifications:create"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_test_config_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_test_all_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notifications:update"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_test_all_json(&caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_logs_handler(httpd_req_t *req) {
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (req->method == HTTP_GET) {
    static const char *const perms[] = {"notifications:read"};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    std::string v;
    int limit = 100, offset = 0, days = 7, success_filter = -1;
    if (query_value(req, "limit", v) && (!parse_query_int(v, &limit) || limit < 1 || limit > 500)) {
      return send_error_json(req, 422, "Invalid request");
    }
    if (query_value(req, "offset", v) && (!parse_query_int(v, &offset) || offset < 0)) {
      return send_error_json(req, 422, "Invalid request");
    }
    bool has_provider = false;
    int64_t provider_id = 0;
    if (query_value(req, "provider_id", v)) {
      if (!parse_positive_id(v, &provider_id)) return send_error_json(req, 422, "Invalid request");
      has_provider = true;
    }
    if (query_value(req, "success", v)) {
      if (v == "true") success_filter = 1;
      else if (v == "false") success_filter = 0;
      else return send_error_json(req, 422, "Invalid request");
    }
    if (query_value(req, "days", v) && (!parse_query_int(v, &days) || days < 1 || days > 90)) {
      return send_error_json(req, 422, "Invalid request");
    }
    std::string event_type;
    const bool has_event = query_value(req, "event_type", event_type);
    int status = 500;
    cJSON *resp = bam_notifications_logs_list_json(&caller, limit, offset, has_provider, provider_id,
                                                   has_event ? event_type.c_str() : nullptr, success_filter, days,
                                                   &status);
    return send_api_result(req, resp, status, false);
  }
  static const char *const perms[] = {"notifications:delete"};
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  std::string v;
  int older_than_days = 30;
  if (query_value(req, "older_than_days", v) &&
      (!parse_query_int(v, &older_than_days) || older_than_days < 1)) {
    return send_error_json(req, 422, "Invalid request");
  }
  int status = 500;
  cJSON *resp = bam_notifications_logs_clear_json(&caller, older_than_days, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_logs_stats_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notifications:read"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  std::string v;
  int days = 7;
  if (query_value(req, "days", v) && (!parse_query_int(v, &days) || days < 1 || days > 90)) {
    return send_error_json(req, 422, "Invalid request");
  }
  int status = 500;
  cJSON *resp = bam_notifications_logs_stats_json(&caller, days, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_app_message_handler(httpd_req_t *req) {
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!notification_send_gate(req, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_app_message_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_app_channels_handler(httpd_req_t *req) {
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!notification_send_gate(req, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_app_channels_json(&caller, &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t notifications_photo_handler(httpd_req_t *req) {
  (void)req;
  return send_error_json(req, 404, "Photo not found");
}

esp_err_t notification_templates_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notification_templates:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_templates_list_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t notification_templates_variables_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notification_templates:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_template_variables_json(&status);
  return send_api_result(req, resp, status, false);
}

esp_err_t notification_templates_preview_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notification_templates:read"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_template_preview_json(doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t notification_templates_item_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/notification-templates");
  int64_t template_id = 0;
  const bool item = segs.size() == 1 && parse_positive_id(segs[0], &template_id);
  const bool reset = segs.size() == 2 && parse_positive_id(segs[0], &template_id) && segs[1] == "reset";
  if (!item && !reset) return send_error_json(req, 404, "Not Found");
  esp_err_t send_err = ESP_OK;
  if (req->method == HTTP_GET && item) {
    static const char *const perms[] = {"notification_templates:read"};
    if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_notifications_template_get_json(template_id, &status);
    return send_api_result(req, resp, status, false);
  }
  static const char *const perms[] = {"notification_templates:update"};
  if (!gate_or_respond(req, perms, 1, false, false, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (req->method == HTTP_PUT && item) {
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_notifications_template_update_json(template_id, doc, &status);
    cJSON_Delete(doc);
  } else if (req->method == HTTP_POST && reset) {
    resp = bam_notifications_template_reset_json(template_id, &status);
  } else {
    return send_error_json(req, 404, "Not Found");
  }
  return send_api_result(req, resp, status, false);
}

esp_err_t user_notifications_preferences_handler(httpd_req_t *req) {
  static const char *const perms[] = {"notifications:user_email"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  if (req->method == HTTP_GET) {
    int status = 500;
    cJSON *resp = bam_notifications_user_prefs_get_json(&caller, &status);
    return send_api_result(req, resp, status, false);
  }
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_notifications_user_prefs_put_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

// ---- Phase-1e rest: OIDC providers, LDAP, long-lived tokens ----------------

esp_err_t auth_oidc_provider_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_oidc_provider_create_json(doc, &status);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_oidc_provider_path_handler(httpd_req_t *req) {
  const std::vector<std::string> segs =
      path_segments_after(request_path(req), "/api/v1/auth/oidc/providers");
  int64_t provider_id = 0;
  const bool single = segs.size() == 1 && parse_positive_id(segs[0], &provider_id);
  const bool icon = segs.size() == 2 && parse_positive_id(segs[0], &provider_id) && segs[1] == "icon";
  if (req->method == HTTP_GET) {
    if (icon) return send_error_json(req, 404, "No icon");
    return send_error_json(req, 404, "Not Found");
  }
  if (req->method == HTTP_DELETE && icon) {
    static const char *const perms[] = {"settings:update"};
    esp_err_t send_err = ESP_OK;
    if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
    return send_auth_result(req, nullptr, 204, false);
  }
  if (!single) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = nullptr;
  if (req->method == HTTP_PUT) {
    cJSON *doc = nullptr;
    if (!read_json_object(req, &doc, &send_err)) return send_err;
    resp = bam_auth_oidc_provider_update_json(provider_id, doc, &status);
    cJSON_Delete(doc);
  } else {
    resp = bam_auth_oidc_provider_delete_json(provider_id, &status);
  }
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_oidc_links_get_handler(httpd_req_t *req) {
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_oidc_links_json(auth.c_str(), &status, &www);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_oidc_link_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/auth/oidc/links");
  int64_t provider_id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &provider_id))) return send_error_json(req, 404, "Not Found");
  const std::string auth = get_header(req, "Authorization");
  int status = 500;
  bool www = false;
  cJSON *resp = bam_auth_oidc_link_remove_json(auth.c_str(), provider_id, &status, &www);
  return send_auth_result(req, resp, status, www);
}

esp_err_t auth_oidc_deferred_handler(httpd_req_t *req) {
  (void)req;
  return send_error_json(req, 503, "OIDC login is not implemented on this device yet");
}

esp_err_t auth_ldap_test_handler(httpd_req_t *req) {
  static const char *const perms[] = {"settings:update"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (req->content_len > 0) {
    if (!read_json_object(req, &doc, &send_err)) return send_err;
  }
  int status = 500;
  cJSON *resp = bam_auth_ldap_test_json(doc, &status);
  if (doc != nullptr) cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_ldap_search_handler(httpd_req_t *req) {
  static const char *const perms[] = {"users:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  std::string q;
  query_value(req, "q", q);
  int status = 500;
  cJSON *resp = bam_auth_ldap_search_json(q.c_str(), &status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_ldap_provision_handler(httpd_req_t *req) {
  static const char *const perms[] = {"users:create"};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, true, nullptr, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_ldap_provision_json(doc, &status);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_tokens_create_handler(httpd_req_t *req) {
  static const char *const perms[] = {"camera:view"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_tokens_create_json(&caller, doc, &status);
  cJSON_Delete(doc);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_tokens_list_handler(httpd_req_t *req) {
  static const char *const perms[] = {"camera:view"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  std::string v;
  bool has_user = false;
  int64_t user_id = 0;
  if (query_value(req, "user_id", v)) {
    if (!parse_positive_id(v, &user_id)) return send_error_json(req, 422, "Invalid request");
    has_user = true;
  }
  int status = 500;
  cJSON *resp = bam_auth_tokens_list_json(&caller, has_user, user_id, &status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_tokens_all_handler(httpd_req_t *req) {
  static const char *const perms[] = {"camera:view"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_tokens_all_json(&caller, &status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t auth_token_revoke_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/auth/tokens");
  int64_t token_id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &token_id))) return send_error_json(req, 404, "Not Found");
  static const char *const perms[] = {"camera:view"};
  bam_auth_caller_t caller = {};
  esp_err_t send_err = ESP_OK;
  if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_auth_token_revoke_json(&caller, token_id, &status);
  return send_auth_result(req, resp, status, false);
}

esp_err_t register_uri(httpd_handle_t h, const char *uri, httpd_method_t method,
                       esp_err_t (*handler)(httpd_req_t *)) {
  httpd_uri_t u = {};
  u.uri = uri;
  u.method = method;
  u.handler = handler;
  const esp_err_t err = httpd_register_uri_handler(h, &u);
  if (err != ESP_OK) ESP_LOGE(TAG, "register %s failed: %s", uri, esp_err_to_name(err));
  return err;
}

esp_err_t register_ws_uri(httpd_handle_t h, const char *uri, esp_err_t (*handler)(httpd_req_t *),
                          esp_err_t (*pre_handshake)(httpd_req_t *)) {
  httpd_uri_t u = {};
  u.uri = uri;
  u.method = HTTP_GET;
  u.handler = handler;
  u.is_websocket = true;
#ifdef CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
  u.ws_pre_handshake_cb = pre_handshake;
#else
  (void)pre_handshake;
#endif
  const esp_err_t err = httpd_register_uri_handler(h, &u);
  if (err != ESP_OK) ESP_LOGE(TAG, "register %s failed: %s", uri, esp_err_to_name(err));
  return err;
}

}  // namespace

esp_err_t print_log_get_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/print-log");
  int64_t id = 0;
  if (segs.size() == 2 && parse_positive_id(segs[0], &id) && segs[1] == "thumbnail") {
    OwnershipAccess access = {};
    esp_err_t send_err = ESP_OK;
    if (!archive_thumbnail_access(req, &access, &send_err)) return send_err;
    std::string bytes;
    int st = 404;
    if (!bam_print_log_thumbnail(id, access.read_all, access.user_id > 0 ? access.user_id : 0, &access.caller,
                                 &bytes, &st)) {
      if (st == 503) return send_error_json(req, 503, "Archive storage not ready");
      if (st == 410) return send_error_json(req, 404, "Thumbnail file not found");
      return send_error_json(req, 404, "Thumbnail not found");
    }
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, bytes.data(), bytes.size());
  }
  if (!segs.empty()) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:read_all", "archives:read_own", &access, &send_err)) return send_err;
  auto query_decoded = [&req](const char *name, bool *present) -> std::string {
    std::string raw;
    if (!query_value(req, name, raw)) {
      *present = false;
      return "";
    }
    *present = true;
    return url_decode_path(raw);
  };
  auto query_int = [&req](const char *name, bool *present, int64_t *out) -> bool {
    std::string v;
    if (!query_value(req, name, v)) {
      *present = false;
      return true;
    }
    *present = true;
    v = bamauth::trim_copy(v);
    if (!v.empty() && v[0] == '+') v.erase(0, 1);
    return parse_signed_int_str(v, out);
  };
  bool has_search = false, has_printer = false, has_user = false, has_status = false;
  bool has_from = false, has_to = false, has_limit = false, has_offset = false, has_sort_by = false;
  bool has_sort_dir = false;
  const std::string search = query_decoded("search", &has_search);
  int64_t printer_id = 0;
  if (!query_int("printer_id", &has_printer, &printer_id)) return send_error_json(req, 422, "Invalid request");
  const std::string created_by = query_decoded("created_by_username", &has_user);
  const std::string st_filter = query_decoded("status", &has_status);
  const std::string date_from = query_decoded("date_from", &has_from);
  const std::string date_to = query_decoded("date_to", &has_to);
  int64_t limit64 = 50, offset64 = 0;
  if (!query_int("limit", &has_limit, &limit64) || !query_int("offset", &has_offset, &offset64)) {
    return send_error_json(req, 422, "Invalid request");
  }
  const std::string sort_by = query_decoded("sort_by", &has_sort_by);
  const std::string sort_dir = query_decoded("sort_dir", &has_sort_dir);
  if (limit64 < 1 || limit64 > 500 || offset64 < 0) return send_error_json(req, 422, "Invalid request");
  const std::string sb = has_sort_by ? sort_by : "date";
  const std::string sd = has_sort_dir ? sort_dir : "desc";
  if (sd != "asc" && sd != "desc") return send_error_json(req, 422, "Invalid request");
  const int64_t owner = access.read_all ? 0 : (access.user_id > 0 ? access.user_id : -1);
  int status = 500;
  cJSON *resp = bam_print_log_list_json(has_search ? search.c_str() : nullptr, has_printer, printer_id,
                                        has_user ? created_by.c_str() : nullptr,
                                        has_status ? st_filter.c_str() : nullptr,
                                        has_from ? date_from.c_str() : nullptr,
                                        has_to ? date_to.c_str() : nullptr, static_cast<int>(limit64),
                                        static_cast<int>(offset64), sb.c_str(), sd.c_str(), owner, &access.caller,
                                        &status);
  return send_api_result(req, resp, status, false);
}

esp_err_t print_log_patch_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/print-log");
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:update_all", "archives:update_own", &access, &send_err)) return send_err;
  cJSON *doc = nullptr;
  if (!read_json_object(req, &doc, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_print_log_patch_json(id, doc, access.read_all, access.user_id > 0 ? access.user_id : 0,
                                         &access.caller, &status);
  cJSON_Delete(doc);
  return send_api_result(req, resp, status, false);
}

esp_err_t print_log_delete_handler(httpd_req_t *req) {
  const std::vector<std::string> segs = path_segments_after(request_path(req), "/api/v1/print-log");
  if (segs.empty()) {
    static const char *const perms[] = {"archives:delete_all"};
    esp_err_t send_err = ESP_OK;
    bam_auth_caller_t caller = {};
    if (!gate_or_respond(req, perms, 1, false, false, &caller, &send_err)) return send_err;
    int status = 500;
    cJSON *resp = bam_print_log_clear_json(&caller, &status);
    return send_api_result(req, resp, status, false);
  }
  int64_t id = 0;
  if (!(segs.size() == 1 && parse_positive_id(segs[0], &id))) return send_error_json(req, 404, "Not Found");
  OwnershipAccess access = {};
  esp_err_t send_err = ESP_OK;
  if (!ownership_gate(req, "archives:delete_all", "archives:delete_own", &access, &send_err)) return send_err;
  int status = 500;
  cJSON *resp = bam_print_log_delete_json(id, access.read_all, access.user_id > 0 ? access.user_id : 0,
                                          &access.caller, &status);
  return send_api_result(req, resp, status, false);
}

extern "C" esp_err_t bam_http_start(bam_runtime_info_t *runtime) {
  if (runtime == nullptr) return ESP_ERR_INVALID_ARG;
  s_runtime = runtime;

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = BAM_HTTP_PORT;
  cfg.stack_size = 16384;  // auth handlers hash passwords (PBKDF2) and parse JSON
  cfg.lru_purge_enable = true;
  cfg.max_uri_handlers = 340;  // 250+ routes incl. exact + wildcard aliases
  cfg.max_open_sockets = 10;  // HTTP + up to 8 realtime /api/v1/ws clients
  esp_err_t err = httpd_start(&s_httpd, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
    return err;
  }
  bam_ws_hub_init(s_httpd);
  bam_domain_set_event_callback(bam_ws_broadcast_json);

  register_uri(s_httpd, "/api/health", HTTP_GET, health_get_handler);
  register_uri(s_httpd, "/api/v1/settings", HTTP_GET, settings_get_handler);
  register_uri(s_httpd, "/api/v1/settings/", HTTP_GET, settings_get_handler);
  register_uri(s_httpd, "/api/v1/settings", HTTP_PUT, settings_update_handler);
  register_uri(s_httpd, "/api/v1/settings/", HTTP_PUT, settings_update_handler);
  register_uri(s_httpd, "/api/v1/settings", HTTP_PATCH, settings_update_handler);
  register_uri(s_httpd, "/api/v1/settings/", HTTP_PATCH, settings_update_handler);
  // Settings -> BuddySearch configuration + mDNS discovery.
  register_uri(s_httpd, "/api/v1/buddysearch/config", HTTP_GET, buddysearch_config_get_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config/", HTTP_GET, buddysearch_config_get_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config", HTTP_PUT, buddysearch_config_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config/", HTTP_PUT, buddysearch_config_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config", HTTP_PATCH, buddysearch_config_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config/", HTTP_PATCH, buddysearch_config_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config", HTTP_POST, buddysearch_config_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/config/", HTTP_POST, buddysearch_config_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/scan", HTTP_POST, buddysearch_scan_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/scan/", HTTP_POST, buddysearch_scan_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/search", HTTP_POST, buddysearch_search_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/search/", HTTP_POST, buddysearch_search_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations", HTTP_GET, buddysearch_locations_get_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations/", HTTP_GET, buddysearch_locations_get_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations", HTTP_PUT, buddysearch_locations_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations/", HTTP_PUT, buddysearch_locations_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations", HTTP_PATCH, buddysearch_locations_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations/", HTTP_PATCH, buddysearch_locations_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations", HTTP_POST, buddysearch_locations_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations/", HTTP_POST, buddysearch_locations_update_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations/pull", HTTP_POST, buddysearch_locations_pull_handler);
  register_uri(s_httpd, "/api/v1/buddysearch/locations/pull/", HTTP_POST, buddysearch_locations_pull_handler);
  register_uri(s_httpd, "/api/v1/auth/status", HTTP_GET, auth_status_get_handler);
  register_uri(s_httpd, "/api/v1/auth/advanced-auth/status", HTTP_GET, auth_advanced_status_get_handler);
  register_uri(s_httpd, "/api/v1/auth/ldap/status", HTTP_GET, auth_ldap_status_get_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/providers", HTTP_GET, auth_oidc_public_providers_get_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/providers/all", HTTP_GET, auth_oidc_all_providers_get_handler);
  register_uri(s_httpd, "/api/v1/auth/setup", HTTP_POST, auth_setup_post_handler);
  register_uri(s_httpd, "/api/v1/auth/login", HTTP_POST, auth_login_post_handler);
  register_uri(s_httpd, "/api/v1/auth/me", HTTP_GET, auth_me_get_handler);
  register_uri(s_httpd, "/api/v1/auth/logout", HTTP_POST, auth_logout_post_handler);
  register_uri(s_httpd, "/api/v1/auth/disable", HTTP_POST, auth_disable_post_handler);
  // Phase-1e: opaque ws/media tokens (verified by the Phase-2c WS/media routes).
  register_uri(s_httpd, "/api/v1/auth/ws-token", HTTP_POST, auth_ws_token_post_handler);
  register_uri(s_httpd, "/api/v1/auth/media-token", HTTP_POST, auth_media_token_post_handler);
  // Phase-2c realtime WebSocket: /api/v1/ws?token=<ws-token> (see ws_hub.h).
  register_ws_uri(s_httpd, "/api/v1/ws", bam_ws_handler, bam_ws_pre_handshake);
  // Phase-1d TOTP 2FA.
  register_uri(s_httpd, "/api/v1/auth/2fa/status", HTTP_GET, auth_2fa_status_get_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/totp/setup", HTTP_POST, auth_2fa_totp_setup_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/totp/enable", HTTP_POST, auth_2fa_totp_enable_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/totp/disable", HTTP_POST, auth_2fa_totp_disable_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/totp/regenerate-backup-codes", HTTP_POST,
               auth_2fa_totp_regenerate_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/verify", HTTP_POST, auth_2fa_verify_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/admin/*", HTTP_DELETE, auth_2fa_admin_disable_handler);
  // Phase-1e rest: SMTP, password reset, email OTP and TOTP encryption status.
  register_uri(s_httpd, "/api/v1/auth/smtp", HTTP_GET, auth_smtp_get_handler);
  register_uri(s_httpd, "/api/v1/auth/smtp", HTTP_POST, auth_smtp_set_handler);
  register_uri(s_httpd, "/api/v1/auth/smtp/test", HTTP_POST, auth_smtp_test_handler);
  register_uri(s_httpd, "/api/v1/auth/advanced-auth/enable", HTTP_POST, auth_advanced_auth_post_handler);
  register_uri(s_httpd, "/api/v1/auth/advanced-auth/disable", HTTP_POST, auth_advanced_auth_post_handler);
  register_uri(s_httpd, "/api/v1/auth/encryption-status", HTTP_GET, auth_encryption_status_get_handler);
  register_uri(s_httpd, "/api/v1/auth/forgot-password", HTTP_POST, auth_forgot_password_handler);
  register_uri(s_httpd, "/api/v1/auth/forgot-password/confirm", HTTP_POST,
               auth_forgot_password_confirm_handler);
  register_uri(s_httpd, "/api/v1/auth/reset-password", HTTP_POST, auth_reset_password_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/email/enable", HTTP_POST, auth_2fa_email_enable_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/email/enable/confirm", HTTP_POST,
               auth_2fa_email_enable_confirm_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/email/disable", HTTP_POST, auth_2fa_email_disable_post_handler);
  register_uri(s_httpd, "/api/v1/auth/2fa/email/send", HTTP_POST, auth_2fa_email_send_post_handler);

  // Phase-2 domain APIs: printers + inventory locations/spools.
  register_uri(s_httpd, "/api/v1/printers", HTTP_GET, printers_list_handler);
  register_uri(s_httpd, "/api/v1/printers/", HTTP_GET, printers_list_handler);
  register_uri(s_httpd, "/api/v1/printers", HTTP_POST, printers_create_handler);
  register_uri(s_httpd, "/api/v1/printers/", HTTP_POST, printers_create_handler);
  register_uri(s_httpd, "/api/v1/printers/camera/stream-token", HTTP_POST,
               printer_camera_stream_token_post_handler);
  register_uri(s_httpd, "/api/v1/printers/*", HTTP_GET, printers_get_handler);
  register_uri(s_httpd, "/api/v1/printers/*", HTTP_PATCH, printers_patch_handler);
  register_uri(s_httpd, "/api/v1/printers/*", HTTP_DELETE, printers_delete_handler);

  register_uri(s_httpd, "/api/v1/inventory/locations", HTTP_GET, locations_list_handler);
  register_uri(s_httpd, "/api/v1/inventory/locations/", HTTP_GET, locations_list_handler);
  register_uri(s_httpd, "/api/v1/inventory/locations", HTTP_POST, locations_create_handler);
  register_uri(s_httpd, "/api/v1/inventory/locations/", HTTP_POST, locations_create_handler);
  register_uri(s_httpd, "/api/v1/inventory/locations/*", HTTP_PATCH, locations_patch_handler);
  register_uri(s_httpd, "/api/v1/inventory/locations/*", HTTP_DELETE, locations_delete_handler);

  register_uri(s_httpd, "/api/v1/inventory/spools", HTTP_GET, spools_list_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools/", HTTP_GET, spools_list_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools", HTTP_POST, spools_create_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools/", HTTP_POST, spools_create_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools/*", HTTP_GET, spools_get_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools/*", HTTP_PATCH, spools_patch_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools/*", HTTP_DELETE, spools_delete_handler);
  register_uri(s_httpd, "/api/v1/inventory/spools/*", HTTP_POST, spools_action_post_handler);

  // Phase-2b: filament catalog + AMS slot assignments.
  register_uri(s_httpd, "/api/v1/filament-catalog", HTTP_GET, filaments_list_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/", HTTP_GET, filaments_list_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog", HTTP_POST, filaments_create_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/", HTTP_POST, filaments_create_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/seed-defaults", HTTP_POST, filaments_seed_defaults_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/calculate-cost", HTTP_POST, filaments_calculate_cost_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/*", HTTP_GET, filaments_get_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/*", HTTP_PATCH, filaments_patch_handler);
  register_uri(s_httpd, "/api/v1/filament-catalog/*", HTTP_DELETE, filaments_delete_handler);
  register_uri(s_httpd, "/api/v1/inventory/assignments", HTTP_GET, assignments_list_handler);
  register_uri(s_httpd, "/api/v1/inventory/assignments/", HTTP_GET, assignments_list_handler);
  register_uri(s_httpd, "/api/v1/inventory/assignments", HTTP_POST, assignments_create_handler);
  register_uri(s_httpd, "/api/v1/inventory/assignments/", HTTP_POST, assignments_create_handler);
  register_uri(s_httpd, "/api/v1/inventory/assignments/*", HTTP_DELETE, assignments_delete_handler);

  // Phase-2b: printer locations (styled groups unioned with printers.location).
  register_uri(s_httpd, "/api/v1/printer-locations", HTTP_GET, printer_locations_list_handler);
  register_uri(s_httpd, "/api/v1/printer-locations/", HTTP_GET, printer_locations_list_handler);
  register_uri(s_httpd, "/api/v1/printer-locations", HTTP_POST, printer_locations_create_handler);
  register_uri(s_httpd, "/api/v1/printer-locations/", HTTP_POST, printer_locations_create_handler);
  register_uri(s_httpd, "/api/v1/printer-locations", HTTP_PATCH, printer_locations_update_handler);
  register_uri(s_httpd, "/api/v1/printer-locations/", HTTP_PATCH, printer_locations_update_handler);
  register_uri(s_httpd, "/api/v1/printer-locations/delete", HTTP_POST, printer_locations_delete_handler);
  register_uri(s_httpd, "/api/v1/printer-locations/assign", HTTP_POST, printer_locations_assign_handler);

  // Phase-2c: maintenance tracking (/api/v1/maintenance/*).
  register_uri(s_httpd, "/api/v1/maintenance/types", HTTP_GET, maintenance_types_list_handler);
  register_uri(s_httpd, "/api/v1/maintenance/types/", HTTP_GET, maintenance_types_list_handler);
  register_uri(s_httpd, "/api/v1/maintenance/types", HTTP_POST, maintenance_types_create_handler);
  register_uri(s_httpd, "/api/v1/maintenance/types/", HTTP_POST, maintenance_types_create_handler);
  register_uri(s_httpd, "/api/v1/maintenance/types/restore-defaults", HTTP_POST,
               maintenance_restore_defaults_handler);
  register_uri(s_httpd, "/api/v1/maintenance/types/*", HTTP_PATCH, maintenance_types_patch_handler);
  register_uri(s_httpd, "/api/v1/maintenance/types/*", HTTP_DELETE, maintenance_types_delete_handler);
  register_uri(s_httpd, "/api/v1/maintenance/overview", HTTP_GET, maintenance_overview_handler);
  register_uri(s_httpd, "/api/v1/maintenance/summary", HTTP_GET, maintenance_summary_handler);
  register_uri(s_httpd, "/api/v1/maintenance/log/export", HTTP_GET, maintenance_log_export_handler);
  register_uri(s_httpd, "/api/v1/maintenance/printers/*", HTTP_GET, maintenance_printers_get_handler);
  register_uri(s_httpd, "/api/v1/maintenance/printers/*", HTTP_POST, maintenance_printers_post_handler);
  register_uri(s_httpd, "/api/v1/maintenance/printers/*", HTTP_PATCH, maintenance_printers_patch_handler);
  register_uri(s_httpd, "/api/v1/maintenance/printers/*", HTTP_DELETE, maintenance_log_delete_handler);
  register_uri(s_httpd, "/api/v1/maintenance/items/*", HTTP_GET, maintenance_items_get_handler);
  register_uri(s_httpd, "/api/v1/maintenance/items/*", HTTP_PATCH, maintenance_items_patch_handler);
  register_uri(s_httpd, "/api/v1/maintenance/items/*", HTTP_DELETE, maintenance_items_delete_handler);
  register_uri(s_httpd, "/api/v1/maintenance/items/*", HTTP_POST, maintenance_items_post_handler);
  register_uri(s_httpd, "/api/v1/maintenance/log", HTTP_DELETE, maintenance_log_delete_handler);
  register_uri(s_httpd, "/api/v1/maintenance/log/*", HTTP_DELETE, maintenance_log_delete_handler);

  // Phase-2c: external sidebar links (CRUD + reorder; icon upload / badge deferred).
  register_uri(s_httpd, "/api/v1/external-links", HTTP_GET, external_links_list_handler);
  register_uri(s_httpd, "/api/v1/external-links/", HTTP_GET, external_links_list_handler);
  register_uri(s_httpd, "/api/v1/external-links", HTTP_POST, external_links_create_handler);
  register_uri(s_httpd, "/api/v1/external-links/", HTTP_POST, external_links_create_handler);
  register_uri(s_httpd, "/api/v1/external-links/reorder", HTTP_PUT, external_links_reorder_handler);
  register_uri(s_httpd, "/api/v1/external-links/*", HTTP_GET, external_links_get_handler);
  register_uri(s_httpd, "/api/v1/external-links/*", HTTP_PATCH, external_links_patch_handler);
  register_uri(s_httpd, "/api/v1/external-links/*", HTTP_DELETE, external_links_delete_handler);

  // Phase 2c: library stats + bulk file operations (move, bulk delete).
  register_uri(s_httpd, "/api/v1/library/stats", HTTP_GET, library_stats_handler);
  register_uri(s_httpd, "/api/v1/library/stats/", HTTP_GET, library_stats_handler);
  register_uri(s_httpd, "/api/v1/library/files/move", HTTP_POST, library_files_move_handler);
  register_uri(s_httpd, "/api/v1/library/files/move/", HTTP_POST, library_files_move_handler);
  register_uri(s_httpd, "/api/v1/library/bulk-delete", HTTP_POST, library_bulk_delete_handler);
  register_uri(s_httpd, "/api/v1/library/bulk-delete/", HTTP_POST, library_bulk_delete_handler);
  register_uri(s_httpd, "/api/v1/library/files/add-to-queue", HTTP_POST, library_files_add_to_queue_handler);
  register_uri(s_httpd, "/api/v1/library/files/add-to-queue/", HTTP_POST, library_files_add_to_queue_handler);
  register_uri(s_httpd, "/api/v1/library/files/extract-zip", HTTP_POST, library_files_extract_zip_handler);

  // Phase 2c: library variant groups (CRUD + member add/remove + by-file lookup).
  register_uri(s_httpd, "/api/v1/library/variant-groups", HTTP_POST, library_variant_groups_create_handler);
  register_uri(s_httpd, "/api/v1/library/variant-groups/", HTTP_POST, library_variant_groups_create_handler);
  register_uri(s_httpd, "/api/v1/library/variant-groups/*", HTTP_POST, library_variant_groups_add_member_handler);
  register_uri(s_httpd, "/api/v1/library/variant-groups/*", HTTP_GET, library_variant_groups_get_handler);
  register_uri(s_httpd, "/api/v1/library/variant-groups/*", HTTP_PATCH, library_variant_groups_patch_handler);
  register_uri(s_httpd, "/api/v1/library/variant-groups/*", HTTP_DELETE, library_variant_groups_delete_handler);

  // Phase 2c: library tags (catalog CRUD + bulk file assignment).
  register_uri(s_httpd, "/api/v1/library/tags", HTTP_GET, library_tags_list_handler);
  register_uri(s_httpd, "/api/v1/library/tags/", HTTP_GET, library_tags_list_handler);
  register_uri(s_httpd, "/api/v1/library/tags", HTTP_POST, library_tags_create_handler);
  register_uri(s_httpd, "/api/v1/library/tags/", HTTP_POST, library_tags_create_handler);
  register_uri(s_httpd, "/api/v1/library/tags/bulk-assign", HTTP_POST, library_tags_bulk_assign_handler);
  register_uri(s_httpd, "/api/v1/library/tags/*", HTTP_PATCH, library_tags_patch_handler);
  register_uri(s_httpd, "/api/v1/library/tags/*", HTTP_DELETE, library_tags_delete_handler);

  // Phase 2c: library trash (list/restore/hard-delete/empty) + admin purge/settings.
  register_uri(s_httpd, "/api/v1/library/trash", HTTP_GET, library_trash_list_handler);
  register_uri(s_httpd, "/api/v1/library/trash/", HTTP_GET, library_trash_list_handler);
  register_uri(s_httpd, "/api/v1/library/trash", HTTP_DELETE, library_trash_empty_handler);
  register_uri(s_httpd, "/api/v1/library/trash/", HTTP_DELETE, library_trash_empty_handler);
  register_uri(s_httpd, "/api/v1/library/trash/settings", HTTP_GET, library_trash_settings_get_handler);
  register_uri(s_httpd, "/api/v1/library/trash/settings", HTTP_PUT, library_trash_settings_put_handler);
  register_uri(s_httpd, "/api/v1/library/trash/*", HTTP_POST, library_trash_restore_handler);
  register_uri(s_httpd, "/api/v1/library/trash/*", HTTP_DELETE, library_trash_hard_delete_handler);
  register_uri(s_httpd, "/api/v1/library/purge/preview", HTTP_GET, library_purge_preview_handler);
  register_uri(s_httpd, "/api/v1/library/purge", HTTP_POST, library_purge_handler);
  register_uri(s_httpd, "/api/v1/library/purge/", HTTP_POST, library_purge_handler);

  // Phase 2c: library folders (tree, CRUD) + library files core.
  register_uri(s_httpd, "/api/v1/library/folders", HTTP_GET, library_folders_list_handler);
  register_uri(s_httpd, "/api/v1/library/folders/", HTTP_GET, library_folders_list_handler);
  register_uri(s_httpd, "/api/v1/library/folders", HTTP_POST, library_folders_create_handler);
  register_uri(s_httpd, "/api/v1/library/folders/", HTTP_POST, library_folders_create_handler);
  register_uri(s_httpd, "/api/v1/library/folders/*", HTTP_GET, library_folders_get_handler);
  register_uri(s_httpd, "/api/v1/library/folders/external", HTTP_POST, library_folders_external_create_handler);
  register_uri(s_httpd, "/api/v1/library/folders/*", HTTP_POST, library_folders_scan_handler);
  register_uri(s_httpd, "/api/v1/library/folders/*", HTTP_PUT, library_folders_put_handler);
  register_uri(s_httpd, "/api/v1/library/folders/*", HTTP_DELETE, library_folders_delete_handler);

  // Phase 2c: library files core (3MF upload, list/get/PUT/delete, download, thumbnail).
  register_uri(s_httpd, "/api/v1/library/files", HTTP_GET, library_files_list_handler);
  register_uri(s_httpd, "/api/v1/library/files/", HTTP_GET, library_files_list_handler);
  register_uri(s_httpd, "/api/v1/library/files", HTTP_POST, library_files_upload_handler);
  register_uri(s_httpd, "/api/v1/library/files/", HTTP_POST, library_files_upload_handler);
  register_uri(s_httpd, "/api/v1/library/files/*", HTTP_GET, library_files_get_handler);
  register_uri(s_httpd, "/api/v1/library/files/*", HTTP_PUT, library_files_put_handler);
  register_uri(s_httpd, "/api/v1/library/files/*", HTTP_DELETE, library_files_delete_handler);
  register_uri(s_httpd, "/api/v1/library/files/*", HTTP_POST, library_files_slicer_token_handler);

  // Phase 2c: print queue (list/get/create/patch/delete/cancel/reorder; dispatch deferred).
  register_uri(s_httpd, "/api/v1/queue", HTTP_GET, queue_list_handler);
  register_uri(s_httpd, "/api/v1/queue/", HTTP_GET, queue_list_handler);
  register_uri(s_httpd, "/api/v1/queue", HTTP_POST, queue_create_handler);
  register_uri(s_httpd, "/api/v1/queue/", HTTP_POST, queue_create_handler);
  register_uri(s_httpd, "/api/v1/queue/reorder", HTTP_POST, queue_reorder_handler);
  register_uri(s_httpd, "/api/v1/queue/duplicate", HTTP_POST, queue_duplicate_handler);
  register_uri(s_httpd, "/api/v1/queue/history", HTTP_GET, queue_history_get_handler);
  register_uri(s_httpd, "/api/v1/queue/history/", HTTP_GET, queue_history_get_handler);
  register_uri(s_httpd, "/api/v1/queue/todo", HTTP_GET, queue_todo_handler);
  register_uri(s_httpd, "/api/v1/queue/todo/", HTTP_GET, queue_todo_handler);
  register_uri(s_httpd, "/api/v1/queue/batches", HTTP_GET, queue_batches_list_handler);
  register_uri(s_httpd, "/api/v1/queue/batches/", HTTP_GET, queue_batches_list_handler);
  register_uri(s_httpd, "/api/v1/queue/batches", HTTP_POST, queue_batch_create_handler);
  register_uri(s_httpd, "/api/v1/queue/batches/", HTTP_POST, queue_batch_create_handler);
  register_uri(s_httpd, "/api/v1/queue/batches/*", HTTP_GET, queue_batch_get_handler);
  register_uri(s_httpd, "/api/v1/queue/batches/*", HTTP_PATCH, queue_batch_update_handler);
  register_uri(s_httpd, "/api/v1/queue/batches/*", HTTP_DELETE, queue_batch_delete_handler);
  register_uri(s_httpd, "/api/v1/queue/batches/*", HTTP_POST, queue_batch_action_handler);
  register_uri(s_httpd, "/api/v1/queue/history/clear", HTTP_POST, queue_history_clear_handler);
  register_uri(s_httpd, "/api/v1/queue/history/clear/", HTTP_POST, queue_history_clear_handler);
  register_uri(s_httpd, "/api/v1/queue/*", HTTP_GET, queue_get_handler);
  register_uri(s_httpd, "/api/v1/queue/*", HTTP_POST, queue_post_handler);
  register_uri(s_httpd, "/api/v1/queue/*", HTTP_PATCH, queue_patch_handler);
  register_uri(s_httpd, "/api/v1/queue/*", HTTP_DELETE, queue_delete_handler);

  // Phase 2c: print archives (3MF upload, list/get/patch/delete/favorite, download, thumbnail).
  register_uri(s_httpd, "/api/v1/archives", HTTP_GET, archives_list_handler);
  register_uri(s_httpd, "/api/v1/archives/", HTTP_GET, archives_list_handler);
  register_uri(s_httpd, "/api/v1/archives/upload", HTTP_POST, archives_upload_handler);
  register_uri(s_httpd, "/api/v1/archives/*", HTTP_POST, archives_post_handler);
  register_uri(s_httpd, "/api/v1/archives/*", HTTP_GET, archives_get_handler);
  register_uri(s_httpd, "/api/v1/archives/*", HTTP_PATCH, archives_patch_handler);
  register_uri(s_httpd, "/api/v1/archives/*", HTTP_DELETE, archives_delete_handler);
  register_uri(s_httpd, "/api/v1/archives/purge/settings", HTTP_PUT, archives_purge_settings_put_handler);
  register_uri(s_httpd, "/api/v1/archives/purge/settings/", HTTP_PUT, archives_purge_settings_put_handler);
  register_uri(s_httpd, "/api/v1/archives/tags/*", HTTP_PUT, archives_tags_rename_handler);

  // Phase 2c: projects (schema v23 projects + project_bom_items).
  register_uri(s_httpd, "/api/v1/projects", HTTP_GET, projects_read_handler);
  register_uri(s_httpd, "/api/v1/projects/", HTTP_GET, projects_read_handler);
  register_uri(s_httpd, "/api/v1/projects", HTTP_POST, projects_create_handler);
  register_uri(s_httpd, "/api/v1/projects/", HTTP_POST, projects_create_handler);
  register_uri(s_httpd, "/api/v1/projects/*", HTTP_GET, projects_read_handler);
  register_uri(s_httpd, "/api/v1/projects/*", HTTP_POST, projects_create_handler);
  register_uri(s_httpd, "/api/v1/projects/*", HTTP_PATCH, projects_update_handler);
  register_uri(s_httpd, "/api/v1/projects/*", HTTP_DELETE, projects_delete_handler);

  // Phase 2c: finance (schema v24 cost centers/wallets/ledger).
  register_uri(s_httpd, "/api/v1/finance/*", HTTP_GET, finance_get_handler);
  register_uri(s_httpd, "/api/v1/finance/*", HTTP_POST, finance_post_handler);
  register_uri(s_httpd, "/api/v1/finance/*", HTTP_PATCH, finance_patch_handler);
  register_uri(s_httpd, "/api/v1/finance/*", HTTP_DELETE, finance_delete_handler);

  // Phase 2c: print log (schema v18 print_log_entries).
  register_uri(s_httpd, "/api/v1/print-log", HTTP_GET, print_log_get_handler);
  register_uri(s_httpd, "/api/v1/print-log/", HTTP_GET, print_log_get_handler);
  register_uri(s_httpd, "/api/v1/print-log/*", HTTP_GET, print_log_get_handler);
  register_uri(s_httpd, "/api/v1/print-log", HTTP_DELETE, print_log_delete_handler);
  register_uri(s_httpd, "/api/v1/print-log/", HTTP_DELETE, print_log_delete_handler);
  register_uri(s_httpd, "/api/v1/print-log/*", HTTP_DELETE, print_log_delete_handler);
  register_uri(s_httpd, "/api/v1/print-log/*", HTTP_PATCH, print_log_patch_handler);

  // Phase-1c admin API: API keys, users, groups (permission-gated).
  register_uri(s_httpd, "/api/v1/api-keys", HTTP_GET, api_keys_list_handler);
  register_uri(s_httpd, "/api/v1/api-keys/", HTTP_GET, api_keys_list_handler);
  register_uri(s_httpd, "/api/v1/api-keys", HTTP_POST, api_keys_create_handler);
  register_uri(s_httpd, "/api/v1/api-keys/", HTTP_POST, api_keys_create_handler);
  register_uri(s_httpd, "/api/v1/api-keys/*", HTTP_GET, api_keys_get_handler);
  register_uri(s_httpd, "/api/v1/api-keys/*", HTTP_PATCH, api_keys_patch_handler);
  register_uri(s_httpd, "/api/v1/api-keys/*", HTTP_DELETE, api_keys_delete_handler);

  register_uri(s_httpd, "/api/v1/users", HTTP_GET, users_list_handler);
  register_uri(s_httpd, "/api/v1/users/", HTTP_GET, users_list_handler);
  register_uri(s_httpd, "/api/v1/users/slim", HTTP_GET, users_slim_handler);
  register_uri(s_httpd, "/api/v1/users", HTTP_POST, users_create_handler);
  register_uri(s_httpd, "/api/v1/users/", HTTP_POST, users_create_handler);
  register_uri(s_httpd, "/api/v1/users/me/change-password", HTTP_POST, users_change_password_handler);
  register_uri(s_httpd, "/api/v1/users/*", HTTP_GET, users_get_handler);
  register_uri(s_httpd, "/api/v1/users/*", HTTP_PATCH, users_patch_handler);
  register_uri(s_httpd, "/api/v1/users/*", HTTP_DELETE, users_delete_handler);

  register_uri(s_httpd, "/api/v1/groups/permissions", HTTP_GET, groups_permissions_handler);
  register_uri(s_httpd, "/api/v1/groups", HTTP_GET, groups_list_handler);
  register_uri(s_httpd, "/api/v1/groups/", HTTP_GET, groups_list_handler);
  register_uri(s_httpd, "/api/v1/groups", HTTP_POST, groups_create_handler);
  register_uri(s_httpd, "/api/v1/groups/", HTTP_POST, groups_create_handler);
  register_uri(s_httpd, "/api/v1/groups/*", HTTP_GET, groups_get_handler);
  register_uri(s_httpd, "/api/v1/groups/*", HTTP_PATCH, groups_patch_handler);
  register_uri(s_httpd, "/api/v1/groups/*", HTTP_DELETE, groups_delete_handler);
  register_uri(s_httpd, "/api/v1/groups/*", HTTP_POST, groups_add_member_handler);

  // Wildcard last: API handlers above win, everything else serves the SPA.
  // Phase 3: notifications, templates, user email preferences.
  register_uri(s_httpd, "/api/v1/notifications", HTTP_GET, notifications_providers_handler);
  register_uri(s_httpd, "/api/v1/notifications/", HTTP_GET, notifications_providers_handler);
  register_uri(s_httpd, "/api/v1/notifications", HTTP_POST, notifications_providers_handler);
  register_uri(s_httpd, "/api/v1/notifications/", HTTP_POST, notifications_providers_handler);
  register_uri(s_httpd, "/api/v1/notifications/test-config", HTTP_POST, notifications_test_config_handler);
  register_uri(s_httpd, "/api/v1/notifications/test-all", HTTP_POST, notifications_test_all_handler);
  register_uri(s_httpd, "/api/v1/notifications/logs", HTTP_GET, notifications_logs_handler);
  register_uri(s_httpd, "/api/v1/notifications/logs", HTTP_DELETE, notifications_logs_handler);
  register_uri(s_httpd, "/api/v1/notifications/logs/stats", HTTP_GET, notifications_logs_stats_handler);
  register_uri(s_httpd, "/api/v1/notifications/app-message", HTTP_POST, notifications_app_message_handler);
  register_uri(s_httpd, "/api/v1/notifications/app-message/channels", HTTP_GET,
               notifications_app_channels_handler);
  register_uri(s_httpd, "/api/v1/notifications/photos/*", HTTP_GET, notifications_photo_handler);
  register_uri(s_httpd, "/api/v1/notifications/*", HTTP_GET, notifications_provider_item_handler);
  register_uri(s_httpd, "/api/v1/notifications/*", HTTP_PATCH, notifications_provider_item_handler);
  register_uri(s_httpd, "/api/v1/notifications/*", HTTP_DELETE, notifications_provider_item_handler);
  register_uri(s_httpd, "/api/v1/notifications/*", HTTP_POST, notifications_provider_item_handler);
  register_uri(s_httpd, "/api/v1/notification-templates", HTTP_GET, notification_templates_list_handler);
  register_uri(s_httpd, "/api/v1/notification-templates/", HTTP_GET, notification_templates_list_handler);
  register_uri(s_httpd, "/api/v1/notification-templates/variables", HTTP_GET,
               notification_templates_variables_handler);
  register_uri(s_httpd, "/api/v1/notification-templates/preview", HTTP_POST,
               notification_templates_preview_handler);
  register_uri(s_httpd, "/api/v1/notification-templates/*", HTTP_GET, notification_templates_item_handler);
  register_uri(s_httpd, "/api/v1/notification-templates/*", HTTP_PUT, notification_templates_item_handler);
  register_uri(s_httpd, "/api/v1/notification-templates/*", HTTP_POST, notification_templates_item_handler);
  register_uri(s_httpd, "/api/v1/user-notifications/preferences", HTTP_GET,
               user_notifications_preferences_handler);
  register_uri(s_httpd, "/api/v1/user-notifications/preferences", HTTP_PUT,
               user_notifications_preferences_handler);

  // Phase-1e rest: OIDC, LDAP and long-lived tokens.
  register_uri(s_httpd, "/api/v1/auth/oidc/providers", HTTP_POST, auth_oidc_provider_create_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/providers/*", HTTP_PUT, auth_oidc_provider_path_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/providers/*", HTTP_DELETE, auth_oidc_provider_path_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/providers/*", HTTP_GET, auth_oidc_provider_path_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/links", HTTP_GET, auth_oidc_links_get_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/links/*", HTTP_DELETE, auth_oidc_link_delete_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/authorize/*", HTTP_GET, auth_oidc_deferred_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/callback", HTTP_GET, auth_oidc_deferred_handler);
  register_uri(s_httpd, "/api/v1/auth/oidc/exchange", HTTP_POST, auth_oidc_deferred_handler);
  register_uri(s_httpd, "/api/v1/auth/ldap/test", HTTP_POST, auth_ldap_test_handler);
  register_uri(s_httpd, "/api/v1/auth/ldap/search", HTTP_GET, auth_ldap_search_handler);
  register_uri(s_httpd, "/api/v1/auth/ldap/provision", HTTP_POST, auth_ldap_provision_handler);
  register_uri(s_httpd, "/api/v1/auth/tokens", HTTP_GET, auth_tokens_list_handler);
  register_uri(s_httpd, "/api/v1/auth/tokens", HTTP_POST, auth_tokens_create_handler);
  register_uri(s_httpd, "/api/v1/auth/tokens/all", HTTP_GET, auth_tokens_all_handler);
  register_uri(s_httpd, "/api/v1/auth/tokens/*", HTTP_DELETE, auth_token_revoke_handler);

  register_uri(s_httpd, "/*", HTTP_GET, static_fallback_handler);

  ESP_LOGI(TAG, "HTTP server listening on port %d (API + SPA from %s)", BAM_HTTP_PORT, BAM_SD_STATIC_DIR);
  return ESP_OK;
}
