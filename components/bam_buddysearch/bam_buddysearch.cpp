// Phase 4: BuddySearch configuration + mDNS discovery on the ESP32-P4.
//
// Mirrors SpoolBuddy's System -> BuddySearch card (up to 8 BuddySearch
// hosts, mDNS scan on _http._tcp.local verified through GET /api/meta) and
// the simulator endpoints /api/v1/buddysearch/config and /scan.
// Targets persist in the upstream-compatible settings table under the
// `buddysearch_urls` key (JSON array), so no schema change is required.

#include "bam_buddysearch.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "bam_storage.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif_ip_addr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mdns.h"

namespace {

constexpr const char *TAG = "bam_buddysearch";
constexpr const char *kUrlsKey = "buddysearch_urls";
constexpr const char *kLocationsKey = "buddysearch_locations";
constexpr const char *kDefaultUrl = "http://bambutagger-buddysearch.local";
constexpr const char *kDefaultLocationFormat = "{shelf} Row {row} Col {col}";
constexpr const char *kStorageNotReady =
    "Authentication storage not ready (microSD missing or database open failed)";
constexpr size_t kMaxTargets = 8;

struct DiscoveryResult {
  std::string host;
  std::string hostname;
  std::string ip;
  std::string version;
  std::string chip;
  std::string mac;
};

struct DiscoveryState {
  bool running = false;
  bool done = false;
  int generation = 0;
  std::string message;
  std::vector<DiscoveryResult> results;
};

DiscoveryState s_discovery;
bool s_mdns_ready = false;

cJSON *error_json(int code, const char *detail, int *status) {
  if (status != nullptr) *status = code;
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "detail", detail != nullptr ? detail : "");
  return obj;
}

std::string lower_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string ipv4_text(const esp_ip4_addr_t &addr) {
  char buf[16] = "";
  esp_ip4addr_ntoa(&addr, buf, sizeof(buf));
  return buf;
}

// ---- settings persistence ---------------------------------------------------

void parse_urls_json(const char *text, std::vector<std::string> &out) {
  out.clear();
  if (text == nullptr) return;
  cJSON *root = cJSON_Parse(text);
  if (root == nullptr) return;
  if (cJSON_IsArray(root)) {
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, root) {
      if (out.size() >= kMaxTargets) break;
      if (cJSON_IsString(item) && item->valuestring != nullptr) out.push_back(item->valuestring);
    }
  }
  cJSON_Delete(root);
}

// Returns true when the DB was readable. `present` reports whether the key
// exists; an unset key falls back to the SpoolBuddy default target.
bool db_read_urls(std::vector<std::string> &urls, bool &present) {
  urls.clear();
  present = false;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  bam_storage_lock();
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1 LIMIT 1;", -1, &stmt, nullptr) ==
      SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, kUrlsKey, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      const unsigned char *text = sqlite3_column_text(stmt, 0);
      if (text != nullptr) {
        present = true;
        parse_urls_json(reinterpret_cast<const char *>(text), urls);
      }
    }
    sqlite3_finalize(stmt);
  }
  bam_storage_unlock();
  return true;
}

std::vector<std::string> load_urls() {
  std::vector<std::string> urls;
  bool present = false;
  if (!db_read_urls(urls, present) || !present) return {kDefaultUrl};
  return urls;
}

bool db_write_urls(const std::vector<std::string> &urls, std::string &error) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    error = kStorageNotReady;
    return false;
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    error = "out of memory";
    return false;
  }
  for (const auto &url : urls) cJSON_AddItemToArray(arr, cJSON_CreateString(url.c_str()));
  char *text = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  if (text == nullptr) {
    error = "out of memory";
    return false;
  }

  bool ok = false;
  bam_storage_lock();
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO settings (key, value, created_at, updated_at) "
                           "VALUES (?1, ?2, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
                           "ON CONFLICT(key) DO UPDATE SET value = excluded.value, "
                           "updated_at = CURRENT_TIMESTAMP;",
                           -1, &stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, kUrlsKey, -1, SQLITE_STATIC);
      sqlite3_bind_text(stmt, 2, text, -1, SQLITE_TRANSIENT);
      ok = sqlite3_step(stmt) == SQLITE_DONE;
      sqlite3_finalize(stmt);
    }
    if (ok) {
      ok = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
    } else {
      sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
  }
  bam_storage_unlock();
  cJSON_free(text);
  if (!ok) error = "database error";
  return ok;
}

bool db_read_setting_text(const char *key, std::string &out, bool &present) {
  out.clear();
  present = false;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  bam_storage_lock();
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1 LIMIT 1;", -1, &stmt, nullptr) ==
      SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      const unsigned char *text = sqlite3_column_text(stmt, 0);
      if (text != nullptr) {
        present = true;
        out = reinterpret_cast<const char *>(text);
      }
    }
    sqlite3_finalize(stmt);
  }
  bam_storage_unlock();
  return true;
}

bool db_write_setting_text(const char *key, const std::string &text, std::string &error) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    error = kStorageNotReady;
    return false;
  }
  bool ok = false;
  bam_storage_lock();
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO settings (key, value, created_at, updated_at) "
                           "VALUES (?1, ?2, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
                           "ON CONFLICT(key) DO UPDATE SET value = excluded.value, "
                           "updated_at = CURRENT_TIMESTAMP;",
                           -1, &stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
      sqlite3_bind_text(stmt, 2, text.c_str(), -1, SQLITE_TRANSIENT);
      ok = sqlite3_step(stmt) == SQLITE_DONE;
      sqlite3_finalize(stmt);
    }
    if (ok) {
      ok = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
    } else {
      sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
  }
  bam_storage_unlock();
  if (!ok) error = "database error";
  return ok;
}

// ---- validation -------------------------------------------------------------

bool normalize_url(const std::string &raw, std::string &out, std::string &error) {
  const size_t start = raw.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) {
    error = "Bitte einen BuddySearch-Hostnamen angeben.";
    return false;
  }
  const size_t end = raw.find_last_not_of(" \t\r\n");
  std::string url = raw.substr(start, end - start + 1);
  if (url.empty()) {
    error = "Bitte einen BuddySearch-Hostnamen angeben.";
    return false;
  }
  const std::string lower = lower_ascii(url);
  if (lower.rfind("http://", 0) == 0) {
    url = url.substr(7);
  } else if (lower.rfind("https://", 0) == 0) {
    error = "Bitte nur den Hostnamen oder die IP-Adresse angeben (BuddySearch nutzt HTTP).";
    return false;
  } else if (url.find("://") != std::string::npos) {
    error = "Bitte nur den Hostnamen oder die IP-Adresse angeben.";
    return false;
  }
  while (!url.empty() && url.back() == '/') url.pop_back();
  if (url.empty()) {
    error = "Bitte einen BuddySearch-Hostnamen angeben.";
    return false;
  }
  for (char c : url) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '/' || c == '?' || c == '#' || c == '@') {
      error = "Bitte nur den Hostnamen oder die IP-Adresse angeben (ohne Pfad).";
      return false;
    }
  }
  out = "http://" + url;
  if (out.size() > 180) {
    error = "Die BuddySearch-Adresse ist zu lang.";
    return false;
  }
  return true;
}

// ---- discovery JSON ---------------------------------------------------------

cJSON *discovery_json(void) {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "running", s_discovery.running);
  cJSON_AddBoolToObject(obj, "done", s_discovery.done);
  cJSON_AddNumberToObject(obj, "generation", s_discovery.generation);
  cJSON_AddStringToObject(obj, "message", s_discovery.message.c_str());
  cJSON *results = cJSON_AddArrayToObject(obj, "results");
  if (results != nullptr) {
    for (const auto &r : s_discovery.results) {
      cJSON *item = cJSON_CreateObject();
      if (item == nullptr) continue;
      cJSON_AddStringToObject(item, "host", r.host.c_str());
      cJSON_AddStringToObject(item, "hostname", r.hostname.c_str());
      cJSON_AddStringToObject(item, "ip", r.ip.c_str());
      cJSON_AddStringToObject(item, "version", r.version.c_str());
      cJSON_AddStringToObject(item, "chip", r.chip.c_str());
      cJSON_AddStringToObject(item, "mac", r.mac.c_str());
      cJSON_AddItemToArray(results, item);
    }
  }
  return obj;
}

cJSON *config_json(int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  const std::vector<std::string> urls = load_urls();
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return error_json(500, "out of memory", status);
  cJSON *arr = cJSON_AddArrayToObject(obj, "urls");
  if (arr != nullptr) {
    for (const auto &url : urls) cJSON_AddItemToArray(arr, cJSON_CreateString(url.c_str()));
  }
  cJSON_AddBoolToObject(obj, "enabled", !urls.empty());
  cJSON_AddNumberToObject(obj, "max_targets", static_cast<double>(kMaxTargets));
  cJSON *disc = discovery_json();
  if (disc != nullptr) cJSON_AddItemToObject(obj, "discovery", disc);
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- HTTP probe for GET /api/meta ------------------------------------------

std::string dechunk(const std::string &in) {
  std::string out;
  size_t pos = 0;
  while (pos < in.size()) {
    const size_t line_end = in.find("\r\n", pos);
    if (line_end == std::string::npos) break;
    std::string size_str = in.substr(pos, line_end - pos);
    const size_t semi = size_str.find(';');
    if (semi != std::string::npos) size_str.resize(semi);
    const unsigned long n = strtoul(size_str.c_str(), nullptr, 16);
    if (n == 0) break;
    pos = line_end + 2;
    size_t take = n;
    if (pos + take > in.size()) take = in.size() - pos;
    out.append(in, pos, take);
    pos += take;
    if (pos + 2 <= in.size() && in.compare(pos, 2, "\r\n") == 0) pos += 2;
  }
  return out;
}

bool host_is_ipv4(const std::string &host) {
  unsigned a = 0, b = 0, c = 0, d = 0;
  char extra = 0;
  if (sscanf(host.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4) return false;
  return a <= 255 && b <= 255 && c <= 255 && d <= 255;
}

bool ensure_mdns_ready() {
  if (s_mdns_ready) return true;
  if (mdns_init() != ESP_OK) return false;
  s_mdns_ready = true;
  return true;
}

std::string resolve_host_ipv4(const std::string &host) {
  if (host_is_ipv4(host)) return host;
  const std::string lower = lower_ascii(host);
  if (lower.size() >= 6 && lower.compare(lower.size() - 6, 6, ".local") == 0) {
    if (!ensure_mdns_ready()) return "";
    const std::string label = host.substr(0, host.size() - 6);
    if (label.empty()) return "";
    esp_ip4_addr_t a4 = {};
    if (mdns_query_a(label.c_str(), 800, &a4) == ESP_OK) return ipv4_text(a4);
    return "";
  }
  return host;
}

struct HttpResult {
  bool transport_ok = false;
  int status = 0;
  std::string body;
  std::string error;
};

HttpResult http_request(const std::string &host, uint16_t port, const std::string &method,
                        const std::string &path, const std::string &body, uint32_t timeout_ms) {
  HttpResult out;
  const std::string ip = resolve_host_ipv4(host);
  if (ip.empty()) {
    out.error = "Verbindung fehlgeschlagen (DNS)";
    return out;
  }
  char port_buf[8];
  snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(port));
  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  if (getaddrinfo(ip.c_str(), port_buf, &hints, &res) != 0 || res == nullptr) {
    out.error = "Verbindung fehlgeschlagen (DNS)";
    return out;
  }
  const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    freeaddrinfo(res);
    out.error = "Verbindung fehlgeschlagen (socket)";
    return out;
  }
  struct timeval tv = {};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  const bool connected = connect(fd, res->ai_addr, res->ai_addrlen) == 0;
  freeaddrinfo(res);
  if (!connected) {
    close(fd);
    out.error = "Verbindung fehlgeschlagen (connect)";
    return out;
  }
  const std::string host_header = port == 80 ? host : (host + ":" + std::to_string(port));
  std::string request = method + " " + path + " HTTP/1.1\r\nHost: " + host_header +
                        "\r\nAccept: application/json\r\n";
  if (!body.empty()) {
    request += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
  }
  request += "Connection: close\r\n\r\n" + body;
  size_t sent = 0;
  while (sent < request.size()) {
    const int n = send(fd, request.data() + sent, request.size() - sent, 0);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
  std::string raw;
  if (sent == request.size()) {
    char buf[1024];
    while (raw.size() < 32768) {
      const int n = recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      raw.append(buf, static_cast<size_t>(n));
    }
  }
  close(fd);
  if (sent != request.size()) {
    out.error = "Verbindung fehlgeschlagen (send)";
    return out;
  }
  if (raw.empty()) {
    out.error = "Verbindung fehlgeschlagen (recv)";
    return out;
  }
  const size_t line_end = raw.find("\r\n");
  const std::string status_line = raw.substr(0, line_end == std::string::npos ? raw.size() : line_end);
  const size_t sp = status_line.find(' ');
  if (sp == std::string::npos) {
    out.error = "Ung\xc3\xbcltige Antwort";
    return out;
  }
  out.status = atoi(status_line.c_str() + sp + 1);
  if (out.status <= 0) {
    out.error = "Ung\xc3\xbcltige Antwort";
    return out;
  }
  const size_t header_end = raw.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    out.error = "Ung\xc3\xbcltige Antwort";
    return out;
  }
  const std::string headers = lower_ascii(raw.substr(0, header_end));
  std::string response_body = raw.substr(header_end + 4);
  if (headers.find("transfer-encoding: chunked") != std::string::npos) response_body = dechunk(response_body);
  out.transport_ok = true;
  out.body = std::move(response_body);
  return out;
}

bool probe_meta(const std::string &host, uint16_t port, std::string &body_out) {
  HttpResult result = http_request(host, port, "GET", "/api/meta", "", 1200);
  if (!result.transport_ok || result.status != 200) return false;
  body_out = std::move(result.body);
  return true;
}

std::string json_string_field(const cJSON *obj, const char *name) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, name);
  if (cJSON_IsString(item) && item->valuestring != nullptr) return item->valuestring;
  return "";
}

// ---- mDNS discovery ---------------------------------------------------------

void run_discovery(std::vector<DiscoveryResult> &found, std::string &message) {
  if (!s_mdns_ready) {
    const esp_err_t init_err = mdns_init();
    if (init_err != ESP_OK) {
      message = "mDNS ist nicht verfuegbar.";
      return;
    }
    s_mdns_ready = true;
  }

  mdns_result_t *results = nullptr;
  const esp_err_t query_err = mdns_query_ptr("_http", "_tcp", 2500, 24, &results);
  if (query_err != ESP_OK) {
    if (results != nullptr) mdns_query_results_free(results);
    message = std::string("mDNS-Suche fehlgeschlagen: ") + esp_err_to_name(query_err);
    return;
  }

  struct Candidate {
    std::string ip;
    std::string hostname;
    std::string instance;
    uint16_t port = 80;
    int priority = 1;
  };
  std::vector<Candidate> candidates;
  for (mdns_result_t *r = results; r != nullptr; r = r->next) {
    std::string host_label = r->hostname != nullptr ? r->hostname : "";
    while (!host_label.empty() && host_label.back() == '.') host_label.pop_back();
    const std::string lhost = lower_ascii(host_label);
    if (lhost.size() > 6 && lhost.compare(lhost.size() - 6, 6, ".local") == 0) {
      host_label.resize(host_label.size() - 6);
    }
    const std::string hostname = host_label.empty() ? std::string() : (host_label + ".local");
    const std::string instance = r->instance_name != nullptr ? r->instance_name : "";
    std::string ip;
    for (mdns_ip_addr_t *a = r->addr; a != nullptr; a = a->next) {
      if (a->addr.type == ESP_IPADDR_TYPE_V4) {
        ip = ipv4_text(a->addr.u_addr.ip4);
        break;
      }
    }
    if (ip.empty() && !host_label.empty()) {
      esp_ip4_addr_t a4 = {};
      if (mdns_query_a(host_label.c_str(), 500, &a4) == ESP_OK) ip = ipv4_text(a4);
    }
    if (ip.empty() && hostname.empty()) continue;
    Candidate c;
    c.ip = ip;
    c.hostname = hostname;
    c.instance = instance;
    c.port = r->port != 0 ? r->port : 80;
    const std::string lname = lower_ascii(hostname + " " + instance);
    c.priority =
        (lname.find("buddy") != std::string::npos || lname.find("spool") != std::string::npos) ? 0 : 1;
    bool duplicate = false;
    for (const auto &existing : candidates) {
      if (existing.ip == c.ip && existing.hostname == c.hostname && existing.port == c.port) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) candidates.push_back(std::move(c));
  }
  mdns_query_results_free(results);

  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const Candidate &a, const Candidate &b) { return a.priority < b.priority; });
  if (candidates.size() > 24) candidates.resize(24);

  for (const auto &c : candidates) {
    const std::string connect_host = !c.ip.empty() ? c.ip : c.hostname;
    std::string host = connect_host;
    if (c.port != 80) host += ":" + std::to_string(static_cast<unsigned>(c.port));
    std::string body;
    if (!probe_meta(connect_host, c.port, body)) continue;
    cJSON *meta = cJSON_Parse(body.c_str());
    if (meta == nullptr || !cJSON_IsObject(meta)) {
      if (meta != nullptr) cJSON_Delete(meta);
      continue;
    }
    const std::string name = json_string_field(meta, "name");
    if (name.find("BuddySearch") == std::string::npos) {
      cJSON_Delete(meta);
      continue;
    }
    bool already = false;
    for (const auto &existing : found) {
      if (existing.host == host) {
        already = true;
        break;
      }
    }
    if (!already) {
      DiscoveryResult item;
      item.host = host;
      item.hostname = c.hostname;
      item.ip = c.ip;
      item.version = json_string_field(meta, "version");
      item.chip = json_string_field(meta, "chip");
      item.mac = json_string_field(meta, "mac");
      found.push_back(std::move(item));
    }
    cJSON_Delete(meta);
  }

  if (found.empty()) {
    message = "Keine BuddySearch-Ger\xc3\xa4te im lokalen Netzwerk gefunden.";
  } else if (found.size() == 1) {
    message = "1 BuddySearch-Ger\xc3\xa4t gefunden.";
  } else {
    message = std::to_string(found.size()) + " BuddySearch-Ger\xc3\xa4te gefunden.";
  }
}

// ---- search forwarding (background worker, coalesced) -----------------------

SemaphoreHandle_t s_fwd_mutex = nullptr;
SemaphoreHandle_t s_fwd_wake = nullptr;
TaskHandle_t s_fwd_task = nullptr;
std::string s_fwd_pending;
bool s_fwd_has_pending = false;

bool parse_http_url(const std::string &url, std::string &host, uint16_t &port) {
  if (url.rfind("http://", 0) != 0) return false;
  std::string rest = url.substr(7);
  const size_t slash = rest.find('/');
  if (slash != std::string::npos) rest.resize(slash);
  if (rest.empty()) return false;
  port = 80;
  const size_t colon = rest.rfind(':');
  if (colon != std::string::npos && rest.find(':') == colon) {
    host = rest.substr(0, colon);
    const std::string port_text = rest.substr(colon + 1);
    char *end = nullptr;
    const long value = strtol(port_text.c_str(), &end, 10);
    if (end == port_text.c_str() || *end != '\0' || value <= 0 || value > 65535) return false;
    port = static_cast<uint16_t>(value);
  } else {
    host = rest;
  }
  return !host.empty();
}

bool post_search(const std::string &url, const std::string &payload) {
  std::string host;
  uint16_t port = 80;
  if (!parse_http_url(url, host, port)) return false;
  HttpResult result = http_request(host, port, "POST", "/api/search", payload, 1500);
  if (!result.transport_ok || result.status != 200) {
    ESP_LOGW(TAG, "BuddySearch POST %s failed (%s, HTTP %d)", url.c_str(),
             result.transport_ok ? "status" : result.error.c_str(), result.status);
    return false;
  }
  return true;
}

void forward_worker(void *) {
  for (;;) {
    if (xSemaphoreTake(s_fwd_wake, portMAX_DELAY) != pdTRUE) continue;
    for (;;) {
      vTaskDelay(pdMS_TO_TICKS(120));  // coalesce rapid search edits
      std::string payload;
      xSemaphoreTake(s_fwd_mutex, portMAX_DELAY);
      if (s_fwd_has_pending) {
        payload = s_fwd_pending;
        s_fwd_has_pending = false;
      }
      xSemaphoreGive(s_fwd_mutex);
      if (payload.empty()) break;
      const std::vector<std::string> urls = load_urls();
      if (urls.empty()) break;
      bool superseded = false;
      for (const auto &url : urls) {
        xSemaphoreTake(s_fwd_mutex, portMAX_DELAY);
        const bool newer = s_fwd_has_pending;
        xSemaphoreGive(s_fwd_mutex);
        if (newer) {
          superseded = true;
          break;
        }
        post_search(url, payload);
      }
      if (!superseded) break;
    }
  }
}

void ensure_forward_worker() {
  if (s_fwd_mutex == nullptr) s_fwd_mutex = xSemaphoreCreateMutex();
  if (s_fwd_wake == nullptr) s_fwd_wake = xSemaphoreCreateBinary();
  if (s_fwd_mutex == nullptr || s_fwd_wake == nullptr) return;
  if (s_fwd_task == nullptr) {
    if (xTaskCreate(forward_worker, "buddy_fwd", 6144, nullptr, 1, &s_fwd_task) != pdPASS) {
      ESP_LOGW(TAG, "BuddySearch forwarder task could not be started");
      s_fwd_task = nullptr;
    }
  }
}

// ---- BuddySearch device settings (Location-Format, LED, shelves) -----------

const std::vector<int> kFallbackPins = {10, 11, 12, 13, 14, 17, 18};

struct LocationShelf {
  std::string name;
  int pin = 0;
  bool enabled = false;
  int rows = 4;
  int cols = 5;
  int pps = 2;
};

struct LocationLed {
  int brightness = 75;
  std::string highlight_color = "#00E676";
  bool pulse = true;
  bool spool_color = false;
};

struct LocationTarget {
  std::string url;
  std::vector<int> allowed_pins;
  std::vector<LocationShelf> shelves;
  bool loaded = true;
};

struct LocationConfig {
  std::string location_format = kDefaultLocationFormat;
  LocationLed led;
  std::vector<LocationTarget> targets;
  bool saved = false;
};

struct LocationSyncResult {
  std::string url;
  bool ok = false;
  std::string message;
};

struct LocationSyncState {
  bool running = false;
  std::string mode;
  int done = 0;
  int total = 0;
  std::vector<LocationSyncResult> results;
};

LocationSyncState s_loc_sync;

std::string trim_copy(const std::string &in) {
  const size_t start = in.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return "";
  const size_t end = in.find_last_not_of(" \t\r\n");
  return in.substr(start, end - start + 1);
}

LocationShelf default_shelf(size_t index, bool pad = false) {
  LocationShelf shelf;
  shelf.pin = pad ? 0 : static_cast<int>(10 + index);
  return shelf;
}

std::vector<LocationShelf> default_shelves() {
  std::vector<LocationShelf> out;
  for (size_t i = 0; i < 4; ++i) out.push_back(default_shelf(i));
  return out;
}

bool valid_location_format(const std::string &raw) {
  const std::string value = trim_copy(raw);
  if (value.empty() || value.size() >= 64) return false;
  for (unsigned char c : value) {
    if (c < 0x20) return false;
  }
  int shelf = 0, row = 0, col = 0;
  size_t i = 0;
  while (i < value.size()) {
    const char c = value[i];
    if (c == '{') {
      const size_t end = value.find('}', i + 1);
      if (end == std::string::npos) return false;
      const std::string token = value.substr(i + 1, end - i - 1);
      if (token == "shelf") shelf++;
      else if (token == "row") row++;
      else if (token == "col") col++;
      else return false;
      i = end + 1;
    } else if (c == '}') {
      return false;
    } else {
      i++;
    }
  }
  return shelf == 1 && row == 1 && col == 1;
}

bool normalize_hex_color(const std::string &raw, std::string &out) {
  const std::string value = trim_copy(raw);
  if (value.size() != 7 || value[0] != '#') return false;
  std::string norm = "#";
  for (size_t i = 1; i < 7; ++i) {
    const char c = value[i];
    if (c >= '0' && c <= '9') norm += c;
    else if (c >= 'a' && c <= 'f') norm += static_cast<char>(c - 'a' + 'A');
    else if (c >= 'A' && c <= 'F') norm += c;
    else return false;
  }
  out = norm;
  return true;
}

int json_int_or(const cJSON *obj, const char *key, int def) {
  if (!cJSON_IsObject(obj)) return def;
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (!cJSON_IsNumber(item)) return def;
  const double value = item->valuedouble;
  if (value < -2147483648.0 || value > 2147483647.0) return def;
  const int iv = static_cast<int>(value);
  return static_cast<double>(iv) == value ? iv : def;
}

bool json_int_strict(const cJSON *obj, const char *key, int &out) {
  if (!cJSON_IsObject(obj)) return false;
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (!cJSON_IsNumber(item)) return false;
  const double value = item->valuedouble;
  if (value < -2147483648.0 || value > 2147483647.0) return false;
  const int iv = static_cast<int>(value);
  if (static_cast<double>(iv) != value) return false;
  out = iv;
  return true;
}

std::vector<int> json_int_list(const cJSON *obj, const char *key) {
  std::vector<int> out;
  if (!cJSON_IsObject(obj)) return out;
  const cJSON *arr = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (!cJSON_IsArray(arr)) return out;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, arr) {
    if (!cJSON_IsNumber(item)) continue;
    const double value = item->valuedouble;
    if (value < -2147483648.0 || value > 2147483647.0) continue;
    const int iv = static_cast<int>(value);
    if (static_cast<double>(iv) == value) out.push_back(iv);
  }
  return out;
}

LocationShelf parse_shelf_lenient(const cJSON *obj, int default_pin) {
  LocationShelf shelf;
  shelf.pin = default_pin;
  if (!cJSON_IsObject(obj)) return shelf;
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(obj, "name");
  if (cJSON_IsString(name) && name->valuestring != nullptr) shelf.name = name->valuestring;
  shelf.pin = json_int_or(obj, "pin", default_pin);
  const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(obj, "enabled");
  if (cJSON_IsBool(enabled)) shelf.enabled = cJSON_IsTrue(enabled);
  shelf.rows = json_int_or(obj, "rows", 4);
  shelf.cols = json_int_or(obj, "cols", 5);
  shelf.pps = json_int_or(obj, "pixelsPerSpool", 2);
  return shelf;
}

bool load_stored_locations(LocationConfig &out) {
  out = LocationConfig{};
  std::string text;
  bool present = false;
  if (!db_read_setting_text(kLocationsKey, text, present) || !present) return false;
  cJSON *doc = cJSON_Parse(text.c_str());
  if (doc == nullptr) return false;
  bool ok = false;
  if (cJSON_IsObject(doc)) {
    const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(doc, "locationFormat");
    if (cJSON_IsString(fmt) && fmt->valuestring != nullptr && valid_location_format(fmt->valuestring)) {
      out.location_format = trim_copy(fmt->valuestring);
      const cJSON *led = cJSON_GetObjectItemCaseSensitive(doc, "led");
      if (cJSON_IsObject(led)) {
        const int brightness = json_int_or(led, "brightness", 75);
        if (brightness >= 0 && brightness <= 100) out.led.brightness = brightness;
        const cJSON *color = cJSON_GetObjectItemCaseSensitive(led, "highlightColor");
        std::string norm;
        if (cJSON_IsString(color) && color->valuestring != nullptr &&
            normalize_hex_color(color->valuestring, norm)) {
          out.led.highlight_color = norm;
        }
        const cJSON *pulse = cJSON_GetObjectItemCaseSensitive(led, "pulse");
        if (cJSON_IsBool(pulse)) out.led.pulse = cJSON_IsTrue(pulse);
        const cJSON *spool_color = cJSON_GetObjectItemCaseSensitive(led, "spoolColor");
        if (cJSON_IsBool(spool_color)) out.led.spool_color = cJSON_IsTrue(spool_color);
      }
      const cJSON *targets = cJSON_GetObjectItemCaseSensitive(doc, "targets");
      if (cJSON_IsArray(targets)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, targets) {
          if (!cJSON_IsObject(item)) continue;
          const cJSON *url = cJSON_GetObjectItemCaseSensitive(item, "url");
          if (!cJSON_IsString(url) || url->valuestring == nullptr || url->valuestring[0] == '\0') continue;
          LocationTarget target;
          target.url = url->valuestring;
          target.loaded = true;
          target.allowed_pins = json_int_list(item, "allowedPins");
          const cJSON *shelves = cJSON_GetObjectItemCaseSensitive(item, "shelves");
          if (cJSON_IsArray(shelves)) {
            const cJSON *shelf = nullptr;
            cJSON_ArrayForEach(shelf, shelves) {
              if (target.shelves.size() >= 4) break;
              target.shelves.push_back(parse_shelf_lenient(shelf, 0));
            }
          }
          while (target.shelves.size() < 4) {
            target.shelves.push_back(default_shelf(target.shelves.size(), true));
          }
          out.targets.push_back(std::move(target));
        }
      }
      out.saved = true;
      ok = true;
    }
  }
  cJSON_Delete(doc);
  return ok;
}

bool save_stored_locations(const LocationConfig &cfg, std::string &error) {
  cJSON *doc = cJSON_CreateObject();
  if (doc == nullptr) {
    error = "out of memory";
    return false;
  }
  cJSON_AddStringToObject(doc, "locationFormat", cfg.location_format.c_str());
  cJSON *led = cJSON_AddObjectToObject(doc, "led");
  if (led != nullptr) {
    cJSON_AddNumberToObject(led, "brightness", cfg.led.brightness);
    cJSON_AddStringToObject(led, "highlightColor", cfg.led.highlight_color.c_str());
    cJSON_AddBoolToObject(led, "pulse", cfg.led.pulse);
    cJSON_AddBoolToObject(led, "spoolColor", cfg.led.spool_color);
  }
  cJSON *targets = cJSON_AddArrayToObject(doc, "targets");
  if (targets != nullptr) {
    for (const auto &target : cfg.targets) {
      cJSON *t = cJSON_CreateObject();
      if (t == nullptr) continue;
      cJSON_AddStringToObject(t, "url", target.url.c_str());
      cJSON *pins = cJSON_AddArrayToObject(t, "allowedPins");
      if (pins != nullptr) {
        for (int pin : target.allowed_pins) cJSON_AddItemToArray(pins, cJSON_CreateNumber(pin));
      }
      cJSON *shelves = cJSON_AddArrayToObject(t, "shelves");
      if (shelves != nullptr) {
        for (const auto &shelf : target.shelves) {
          cJSON *s = cJSON_CreateObject();
          if (s == nullptr) continue;
          cJSON_AddStringToObject(s, "name", shelf.name.c_str());
          cJSON_AddNumberToObject(s, "pin", shelf.pin);
          cJSON_AddBoolToObject(s, "enabled", shelf.enabled);
          cJSON_AddNumberToObject(s, "rows", shelf.rows);
          cJSON_AddNumberToObject(s, "cols", shelf.cols);
          cJSON_AddNumberToObject(s, "pixelsPerSpool", shelf.pps);
          cJSON_AddItemToArray(shelves, s);
        }
      }
      cJSON_AddItemToArray(targets, t);
    }
  }
  char *text = cJSON_PrintUnformatted(doc);
  cJSON_Delete(doc);
  if (text == nullptr) {
    error = "out of memory";
    return false;
  }
  const std::string stored(text);
  cJSON_free(text);
  return db_write_setting_text(kLocationsKey, stored, error);
}

void prune_stored_locations(const std::vector<std::string> &urls) {
  LocationConfig stored;
  if (!load_stored_locations(stored)) return;
  std::vector<LocationTarget> kept;
  for (const auto &target : stored.targets) {
    if (std::find(urls.begin(), urls.end(), target.url) != urls.end()) kept.push_back(target);
  }
  if (kept.size() == stored.targets.size()) return;
  stored.targets = std::move(kept);
  std::string error;
  save_stored_locations(stored, error);
}

cJSON *locations_sync_json() {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "running", s_loc_sync.running);
  cJSON_AddStringToObject(obj, "mode", s_loc_sync.mode.c_str());
  cJSON_AddNumberToObject(obj, "done", s_loc_sync.done);
  cJSON_AddNumberToObject(obj, "total", s_loc_sync.total);
  cJSON *results = cJSON_AddArrayToObject(obj, "results");
  if (results != nullptr) {
    for (const auto &result : s_loc_sync.results) {
      cJSON *item = cJSON_CreateObject();
      if (item == nullptr) continue;
      cJSON_AddStringToObject(item, "url", result.url.c_str());
      cJSON_AddBoolToObject(item, "ok", result.ok);
      cJSON_AddStringToObject(item, "message", result.message.c_str());
      cJSON_AddItemToArray(results, item);
    }
  }
  return obj;
}

void add_shelf_json(cJSON *target, const LocationShelf &shelf) {
  cJSON *s = cJSON_CreateObject();
  if (s == nullptr) return;
  cJSON_AddStringToObject(s, "name", shelf.name.c_str());
  cJSON_AddNumberToObject(s, "pin", shelf.pin);
  cJSON_AddBoolToObject(s, "enabled", shelf.enabled);
  cJSON_AddNumberToObject(s, "rows", shelf.rows);
  cJSON_AddNumberToObject(s, "cols", shelf.cols);
  cJSON_AddNumberToObject(s, "pixelsPerSpool", shelf.pps);
  cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(target, "shelves"), s);
}

cJSON *locations_payload_json() {
  const std::vector<std::string> urls = load_urls();
  LocationConfig stored;
  const bool has_stored = load_stored_locations(stored);
  LocationConfig effective;
  if (has_stored) effective = stored;
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  cJSON_AddStringToObject(root, "locationFormat", effective.location_format.c_str());
  cJSON *led = cJSON_AddObjectToObject(root, "led");
  if (led != nullptr) {
    cJSON_AddNumberToObject(led, "brightness", effective.led.brightness);
    cJSON_AddStringToObject(led, "highlightColor", effective.led.highlight_color.c_str());
    cJSON_AddBoolToObject(led, "pulse", effective.led.pulse);
    cJSON_AddBoolToObject(led, "spoolColor", effective.led.spool_color);
  }
  cJSON_AddBoolToObject(root, "saved", has_stored);
  cJSON *targets = cJSON_AddArrayToObject(root, "targets");
  for (const auto &url : urls) {
    LocationTarget target;
    bool found = false;
    if (has_stored) {
      for (const auto &stored_target : stored.targets) {
        if (stored_target.url == url) {
          target = stored_target;
          found = true;
          break;
        }
      }
    }
    if (!found) {
      target = LocationTarget{};
      target.url = url;
      target.loaded = false;
      target.shelves = default_shelves();
    } else {
      target.loaded = true;
      while (target.shelves.size() < 4) target.shelves.push_back(default_shelf(target.shelves.size(), true));
    }
    cJSON *t = cJSON_CreateObject();
    if (t == nullptr) continue;
    cJSON_AddStringToObject(t, "url", url.c_str());
    cJSON_AddBoolToObject(t, "loaded", target.loaded);
    cJSON *pins = cJSON_AddArrayToObject(t, "allowedPins");
    if (pins != nullptr) {
      for (int pin : target.allowed_pins) cJSON_AddItemToArray(pins, cJSON_CreateNumber(pin));
    }
    cJSON_AddArrayToObject(t, "shelves");
    for (const auto &shelf : target.shelves) add_shelf_json(t, shelf);
    cJSON_AddItemToArray(targets, t);
  }
  cJSON *sync = locations_sync_json();
  if (sync != nullptr) cJSON_AddItemToObject(root, "sync", sync);
  return root;
}

std::string http_error_text(int status, const std::string &body) {
  std::string text = "HTTP " + std::to_string(status);
  cJSON *doc = cJSON_Parse(body.c_str());
  if (doc != nullptr) {
    if (cJSON_IsObject(doc)) {
      std::string detail = json_string_field(doc, "error");
      if (detail.empty()) detail = json_string_field(doc, "detail");
      if (!detail.empty()) text += ": " + detail;
    }
    cJSON_Delete(doc);
  }
  return text;
}

std::vector<LocationSyncResult> push_locations(const LocationConfig &cfg) {
  std::vector<LocationSyncResult> results;
  cJSON *format_doc = cJSON_CreateObject();
  cJSON_AddStringToObject(format_doc, "locationFormat", cfg.location_format.c_str());
  char *format_text = cJSON_PrintUnformatted(format_doc);
  cJSON_Delete(format_doc);
  const std::string format_body = format_text != nullptr ? format_text : "";
  if (format_text != nullptr) cJSON_free(format_text);

  for (const auto &target : cfg.targets) {
    LocationSyncResult result;
    result.url = target.url;
    std::string host;
    uint16_t port = 80;
    if (!parse_http_url(target.url, host, port)) {
      result.message = "Verbindung fehlgeschlagen (URL)";
      results.push_back(result);
      continue;
    }
    HttpResult first = http_request(host, port, "PUT", "/api/config/bambuddy", format_body, 1500);
    if (!first.transport_ok) {
      result.message = "Location-Format: " + first.error;
    } else if (first.status != 200) {
      result.message = "Location-Format: " + http_error_text(first.status, first.body);
    } else {
      cJSON *led_doc = cJSON_CreateObject();
      cJSON_AddNumberToObject(led_doc, "brightness", cfg.led.brightness);
      cJSON_AddStringToObject(led_doc, "highlightColor", cfg.led.highlight_color.c_str());
      cJSON_AddBoolToObject(led_doc, "pulse", cfg.led.pulse);
      cJSON_AddBoolToObject(led_doc, "spoolColor", cfg.led.spool_color);
      cJSON *shelves = cJSON_AddArrayToObject(led_doc, "shelves");
      if (shelves != nullptr) {
        for (const auto &shelf : target.shelves) {
          cJSON *s = cJSON_CreateObject();
          if (s == nullptr) continue;
          cJSON_AddStringToObject(s, "name", shelf.name.c_str());
          cJSON_AddNumberToObject(s, "pin", shelf.pin);
          cJSON_AddBoolToObject(s, "enabled", shelf.enabled);
          cJSON_AddNumberToObject(s, "rows", shelf.rows);
          cJSON_AddNumberToObject(s, "cols", shelf.cols);
          cJSON_AddNumberToObject(s, "pixelsPerSpool", shelf.pps);
          cJSON_AddItemToArray(shelves, s);
        }
      }
      char *led_text = cJSON_PrintUnformatted(led_doc);
      cJSON_Delete(led_doc);
      const std::string led_body = led_text != nullptr ? led_text : "";
      if (led_text != nullptr) cJSON_free(led_text);
      HttpResult second = http_request(host, port, "PUT", "/api/config/led", led_body, 1500);
      if (!second.transport_ok) {
        result.message = "Regale: " + second.error;
      } else if (second.status != 200) {
        result.message = "Regale: " + http_error_text(second.status, second.body);
      } else {
        result.ok = true;
      }
    }
    results.push_back(result);
  }
  return results;
}

bool parse_device_config(const std::string &url, const std::string &body, LocationTarget &target,
                         std::string &device_format, LocationLed &device_led, std::string &error) {
  device_led = LocationLed{};
  device_format.clear();
  cJSON *doc = cJSON_Parse(body.c_str());
  if (doc == nullptr || !cJSON_IsObject(doc)) {
    if (doc != nullptr) cJSON_Delete(doc);
    error = "Antwort des Ger\xc3\xa4ts ist kein g\xc3\xbcltiges JSON";
    return false;
  }
  const cJSON *cfg = cJSON_GetObjectItemCaseSensitive(doc, "config");
  if (!cJSON_IsObject(cfg)) {
    cJSON_Delete(doc);
    error = "Antwort enth\xc3\xa4lt keine Konfiguration";
    return false;
  }
  const cJSON *led = cJSON_GetObjectItemCaseSensitive(cfg, "led");
  const cJSON *shelves = cJSON_IsObject(led) ? cJSON_GetObjectItemCaseSensitive(led, "shelves") : nullptr;
  if (!cJSON_IsObject(led) || !cJSON_IsArray(shelves)) {
    cJSON_Delete(doc);
    error = "Konfiguration enth\xc3\xa4lt keine Regal-Daten";
    return false;
  }
  target = LocationTarget{};
  target.url = url;
  target.loaded = true;
  const int brightness = json_int_or(led, "brightness", 75);
  if (brightness >= 0 && brightness <= 100) device_led.brightness = brightness;
  const cJSON *color = cJSON_GetObjectItemCaseSensitive(led, "highlightColor");
  std::string norm;
  if (cJSON_IsString(color) && color->valuestring != nullptr && normalize_hex_color(color->valuestring, norm)) {
    device_led.highlight_color = norm;
  }
  const cJSON *pulse = cJSON_GetObjectItemCaseSensitive(led, "pulse");
  if (cJSON_IsBool(pulse)) device_led.pulse = cJSON_IsTrue(pulse);
  const cJSON *spool_color = cJSON_GetObjectItemCaseSensitive(led, "spoolColor");
  if (cJSON_IsBool(spool_color)) device_led.spool_color = cJSON_IsTrue(spool_color);
  target.allowed_pins = json_int_list(led, "allowedPins");
  int shelf_count = 0;
  const cJSON *shelf = nullptr;
  cJSON_ArrayForEach(shelf, shelves) {
    shelf_count++;
    if (target.shelves.size() < 4) target.shelves.push_back(parse_shelf_lenient(shelf, -1));
  }
  if (shelf_count < 4 || target.shelves.size() != 4) {
    cJSON_Delete(doc);
    error = "Ger\xc3\xa4t liefert nicht genau 4 Regale";
    return false;
  }
  const cJSON *bambuddy = cJSON_GetObjectItemCaseSensitive(cfg, "bambuddy");
  if (cJSON_IsObject(bambuddy)) {
    const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(bambuddy, "locationFormat");
    if (cJSON_IsString(fmt) && fmt->valuestring != nullptr) device_format = fmt->valuestring;
  }
  cJSON_Delete(doc);
  return true;
}

std::string allowed_pins_label(const std::vector<int> &allowed) {
  const std::vector<int> &list = allowed.empty() ? kFallbackPins : allowed;
  std::string out;
  for (size_t i = 0; i < list.size(); ++i) {
    if (i != 0) out += ", ";
    out += std::to_string(list[i]);
  }
  return out;
}

bool pin_allowed_location(int pin, const std::vector<int> &allowed) {
  const std::vector<int> &list = allowed.empty() ? kFallbackPins : allowed;
  return std::find(list.begin(), list.end(), pin) != list.end();
}

bool validate_target_shelves(const std::string &url, const cJSON *provided,
                             const std::vector<LocationShelf> *old_shelves,
                             const std::vector<int> &allowed, std::vector<LocationShelf> &cleaned,
                             std::vector<std::string> &enabled_names, std::string &error) {
  if (provided == nullptr && old_shelves == nullptr) {
    error = "F\xc3\xbcr " + url + " fehlt die Regal-Konfiguration.";
    return false;
  }
  if (provided != nullptr) {
    if (!cJSON_IsArray(provided) || cJSON_GetArraySize(provided) != 4) {
      error = "Jedes BuddySearch-Ger\xc3\xa4t braucht genau 4 Regal-Eintr\xc3\xa4ge.";
      return false;
    }
  } else if (old_shelves->size() != 4) {
    error = "Jedes BuddySearch-Ger\xc3\xa4t braucht genau 4 Regal-Eintr\xc3\xa4ge.";
    return false;
  }

  cleaned.clear();
  std::vector<int> used_pins;
  int enabled_count = 0;
  for (int index = 0; index < 4; ++index) {
    const std::string where = "Regal " + std::to_string(index + 1) + " (" + url + "): ";
    LocationShelf shelf;
    if (provided != nullptr) {
      const cJSON *raw = cJSON_GetArrayItem(provided, index);
      if (!cJSON_IsObject(raw)) {
        error = where + "ung\xc3\xbcltiger Eintrag.";
        return false;
      }
      const cJSON *name = cJSON_GetObjectItemCaseSensitive(raw, "name");
      if (name != nullptr && !cJSON_IsString(name)) {
        error = where + "ung\xc3\xbcltiger Regalname.";
        return false;
      }
      shelf.name = trim_copy((cJSON_IsString(name) && name->valuestring != nullptr) ? name->valuestring : "");
      int pin = -1;
      if (!json_int_strict(raw, "pin", pin)) pin = -1;
      shelf.pin = pin;
      shelf.enabled = false;
      const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(raw, "enabled");
      if (enabled != nullptr) {
        if (!cJSON_IsBool(enabled)) {
          error = where + "ung\xc3\xbcltiger Eintrag.";
          return false;
        }
        shelf.enabled = cJSON_IsTrue(enabled);
      }
      int rows = -1, cols = -1, pps = -1;
      json_int_strict(raw, "rows", rows);
      json_int_strict(raw, "cols", cols);
      json_int_strict(raw, "pixelsPerSpool", pps);
      shelf.rows = rows;
      shelf.cols = cols;
      shelf.pps = pps;
    } else {
      shelf = (*old_shelves)[static_cast<size_t>(index)];
      shelf.name = trim_copy(shelf.name);
    }
    if (shelf.name.size() > 31) {
      error = where + "Name darf maximal 31 Zeichen lang sein.";
      return false;
    }
    if (!pin_allowed_location(shelf.pin, allowed)) {
      error = where + "GPIO " + std::to_string(shelf.pin) + " ist nicht erlaubt (erlaubt: " +
              allowed_pins_label(allowed) + ").";
      return false;
    }
    if (shelf.rows < 1 || shelf.rows > 12 || shelf.cols < 1 || shelf.cols > 12 ||
        shelf.pps < 1 || shelf.pps > 8) {
      error = where + "ung\xc3\xbcltiges Raster (1-12 Reihen/Spalten, 1-8 Pixel pro Spule).";
      return false;
    }
    if (static_cast<long>(shelf.rows) * shelf.cols * shelf.pps > 300) {
      error = where + "zu viele LEDs (maximal 300).";
      return false;
    }
    if (!shelf.enabled) {
      cleaned.push_back(shelf);
      continue;
    }
    if (shelf.name.empty()) {
      error = where + "Bitte einen Regalnamen eintragen.";
      return false;
    }
    const std::string key = lower_ascii(shelf.name);
    if (std::find(enabled_names.begin(), enabled_names.end(), key) != enabled_names.end()) {
      error = "Regalname \"" + shelf.name + "\" wird doppelt verwendet.";
      return false;
    }
    if (std::find(used_pins.begin(), used_pins.end(), shelf.pin) != used_pins.end()) {
      error = where + "GPIO " + std::to_string(shelf.pin) + " wird von mehreren Regalen verwendet.";
      return false;
    }
    enabled_names.push_back(key);
    used_pins.push_back(shelf.pin);
    enabled_count++;
    cleaned.push_back(shelf);
  }
  if (enabled_count == 0) {
    error = "Mindestens ein Regal muss bei " + url + " aktiviert sein.";
    return false;
  }
  return true;
}

cJSON *locations_update_impl(const cJSON *body, int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  if (!cJSON_IsObject(body)) return error_json(422, "Ung\xc3\xbcltige Konfiguration.", status);
  const cJSON *format_item = cJSON_GetObjectItemCaseSensitive(body, "locationFormat");
  if (!cJSON_IsString(format_item) || format_item->valuestring == nullptr ||
      !valid_location_format(format_item->valuestring)) {
    return error_json(
        422, "Location-Format muss {shelf}, {row} und {col} je einmal enthalten (maximal 63 Zeichen).", status);
  }
  LocationConfig cfg;
  cfg.location_format = trim_copy(format_item->valuestring);
  const cJSON *led_item = cJSON_GetObjectItemCaseSensitive(body, "led");
  if (!cJSON_IsObject(led_item)) return error_json(422, "led fehlt.", status);
  int brightness = -1;
  if (!json_int_strict(led_item, "brightness", brightness) || brightness < 0 || brightness > 100) {
    return error_json(422, "Helligkeit muss zwischen 0 und 100 Prozent liegen.", status);
  }
  cfg.led.brightness = brightness;
  const cJSON *color_item = cJSON_GetObjectItemCaseSensitive(led_item, "highlightColor");
  std::string color;
  if (!cJSON_IsString(color_item) || color_item->valuestring == nullptr ||
      !normalize_hex_color(color_item->valuestring, color)) {
    return error_json(422, "Markierungsfarbe muss das Format #RRGGBB haben.", status);
  }
  cfg.led.highlight_color = color;
  const cJSON *pulse_item = cJSON_GetObjectItemCaseSensitive(led_item, "pulse");
  const cJSON *spool_item = cJSON_GetObjectItemCaseSensitive(led_item, "spoolColor");
  if (!cJSON_IsBool(pulse_item) || !cJSON_IsBool(spool_item)) {
    return error_json(422, "Ung\xc3\xbcltige LED-Einstellung.", status);
  }
  cfg.led.pulse = cJSON_IsTrue(pulse_item);
  cfg.led.spool_color = cJSON_IsTrue(spool_item);

  const std::vector<std::string> urls = load_urls();
  if (urls.empty()) return error_json(422, "Keine BuddySearch-Ger\xc3\xa4te konfiguriert.", status);
  LocationConfig stored;
  const bool has_stored = load_stored_locations(stored);
  const cJSON *targets_item = cJSON_GetObjectItemCaseSensitive(body, "targets");
  if (!cJSON_IsArray(targets_item)) return error_json(422, "targets muss eine Liste sein.", status);
  std::map<std::string, const cJSON *> provided;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, targets_item) {
    if (!cJSON_IsObject(item)) return error_json(422, "Ung\xc3\xbcltiger Ger\xc3\xa4teeintrag.", status);
    const cJSON *url_item = cJSON_GetObjectItemCaseSensitive(item, "url");
    if (!cJSON_IsString(url_item) || url_item->valuestring == nullptr) {
      return error_json(422, "Ung\xc3\xbcltiger Ger\xc3\xa4teeintrag.", status);
    }
    const std::string url = url_item->valuestring;
    if (std::find(urls.begin(), urls.end(), url) == urls.end()) {
      return error_json(422, ("Unbekanntes BuddySearch-Ger\xc3\xa4t: " + url).c_str(), status);
    }
    provided[url] = cJSON_GetObjectItemCaseSensitive(item, "shelves");
  }

  std::vector<std::string> enabled_names;
  for (const auto &url : urls) {
    const LocationTarget *old = nullptr;
    if (has_stored) {
      for (const auto &stored_target : stored.targets) {
        if (stored_target.url == url) {
          old = &stored_target;
          break;
        }
      }
    }
    const std::vector<int> allowed = old != nullptr ? old->allowed_pins : std::vector<int>{};
    const cJSON *provided_shelves = nullptr;
    const std::vector<LocationShelf> *fallback_shelves = nullptr;
    const auto provided_it = provided.find(url);
    if (provided_it != provided.end()) {
      provided_shelves = provided_it->second;
      if (provided_shelves == nullptr) {
        return error_json(422, ("F\xc3\xbcr " + url + " fehlt die Regal-Konfiguration.").c_str(), status);
      }
    } else if (old != nullptr) {
      fallback_shelves = &old->shelves;
    } else {
      return error_json(422, ("F\xc3\xbcr " + url + " fehlt die Regal-Konfiguration.").c_str(), status);
    }
    LocationTarget target;
    target.url = url;
    target.allowed_pins = allowed;
    target.loaded = true;
    std::string error;
    if (!validate_target_shelves(url, provided_shelves, fallback_shelves, allowed, target.shelves,
                                 enabled_names, error)) {
      return error_json(422, error.c_str(), status);
    }
    cfg.targets.push_back(std::move(target));
  }
  cfg.saved = true;
  std::string save_error;
  if (!save_stored_locations(cfg, save_error)) {
    return error_json(save_error == kStorageNotReady ? 503 : 500, save_error.c_str(), status);
  }
  s_loc_sync = LocationSyncState{};
  s_loc_sync.mode = "push";
  s_loc_sync.total = static_cast<int>(urls.size());
  s_loc_sync.results = push_locations(cfg);
  s_loc_sync.done = static_cast<int>(s_loc_sync.results.size());
  if (status != nullptr) *status = 200;
  return locations_payload_json();
}

cJSON *locations_pull_impl(const cJSON *body, int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  bool include_shared = false;
  if (cJSON_IsObject(body)) {
    const cJSON *shared = cJSON_GetObjectItemCaseSensitive(body, "includeShared");
    if (cJSON_IsBool(shared)) include_shared = cJSON_IsTrue(shared);
  }
  const std::vector<std::string> urls = load_urls();
  LocationConfig cfg;
  const bool has_stored = load_stored_locations(cfg);
  std::map<std::string, LocationTarget> fresh;
  std::string pulled_format;
  bool have_format = false;
  LocationLed pulled_led;
  bool have_led = false;

  s_loc_sync = LocationSyncState{};
  s_loc_sync.mode = "pull";
  s_loc_sync.total = static_cast<int>(urls.size());
  for (const auto &url : urls) {
    LocationSyncResult result;
    result.url = url;
    std::string error;
    std::string host;
    uint16_t port = 80;
    if (!parse_http_url(url, host, port)) {
      error = "Verbindung fehlgeschlagen (URL)";
    } else {
      HttpResult response = http_request(host, port, "GET", "/api/config", "", 1500);
      if (!response.transport_ok) {
        error = response.error;
      } else if (response.status != 200) {
        error = http_error_text(response.status, response.body);
      } else {
        LocationTarget target;
        std::string device_format;
        LocationLed device_led;
        if (parse_device_config(url, response.body, target, device_format, device_led, error)) {
          fresh[url] = target;
          if (!have_format && valid_location_format(device_format)) {
            pulled_format = trim_copy(device_format);
            have_format = true;
          }
          if (!have_led) {
            pulled_led = device_led;
            have_led = true;
          }
          result.ok = true;
        }
      }
    }
    result.message = result.ok ? "" : error;
    s_loc_sync.results.push_back(result);
  }
  s_loc_sync.done = static_cast<int>(s_loc_sync.results.size());

  if (!fresh.empty()) {
    std::vector<LocationTarget> merged;
    for (const auto &url : urls) {
      const auto it = fresh.find(url);
      if (it != fresh.end()) {
        merged.push_back(it->second);
        continue;
      }
      if (has_stored) {
        for (const auto &old : cfg.targets) {
          if (old.url == url) {
            merged.push_back(old);
            break;
          }
        }
      }
    }
    cfg.targets = std::move(merged);
    if (include_shared) {
      if (have_format) cfg.location_format = pulled_format;
      if (have_led) cfg.led = pulled_led;
    }
    cfg.saved = true;
    std::string save_error;
    if (!save_stored_locations(cfg, save_error)) {
      return error_json(save_error == kStorageNotReady ? 503 : 500, save_error.c_str(), status);
    }
  }
  if (status != nullptr) *status = 200;
  return locations_payload_json();
}

}  // namespace

extern "C" cJSON *bam_buddysearch_locations_get_json(int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  if (status != nullptr) *status = 200;
  return locations_payload_json();
}

extern "C" cJSON *bam_buddysearch_locations_update_json(const cJSON *body, int *status) {
  return locations_update_impl(body, status);
}

extern "C" cJSON *bam_buddysearch_locations_pull_json(const cJSON *body, int *status) {
  return locations_pull_impl(body, status);
}

extern "C" cJSON *bam_buddysearch_config_json(int *status) {
  return config_json(status);
}

extern "C" cJSON *bam_buddysearch_config_update_json(const cJSON *body, int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  if (!cJSON_IsObject(body)) return error_json(422, "Bitte BuddySearch-URLs angeben.", status);

  std::vector<std::string> raw;
  const cJSON *urls_item = cJSON_GetObjectItemCaseSensitive(body, "urls");
  if (urls_item != nullptr) {
    if (!cJSON_IsArray(urls_item)) return error_json(422, "urls muss eine Liste sein.", status);
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, urls_item) {
      if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return error_json(422, "Bitte einen BuddySearch-Hostnamen angeben.", status);
      }
      raw.push_back(item->valuestring);
    }
  } else {
    const cJSON *single = cJSON_GetObjectItemCaseSensitive(body, "url");
    if (single == nullptr) single = cJSON_GetObjectItemCaseSensitive(body, "buddysearch_url");
    if (single == nullptr || !cJSON_IsString(single) || single->valuestring == nullptr) {
      return error_json(422, "Bitte BuddySearch-URLs angeben.", status);
    }
    raw.push_back(single->valuestring);
  }
  if (raw.size() > kMaxTargets) {
    return error_json(422, "Maximal 8 BuddySearch-Ger\xc3\xa4te werden unterst\xc3\xbctzt.", status);
  }

  std::vector<std::string> cleaned;
  cleaned.reserve(raw.size());
  for (const auto &input : raw) {
    std::string url;
    std::string error;
    if (!normalize_url(input, url, error)) return error_json(422, error.c_str(), status);
    bool duplicate = false;
    for (const auto &existing : cleaned) {
      if (existing == url) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      return error_json(422, "Jede BuddySearch-URL darf nur einmal vorkommen.", status);
    }
    cleaned.push_back(std::move(url));
  }

  std::string write_error;
  if (!db_write_urls(cleaned, write_error)) {
    return error_json(write_error == kStorageNotReady ? 503 : 500, write_error.c_str(), status);
  }
  prune_stored_locations(cleaned);
  if (cleaned.empty()) {
    ESP_LOGI(TAG, "BuddySearch forwarding disabled");
  } else {
    std::string joined;
    for (size_t i = 0; i < cleaned.size(); ++i) {
      if (i != 0) joined += ", ";
      joined += cleaned[i];
    }
    ESP_LOGI(TAG, "BuddySearch targets (%u): %s", static_cast<unsigned>(cleaned.size()), joined.c_str());
  }
  return config_json(status);
}

extern "C" cJSON *bam_buddysearch_scan_json(int *status) {
  s_discovery.running = true;
  s_discovery.done = false;
  s_discovery.generation++;
  s_discovery.message = "Suche nach BuddySearch-Ger\xc3\xa4ten l\xc3\xa4uft...";
  s_discovery.results.clear();

  std::vector<DiscoveryResult> found;
  std::string message;
  run_discovery(found, message);

  s_discovery.running = false;
  s_discovery.done = true;
  s_discovery.generation++;
  s_discovery.message = message;
  s_discovery.results = std::move(found);
  if (status != nullptr) *status = 200;
  return discovery_json();
}

extern "C" cJSON *bam_buddysearch_search_json(const cJSON *body, int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  if (!cJSON_IsObject(body)) {
    return error_json(422, "Ung\xc3\xbcltiger Suchauftrag.", status);
  }
  const cJSON *query_item = cJSON_GetObjectItemCaseSensitive(body, "query");
  std::string query;
  if (query_item != nullptr && !cJSON_IsNull(query_item)) {
    if (!cJSON_IsString(query_item) || query_item->valuestring == nullptr) {
      return error_json(422, "query muss ein String sein.", status);
    }
    query = query_item->valuestring;
  }
  const cJSON *ids_item = cJSON_GetObjectItemCaseSensitive(body, "ids");
  if (!cJSON_IsArray(ids_item)) return error_json(422, "ids muss eine Liste sein.", status);

  cJSON *payload = cJSON_CreateObject();
  if (payload == nullptr) return error_json(500, "out of memory", status);
  cJSON_AddStringToObject(payload, "query", query.c_str());
  cJSON *ids_out = cJSON_AddArrayToObject(payload, "ids");
  int count = 0;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, ids_item) {
    if (!cJSON_IsNumber(item)) {
      cJSON_Delete(payload);
      return error_json(422, "ids muss eine Liste sein.", status);
    }
    const double value = item->valuedouble;
    if (value < 0 || value > 9007199254740991.0) {
      cJSON_Delete(payload);
      return error_json(422, "ids muss eine Liste sein.", status);
    }
    const int64_t int_value = static_cast<int64_t>(value);
    if (static_cast<double>(int_value) != value) {
      cJSON_Delete(payload);
      return error_json(422, "ids muss eine Liste sein.", status);
    }
    if (count < 512) {
      cJSON_AddItemToArray(ids_out, cJSON_CreateNumber(static_cast<double>(int_value)));
      count++;
    }
  }
  char *body_text = cJSON_PrintUnformatted(payload);
  cJSON_Delete(payload);
  if (body_text == nullptr) return error_json(500, "out of memory", status);
  const std::string payload_text(body_text);
  cJSON_free(body_text);

  const std::vector<std::string> urls = load_urls();
  const bool queued = !urls.empty();
  bool changed = false;
  if (!queued) {
    if (s_fwd_mutex != nullptr) {
      xSemaphoreTake(s_fwd_mutex, portMAX_DELAY);
      s_fwd_has_pending = false;
      s_fwd_pending.clear();
      xSemaphoreGive(s_fwd_mutex);
    }
  } else {
    ensure_forward_worker();
    if (s_fwd_mutex != nullptr && s_fwd_wake != nullptr) {
      xSemaphoreTake(s_fwd_mutex, portMAX_DELAY);
      changed = !s_fwd_has_pending || s_fwd_pending != payload_text;
      if (changed) {
        s_fwd_pending = payload_text;
        s_fwd_has_pending = true;
      }
      xSemaphoreGive(s_fwd_mutex);
      if (changed) xSemaphoreGive(s_fwd_wake);
    }
  }

  cJSON *resp = cJSON_CreateObject();
  if (resp == nullptr) return error_json(500, "out of memory", status);
  cJSON_AddBoolToObject(resp, "ok", true);
  cJSON_AddNumberToObject(resp, "targets", static_cast<double>(urls.size()));
  cJSON_AddBoolToObject(resp, "queued", queued);
  cJSON_AddBoolToObject(resp, "changed", changed);
  if (status != nullptr) *status = 200;
  return resp;
}
