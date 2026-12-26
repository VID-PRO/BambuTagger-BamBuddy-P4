// Phase-1 HTTP server: health contract, SQLite-backed settings subset,
// auth placeholder, and static-file serving of the upstream Bambuddy SPA from
// /sdcard/bambuddy/static (with SPA fallback to index.html).

#include "http_api.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>

#include "board_config.h"
#include "bam_storage.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"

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
  if (code == 200) {
    httpd_resp_set_status(req, "200 OK");
  } else if (code == 400) {
    httpd_resp_set_status(req, "400 Bad Request");
  } else if (code == 404) {
    httpd_resp_set_status(req, "404 Not Found");
  } else if (code == 405) {
    httpd_resp_set_status(req, "405 Method Not Allowed");
  } else if (code == 422) {
    httpd_resp_set_status(req, "422 Unprocessable Entity");
  } else {
    httpd_resp_set_status(req, "500 Internal Server Error");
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

// ---- /api/v1/settings (Phase-1 subset) -------------------------------------

esp_err_t settings_get_handler(httpd_req_t *req) {
  return send_json_obj(req, bam_settings_get_json());
}

esp_err_t settings_update_handler(httpd_req_t *req) {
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

// ---- /api/v1/auth/status (Phase-1 placeholder, auth not ported yet) --------

esp_err_t auth_status_get_handler(httpd_req_t *req) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "auth_enabled", false);
  cJSON_AddBoolToObject(root, "requires_setup", false);
  return send_json_obj(req, root);
}

// ---- Static SPA serving from /sdcard/bambuddy/static -----------------------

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
<span class="badge">ESP32-P4 · Phase 1</span>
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
  <li><a href="/api/v1/auth/status">GET /api/v1/auth/status</a> – Auth-Status (Phase-1-Platzhalter)</li>
</ul>
<p style="color:#7d8a80;font-size:12.5px">Datenbank: <code>/sdcard/bambuddy/bambuddy.db</code> · Static:
<code>/sdcard/bambuddy/static</code></p>
</main></body></html>)HTML";
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, kHtml);
}

esp_err_t static_fallback_handler(httpd_req_t *req) {
  std::string uri(req->uri ? req->uri : "/");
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

}  // namespace

extern "C" esp_err_t bam_http_start(bam_runtime_info_t *runtime) {
  if (runtime == nullptr) return ESP_ERR_INVALID_ARG;
  s_runtime = runtime;

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = BAM_HTTP_PORT;
  cfg.stack_size = 8192;
  cfg.lru_purge_enable = true;
  cfg.max_uri_handlers = 16;
  esp_err_t err = httpd_start(&s_httpd, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
    return err;
  }

  register_uri(s_httpd, "/api/health", HTTP_GET, health_get_handler);
  register_uri(s_httpd, "/api/v1/settings", HTTP_GET, settings_get_handler);
  register_uri(s_httpd, "/api/v1/settings/", HTTP_GET, settings_get_handler);
  register_uri(s_httpd, "/api/v1/settings", HTTP_PUT, settings_update_handler);
  register_uri(s_httpd, "/api/v1/settings/", HTTP_PUT, settings_update_handler);
  register_uri(s_httpd, "/api/v1/settings", HTTP_PATCH, settings_update_handler);
  register_uri(s_httpd, "/api/v1/settings/", HTTP_PATCH, settings_update_handler);
  register_uri(s_httpd, "/api/v1/auth/status", HTTP_GET, auth_status_get_handler);
  // Wildcard last: API handlers above win, everything else serves the SPA.
  register_uri(s_httpd, "/*", HTTP_GET, static_fallback_handler);

  ESP_LOGI(TAG, "HTTP server listening on port %d (API + SPA from %s)", BAM_HTTP_PORT, BAM_SD_STATIC_DIR);
  return ESP_OK;
}
