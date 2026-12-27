// Phase 2c WebSocket hub: /api/v1/ws (token gate + realtime domain events).
// See main/ws_hub.h for the contract; mirrored by tools/simulate_p4.py.

#include "ws_hub.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "bam_auth.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_http_server.h"

namespace {

constexpr const char *TAG = "bam_ws";
constexpr int kMaxClients = 8;
constexpr size_t kMaxIncomingFrame = 2048;

struct WsClient {
  int fd = 0;
  std::string token;  // ws-token presented at handshake ("" when auth was off)
  bool auth_at_connect = false;
};

httpd_handle_t s_server = nullptr;
std::mutex s_mutex;
std::vector<WsClient> s_clients;

std::string query_param(httpd_req_t *req, const char *name) {
  if (req == nullptr) return "";
  const char *q = std::strchr(req->uri, '?');
  if (q == nullptr) return "";
  char value[160] = "";
  if (httpd_query_key_value(q + 1, name, value, sizeof(value)) != ESP_OK) return "";
  return std::string(value);
}

// Whether the request's token is acceptable right now (mirrors upstream's
// pre-handshake check plus the post-connect re-check). Auth off: always true.
bool ws_auth_ok(httpd_req_t *req) {
  if (!bam_auth_auth_enabled()) return true;
  const std::string token = query_param(req, "token");
  if (token.empty()) return false;
  char username[128] = "";
  int64_t api_key_id = 0;
  if (!bam_auth_verify_ws_token(token.c_str(), username, sizeof(username), &api_key_id)) return false;
  return bam_auth_ws_principal_may_connect(username, api_key_id);
}

void send_text_frame(int fd, const char *text) {
  if (s_server == nullptr || fd <= 0 || text == nullptr) return;
  httpd_ws_frame_t frame = {};
  frame.final = true;
  frame.type = HTTPD_WS_TYPE_TEXT;
  frame.payload = reinterpret_cast<uint8_t *>(const_cast<char *>(text));
  frame.len = std::strlen(text);
  httpd_ws_send_frame_async(s_server, fd, &frame);
}

void send_close_frame(int fd, uint16_t code) {
  if (s_server == nullptr || fd <= 0) return;
  uint8_t payload[2] = {static_cast<uint8_t>(code >> 8), static_cast<uint8_t>(code & 0xFF)};
  httpd_ws_frame_t frame = {};
  frame.final = true;
  frame.type = HTTPD_WS_TYPE_CLOSE;
  frame.payload = payload;
  frame.len = sizeof(payload);
  httpd_ws_send_frame_async(s_server, fd, &frame);
}

// Whether a connected client may still receive events: the socket is still a
// WebSocket and (when auth is enabled) the presented token is still valid and
// its principal still holds websocket:connect. Called without s_mutex held.
bool client_still_authorized(const WsClient &client) {
  if (s_server == nullptr || httpd_ws_get_fd_info(s_server, client.fd) != HTTPD_WS_CLIENT_WEBSOCKET) return false;
  if (!bam_auth_auth_enabled()) return true;
  if (client.token.empty()) return false;
  char username[128] = "";
  int64_t api_key_id = 0;
  if (!bam_auth_verify_ws_token(client.token.c_str(), username, sizeof(username), &api_key_id)) return false;
  return bam_auth_ws_principal_may_connect(username, api_key_id);
}

void remove_fd_locked(int fd) {
  for (size_t i = 0; i < s_clients.size();) {
    if (s_clients[i].fd == fd) {
      s_clients.erase(s_clients.begin() + static_cast<long>(i));
    } else {
      i++;
    }
  }
}

void close_and_remove(const WsClient &client) {
  send_close_frame(client.fd, 4401);
  std::lock_guard<std::mutex> lock(s_mutex);
  remove_fd_locked(client.fd);
}

bool client_scope_allows(const WsClient &client, int64_t printer_id) {
  if (!bam_auth_auth_enabled()) return true;
  if (client.token.empty()) return false;
  char username[128] = "";
  int64_t api_key_id = 0;
  if (!bam_auth_verify_ws_token(client.token.c_str(), username, sizeof(username), &api_key_id)) return false;
  bool unrestricted = false;
  std::vector<int64_t> ids;
  bam_auth_printer_scope_ids_for_principal(username, api_key_id, &unrestricted, &ids);
  if (unrestricted) return true;
  return std::binary_search(ids.begin(), ids.end(), printer_id);
}

bool event_printer_id(const char *json_text, int64_t *printer_id) {
  bool found = false;
  cJSON *parsed = cJSON_Parse(json_text);
  if (parsed == nullptr) return false;
  if (cJSON_IsObject(parsed)) {
    const cJSON *pid = cJSON_GetObjectItemCaseSensitive(parsed, "printer_id");
    if (pid != nullptr && cJSON_IsNumber(pid)) {
      *printer_id = static_cast<int64_t>(pid->valuedouble);
      found = true;
    }
    if (!found) {
      const cJSON *data = cJSON_GetObjectItemCaseSensitive(parsed, "data");
      if (data != nullptr && cJSON_IsObject(data)) {
        pid = cJSON_GetObjectItemCaseSensitive(data, "printer_id");
        if (pid != nullptr && cJSON_IsNumber(pid)) {
          *printer_id = static_cast<int64_t>(pid->valuedouble);
          found = true;
        }
      }
    }
  }
  cJSON_Delete(parsed);
  return found;
}

void broadcast_raw(const char *json_text) {
  if (json_text == nullptr) return;
  std::vector<WsClient> clients;
  {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_clients.empty()) return;
    clients = s_clients;
  }
  int64_t filter_printer_id = 0;
  const bool has_printer_filter = event_printer_id(json_text, &filter_printer_id);
  for (const auto &client : clients) {
    if (!client_still_authorized(client)) {
      close_and_remove(client);
      continue;
    }
    if (has_printer_filter && !client_scope_allows(client, filter_printer_id)) continue;
    if (httpd_ws_get_fd_info(s_server, client.fd) != HTTPD_WS_CLIENT_WEBSOCKET) {
      std::lock_guard<std::mutex> lock(s_mutex);
      remove_fd_locked(client.fd);
      continue;
    }
    send_text_frame(client.fd, json_text);
  }
}

}  // namespace

extern "C" {

void bam_ws_hub_init(httpd_handle_t server) {
  std::lock_guard<std::mutex> lock(s_mutex);
  s_server = server;
  s_clients.clear();
}

esp_err_t bam_ws_pre_handshake(httpd_req_t *req) {
  if (ws_auth_ok(req)) return ESP_OK;
  ESP_LOGI(TAG, "WebSocket handshake refused (missing/invalid token or permission)");
  return ESP_FAIL;  // esp_http_server closes the socket without upgrading
}

esp_err_t bam_ws_handler(httpd_req_t *req) {
  const int fd = httpd_req_to_sockfd(req);
  if (req->method == HTTP_GET) {
    // Handshake response was already sent by esp_http_server. Re-check after
    // the handshake (upstream closes with 4401 when the session ended during
    // the connect) and register the socket for broadcasts.
    if (!ws_auth_ok(req)) {
      send_close_frame(fd, 4401);
      return ESP_FAIL;
    }
    {
      std::lock_guard<std::mutex> lock(s_mutex);
      // Prune stale entries before enforcing the client cap.
      for (size_t i = 0; i < s_clients.size();) {
        if (s_server == nullptr || httpd_ws_get_fd_info(s_server, s_clients[i].fd) != HTTPD_WS_CLIENT_WEBSOCKET) {
          s_clients.erase(s_clients.begin() + static_cast<long>(i));
        } else {
          i++;
        }
      }
      if (s_clients.size() >= kMaxClients) {
        ESP_LOGW(TAG, "WebSocket refused: too many clients");
        send_close_frame(fd, 1013);
        return ESP_FAIL;
      }
      WsClient client;
      client.fd = fd;
      client.auth_at_connect = bam_auth_auth_enabled();
      if (client.auth_at_connect) client.token = query_param(req, "token");
      s_clients.push_back(client);
    }
    ESP_LOGI(TAG, "WebSocket client connected (fd=%d, auth=%s)", fd, bam_auth_auth_enabled() ? "token" : "off");
    return ESP_OK;
  }

  httpd_ws_frame_t frame = {};
  esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
  if (err != ESP_OK) {
    std::lock_guard<std::mutex> lock(s_mutex);
    remove_fd_locked(fd);
    return err;
  }
  if (frame.type != HTTPD_WS_TYPE_TEXT && frame.type != HTTPD_WS_TYPE_BINARY) return ESP_OK;
  if (frame.len == 0 || frame.len > kMaxIncomingFrame) {
    ESP_LOGW(TAG, "WebSocket frame too large/invalid (%u bytes), closing fd=%d", static_cast<unsigned>(frame.len), fd);
    std::lock_guard<std::mutex> lock(s_mutex);
    remove_fd_locked(fd);
    return ESP_FAIL;
  }
  std::vector<uint8_t> payload(frame.len + 1, 0);
  frame.payload = payload.data();
  err = httpd_ws_recv_frame(req, &frame, frame.len);
  if (err != ESP_OK) {
    std::lock_guard<std::mutex> lock(s_mutex);
    remove_fd_locked(fd);
    return err;
  }
  if (frame.type == HTTPD_WS_TYPE_BINARY) return ESP_OK;  // unsupported, ignored
  cJSON *doc = cJSON_ParseWithLength(reinterpret_cast<const char *>(payload.data()), frame.len);
  if (doc == nullptr || !cJSON_IsObject(doc)) {
    if (doc != nullptr) cJSON_Delete(doc);
    ESP_LOGI(TAG, "WebSocket invalid JSON from fd=%d, closing", fd);
    std::lock_guard<std::mutex> lock(s_mutex);
    remove_fd_locked(fd);
    return ESP_FAIL;
  }
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(doc, "type");
  if (cJSON_IsString(type) && type->valuestring != nullptr) {
    if (std::strcmp(type->valuestring, "ping") == 0) {
      send_text_frame(fd, "{\"type\":\"pong\"}");
    }
    // "get_status": accepted, no reply until live MQTT telemetry exists.
  }
  cJSON_Delete(doc);
  return ESP_OK;
}

void bam_ws_broadcast_json(const char *json_text) { broadcast_raw(json_text); }

void bam_ws_close_all(uint16_t code) {
  std::vector<WsClient> clients;
  {
    std::lock_guard<std::mutex> lock(s_mutex);
    clients = s_clients;
    s_clients.clear();
  }
  for (const auto &client : clients) {
    if (s_server != nullptr && httpd_ws_get_fd_info(s_server, client.fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
      send_close_frame(client.fd, code);
    }
  }
}

void bam_ws_broadcast_inventory_changed(void) { broadcast_raw("{\"type\":\"inventory_changed\"}"); }

void bam_ws_broadcast_spool_assignment_changed(int64_t printer_id, int64_t ams_id, int64_t tray_id) {
  char buf[160];
  std::snprintf(buf, sizeof(buf),
                "{\"type\":\"spool_assignment_changed\",\"printer_id\":%lld,\"ams_id\":%lld,\"tray_id\":%lld}",
                static_cast<long long>(printer_id), static_cast<long long>(ams_id), static_cast<long long>(tray_id));
  broadcast_raw(buf);
}

void bam_ws_broadcast_printer_locations_changed(void) { broadcast_raw("{\"type\":\"printer_locations_changed\"}"); }

void bam_ws_broadcast_archive_created(bool has_printer, int64_t printer_id) {
  char pid[32] = "null";
  if (has_printer) std::snprintf(pid, sizeof(pid), "%lld", static_cast<long long>(printer_id));
  char buf[160];
  std::snprintf(buf, sizeof(buf), "{\"type\":\"archive_created\",\"data\":{\"printer_id\":%s}}", pid);
  broadcast_raw(buf);
}

void bam_ws_broadcast_archive_updated(bool has_printer, int64_t printer_id) {
  char pid[32] = "null";
  if (has_printer) std::snprintf(pid, sizeof(pid), "%lld", static_cast<long long>(printer_id));
  char buf[200];
  std::snprintf(buf, sizeof(buf),
                "{\"type\":\"archive_updated\",\"printer_id\":%s,\"data\":{\"printer_id\":%s}}", pid, pid);
  broadcast_raw(buf);
}

void bam_ws_broadcast_library_files_changed(void) {
  broadcast_raw("{\"type\":\"library_files_changed\",\"data\":{}}");
}

void bam_ws_broadcast_printer_plates_changed(int64_t printer_id, bool has_remaining, int64_t remaining,
                                             bool has_capacity, int64_t capacity) {
  char rem[32] = "null";
  char cap[32] = "null";
  if (has_remaining) std::snprintf(rem, sizeof(rem), "%lld", static_cast<long long>(remaining));
  if (has_capacity) std::snprintf(cap, sizeof(cap), "%lld", static_cast<long long>(capacity));
  char buf[224];
  std::snprintf(buf, sizeof(buf),
                "{\"type\":\"printer_plates_changed\",\"printer_id\":%lld,\"data\":{\"plates_remaining\":%s,"
                "\"plate_capacity\":%s}}",
                static_cast<long long>(printer_id), rem, cap);
  broadcast_raw(buf);
}

}  // extern "C"
