// WLED spool search: highlight Filament/Inventory search matches on WLED
// shelf strips (ported from Bambuddy's wled_spool_search feature).
//
// Settings are persisted in the settings table under `wled_spool_search_config`
// (same JSON shape as upstream). WLED is driven through its JSON API using
// per-segment individual LED frames ({"seg":[{"id":X,"i":[...]}]}) with
// pulse frames, exponential retry backoff and unfreezing on clear.

#include "bam_wled_search.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bam_storage.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

namespace {

constexpr const char *TAG = "bam_wled";
constexpr const char *kConfigKey = "wled_spool_search_config";
constexpr const char *kStorageNotReady =
    "Authentication storage not ready (microSD missing or database open failed)";
constexpr const char *kDefaultLocationFormat = "{shelf} Row {row} Col {col}";
constexpr const char *kDefaultColor = "#00E676";
constexpr int kMaxShelves = 4;
constexpr int kMaxLedsPerShelf = 300;
constexpr int kMaxRows = 12;
constexpr int kMaxCols = 12;
constexpr int kMaxPixelsPerSpool = 8;
constexpr int kMaxSegmentId = 31;
constexpr int kMaxColorsPerRequest = 256;
constexpr double kPulsePeriodSeconds = 1.6;
constexpr double kPulseMinFactor = 0.28;
constexpr double kPulseMaxFactor = 1.0;

struct Rgb {
  int r = 0;
  int g = 230;
  int b = 118;
};

struct WledShelf {
  std::string name;
  bool enabled = true;
  bool has_url = false;
  std::string url;
  int segment_id = 0;
  int rows = 4;
  int cols = 5;
  int pps = 2;
};

struct WledConfig {
  bool enabled = false;
  std::string location_format = kDefaultLocationFormat;
  int brightness = 100;
  std::string color = kDefaultColor;
  bool pulse = true;
  bool spool_color = false;
  std::vector<WledShelf> shelves;
};

struct SpoolRef {
  int id = 0;
  bool has_location = false;
  std::string storage_location;
  bool has_rgba = false;
  std::string rgba;
};

cJSON *error_json(int code, const std::string &detail, int *status) {
  if (status != nullptr) *status = code;
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "detail", detail.c_str());
  return obj;
}

std::string trim_copy(const std::string &in) {
  const size_t start = in.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) return "";
  const size_t end = in.find_last_not_of(" \t\r\n");
  return in.substr(start, end - start + 1);
}

std::string lower_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

bool json_bool_field(const cJSON *obj, const char *key, bool def, bool &out, std::string &error) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (item == nullptr) {
    out = def;
    return true;
  }
  if (!cJSON_IsBool(item)) {
    error = std::string(key) + ": Input should be a valid boolean";
    return false;
  }
  out = cJSON_IsTrue(item);
  return true;
}

bool json_int_field(const cJSON *obj, const char *key, int def, int low, int high, int &out,
                    std::string &error) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (item == nullptr) {
    out = def;
    return true;
  }
  if (!cJSON_IsNumber(item)) {
    error = std::string(key) + ": Input should be a valid integer";
    return false;
  }
  const double value = item->valuedouble;
  if (value < -2147483648.0 || value > 2147483647.0) {
    error = std::string(key) + ": Input should be a valid integer";
    return false;
  }
  const int iv = static_cast<int>(value);
  if (static_cast<double>(iv) != value) {
    error = std::string(key) + ": Input should be a valid integer";
    return false;
  }
  if (iv < low) {
    error = std::string(key) + ": Input should be greater than or equal to " + std::to_string(low);
    return false;
  }
  if (iv > high) {
    error = std::string(key) + ": Input should be less than or equal to " + std::to_string(high);
    return false;
  }
  out = iv;
  return true;
}

// ---- WLED URL validation ----------------------------------------------------

bool parse_standard_ipv4(const std::string &host, int octets[4]) {
  int a = -1, b = -1, c = -1, d = -1;
  char extra = 0;
  if (sscanf(host.c_str(), "%d.%d.%d.%d%c", &a, &b, &c, &d, &extra) != 4) return false;
  if (a < 0 || b < 0 || c < 0 || d < 0 || a > 255 || b > 255 || c > 255 || d > 255) return false;
  octets[0] = a;
  octets[1] = b;
  octets[2] = c;
  octets[3] = d;
  return true;
}

bool normalize_wled_url(const std::string &raw, bool required, std::string &out, std::string &error) {
  out.clear();
  const std::string value = trim_copy(raw);
  if (value.empty()) {
    if (required) {
      error = "WLED URL is required";
      return false;
    }
    return true;
  }
  if (value.size() > 500) {
    error = "WLED URL must be at most 500 characters";
    return false;
  }
  std::string normalized = value;
  while (!normalized.empty() && normalized.back() == '/') normalized.pop_back();
  const std::string lower = lower_ascii(normalized);
  std::string rest;
  if (lower.rfind("http://", 0) == 0) {
    rest = normalized.substr(7);
  } else if (lower.rfind("https://", 0) == 0) {
    rest = normalized.substr(8);
  } else {
    error = "WLED URL must use http or https";
    return false;
  }
  const size_t slash = rest.find('/');
  const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
  if (authority.empty()) {
    error = "WLED URL must include a hostname";
    return false;
  }
  if (authority.find('@') != std::string::npos) {
    error = "WLED URL must not include credentials";
    return false;
  }
  std::string host = authority;
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(':') == colon) {
    host = authority.substr(0, colon);
    const std::string port_text = authority.substr(colon + 1);
    if (port_text.empty()) {
      error = "WLED URL has an invalid port";
      return false;
    }
    for (char c : port_text) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        error = "WLED URL has an invalid port";
        return false;
      }
    }
    const int port = atoi(port_text.c_str());
    if (port <= 0 || port > 65535) {
      error = "WLED URL has an invalid port";
      return false;
    }
  }
  if (host.empty()) {
    error = "WLED URL must include a hostname";
    return false;
  }
  for (unsigned char c : host) {
    if (c > 127) {
      error = "WLED URL must use an ASCII host name";
      return false;
    }
  }
  const std::string lhost = lower_ascii(host);
  if (lhost == "metadata" || lhost == "metadata.google.internal" || lhost == "instance-data") {
    error = "WLED URL must not point to a cloud metadata endpoint";
    return false;
  }
  int octets[4] = {0, 0, 0, 0};
  const bool standard_ipv4 = parse_standard_ipv4(lhost, octets);
  bool numeric_like = !lhost.empty();
  for (char c : lhost) {
    const bool is_hex_prefix = c == 'x' || (c >= 'a' && c <= 'f');
    if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.' || is_hex_prefix)) {
      numeric_like = false;
      break;
    }
  }
  if (numeric_like && !standard_ipv4) {
    error = "WLED URL must not use numeric-encoded IP addresses; use standard dotted-decimal notation";
    return false;
  }
  if (standard_ipv4) {
    if (octets[0] == 169 && octets[1] == 254) {
      error = "WLED URL must not point to a link-local address (169.254.x.x)";
      return false;
    }
    if (octets[0] == 0 && octets[1] == 0 && octets[2] == 0 && octets[3] == 0) {
      error = "WLED URL must not point to a multicast or unspecified address";
      return false;
    }
    if (octets[0] >= 224 && octets[0] <= 239) {
      error = "WLED URL must not point to a multicast or unspecified address";
      return false;
    }
  }
  out = normalized;
  return true;
}

// ---- Location format parsing ------------------------------------------------

struct FormatToken {
  std::string kind;
  std::string literal;
};

bool compile_location_format(const std::string &fmt, std::vector<FormatToken> &tokens, std::string &error) {
  tokens.clear();
  if (fmt.empty()) {
    error = "Location format must not be empty";
    return false;
  }
  int shelf = 0, row = 0, col = 0;
  std::string literal;
  size_t i = 0;
  auto flush_literal = [&]() {
    if (!literal.empty()) {
      tokens.push_back({"lit", literal});
      literal.clear();
    }
  };
  while (i < fmt.size()) {
    const char c = fmt[i];
    if (c == '{') {
      const size_t end = fmt.find('}', i + 1);
      if (end == std::string::npos) {
        error = "Location format has an unclosed '{'";
        return false;
      }
      const std::string name = fmt.substr(i + 1, end - i - 1);
      if (name == "shelf") shelf++;
      else if (name == "row") row++;
      else if (name == "col") col++;
      else {
        error = "Unknown placeholder '{" + name + "}' in location format; allowed: {shelf}, {row}, {col}";
        return false;
      }
      flush_literal();
      tokens.push_back({name, ""});
      i = end + 1;
    } else if (c == '}') {
      error = "Location format has an unmatched '}'";
      return false;
    } else {
      literal += c;
      i++;
    }
  }
  flush_literal();
  if (shelf != 1 || row != 1 || col != 1) {
    error = "Location format must contain {shelf}, {row} and {col} exactly once each";
    return false;
  }
  return true;
}

bool valid_location_format(const std::string &raw, std::string &trimmed) {
  trimmed = trim_copy(raw);
  std::vector<FormatToken> tokens;
  std::string error;
  return compile_location_format(trimmed, tokens, error);
}

bool match_literal(const std::string &literal, const std::string &text, size_t pos, size_t &next_pos) {
  size_t i = 0;
  size_t p = pos;
  const size_t n = literal.size();
  while (i < n) {
    const unsigned char ch = static_cast<unsigned char>(literal[i]);
    if (std::isspace(ch)) {
      while (i < n && std::isspace(static_cast<unsigned char>(literal[i]))) i++;
      while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p]))) p++;
    } else {
      if (p >= text.size() ||
          std::tolower(static_cast<unsigned char>(text[p])) !=
              std::tolower(static_cast<unsigned char>(literal[i]))) {
        return false;
      }
      p++;
      i++;
    }
  }
  next_pos = p;
  return true;
}

bool match_tokens(const std::vector<FormatToken> &tokens, size_t index, const std::string &text,
                  size_t pos, const std::string &shelf, int row, int col, std::string &out_shelf,
                  int &out_row, int &out_col) {
  if (index >= tokens.size()) {
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) pos++;
    if (pos != text.size()) return false;
    out_shelf = shelf;
    out_row = row;
    out_col = col;
    return true;
  }
  const FormatToken &token = tokens[index];
  if (token.kind == "lit") {
    size_t next = pos;
    if (!match_literal(token.literal, text, pos, next)) return false;
    return match_tokens(tokens, index + 1, text, next, shelf, row, col, out_shelf, out_row, out_col);
  }
  if (token.kind == "shelf") {
    size_t start = pos;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) start++;
    for (size_t end = start + 1; end <= text.size(); ++end) {
      std::string candidate = trim_copy(text.substr(start, end - start));
      if (candidate.empty()) continue;
      if (match_tokens(tokens, index + 1, text, end, candidate, row, col, out_shelf, out_row, out_col)) {
        return true;
      }
    }
    return false;
  }
  size_t p = pos;
  while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p]))) p++;
  int value = 0;
  for (int digits = 0; digits < 3; ++digits) {
    if (p >= text.size() || text[p] < '0' || text[p] > '9') break;
    value = value * 10 + (text[p] - '0');
    p++;
    if (value <= 0) continue;
    const bool matched = token.kind == "row"
                             ? match_tokens(tokens, index + 1, text, p, shelf, value, col, out_shelf, out_row, out_col)
                             : match_tokens(tokens, index + 1, text, p, shelf, row, value, out_shelf, out_row, out_col);
    if (matched) return true;
  }
  return false;
}

int cell_first_led(int row, int col, int rows, int cols, int pps) {
  if (row < 1 || row > rows || col < 1 || col > cols || pps < 1) return -1;
  const int r = row - 1;
  const int c = col - 1;
  const int col_order = (r % 2 == 0) ? c : cols - 1 - c;
  return (r * cols + col_order) * pps;
}

// ---- Colours and pulse ------------------------------------------------------

int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

Rgb parse_hex_color(const std::string &raw, Rgb fallback) {
  std::string text = trim_copy(raw);
  if (!text.empty() && text[0] == '#') text = text.substr(1);
  if (text.size() < 6) return fallback;
  const int r1 = hex_nibble(text[0]), r2 = hex_nibble(text[1]);
  const int g1 = hex_nibble(text[2]), g2 = hex_nibble(text[3]);
  const int b1 = hex_nibble(text[4]), b2 = hex_nibble(text[5]);
  if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return fallback;
  return Rgb{r1 * 16 + r2, g1 * 16 + g2, b1 * 16 + b2};
}

double pulse_factor(bool pulse, double seconds) {
  if (!pulse) return 1.0;
  double phase = fmod(seconds, kPulsePeriodSeconds);
  if (phase < 0) phase += kPulsePeriodSeconds;
  phase /= kPulsePeriodSeconds;
  return kPulseMinFactor + (kPulseMaxFactor - kPulseMinFactor) *
                               (0.5 - 0.5 * cos(phase * 2.0 * 3.14159265358979323846));
}

std::string scale_color(const Rgb &rgb, int brightness, double factor) {
  const double scale = std::max(0, std::min(100, brightness)) / 100.0 * factor;
  const int r = std::max(0, std::min(255, static_cast<int>(lround(rgb.r * scale))));
  const int g = std::max(0, std::min(255, static_cast<int>(lround(rgb.g * scale))));
  const int b = std::max(0, std::min(255, static_cast<int>(lround(rgb.b * scale))));
  char buf[8];
  snprintf(buf, sizeof(buf), "%02X%02X%02X", r, g, b);
  return buf;
}

// ---- Config validation / JSON ----------------------------------------------

bool validate_config_json(const cJSON *payload, WledConfig &out, std::string &error) {
  out = WledConfig{};
  if (!cJSON_IsObject(payload)) {
    error = "Input should be a valid object";
    return false;
  }
  if (!json_bool_field(payload, "enabled", false, out.enabled, error)) return false;
  const cJSON *fmt = cJSON_GetObjectItemCaseSensitive(payload, "location_format");
  if (fmt == nullptr) {
    out.location_format = kDefaultLocationFormat;
  } else {
    if (!cJSON_IsString(fmt) || fmt->valuestring == nullptr) {
      error = "location_format: Input should be a valid string";
      return false;
    }
    if (strlen(fmt->valuestring) > 200) {
      error = "location_format: String should have at most 200 characters";
      return false;
    }
    if (!valid_location_format(fmt->valuestring, out.location_format)) {
      error = "Location format must contain {shelf}, {row} and {col} exactly once each";
      return false;
    }
  }
  if (!json_int_field(payload, "brightness", 100, 0, 100, out.brightness, error)) return false;
  const cJSON *color = cJSON_GetObjectItemCaseSensitive(payload, "color");
  if (color == nullptr) {
    out.color = kDefaultColor;
  } else {
    if (!cJSON_IsString(color) || color->valuestring == nullptr) {
      error = "color: Input should be a valid string";
      return false;
    }
    const std::string value = trim_copy(color->valuestring);
    if (value.size() != 7 || value[0] != '#') {
      error = "Highlight colour must be in #RRGGBB format";
      return false;
    }
    for (size_t i = 1; i < 7; ++i) {
      if (hex_nibble(value[i]) < 0) {
        error = "Highlight colour must be in #RRGGBB format";
        return false;
      }
    }
    out.color = value;
    for (char &c : out.color) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  if (!json_bool_field(payload, "pulse", true, out.pulse, error)) return false;
  if (!json_bool_field(payload, "spool_color", false, out.spool_color, error)) return false;

  const cJSON *shelves = cJSON_GetObjectItemCaseSensitive(payload, "shelves");
  if (shelves != nullptr) {
    if (!cJSON_IsArray(shelves)) {
      error = "shelves: Input should be a valid list";
      return false;
    }
    if (cJSON_GetArraySize(shelves) > kMaxShelves) {
      error = "List should have at most 4 items";
      return false;
    }
    std::set<std::string> names;
    std::set<std::string> endpoints;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, shelves) {
      if (!cJSON_IsObject(item)) {
        error = "Shelf input should be a valid object";
        return false;
      }
      WledShelf shelf;
      const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
      if (name == nullptr || !cJSON_IsString(name) || name->valuestring == nullptr) {
        error = "Shelf name: Input should be a valid string";
        return false;
      }
      if (strlen(name->valuestring) > 100) {
        error = "Shelf name: String should have at most 100 characters";
        return false;
      }
      shelf.name = trim_copy(name->valuestring);
      if (shelf.name.empty()) {
        error = "Shelf name must not be empty";
        return false;
      }
      if (!json_bool_field(item, "enabled", true, shelf.enabled, error)) return false;
      const cJSON *url = cJSON_GetObjectItemCaseSensitive(item, "url");
      if (url != nullptr && !cJSON_IsNull(url)) {
        if (!cJSON_IsString(url) || url->valuestring == nullptr) {
          error = "WLED URL must be a string";
          return false;
        }
        if (!normalize_wled_url(url->valuestring, false, shelf.url, error)) return false;
        shelf.has_url = !shelf.url.empty();
      }
      if (!json_int_field(item, "segment_id", 0, 0, kMaxSegmentId, shelf.segment_id, error)) return false;
      if (!json_int_field(item, "rows", 4, 1, kMaxRows, shelf.rows, error)) return false;
      if (!json_int_field(item, "cols", 5, 1, kMaxCols, shelf.cols, error)) return false;
      if (!json_int_field(item, "pixels_per_spool", 2, 1, kMaxPixelsPerSpool, shelf.pps, error)) return false;
      if (shelf.enabled && !shelf.has_url) {
        error = "Shelf '" + shelf.name + "': WLED URL is required when the shelf is enabled";
        return false;
      }
      const int leds = shelf.rows * shelf.cols * shelf.pps;
      if (leds > kMaxLedsPerShelf) {
        error = "Shelf '" + shelf.name + "' has " + std::to_string(leds) + " LEDs; at most 300 are allowed";
        return false;
      }
      const std::string name_key = lower_ascii(shelf.name);
      if (names.count(name_key) != 0) {
        error = "Shelf name '" + shelf.name + "' is used more than once";
        return false;
      }
      names.insert(name_key);
      if (shelf.enabled && shelf.has_url) {
        const std::string endpoint = shelf.url + "\n" + std::to_string(shelf.segment_id);
        if (endpoints.count(endpoint) != 0) {
          error = "Shelf '" + shelf.name + "': WLED URL and segment " + std::to_string(shelf.segment_id) +
                  " are already used by another shelf";
          return false;
        }
        endpoints.insert(endpoint);
      }
      out.shelves.push_back(std::move(shelf));
    }
  }
  return true;
}

void add_config_json_fields(cJSON *obj, const WledConfig &cfg) {
  cJSON_AddBoolToObject(obj, "enabled", cfg.enabled);
  cJSON_AddStringToObject(obj, "location_format", cfg.location_format.c_str());
  cJSON_AddNumberToObject(obj, "brightness", cfg.brightness);
  cJSON_AddStringToObject(obj, "color", cfg.color.c_str());
  cJSON_AddBoolToObject(obj, "pulse", cfg.pulse);
  cJSON_AddBoolToObject(obj, "spool_color", cfg.spool_color);
  cJSON *shelves = cJSON_AddArrayToObject(obj, "shelves");
  if (shelves == nullptr) return;
  for (const auto &shelf : cfg.shelves) {
    cJSON *item = cJSON_CreateObject();
    if (item == nullptr) continue;
    cJSON_AddStringToObject(item, "name", shelf.name.c_str());
    cJSON_AddBoolToObject(item, "enabled", shelf.enabled);
    if (shelf.has_url) cJSON_AddStringToObject(item, "url", shelf.url.c_str());
    else cJSON_AddNullToObject(item, "url");
    cJSON_AddNumberToObject(item, "segment_id", shelf.segment_id);
    cJSON_AddNumberToObject(item, "rows", shelf.rows);
    cJSON_AddNumberToObject(item, "cols", shelf.cols);
    cJSON_AddNumberToObject(item, "pixels_per_spool", shelf.pps);
    cJSON_AddItemToArray(shelves, item);
  }
}

cJSON *config_to_json(const WledConfig &cfg) {
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) add_config_json_fields(obj, cfg);
  return obj;
}

bool db_read_config_text(std::string &out) {
  out.clear();
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  bam_storage_lock();
  bool found = false;
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1 LIMIT 1;", -1, &stmt, nullptr) ==
      SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, kConfigKey, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      const unsigned char *text = sqlite3_column_text(stmt, 0);
      if (text != nullptr) {
        out = reinterpret_cast<const char *>(text);
        found = true;
      }
    }
    sqlite3_finalize(stmt);
  }
  bam_storage_unlock();
  return found;
}

bool db_write_config_text(const std::string &text, std::string &error) {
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
      sqlite3_bind_text(stmt, 1, kConfigKey, -1, SQLITE_STATIC);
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

WledConfig load_stored_config() {
  WledConfig cfg;
  std::string text;
  if (!db_read_config_text(text) || text.empty()) return cfg;
  cJSON *doc = cJSON_Parse(text.c_str());
  if (doc == nullptr) return cfg;
  WledConfig parsed;
  std::string error;
  const bool ok = validate_config_json(doc, parsed, error);
  cJSON_Delete(doc);
  return ok ? parsed : cfg;
}

// ---- Highlight plan ---------------------------------------------------------

struct Placement {
  int first_led = 0;
  int pixels = 0;
  Rgb rgb;
};

struct SegmentChannel {
  std::string url;
  int segment_id = 0;
  std::string shelf_name;
  int led_count = 0;
  std::vector<Placement> placements;
};

struct HighlightPlan {
  std::map<std::string, std::vector<SegmentChannel>> channels_by_url;
  int located_spools = 0;
  std::vector<std::pair<std::string, int>> shelf_hits;
};

HighlightPlan build_highlight_plan(const WledConfig &cfg, const std::vector<SpoolRef> &spools) {
  HighlightPlan plan;
  std::vector<const WledShelf *> enabled;
  for (const auto &shelf : cfg.shelves) {
    if (shelf.enabled && shelf.has_url) enabled.push_back(&shelf);
  }
  if (!cfg.enabled || enabled.empty() || spools.empty()) return plan;
  std::vector<FormatToken> tokens;
  std::string error;
  if (!compile_location_format(cfg.location_format, tokens, error)) {
    compile_location_format(kDefaultLocationFormat, tokens, error);
  }
  const Rgb highlight_rgb = parse_hex_color(cfg.color, Rgb{});
  std::map<std::string, int> shelf_index_by_name;
  for (size_t i = 0; i < enabled.size(); ++i) {
    const std::string key = lower_ascii(trim_copy(enabled[i]->name));
    if (shelf_index_by_name.find(key) == shelf_index_by_name.end()) {
      shelf_index_by_name[key] = static_cast<int>(i);
    }
  }
  std::vector<std::vector<Placement>> placements(enabled.size());
  std::vector<std::set<int>> hits(enabled.size());
  std::set<int> located;
  for (const auto &spool : spools) {
    if (!spool.has_location) continue;
    const std::string raw = trim_copy(spool.storage_location);
    if (raw.empty()) continue;
    std::string shelf_name;
    int row = 0, col = 0;
    if (!match_tokens(tokens, 0, raw, 0, "", 0, 0, shelf_name, row, col)) continue;
    auto it = shelf_index_by_name.find(lower_ascii(trim_copy(shelf_name)));
    if (it == shelf_index_by_name.end()) continue;
    const int idx = it->second;
    const WledShelf &shelf = *enabled[static_cast<size_t>(idx)];
    const int first = cell_first_led(row, col, shelf.rows, shelf.cols, shelf.pps);
    if (first < 0) continue;
    Rgb rgb = highlight_rgb;
    if (cfg.spool_color && spool.has_rgba) rgb = parse_hex_color(spool.rgba, highlight_rgb);
    placements[static_cast<size_t>(idx)].push_back(Placement{first, shelf.pps, rgb});
    hits[static_cast<size_t>(idx)].insert(spool.id);
    located.insert(spool.id);
  }
  for (size_t i = 0; i < enabled.size(); ++i) {
    if (placements[i].empty()) continue;
    const WledShelf &shelf = *enabled[i];
    SegmentChannel channel;
    channel.url = shelf.url;
    channel.segment_id = shelf.segment_id;
    channel.shelf_name = shelf.name;
    channel.led_count = shelf.rows * shelf.cols * shelf.pps;
    channel.placements = placements[i];
    plan.channels_by_url[shelf.url].push_back(std::move(channel));
    plan.shelf_hits.emplace_back(shelf.name, static_cast<int>(hits[i].size()));
  }
  plan.located_spools = static_cast<int>(located.size());
  return plan;
}

std::vector<std::string> render_channel_leds(const SegmentChannel &channel, const WledConfig &cfg,
                                             double factor) {
  std::vector<std::string> leds(static_cast<size_t>(std::max(0, channel.led_count)), "000000");
  for (const auto &placement : channel.placements) {
    const std::string color = scale_color(placement.rgb, cfg.brightness, factor);
    for (int offset = 0; offset < placement.pixels; ++offset) {
      const int index = placement.first_led + offset;
      if (index >= 0 && index < channel.led_count) leds[static_cast<size_t>(index)] = color;
    }
  }
  return leds;
}

std::vector<cJSON *> build_frame_payloads(const std::vector<SegmentChannel> &channels, const WledConfig &cfg,
                                          double factor) {
  std::vector<cJSON *> payloads;
  cJSON *current_segs = nullptr;
  int current_size = 0;
  auto flush = [&]() {
    if (current_segs != nullptr && cJSON_GetArraySize(current_segs) > 0) {
      cJSON *root = cJSON_CreateObject();
      if (root != nullptr) {
        cJSON_AddItemToObject(root, "seg", current_segs);
        payloads.push_back(root);
      } else {
        cJSON_Delete(current_segs);
      }
    } else if (current_segs != nullptr) {
      cJSON_Delete(current_segs);
    }
    current_segs = nullptr;
    current_size = 0;
  };
  for (const auto &channel : channels) {
    const std::vector<std::string> leds = render_channel_leds(channel, cfg, factor);
    for (size_t start = 0; start < leds.size(); start += kMaxColorsPerRequest) {
      const size_t chunk_size = std::min(static_cast<size_t>(kMaxColorsPerRequest), leds.size() - start);
      if (current_segs == nullptr) current_segs = cJSON_CreateArray();
      if (current_segs == nullptr) return payloads;
      if (current_size > 0 && current_size + static_cast<int>(chunk_size) > kMaxColorsPerRequest) flush();
      if (current_segs == nullptr) current_segs = cJSON_CreateArray();
      if (current_segs == nullptr) return payloads;
      cJSON *seg = cJSON_CreateObject();
      if (seg == nullptr) continue;
      cJSON_AddNumberToObject(seg, "id", channel.segment_id);
      cJSON *i_array = cJSON_AddArrayToObject(seg, "i");
      if (i_array != nullptr) {
        if (start > 0) cJSON_AddItemToArray(i_array, cJSON_CreateNumber(static_cast<double>(start)));
        for (size_t j = 0; j < chunk_size; ++j) {
          cJSON_AddItemToArray(i_array, cJSON_CreateString(leds[start + j].c_str()));
        }
      }
      cJSON_AddItemToArray(current_segs, seg);
      current_size += static_cast<int>(chunk_size);
    }
  }
  flush();
  return payloads;
}

// ---- HTTP client (lwIP sockets, plain HTTP) ---------------------------------

struct ParsedUrl {
  std::string host;
  int port = 80;
  std::string base_path;
  std::string host_header;
  bool https = false;
};

bool parse_wled_url(const std::string &url, ParsedUrl &out) {
  std::string rest;
  const std::string lower = lower_ascii(url);
  if (lower.rfind("http://", 0) == 0) {
    rest = url.substr(7);
    out.https = false;
  } else if (lower.rfind("https://", 0) == 0) {
    rest = url.substr(8);
    out.https = true;
  } else {
    return false;
  }
  const size_t slash = rest.find('/');
  const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
  out.base_path = slash == std::string::npos ? "" : rest.substr(slash);
  while (!out.base_path.empty() && out.base_path.back() == '/') out.base_path.pop_back();
  if (authority.empty()) return false;
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(':') == colon) {
    out.host = authority.substr(0, colon);
    out.port = atoi(authority.substr(colon + 1).c_str());
    if (out.port <= 0 || out.port > 65535) return false;
  } else {
    out.host = authority;
    out.port = out.https ? 443 : 80;
  }
  if (out.host.empty()) return false;
  out.host_header = out.port == (out.https ? 443 : 80)
                        ? out.host
                        : (out.host + ":" + std::to_string(out.port));
  return true;
}

struct HttpResult {
  bool transport_ok = false;
  int status = 0;
  std::string body;
  std::string error;
};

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

HttpResult http_request(const std::string &url, const std::string &method, const std::string &path,
                        const std::string &body, uint32_t timeout_ms) {
  HttpResult out;
  ParsedUrl parsed;
  if (!parse_wled_url(url, parsed)) {
    out.error = "Could not connect to WLED";
    return out;
  }
  if (parsed.https) {
    // WLED's local JSON API is plain HTTP; TLS is not used by this port.
    out.error = "Could not connect to WLED";
    return out;
  }
  char port_buf[8];
  snprintf(port_buf, sizeof(port_buf), "%d", parsed.port);
  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  if (getaddrinfo(parsed.host.c_str(), port_buf, &hints, &res) != 0 || res == nullptr) {
    out.error = "Could not connect to WLED";
    return out;
  }
  const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    freeaddrinfo(res);
    out.error = "Could not connect to WLED";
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
    out.error = "Could not connect to WLED";
    return out;
  }
  std::string request = method + " " + parsed.base_path + path + " HTTP/1.1\r\nHost: " +
                        parsed.host_header + "\r\nAccept: application/json\r\n";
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
    while (raw.size() < 65536) {
      const int n = recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) break;
      raw.append(buf, static_cast<size_t>(n));
    }
  }
  close(fd);
  if (sent != request.size() || raw.empty()) {
    out.error = "Could not connect to WLED";
    return out;
  }
  const size_t line_end = raw.find("\r\n");
  const std::string status_line = raw.substr(0, line_end == std::string::npos ? raw.size() : line_end);
  const size_t sp = status_line.find(' ');
  if (sp == std::string::npos) {
    out.error = "Could not connect to WLED";
    return out;
  }
  out.status = atoi(status_line.c_str() + sp + 1);
  const size_t header_end = raw.find("\r\n\r\n");
  if (out.status <= 0 || header_end == std::string::npos) {
    out.error = "Could not connect to WLED";
    return out;
  }
  const std::string headers = lower_ascii(raw.substr(0, header_end));
  std::string response_body = raw.substr(header_end + 4);
  if (headers.find("transfer-encoding: chunked") != std::string::npos) response_body = dechunk(response_body);
  out.transport_ok = true;
  out.body = std::move(response_body);
  return out;
}

bool wled_post_payload(const std::string &url, const cJSON *payload) {
  char *text = cJSON_PrintUnformatted(payload);
  if (text == nullptr) return false;
  const std::string body(text);
  cJSON_free(text);
  const HttpResult result = http_request(url, "POST", "/json/state", body, 3000);
  if (!result.transport_ok || result.status < 200 || result.status >= 300) return false;
  cJSON *doc = cJSON_Parse(result.body.c_str());
  const bool ok = doc != nullptr && cJSON_IsObject(doc);
  if (doc != nullptr) cJSON_Delete(doc);
  return ok;
}

// ---- Manager state + background worker --------------------------------------

struct ManagerState {
  WledConfig config;
  std::vector<int> active_ids;
  std::vector<SpoolRef> active_spools;
  std::map<std::string, std::vector<SegmentChannel>> channels_by_url;
  int located_spools = 0;
  std::vector<std::pair<std::string, int>> shelf_hits;
  std::vector<std::pair<std::string, int>> touched;
  std::vector<std::string> powered_on;
  std::map<std::string, int64_t> retry_after_ms;
  std::map<std::string, int> failures;
  std::set<std::string> unreachable;
  uint32_t generation = 0;
};

ManagerState s_mgr;
SemaphoreHandle_t s_mgr_mutex = nullptr;
SemaphoreHandle_t s_mgr_wake = nullptr;
TaskHandle_t s_mgr_task = nullptr;

int64_t now_ms() { return esp_timer_get_time() / 1000; }

bool has_touched(const std::string &url, int segment) {
  for (const auto &entry : s_mgr.touched) {
    if (entry.first == url && entry.second == segment) return true;
  }
  return false;
}

void clear_touched(const std::string &url, int segment) {
  s_mgr.touched.erase(
      std::remove(s_mgr.touched.begin(), s_mgr.touched.end(), std::make_pair(url, segment)),
      s_mgr.touched.end());
}

bool is_powered_on(const std::string &url) {
  return std::find(s_mgr.powered_on.begin(), s_mgr.powered_on.end(), url) != s_mgr.powered_on.end();
}

void manager_reschedule_locked() {
  s_mgr.generation++;
  HighlightPlan plan;
  if (s_mgr.config.enabled && !s_mgr.active_ids.empty()) {
    plan = build_highlight_plan(s_mgr.config, s_mgr.active_spools);
  }
  s_mgr.channels_by_url = std::move(plan.channels_by_url);
  s_mgr.located_spools = plan.located_spools;
  s_mgr.shelf_hits = std::move(plan.shelf_hits);
  if (!s_mgr.channels_by_url.empty() || !s_mgr.touched.empty()) {
    if (s_mgr_wake != nullptr) xSemaphoreGive(s_mgr_wake);
  }
}

void manager_note_failure_locked(const std::string &url) {
  const int failures = ++s_mgr.failures[url];
  double delay_s = 2.0 * pow(2.0, failures - 1);
  if (delay_s > 30.0) delay_s = 30.0;
  s_mgr.retry_after_ms[url] = now_ms() + static_cast<int64_t>(delay_s * 1000.0);
  if (s_mgr.unreachable.insert(url).second) {
    ESP_LOGW(TAG, "[WLED spool search] %s unreachable; retrying with backoff (max 30s)", url.c_str());
  }
}

void manager_note_success_locked(const std::string &url) {
  s_mgr.retry_after_ms.erase(url);
  s_mgr.failures.erase(url);
  if (s_mgr.unreachable.erase(url) != 0) {
    ESP_LOGI(TAG, "[WLED spool search] %s answers again", url.c_str());
  }
}

void sync_url(uint32_t generation, const std::string &url, std::vector<SegmentChannel> channels,
              const WledConfig &cfg, double factor, int64_t now) {
  std::vector<cJSON *> payloads;
  int stale[8];
  int stale_count = 0;
  {
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    auto retry = s_mgr.retry_after_ms.find(url);
    if (retry != s_mgr.retry_after_ms.end() && retry->second > now) {
      xSemaphoreGive(s_mgr_mutex);
      return;
    }
    std::set<int> active_segments;
    for (const auto &channel : channels) active_segments.insert(channel.segment_id);
    std::set<int> stale_set;
    for (const auto &entry : s_mgr.touched) {
      if (entry.first == url && active_segments.count(entry.second) == 0) stale_set.insert(entry.second);
    }
    for (int segment : stale_set) {
      if (stale_count < 8) stale[stale_count++] = segment;
    }
    const bool need_on = !channels.empty() && !is_powered_on(url);
    if (need_on) {
      cJSON *on = cJSON_CreateObject();
      if (on != nullptr) {
        cJSON_AddBoolToObject(on, "on", true);
        cJSON_AddNumberToObject(on, "tt", 0);
        payloads.push_back(on);
      }
    }
    for (int segment : stale_set) {
      cJSON *unfreeze = cJSON_CreateObject();
      cJSON *seg = cJSON_CreateArray();
      cJSON *item = cJSON_CreateObject();
      if (unfreeze != nullptr && seg != nullptr && item != nullptr) {
        cJSON_AddNumberToObject(item, "id", segment);
        cJSON_AddBoolToObject(item, "frz", false);
        cJSON_AddItemToArray(seg, item);
        cJSON_AddItemToObject(unfreeze, "seg", seg);
        payloads.push_back(unfreeze);
      } else {
        if (item != nullptr) cJSON_Delete(item);
        if (seg != nullptr) cJSON_Delete(seg);
        if (unfreeze != nullptr) cJSON_Delete(unfreeze);
      }
    }
    if (!channels.empty()) {
      for (const auto &channel : channels) {
        if (!has_touched(url, channel.segment_id)) {
          s_mgr.touched.emplace_back(url, channel.segment_id);
        }
      }
      std::vector<cJSON *> frames = build_frame_payloads(channels, cfg, factor);
      for (cJSON *frame : frames) payloads.push_back(frame);
    }
    xSemaphoreGive(s_mgr_mutex);
  }
  if (payloads.empty()) return;
  bool ok = true;
  size_t sent = 0;
  for (; sent < payloads.size(); ++sent) {
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    const bool stale_gen = generation != s_mgr.generation;
    xSemaphoreGive(s_mgr_mutex);
    if (stale_gen) {
      ok = false;
      break;
    }
    if (!wled_post_payload(url, payloads[sent])) {
      ok = false;
      break;
    }
  }
  for (size_t i = sent; i < payloads.size(); ++i) cJSON_Delete(payloads[i]);
  for (size_t i = 0; i < sent && i < payloads.size(); ++i) cJSON_Delete(payloads[i]);
  // The loop above deletes each payload only once; rebuild cleanup below.
  xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
  const bool still_current = generation == s_mgr.generation;
  if (ok && still_current) {
    manager_note_success_locked(url);
    for (int i = 0; i < stale_count; ++i) clear_touched(url, stale[i]);
    if (!channels.empty()) {
      if (!is_powered_on(url)) s_mgr.powered_on.push_back(url);
    } else {
      s_mgr.powered_on.erase(std::remove(s_mgr.powered_on.begin(), s_mgr.powered_on.end(), url),
                             s_mgr.powered_on.end());
    }
  } else if (still_current) {
    manager_note_failure_locked(url);
  }
  xSemaphoreGive(s_mgr_mutex);
}

void wled_worker(void *) {
  for (;;) {
    if (xSemaphoreTake(s_mgr_wake, portMAX_DELAY) != pdTRUE) continue;
    vTaskDelay(pdMS_TO_TICKS(120));  // debounce rapid search edits
    uint32_t my_gen = 0;
    bool has_work = false;
    {
      xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
      my_gen = s_mgr.generation;
      has_work = !s_mgr.channels_by_url.empty() || !s_mgr.touched.empty();
      xSemaphoreGive(s_mgr_mutex);
    }
    if (!has_work) continue;
    const int64_t start_us = esp_timer_get_time();
    for (;;) {
      std::map<std::string, std::vector<SegmentChannel>> channels_by_url;
      std::vector<std::pair<std::string, int>> touched;
      WledConfig config;
      uint32_t generation = 0;
      {
        xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
        generation = s_mgr.generation;
        channels_by_url = s_mgr.channels_by_url;
        touched = s_mgr.touched;
        config = s_mgr.config;
        xSemaphoreGive(s_mgr_mutex);
      }
      if (generation != my_gen) break;
      if (channels_by_url.empty() && touched.empty()) break;
      const double elapsed = static_cast<double>(esp_timer_get_time() - start_us) / 1000000.0;
      const double factor = pulse_factor(config.pulse, elapsed);
      const int64_t now = now_ms();
      std::set<std::string> urls;
      for (const auto &entry : channels_by_url) urls.insert(entry.first);
      for (const auto &entry : touched) urls.insert(entry.first);
      for (const auto &url : urls) {
        auto it = channels_by_url.find(url);
        std::vector<SegmentChannel> channels =
            it == channels_by_url.end() ? std::vector<SegmentChannel>{} : it->second;
        sync_url(my_gen, url, std::move(channels), config, factor, now);
      }
      xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
      const bool changed = generation != s_mgr.generation;
      const bool idle = s_mgr.channels_by_url.empty() && s_mgr.touched.empty();
      xSemaphoreGive(s_mgr_mutex);
      if (changed || idle) break;
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }
}

void ensure_worker() {
  if (s_mgr_mutex == nullptr) s_mgr_mutex = xSemaphoreCreateMutex();
  if (s_mgr_wake == nullptr) s_mgr_wake = xSemaphoreCreateBinary();
  if (s_mgr_mutex == nullptr || s_mgr_wake == nullptr) return;
  if (s_mgr_task == nullptr) {
    if (xTaskCreate(wled_worker, "wled_spool", 8192, nullptr, 1, &s_mgr_task) != pdPASS) {
      ESP_LOGW(TAG, "WLED spool search worker could not be started");
      s_mgr_task = nullptr;
    }
  }
}

void manager_configure(const WledConfig &config) {
  ensure_worker();
  if (s_mgr_mutex == nullptr) return;
  xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
  s_mgr.config = config;
  s_mgr.retry_after_ms.clear();
  s_mgr.failures.clear();
  manager_reschedule_locked();
  xSemaphoreGive(s_mgr_mutex);
}

cJSON *manager_summary_json_locked() {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "active", !s_mgr.active_ids.empty() && s_mgr.config.enabled);
  cJSON_AddNumberToObject(obj, "matched_spools", static_cast<double>(s_mgr.active_spools.size()));
  cJSON_AddNumberToObject(obj, "located_spools", s_mgr.located_spools);
  cJSON *shelves = cJSON_AddArrayToObject(obj, "shelves");
  if (shelves != nullptr) {
    for (const auto &hit : s_mgr.shelf_hits) {
      cJSON *item = cJSON_CreateObject();
      if (item == nullptr) continue;
      cJSON_AddStringToObject(item, "name", hit.first.c_str());
      cJSON_AddNumberToObject(item, "count", hit.second);
      cJSON_AddItemToArray(shelves, item);
    }
  }
  return obj;
}

cJSON *manager_set_search(const std::vector<int> &ids_in, const std::vector<SpoolRef> &spools) {
  ensure_worker();
  std::vector<int> ids;
  std::set<int> seen;
  for (int id : ids_in) {
    if (id <= 0 || seen.count(id) != 0) continue;
    seen.insert(id);
    ids.push_back(id);
  }
  if (s_mgr_mutex == nullptr) return nullptr;
  xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
  s_mgr.active_ids = ids;
  s_mgr.active_spools = ids.empty() ? std::vector<SpoolRef>{} : spools;
  s_mgr.retry_after_ms.clear();
  s_mgr.failures.clear();
  manager_reschedule_locked();
  cJSON *summary = manager_summary_json_locked();
  xSemaphoreGive(s_mgr_mutex);
  return summary;
}

WledConfig manager_config_copy() {
  WledConfig cfg;
  if (s_mgr_mutex == nullptr) return cfg;
  xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
  cfg = s_mgr.config;
  xSemaphoreGive(s_mgr_mutex);
  return cfg;
}

cJSON *test_connection_info(const std::string &url, int *status) {
  const HttpResult result = http_request(url, "GET", "/json/info", "", 3000);
  if (!result.transport_ok) return error_json(502, "Could not connect to WLED", status);
  if (result.status < 200 || result.status >= 300) {
    return error_json(502, "WLED returned HTTP " + std::to_string(result.status), status);
  }
  cJSON *doc = cJSON_Parse(result.body.c_str());
  if (doc == nullptr || !cJSON_IsObject(doc)) {
    if (doc != nullptr) cJSON_Delete(doc);
    return error_json(502, "Could not connect to WLED", status);
  }
  cJSON *out = cJSON_CreateObject();
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(doc, "name");
  const std::string name_text = (cJSON_IsString(name) && name->valuestring != nullptr)
                                    ? trim_copy(name->valuestring)
                                    : "";
  if (name_text.empty()) cJSON_AddNullToObject(out, "name");
  else cJSON_AddStringToObject(out, "name", name_text.c_str());
  const cJSON *ver = cJSON_GetObjectItemCaseSensitive(doc, "ver");
  const std::string ver_text = (cJSON_IsString(ver) && ver->valuestring != nullptr)
                                   ? trim_copy(ver->valuestring)
                                   : "";
  if (ver_text.empty()) cJSON_AddNullToObject(out, "version");
  else cJSON_AddStringToObject(out, "version", ver_text.c_str());
  const cJSON *leds = cJSON_GetObjectItemCaseSensitive(doc, "leds");
  if (cJSON_IsObject(leds)) {
    const cJSON *count = cJSON_GetObjectItemCaseSensitive(leds, "count");
    if (cJSON_IsNumber(count)) cJSON_AddNumberToObject(out, "leds", count->valuedouble);
    else cJSON_AddNullToObject(out, "leds");
    const cJSON *maxseg = cJSON_GetObjectItemCaseSensitive(leds, "maxseg");
    if (cJSON_IsNumber(maxseg)) cJSON_AddNumberToObject(out, "max_segments", maxseg->valuedouble);
    else cJSON_AddNullToObject(out, "max_segments");
  } else {
    cJSON_AddNullToObject(out, "leds");
    cJSON_AddNullToObject(out, "max_segments");
  }
  cJSON_Delete(doc);
  if (status != nullptr) *status = 200;
  return out;
}

// ---- Highlight request parsing ---------------------------------------------

bool parse_highlight_request(const cJSON *body, std::vector<int> &spool_ids, bool &has_spools,
                             std::vector<SpoolRef> &spools, std::string &error) {
  if (!cJSON_IsObject(body)) {
    error = "Input should be a valid object";
    return false;
  }
  spool_ids.clear();
  has_spools = false;
  spools.clear();
  const cJSON *ids_item = cJSON_GetObjectItemCaseSensitive(body, "spool_ids");
  if (ids_item != nullptr && !cJSON_IsNull(ids_item)) {
    if (!cJSON_IsArray(ids_item)) {
      error = "spool_ids: Input should be a valid list";
      return false;
    }
    if (cJSON_GetArraySize(ids_item) > 10000) {
      error = "spool_ids: List should have at most 10000 items";
      return false;
    }
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, ids_item) {
      if (!cJSON_IsNumber(item)) {
        error = "spool_ids: Input should be a valid integer";
        return false;
      }
      const double value = item->valuedouble;
      if (value < -2147483648.0 || value > 2147483647.0 || static_cast<double>(static_cast<int>(value)) != value) {
        error = "spool_ids: Input should be a valid integer";
        return false;
      }
      spool_ids.push_back(static_cast<int>(value));
    }
  }
  const cJSON *spools_item = cJSON_GetObjectItemCaseSensitive(body, "spools");
  if (spools_item != nullptr && !cJSON_IsNull(spools_item)) {
    has_spools = true;
    if (!cJSON_IsArray(spools_item)) {
      error = "spools: Input should be a valid list";
      return false;
    }
    if (cJSON_GetArraySize(spools_item) > 10000) {
      error = "spools: List should have at most 10000 items";
      return false;
    }
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, spools_item) {
      if (!cJSON_IsObject(item)) {
        error = "spools: Input should be a valid object";
        return false;
      }
      int id = 0;
      if (!json_int_field(item, "id", 0, -2147483647, 2147483647, id, error)) {
        error = "spools.id: Input should be a valid integer";
        return false;
      }
      // Preserve required-id semantics: missing id is an error.
      if (cJSON_GetObjectItemCaseSensitive(item, "id") == nullptr) {
        error = "spools.id: Field required";
        return false;
      }
      SpoolRef ref;
      ref.id = id;
      const cJSON *loc = cJSON_GetObjectItemCaseSensitive(item, "storage_location");
      if (loc != nullptr && !cJSON_IsNull(loc)) {
        if (!cJSON_IsString(loc) || loc->valuestring == nullptr) {
          error = "spools.storage_location: Input should be a valid string";
          return false;
        }
        if (strlen(loc->valuestring) > 255) {
          error = "spools.storage_location: String should have at most 255 characters";
          return false;
        }
        ref.has_location = true;
        ref.storage_location = loc->valuestring;
      }
      const cJSON *rgba = cJSON_GetObjectItemCaseSensitive(item, "rgba");
      if (rgba != nullptr && !cJSON_IsNull(rgba)) {
        if (!cJSON_IsString(rgba) || rgba->valuestring == nullptr) {
          error = "spools.rgba: Input should be a valid string";
          return false;
        }
        if (strlen(rgba->valuestring) > 16) {
          error = "spools.rgba: String should have at most 16 characters";
          return false;
        }
        ref.has_rgba = true;
        ref.rgba = rgba->valuestring;
      }
      spools.push_back(std::move(ref));
    }
  }
  return true;
}

}  // namespace

extern "C" void bam_wled_spool_init(void) {
  ensure_worker();
  const WledConfig cfg = load_stored_config();
  manager_configure(cfg);
}

extern "C" cJSON *bam_wled_spool_config_get_json(int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  if (status != nullptr) *status = 200;
  return config_to_json(load_stored_config());
}

extern "C" cJSON *bam_wled_spool_config_update_json(const cJSON *body, int *status) {
  if (bam_storage_db() == nullptr) return error_json(503, kStorageNotReady, status);
  WledConfig cfg;
  std::string error;
  if (!validate_config_json(body, cfg, error)) return error_json(422, error, status);
  cJSON *doc = config_to_json(cfg);
  if (doc == nullptr) return error_json(500, "out of memory", status);
  char *text = cJSON_PrintUnformatted(doc);
  cJSON_Delete(doc);
  if (text == nullptr) return error_json(500, "out of memory", status);
  const std::string stored(text);
  cJSON_free(text);
  std::string write_error;
  if (!db_write_config_text(stored, write_error)) {
    return error_json(write_error == kStorageNotReady ? 503 : 500, write_error, status);
  }
  manager_configure(cfg);
  if (status != nullptr) *status = 200;
  return config_to_json(cfg);
}

extern "C" cJSON *bam_wled_spool_highlight_json(const cJSON *body, int *status) {
  std::vector<int> spool_ids;
  bool has_spools = false;
  std::vector<SpoolRef> parsed_spools;
  std::string error;
  if (!parse_highlight_request(body, spool_ids, has_spools, parsed_spools, error)) {
    return error_json(422, error, status);
  }
  std::vector<int> ids;
  std::vector<SpoolRef> refs;
  if (has_spools) {
    std::set<int> seen;
    for (const auto &ref : parsed_spools) {
      if (ref.id <= 0 || seen.count(ref.id) != 0) continue;
      seen.insert(ref.id);
      ids.push_back(ref.id);
      refs.push_back(ref);
    }
  } else {
    std::set<int> seen;
    for (int id : spool_ids) {
      if (id <= 0 || seen.count(id) != 0) continue;
      seen.insert(id);
      ids.push_back(id);
    }
    const WledConfig cfg = manager_config_copy();
    if (!ids.empty() && cfg.enabled && !cfg.shelves.empty()) {
      sqlite3 *db = bam_storage_db();
      if (db == nullptr) return error_json(503, kStorageNotReady, status);
      bam_storage_lock();
      sqlite3_stmt *stmt = nullptr;
      if (sqlite3_prepare_v2(
              db, "SELECT id, storage_location, rgba FROM spool WHERE id = ?1 AND archived_at IS NULL LIMIT 1;",
              -1, &stmt, nullptr) == SQLITE_OK) {
        for (int id : ids) {
          sqlite3_reset(stmt);
          sqlite3_clear_bindings(stmt);
          sqlite3_bind_int(stmt, 1, id);
          if (sqlite3_step(stmt) == SQLITE_ROW) {
            SpoolRef ref;
            ref.id = id;
            const unsigned char *loc = sqlite3_column_text(stmt, 1);
            if (loc != nullptr) {
              ref.has_location = true;
              ref.storage_location = reinterpret_cast<const char *>(loc);
            }
            const unsigned char *rgba = sqlite3_column_text(stmt, 2);
            if (rgba != nullptr) {
              ref.has_rgba = true;
              ref.rgba = reinterpret_cast<const char *>(rgba);
            }
            refs.push_back(std::move(ref));
          }
        }
        sqlite3_finalize(stmt);
      }
      bam_storage_unlock();
    }
  }
  cJSON *summary = manager_set_search(ids, refs);
  if (summary == nullptr) return error_json(500, "out of memory", status);
  if (status != nullptr) *status = 200;
  return summary;
}

extern "C" cJSON *bam_wled_spool_clear_json(int *status) {
  cJSON *summary = manager_set_search({}, {});
  if (summary == nullptr) return error_json(500, "out of memory", status);
  if (status != nullptr) *status = 200;
  return summary;
}

extern "C" cJSON *bam_wled_spool_test_connection_json(const cJSON *body, int *status) {
  if (!cJSON_IsObject(body)) return error_json(422, "Input should be a valid object", status);
  const cJSON *url_item = cJSON_GetObjectItemCaseSensitive(body, "url");
  if (url_item == nullptr) return error_json(422, "Field required", status);
  if (!cJSON_IsString(url_item) || url_item->valuestring == nullptr) {
    return error_json(422, "WLED URL must be a string", status);
  }
  std::string url, error;
  if (!normalize_wled_url(url_item->valuestring, true, url, error)) {
    return error_json(422, error, status);
  }
  return test_connection_info(url, status);
}
