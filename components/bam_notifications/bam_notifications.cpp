// Phase 3: notification providers, logs, templates and per-user email
// preferences (mirrors upstream api/routes/notifications.py,
// notification_templates.py, user_notifications.py, services/secret_fields.py,
// schemas/notification.py and models/notification_template.py).
//
// Delivery on the device: "email" providers are sent through the shared SMTP
// client from bam_auth (lwIP + mbedTLS); other provider types are stored and
// validated here but their HTTP/API transports remain simulator/host-side for
// now (test delivery reports that instead of pretending to send).

#include "bam_notifications.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "esp_crt_bundle.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ssl.h"

extern "C" {
extern const char notification_defaults_json_start[] asm("_binary_notification_defaults_json_start");
extern const char notification_defaults_json_end[] asm("_binary_notification_defaults_json_end");
}

namespace bamauth {
namespace {

constexpr const char *kSecretPlaceholder = "********";

const char *kProviderTypes[] = {"callmebot", "ntfy", "pushover", "telegram", "email", "discord",
                                "webhook", "homeassistant", "bark", "gotify", "notify"};
const char *kPhotoEvents[] = {"print_start", "print_complete", "print_failed", "print_stopped", "print_progress",
                              "first_layer_complete", "printer_error", "ai_failure_detection", "plate_not_empty",
                              "print_confirm_request"};
const char *kSecretFields[] = {"apikey", "auth_token", "user_key", "app_token", "bot_token", "password",
                               "webhook_url", "auth_header", "device_key", "token"};

const char *kFlagNames[] = {
    "on_print_start", "on_print_complete", "on_print_failed", "on_print_stopped", "on_print_progress",
    "on_print_missing_spool_assignment", "on_billing_charge_failed", "on_printer_offline", "on_printer_error",
    "on_ai_failure_detection", "on_filament_low", "on_maintenance_due", "on_ams_humidity_high",
    "on_ams_temperature_high", "on_ams_drying_complete", "on_ams_drying_suspended", "on_ams_ht_humidity_high",
    "on_ams_ht_temperature_high", "on_ha_sensor_alert", "on_location_ha_sensor_alert", "on_plate_not_empty",
    "on_plate_clear_required", "on_plate_changer_empty", "on_print_confirm_request", "on_bed_cooled",
    "on_first_layer_complete", "on_print_pause_upcoming", "on_print_paused", "on_app_message",
    "on_stock_reorder_alert", "on_stock_break_alert", "on_queue_job_added", "on_queue_job_assigned",
    "on_queue_job_started", "on_queue_job_waiting", "on_queue_job_skipped", "on_queue_job_failed",
    "on_queue_completed", "on_filament_out_of_stock"};
const bool kFlagDefaults[] = {
    false, true, true, true, false, false, true, false, false, false, false, false, false,
    false, false, true, false, false, false, false, true, false, true, true, false, false,
    false, false, false, false, false, false, false, false, true, true, true, false, false};
constexpr size_t kFlagCount = sizeof(kFlagNames) / sizeof(kFlagNames[0]);

bool s_notifications_initialized = false;
std::map<std::string, std::vector<int64_t>> s_app_message_times;

bool in_list(const char *value, const char *const *list, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (std::strcmp(value, list[i]) == 0) return true;
  }
  return false;
}

bool provider_type_valid(const std::string &type) {
  return in_list(type.c_str(), kProviderTypes, sizeof(kProviderTypes) / sizeof(kProviderTypes[0]));
}

bool photo_event_valid(const std::string &event) {
  return in_list(event.c_str(), kPhotoEvents, sizeof(kPhotoEvents) / sizeof(kPhotoEvents[0]));
}

bool is_secret_field(const std::string &key) {
  return in_list(key.c_str(), kSecretFields, sizeof(kSecretFields) / sizeof(kSecretFields[0]));
}

cJSON *error_json(int code, const char *detail, int *status) {
  if (status != nullptr) *status = code;
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "detail", detail != nullptr ? detail : "error");
  return obj;
}

std::string json_text(const cJSON *obj) {
  if (obj == nullptr) return "";
  char *raw = cJSON_PrintUnformatted(obj);
  if (raw == nullptr) return "";
  std::string out(raw);
  cJSON_free(raw);
  return out;
}

cJSON *parse_json_text(const std::string &text) {
  if (text.empty()) return nullptr;
  return cJSON_ParseWithLength(text.c_str(), text.size());
}

std::string col_str(sqlite3_stmt *st, int idx) {
  if (st == nullptr || sqlite3_column_type(st, idx) == SQLITE_NULL) return "";
  const unsigned char *t = sqlite3_column_text(st, idx);
  if (t == nullptr) return "";
  return std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, idx)));
}

bool col_has(sqlite3_stmt *st, int idx) { return st != nullptr && sqlite3_column_type(st, idx) != SQLITE_NULL; }

std::string value_text(const cJSON *value) {
  if (value == nullptr || cJSON_IsNull(value)) return "";
  if (cJSON_IsString(value)) return value->valuestring != nullptr ? value->valuestring : "";
  if (cJSON_IsBool(value)) return cJSON_IsTrue(value) ? "true" : "false";
  if (cJSON_IsNumber(value)) {
    char buf[48];
    if (value->valuedouble == static_cast<double>(static_cast<long long>(value->valuedouble))) {
      snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value->valuedouble));
    } else {
      snprintf(buf, sizeof(buf), "%.15g", value->valuedouble);
    }
    return buf;
  }
  return json_text(value);
}

bool is_placeholder_value(const cJSON *value) {
  return cJSON_IsString(value) && value->valuestring != nullptr &&
         std::strcmp(value->valuestring, kSecretPlaceholder) == 0;
}

bool has_placeholder(const cJSON *config) {
  if (!cJSON_IsObject(config)) return false;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, config) {
    if (is_placeholder_value(item)) return true;
  }
  return false;
}

cJSON *mask_config_object(const cJSON *config) {
  cJSON *out = cJSON_CreateObject();
  if (out == nullptr || !cJSON_IsObject(config)) return out;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, config) {
    if (item->string == nullptr) continue;
    const bool secret = is_secret_field(item->string);
    const bool truthy = !(cJSON_IsNull(item) || cJSON_IsFalse(item) ||
                          (cJSON_IsString(item) && (item->valuestring == nullptr || item->valuestring[0] == '\0')) ||
                          (cJSON_IsNumber(item) && item->valuedouble == 0.0));
    if (secret && truthy) {
      cJSON_AddStringToObject(out, item->string, kSecretPlaceholder);
    } else {
      cJSON_AddItemToObject(out, item->string, cJSON_Duplicate(item, 1));
    }
  }
  return out;
}

cJSON *masked_config_from_text(const std::string &config_json) {
  cJSON *parsed = parse_json_text(config_json);
  if (!cJSON_IsObject(parsed)) {
    if (parsed != nullptr) cJSON_Delete(parsed);
    return cJSON_CreateObject();
  }
  cJSON *masked = mask_config_object(parsed);
  cJSON_Delete(parsed);
  return masked;
}

std::vector<std::string> destination_fields(const std::string &type) {
  if (type == "email") return {"smtp_server", "smtp_port", "security"};
  if (type == "ntfy" || type == "bark" || type == "gotify") return {"server"};
  if (type == "webhook") return {"webhook_url"};
  return {};
}

std::string effective_value_text(const cJSON *config, const std::string &field, const std::string &type) {
  if (cJSON_IsObject(config)) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(config, field.c_str());
    if (item != nullptr) return value_text(item);
  }
  if (type == "email" && field == "security") return "starttls";
  return "";
}

bool validate_notify_config(const cJSON *config, std::string &err) {
  if (!cJSON_IsObject(config)) {
    err = "Notify! configuration must be an object";
    return false;
  }
  const cJSON *device = cJSON_GetObjectItemCaseSensitive(config, "device_id");
  const cJSON *token = cJSON_GetObjectItemCaseSensitive(config, "token");
  const bool ok_device = cJSON_IsString(device) && device->valuestring != nullptr && trim_copy(device->valuestring).size() > 0;
  const bool ok_token = cJSON_IsString(token) && token->valuestring != nullptr && trim_copy(token->valuestring).size() > 0;
  if (!ok_device || !ok_token) {
    err = "Notify! configuration requires device_id and token";
    return false;
  }
  return true;
}

// Returns HTTP-like code (0 = ok), out_json is the merged config when 0.
int merge_config(const std::string &stored_type, const cJSON *stored, const std::string &new_type,
                 const cJSON *incoming, std::string &out_json, std::string &err) {
  if (!cJSON_IsObject(incoming)) {
    err = "Invalid request";
    return 422;
  }
  std::vector<std::string> kept;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, incoming) {
    if (item->string != nullptr && is_placeholder_value(item)) kept.push_back(item->string);
  }
  if (kept.empty()) {
    out_json = json_text(incoming);
    return 0;
  }
  if (new_type != stored_type) {
    std::string keys;
    for (size_t i = 0; i < kept.size(); ++i) {
      if (i > 0) keys += ", ";
      keys += kept[i];
    }
    err = "Enter " + keys + " again for the new provider type";
    return 400;
  }
  std::vector<std::string> unknown;
  for (const auto &key : kept) {
    const cJSON *stored_value = cJSON_GetObjectItemCaseSensitive(stored, key.c_str());
    if (!is_secret_field(key) || stored_value == nullptr || cJSON_IsNull(stored_value) ||
        (cJSON_IsString(stored_value) && (stored_value->valuestring == nullptr || stored_value->valuestring[0] == '\0'))) {
      unknown.push_back(key);
    }
  }
  if (!unknown.empty()) {
    std::string keys;
    for (size_t i = 0; i < unknown.size(); ++i) {
      if (i > 0) keys += ", ";
      keys += unknown[i];
    }
    err = "Enter " + keys + "; there is no stored value to keep";
    return 400;
  }
  std::vector<std::string> moved;
  for (const auto &field : destination_fields(stored_type)) {
    const cJSON *inc = cJSON_IsObject(incoming) ? cJSON_GetObjectItemCaseSensitive(incoming, field.c_str()) : nullptr;
    if (inc != nullptr && is_placeholder_value(inc)) continue;
    if (effective_value_text(incoming, field, stored_type) != effective_value_text(stored, field, stored_type)) {
      moved.push_back(field);
    }
  }
  if (!moved.empty()) {
    std::string keys;
    for (size_t i = 0; i < kept.size(); ++i) {
      if (i > 0) keys += ", ";
      keys += kept[i];
    }
    std::string fields;
    for (size_t i = 0; i < moved.size(); ++i) {
      if (i > 0) fields += ", ";
      fields += moved[i];
    }
    err = "Enter " + keys + " again: " + fields + " changed";
    return 400;
  }
  cJSON *merged = cJSON_CreateObject();
  if (merged == nullptr) return 500;
  cJSON_ArrayForEach(item, incoming) {
    if (item->string == nullptr) continue;
    if (is_placeholder_value(item)) {
      const cJSON *stored_value = cJSON_GetObjectItemCaseSensitive(stored, item->string);
      cJSON_AddItemToObject(merged, item->string, cJSON_Duplicate(stored_value, 1));
    } else {
      cJSON_AddItemToObject(merged, item->string, cJSON_Duplicate(item, 1));
    }
  }
  out_json = json_text(merged);
  cJSON_Delete(merged);
  return 0;
}

// ---- provider rows ---------------------------------------------------------

struct Provider {
  int64_t id = 0;
  std::string name;
  std::string type;
  bool enabled = true;
  std::string config_json = "{}";
  bool attach_photo = true;
  std::string photo_skip_json = "[]";
  bool flags[kFlagCount];
  std::string telegram_verdict_mode = "buttons";
  bool quiet_hours_enabled = false;
  std::string qhs, qhe;
  bool daily_digest_enabled = false;
  std::string digest_time;
  bool has_printer = false;
  int64_t printer_id = 0;
  bool has_last_success = false;
  std::string last_success, last_error, last_error_at, created_at, updated_at;
};

Provider default_provider() {
  Provider p;
  for (size_t i = 0; i < kFlagCount; ++i) p.flags[i] = kFlagDefaults[i];
  return p;
}

std::string build_provider_columns() {
  std::string c = "id, name, provider_type, enabled, config, attach_photo, photo_skip_events";
  for (size_t i = 0; i < kFlagCount; ++i) {
    c += ", ";
    c += kFlagNames[i];
  }
  c += ", telegram_verdict_mode, quiet_hours_enabled, quiet_hours_start, quiet_hours_end, daily_digest_enabled, "
       "daily_digest_time, printer_id, last_success, last_error, last_error_at, created_at, updated_at";
  return c;
}

const std::string &provider_columns() {
  static const std::string cols = build_provider_columns();
  return cols;
}

void load_provider_row(sqlite3_stmt *st, Provider &p) {
  p = default_provider();
  p.id = sqlite3_column_int64(st, 0);
  p.name = col_str(st, 1);
  p.type = col_str(st, 2);
  p.enabled = sqlite3_column_int(st, 3) != 0;
  p.config_json = col_str(st, 4);
  if (p.config_json.empty()) p.config_json = "{}";
  p.attach_photo = sqlite3_column_int(st, 5) != 0;
  p.photo_skip_json = col_str(st, 6);
  if (p.photo_skip_json.empty()) p.photo_skip_json = "[]";
  for (size_t i = 0; i < kFlagCount; ++i) p.flags[i] = sqlite3_column_int(st, 7 + static_cast<int>(i)) != 0;
  int idx = 7 + static_cast<int>(kFlagCount);
  p.telegram_verdict_mode = col_str(st, idx);
  if (p.telegram_verdict_mode.empty()) p.telegram_verdict_mode = "buttons";
  p.quiet_hours_enabled = sqlite3_column_int(st, idx + 1) != 0;
  p.qhs = col_str(st, idx + 2);
  p.qhe = col_str(st, idx + 3);
  p.daily_digest_enabled = sqlite3_column_int(st, idx + 4) != 0;
  p.digest_time = col_str(st, idx + 5);
  p.has_printer = col_has(st, idx + 6);
  p.printer_id = p.has_printer ? sqlite3_column_int64(st, idx + 6) : 0;
  p.has_last_success = col_has(st, idx + 7);
  p.last_success = col_str(st, idx + 7);
  p.last_error = col_str(st, idx + 8);
  p.last_error_at = col_str(st, idx + 9);
  p.created_at = col_str(st, idx + 10);
  p.updated_at = col_str(st, idx + 11);
}

bool get_provider_locked(sqlite3 *db, int64_t id, Provider &out) {
  if (db == nullptr) return false;
  const std::string sql = "SELECT " + provider_columns() + " FROM notification_providers WHERE id = ?1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_provider_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *provider_to_json(const Provider &p) {
  cJSON *out = cJSON_CreateObject();
  if (out == nullptr) return nullptr;
  cJSON_AddNumberToObject(out, "id", static_cast<double>(p.id));
  cJSON_AddStringToObject(out, "name", p.name.c_str());
  cJSON_AddStringToObject(out, "provider_type", p.type.c_str());
  cJSON_AddBoolToObject(out, "enabled", p.enabled);
  cJSON_AddItemToObject(out, "config", masked_config_from_text(p.config_json));
  cJSON_AddBoolToObject(out, "attach_photo", p.attach_photo);
  cJSON *skip = parse_json_text(p.photo_skip_json);
  if (!cJSON_IsArray(skip)) {
    if (skip != nullptr) cJSON_Delete(skip);
    skip = cJSON_CreateArray();
  }
  cJSON_AddItemToObject(out, "photo_skip_events", skip);
  for (size_t i = 0; i < kFlagCount; ++i) cJSON_AddBoolToObject(out, kFlagNames[i], p.flags[i]);
  cJSON_AddStringToObject(out, "telegram_verdict_mode", p.telegram_verdict_mode.c_str());
  cJSON_AddBoolToObject(out, "quiet_hours_enabled", p.quiet_hours_enabled);
  if (p.qhs.empty()) cJSON_AddNullToObject(out, "quiet_hours_start");
  else cJSON_AddStringToObject(out, "quiet_hours_start", p.qhs.c_str());
  if (p.qhe.empty()) cJSON_AddNullToObject(out, "quiet_hours_end");
  else cJSON_AddStringToObject(out, "quiet_hours_end", p.qhe.c_str());
  cJSON_AddBoolToObject(out, "daily_digest_enabled", p.daily_digest_enabled);
  if (p.digest_time.empty()) cJSON_AddNullToObject(out, "daily_digest_time");
  else cJSON_AddStringToObject(out, "daily_digest_time", p.digest_time.c_str());
  if (p.has_printer) cJSON_AddNumberToObject(out, "printer_id", static_cast<double>(p.printer_id));
  else cJSON_AddNullToObject(out, "printer_id");
  if (p.has_last_success && !p.last_success.empty()) {
    cJSON_AddStringToObject(out, "last_success", to_iso_datetime(p.last_success).c_str());
  } else {
    cJSON_AddNullToObject(out, "last_success");
  }
  if (p.last_error.empty()) cJSON_AddNullToObject(out, "last_error");
  else cJSON_AddStringToObject(out, "last_error", p.last_error.c_str());
  if (p.last_error_at.empty()) cJSON_AddNullToObject(out, "last_error_at");
  else cJSON_AddStringToObject(out, "last_error_at", to_iso_datetime(p.last_error_at).c_str());
  cJSON_AddStringToObject(out, "created_at", to_iso_datetime(p.created_at).c_str());
  cJSON_AddStringToObject(out, "updated_at", to_iso_datetime(p.updated_at).c_str());
  return out;
}

struct Scope {
  bool unrestricted = true;
  std::vector<int64_t> ids;
};

Scope compute_scope(const bam_auth_caller_t *caller) {
  Scope s;
  if (caller == nullptr) return s;
  if (!bam_auth_printer_scope_ids(caller, &s.unrestricted, &s.ids)) {
    s.unrestricted = false;
    s.ids.clear();
  }
  return s;
}

bool provider_visible(const Provider &p, const Scope &scope) {
  if (scope.unrestricted) return true;
  if (!p.has_printer) return false;
  return std::find(scope.ids.begin(), scope.ids.end(), p.printer_id) != scope.ids.end();
}

bool printer_exists_locked(sqlite3 *db, int64_t id) {
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM printers WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  const bool found = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return found;
}

bool normalize_hhmm(const char *value, std::string &out) {
  if (value == nullptr) return false;
  const char *colon = std::strchr(value, ':');
  if (colon == nullptr || std::strchr(colon + 1, ':') != nullptr) return false;
  std::string hs(value, static_cast<size_t>(colon - value));
  std::string ms(colon + 1);
  if (hs.empty() || ms.empty()) return false;
  for (char c : hs) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
  for (char c : ms) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
  const long h = std::strtol(hs.c_str(), nullptr, 10);
  const long m = std::strtol(ms.c_str(), nullptr, 10);
  if (h < 0 || h > 23 || m < 0 || m > 59) return false;
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%02ld:%02ld", h, m);
  out = buf;
  return true;
}

bool valid_photo_skip_json(const cJSON *arr, std::string &out_json) {
  if (!cJSON_IsArray(arr)) return false;
  cJSON *clean = cJSON_CreateArray();
  if (clean == nullptr) return false;
  std::set<std::string> seen;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, arr) {
    if (!cJSON_IsString(item) || item->valuestring == nullptr || !photo_event_valid(item->valuestring)) {
      cJSON_Delete(clean);
      return false;
    }
    if (seen.insert(item->valuestring).second) cJSON_AddItemToArray(clean, cJSON_CreateString(item->valuestring));
  }
  out_json = json_text(clean);
  cJSON_Delete(clean);
  return true;
}

// Applies fields from body onto p (copy of existing for updates / defaults for
// creates). Config is returned separately for secret merging.
int apply_provider_fields(const cJSON *body, Provider &p, bool is_create, cJSON **config_out, bool *config_present,
                          bool *printer_present, std::string &err) {
  if (body == nullptr || !cJSON_IsObject(body)) {
    err = "Invalid request";
    return 422;
  }
  *config_out = nullptr;
  *config_present = false;
  *printer_present = false;
  if (is_create) p = default_provider();

  auto get = [&](const char *key) { return cJSON_GetObjectItemCaseSensitive(body, key); };
  const cJSON *item = get("name");
  if (item != nullptr && !cJSON_IsNull(item)) {
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
      err = "Invalid request";
      return 422;
    }
    const std::string name = item->valuestring;
    if (name.empty() || name.size() > 100) {
      err = "Invalid request";
      return 422;
    }
    p.name = name;
  }
  item = get("provider_type");
  if (item != nullptr && !cJSON_IsNull(item)) {
    if (!cJSON_IsString(item) || item->valuestring == nullptr || !provider_type_valid(item->valuestring)) {
      err = "Invalid request";
      return 422;
    }
    p.type = item->valuestring;
  }
  item = get("config");
  if (item != nullptr && !cJSON_IsNull(item)) {
    if (!cJSON_IsObject(item)) {
      err = "Invalid request";
      return 422;
    }
    *config_out = cJSON_Duplicate(item, 1);
    *config_present = true;
  }
  for (const char *key : {"enabled", "attach_photo"}) {
    item = get(key);
    if (item != nullptr && !cJSON_IsNull(item)) {
      if (!cJSON_IsBool(item)) {
        err = "Invalid request";
        return 422;
      }
      if (std::strcmp(key, "enabled") == 0) p.enabled = cJSON_IsTrue(item);
      else p.attach_photo = cJSON_IsTrue(item);
    }
  }
  item = get("photo_skip_events");
  if (item != nullptr && !cJSON_IsNull(item)) {
    std::string skip_json;
    if (!valid_photo_skip_json(item, skip_json)) {
      err = "Invalid request";
      return 422;
    }
    p.photo_skip_json = skip_json;
  }
  for (size_t i = 0; i < kFlagCount; ++i) {
    item = get(kFlagNames[i]);
    if (item != nullptr && !cJSON_IsNull(item)) {
      if (!cJSON_IsBool(item)) {
        err = "Invalid request";
        return 422;
      }
      p.flags[i] = cJSON_IsTrue(item);
    }
  }
  item = get("telegram_verdict_mode");
  if (item != nullptr && !cJSON_IsNull(item)) {
    if (!cJSON_IsString(item) || item->valuestring == nullptr ||
        (std::strcmp(item->valuestring, "buttons") != 0 && std::strcmp(item->valuestring, "reactions") != 0 &&
         std::strcmp(item->valuestring, "both") != 0)) {
      err = "Invalid request";
      return 422;
    }
    p.telegram_verdict_mode = item->valuestring;
  }
  for (const char *key : {"quiet_hours_enabled", "daily_digest_enabled"}) {
    item = get(key);
    if (item != nullptr && !cJSON_IsNull(item)) {
      if (!cJSON_IsBool(item)) {
        err = "Invalid request";
        return 422;
      }
      if (std::strcmp(key, "quiet_hours_enabled") == 0) p.quiet_hours_enabled = cJSON_IsTrue(item);
      else p.daily_digest_enabled = cJSON_IsTrue(item);
    }
  }
  auto apply_time = [&](const char *key, std::string &target) -> bool {
    const cJSON *v = get(key);
    if (v == nullptr) return true;  // absent: keep existing
    if (cJSON_IsNull(v)) {
      target.clear();
      return true;
    }
    if (!cJSON_IsString(v) || v->valuestring == nullptr) return false;
    std::string normalized;
    if (!normalize_hhmm(v->valuestring, normalized)) return false;
    target = normalized;
    return true;
  };
  if (!apply_time("quiet_hours_start", p.qhs) || !apply_time("quiet_hours_end", p.qhe) ||
      !apply_time("daily_digest_time", p.digest_time)) {
    err = "Invalid request";
    return 422;
  }
  item = get("printer_id");
  if (item != nullptr) {
    *printer_present = true;
    if (cJSON_IsNull(item)) {
      p.has_printer = false;
      p.printer_id = 0;
    } else {
      if (!cJSON_IsNumber(item) || item->valuedouble != std::floor(item->valuedouble)) {
        err = "Invalid request";
        return 422;
      }
      p.has_printer = true;
      p.printer_id = static_cast<int64_t>(item->valuedouble);
    }
  }
  if (is_create) {
    if (p.name.empty() || p.type.empty() || *config_out == nullptr) {
      err = "Invalid request";
      return 422;
    }
  }
  return 0;
}

void bind_text_or_null(sqlite3_stmt *st, int idx, const std::string &value) {
  if (value.empty()) sqlite3_bind_null(st, idx);
  else sqlite3_bind_text(st, idx, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

bool save_provider_locked(sqlite3 *db, Provider &p, bool insert) {
  std::string columns = "name, provider_type, enabled, config, attach_photo, photo_skip_events";
  for (size_t i = 0; i < kFlagCount; ++i) {
    columns += ", ";
    columns += kFlagNames[i];
  }
  columns += ", telegram_verdict_mode, quiet_hours_enabled, quiet_hours_start, quiet_hours_end, "
             "daily_digest_enabled, daily_digest_time, printer_id";
  std::vector<std::string> cols;
  {
    size_t start = 0;
    for (;;) {
      const size_t comma = columns.find(',', start);
      std::string part = columns.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
      part = trim_copy(part);
      if (!part.empty()) cols.push_back(part);
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
  }
  const int bind_count = static_cast<int>(cols.size());
  std::string sql;
  if (insert) {
    sql = "INSERT INTO notification_providers (" + columns + ", created_at, updated_at) VALUES (";
    for (int i = 0; i < bind_count; ++i) sql += (i == 0 ? "?" : ", ?");
    sql += ", CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
  } else {
    sql = "UPDATE notification_providers SET ";
    for (int i = 0; i < bind_count; ++i) {
      if (i > 0) sql += ", ";
      sql += cols[static_cast<size_t>(i)] + " = ?";
    }
    sql += ", updated_at = CURRENT_TIMESTAMP WHERE id = ?;";
  }
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  int idx = 1;
  sqlite3_bind_text(st, idx++, p.name.c_str(), static_cast<int>(p.name.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, idx++, p.type.c_str(), static_cast<int>(p.type.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, p.enabled ? 1 : 0);
  sqlite3_bind_text(st, idx++, p.config_json.c_str(), static_cast<int>(p.config_json.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, p.attach_photo ? 1 : 0);
  sqlite3_bind_text(st, idx++, p.photo_skip_json.c_str(), static_cast<int>(p.photo_skip_json.size()),
                    SQLITE_TRANSIENT);
  for (size_t i = 0; i < kFlagCount; ++i) sqlite3_bind_int(st, idx++, p.flags[i] ? 1 : 0);
  sqlite3_bind_text(st, idx++, p.telegram_verdict_mode.c_str(), static_cast<int>(p.telegram_verdict_mode.size()),
                    SQLITE_TRANSIENT);
  sqlite3_bind_int(st, idx++, p.quiet_hours_enabled ? 1 : 0);
  bind_text_or_null(st, idx++, p.qhs);
  bind_text_or_null(st, idx++, p.qhe);
  sqlite3_bind_int(st, idx++, p.daily_digest_enabled ? 1 : 0);
  bind_text_or_null(st, idx++, p.digest_time);
  if (p.has_printer) sqlite3_bind_int64(st, idx++, p.printer_id);
  else sqlite3_bind_null(st, idx++);
  if (!insert) sqlite3_bind_int64(st, idx++, p.id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  if (ok && insert) p.id = sqlite3_last_insert_rowid(db);
  sqlite3_finalize(st);
  return ok;
}

// ---- delivery --------------------------------------------------------------

struct DefaultsDoc {
  cJSON *root = nullptr;
};

cJSON *defaults_root() {
  static cJSON *g_root = nullptr;
  static bool g_loaded = false;
  if (!g_loaded) {
    g_loaded = true;
    const size_t len = static_cast<size_t>(notification_defaults_json_end - notification_defaults_json_start);
    if (len > 0) g_root = cJSON_ParseWithLength(notification_defaults_json_start, len);
  }
  return g_root;
}

std::string strip_placeholders(const std::string &text, const std::map<std::string, std::string> &vars) {
  std::string out;
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '{') {
      const size_t close = text.find('}', i + 1);
      if (close != std::string::npos) {
        const std::string name = text.substr(i + 1, close - i - 1);
        bool valid = !name.empty();
        for (char c : name) {
          if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
            valid = false;
            break;
          }
        }
        if (valid) {
          auto it = vars.find(name);
          if (it != vars.end()) out += it->second;
          i = close + 1;
          continue;
        }
      }
    }
    out += text[i++];
  }
  return out;
}

void render_template(const std::string &title_t, const std::string &body_t,
                     const std::map<std::string, std::string> &vars, std::string &title, std::string &body) {
  title = strip_placeholders(title_t, vars);
  body = strip_placeholders(body_t, vars);
}

bool load_template_row_locked(sqlite3 *db, const std::string &event_type, std::string &title_t,
                             std::string &body_t) {
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT title_template, body_template FROM notification_templates WHERE event_type = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, event_type.c_str(), static_cast<int>(event_type.size()), SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    title_t = col_str(st, 0);
    body_t = col_str(st, 1);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool find_default_template(const std::string &event_type, std::string &title_t, std::string &body_t) {
  cJSON *root = defaults_root();
  if (!cJSON_IsObject(root)) return false;
  const cJSON *templates = cJSON_GetObjectItemCaseSensitive(root, "templates");
  if (!cJSON_IsArray(templates)) return false;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, templates) {
    if (!cJSON_IsObject(item)) continue;
    const cJSON *et = cJSON_GetObjectItemCaseSensitive(item, "event_type");
    if (cJSON_IsString(et) && et->valuestring != nullptr && event_type == et->valuestring) {
      const cJSON *tt = cJSON_GetObjectItemCaseSensitive(item, "title_template");
      const cJSON *bt = cJSON_GetObjectItemCaseSensitive(item, "body_template");
      title_t = cJSON_IsString(tt) && tt->valuestring != nullptr ? tt->valuestring : "";
      body_t = cJSON_IsString(bt) && bt->valuestring != nullptr ? bt->valuestring : "";
      return true;
    }
  }
  return false;
}

std::string config_string(const cJSON *config, const char *key) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(config, key);
  if (cJSON_IsString(item) && item->valuestring != nullptr) return trim_copy(item->valuestring);
  if (cJSON_IsNumber(item)) return value_text(item);
  return "";
}

bool config_bool_default_true(const cJSON *config, const char *key) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(config, key);
  if (item == nullptr || cJSON_IsNull(item)) return true;
  if (cJSON_IsBool(item)) return cJSON_IsTrue(item);
  if (cJSON_IsString(item) && item->valuestring != nullptr) return to_lower_ascii(item->valuestring) != "false";
  return true;
}

std::string url_encode_component(const std::string &s) {
  static const char *hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 0x0F]);
    }
  }
  return out;
}

std::string sanitize_header(const std::string &value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) out.push_back((c == '\r' || c == '\n') ? ' ' : c);
  return out;
}

bool safe_provider_url(const std::string &url, const char *label, std::string &err) {
  const size_t sep = url.find("://");
  if (sep == std::string::npos) {
    err = std::string(label) + " URL must be an http or https address";
    return false;
  }
  const std::string scheme = to_lower_ascii(url.substr(0, sep));
  if (scheme != "http" && scheme != "https") {
    err = std::string(label) + " URL must be an http or https address";
    return false;
  }
  std::string rest = url.substr(sep + 3);
  const size_t slash = rest.find('/');
  std::string hostport = rest.substr(0, slash == std::string::npos ? std::string::npos : slash);
  std::string host = hostport;
  const size_t colon = hostport.rfind(':');
  if (colon != std::string::npos && hostport.find(':') == colon) host = hostport.substr(0, colon);
  host = to_lower_ascii(host);
  if (host.empty()) {
    err = std::string(label) + " URL is required";
    return false;
  }
  if (host == "localhost" || host == "::1" || host == "[::1]" || host.rfind("127.", 0) == 0 ||
      host == "0.0.0.0") {
    err = std::string(label) + " URL must not point to a local address";
    return false;
  }
  bool private_host = host.rfind("10.", 0) == 0 || host.rfind("192.168.", 0) == 0 ||
                      host.rfind("169.254.", 0) == 0 || host.rfind("172.", 0) == 0;
  if (private_host) {
    err = std::string(label) + " URL must not point to a private address";
    return false;
  }
  return true;
}

struct HttpHeader {
  std::string name;
  std::string value;
};

struct ParsedHttpUrl {
  std::string host;
  std::string path = "/";
  int port = 80;
  bool tls = false;
};

bool parse_http_url(const std::string &url, ParsedHttpUrl &out) {
  const size_t sep = url.find("://");
  if (sep == std::string::npos) return false;
  const std::string scheme = to_lower_ascii(url.substr(0, sep));
  if (scheme != "http" && scheme != "https") return false;
  out.tls = scheme == "https";
  out.port = out.tls ? 443 : 80;
  const std::string rest = url.substr(sep + 3);
  const size_t slash = rest.find('/');
  std::string hostport = rest.substr(0, slash == std::string::npos ? std::string::npos : slash);
  out.path = slash == std::string::npos ? "/" : rest.substr(slash);
  const size_t colon = hostport.rfind(':');
  if (colon != std::string::npos && hostport.find(':') == colon) {
    const std::string port_s = hostport.substr(colon + 1);
    if (port_s.empty()) return false;
    for (char c : port_s) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    const long p = std::strtol(port_s.c_str(), nullptr, 10);
    if (p <= 0 || p > 65535) return false;
    out.port = static_cast<int>(p);
    hostport = hostport.substr(0, colon);
  }
  out.host = hostport;
  return !out.host.empty();
}

class HttpTlsClient {
 public:
  HttpTlsClient() {
    mbedtls_ssl_init(&ssl_);
    mbedtls_ssl_config_init(&conf_);
    mbedtls_entropy_init(&entropy_);
    mbedtls_ctr_drbg_init(&ctr_);
  }
  ~HttpTlsClient() {
    mbedtls_ssl_free(&ssl_);
    mbedtls_ssl_config_free(&conf_);
    mbedtls_ctr_drbg_free(&ctr_);
    mbedtls_entropy_free(&entropy_);
  }
  bool handshake(int fd, const std::string &host) {
    fd_ = fd;
    static const unsigned char kPers[] = "bambuddy-http";
    if (mbedtls_ctr_drbg_seed(&ctr_, mbedtls_entropy_func, &entropy_, kPers, sizeof(kPers) - 1) != 0) return false;
    if (mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
      return false;
    }
    mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &ctr_);
    esp_crt_bundle_attach(&conf_);
    if (mbedtls_ssl_setup(&ssl_, &conf_) != 0) return false;
    mbedtls_ssl_set_hostname(&ssl_, host.c_str());
    mbedtls_ssl_set_bio(&ssl_, &fd_, bio_send, bio_recv, nullptr);
    int rc = 0;
    while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
      if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
    }
    ready_ = true;
    return true;
  }
  bool write_all(const std::string &data) {
    size_t off = 0;
    while (off < data.size()) {
      const int n = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char *>(data.data() + off),
                                      data.size() - off);
      if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
      if (n <= 0) return false;
      off += static_cast<size_t>(n);
    }
    return true;
  }
  int read_some(char *buf, size_t len) {
    for (;;) {
      const int n = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char *>(buf), len);
      if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
      return n;
    }
  }
  void close() {
    if (ready_) {
      mbedtls_ssl_close_notify(&ssl_);
      ready_ = false;
    }
  }

 private:
  static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    const int fd = *reinterpret_cast<const int *>(ctx);
    const int n = lwip_send(fd, buf, len, 0);
    return n <= 0 ? -1 : n;
  }
  static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    const int fd = *reinterpret_cast<const int *>(ctx);
    const int n = lwip_recv(fd, buf, len, 0);
    if (n == 0) return 0;
    return n < 0 ? -1 : n;
  }
  int fd_ = -1;
  bool ready_ = false;
  mbedtls_ssl_context ssl_;
  mbedtls_ssl_config conf_;
  mbedtls_entropy_context entropy_;
  mbedtls_ctr_drbg_context ctr_;
};

int http_request(const ParsedHttpUrl &url, const std::string &method, const std::vector<HttpHeader> &headers,
                 const std::string &body) {
  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  char port_s[16];
  std::snprintf(port_s, sizeof(port_s), "%d", url.port);
  struct addrinfo *res = nullptr;
  if (getaddrinfo(url.host.c_str(), port_s, &hints, &res) != 0 || res == nullptr) return 0;
  int fd = -1;
  for (struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
    fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
    lwip_close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0) return 0;
  struct timeval tv = {};
  tv.tv_sec = 10;
  tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  HttpTlsClient tls;
  if (url.tls && !tls.handshake(fd, url.host)) {
    lwip_close(fd);
    return 0;
  }
  std::string req = method + " " + url.path + " HTTP/1.1\r\nHost: " + url.host;
  if ((url.tls && url.port != 443) || (!url.tls && url.port != 80)) req += ":" + std::to_string(url.port);
  req += "\r\nConnection: close\r\n";
  if (!body.empty() || method == "POST") req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  for (const auto &h : headers) req += h.name + ": " + sanitize_header(h.value) + "\r\n";
  req += "\r\n";
  req += body;
  bool sent = true;
  if (url.tls) {
    sent = tls.write_all(req);
  } else {
    size_t off = 0;
    while (off < req.size()) {
      const int n = lwip_send(fd, req.data() + off, req.size() - off, 0);
      if (n <= 0) {
        sent = false;
        break;
      }
      off += static_cast<size_t>(n);
    }
  }
  if (!sent) {
    tls.close();
    lwip_close(fd);
    return 0;
  }
  std::string response;
  char buf[512];
  while (response.size() < 2048 && response.find('\n') == std::string::npos) {
    const int n = url.tls ? tls.read_some(buf, sizeof(buf)) : lwip_recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    response.append(buf, static_cast<size_t>(n));
  }
  tls.close();
  lwip_close(fd);
  const size_t sp = response.find(' ');
  if (response.rfind("HTTP/", 0) != 0 || sp == std::string::npos) return 0;
  return std::atoi(response.c_str() + sp + 1);
}

std::pair<bool, std::string> http_result(int status) {
  if (status >= 200 && status < 300) return {true, "Message sent successfully"};
  if (status > 0) return {false, "HTTP " + std::to_string(status)};
  return {false, "Request failed"};
}

std::pair<bool, std::string> deliver_notification(const std::string &type, const cJSON *config,
                                                  const std::string &title, const std::string &message) {
  if (type == "email") {
    const std::string server = config_string(config, "smtp_server");
    const std::string from = config_string(config, "from_email");
    const std::string to = config_string(config, "to_email");
    const std::string username = config_string(config, "username");
    const std::string password = config_string(config, "password");
    const std::string security = config_string(config, "security").empty() ? "starttls"
                                                                             : config_string(config, "security");
    const bool auth_enabled = config_bool_default_true(config, "auth_enabled");
    if (server.empty() || from.empty() || to.empty()) {
      return {false, "SMTP server, from email, and to email are required"};
    }
    if (auth_enabled && (username.empty() || password.empty())) {
      return {false, "Username and password are required when authentication is enabled"};
    }
    int port = 587;
    const std::string port_s = config_string(config, "smtp_port");
    if (!port_s.empty()) {
      char *end = nullptr;
      const long parsed = std::strtol(port_s.c_str(), &end, 10);
      if (end != port_s.c_str() && *end == '\0' && parsed > 0 && parsed <= 65535) port = static_cast<int>(parsed);
    }
    const bool ok = bam_auth_send_email_config(server.c_str(), port, security.c_str(), auth_enabled,
                                               username.c_str(), password.c_str(), from.c_str(), "Bambuddy",
                                               to.c_str(), ("[Bambuddy] " + title).c_str(), message.c_str(), "");
    if (!ok) return {false, "Email error: SMTP send failed"};
    return {true, "Email sent successfully"};
  }
  if (type == "webhook") {
    const std::string url = config_string(config, "webhook_url");
    if (url.empty()) return {false, "Webhook URL is required"};
    std::string err;
    if (!safe_provider_url(url, "Webhook", err)) return {false, err};
    ParsedHttpUrl u;
    if (!parse_http_url(url, u)) return {false, "Webhook URL must be an http or https address"};
    const std::string format = config_string(config, "payload_format");
    cJSON *payload = cJSON_CreateObject();
    if (payload == nullptr) return {false, "out of memory"};
    if (format == "slack") {
      cJSON_AddStringToObject(payload, "text", ("*" + title + "*\n" + message).c_str());
    } else {
      cJSON_AddStringToObject(payload, "title", title.c_str());
      cJSON_AddStringToObject(payload, "message", message.c_str());
      cJSON_AddStringToObject(payload, "source", "bambuddy");
    }
    const std::string body = json_text(payload);
    cJSON_Delete(payload);
    std::vector<HttpHeader> headers = {{"Content-Type", "application/json"}};
    const std::string auth = config_string(config, "auth_header");
    if (!auth.empty()) headers.push_back({"Authorization", auth});
    return http_result(http_request(u, "POST", headers, body));
  }
  if (type == "ntfy") {
    std::string server = config_string(config, "server");
    if (server.empty()) server = "https://ntfy.sh";
    while (!server.empty() && server.back() == '/') server.pop_back();
    const std::string topic = config_string(config, "topic");
    if (topic.empty()) return {false, "Topic is required"};
    std::string err;
    if (!safe_provider_url(server, "ntfy server", err)) return {false, err};
    ParsedHttpUrl u;
    if (!parse_http_url(server + "/" + url_encode_component(topic), u)) return {false, "Invalid ntfy server URL"};
    std::vector<HttpHeader> headers = {{"Title", title}, {"Content-Type", "text/plain; charset=utf-8"}};
    const std::string token = config_string(config, "auth_token");
    if (!token.empty()) headers.push_back({"Authorization", "Bearer " + token});
    return http_result(http_request(u, "POST", headers, message));
  }
  if (type == "discord") {
    const std::string url = config_string(config, "webhook_url");
    if (url.empty()) return {false, "Webhook URL is required"};
    if (url.rfind("https://discord.com/api/webhooks/", 0) != 0 &&
        url.rfind("https://discordapp.com/api/webhooks/", 0) != 0) {
      return {false, "Invalid Discord webhook URL"};
    }
    ParsedHttpUrl u;
    if (!parse_http_url(url, u)) return {false, "Invalid Discord webhook URL"};
    cJSON *payload = cJSON_CreateObject();
    if (payload == nullptr) return {false, "out of memory"};
    cJSON *embeds = cJSON_AddArrayToObject(payload, "embeds");
    cJSON *embed = cJSON_CreateObject();
    cJSON_AddStringToObject(embed, "title", title.c_str());
    cJSON_AddStringToObject(embed, "description", message.c_str());
    cJSON_AddNumberToObject(embed, "color", 0x00AE42);
    cJSON_AddItemToArray(embeds, embed);
    const std::string body = json_text(payload);
    cJSON_Delete(payload);
    return http_result(http_request(u, "POST", {{"Content-Type", "application/json"}}, body));
  }
  if (type == "gotify") {
    std::string server = config_string(config, "server");
    while (!server.empty() && server.back() == '/') server.pop_back();
    const std::string token = config_string(config, "app_token");
    if (server.empty() || token.empty()) return {false, "Server URL and app token are required"};
    std::string err;
    if (!safe_provider_url(server, "Gotify server", err)) return {false, err};
    ParsedHttpUrl u;
    if (!parse_http_url(server + "/message?token=" + url_encode_component(token), u)) {
      return {false, "Invalid Gotify server URL"};
    }
    cJSON *payload = cJSON_CreateObject();
    if (payload == nullptr) return {false, "out of memory"};
    cJSON_AddStringToObject(payload, "title", title.c_str());
    cJSON_AddStringToObject(payload, "message", message.c_str());
    cJSON_AddNumberToObject(payload, "priority", 5);
    const std::string body = json_text(payload);
    cJSON_Delete(payload);
    return http_result(http_request(u, "POST", {{"Content-Type", "application/json"}}, body));
  }
  if (type == "bark") {
    std::string server = config_string(config, "server");
    if (server.empty()) server = "https://api.day.app";
    while (!server.empty() && server.back() == '/') server.pop_back();
    const std::string key = config_string(config, "device_key");
    if (key.empty()) return {false, "Device key is required"};
    std::string err;
    if (!safe_provider_url(server, "Bark server", err)) return {false, err};
    ParsedHttpUrl u;
    if (!parse_http_url(server + "/push", u)) return {false, "Invalid Bark server URL"};
    cJSON *payload = cJSON_CreateObject();
    if (payload == nullptr) return {false, "out of memory"};
    cJSON_AddStringToObject(payload, "device_key", key.c_str());
    cJSON_AddStringToObject(payload, "title", title.c_str());
    cJSON_AddStringToObject(payload, "body", message.c_str());
    const std::string body = json_text(payload);
    cJSON_Delete(payload);
    return http_result(http_request(u, "POST", {{"Content-Type", "application/json"}}, body));
  }
  if (type == "telegram") {
    const std::string token = config_string(config, "bot_token");
    const std::string chat_id = config_string(config, "chat_id");
    if (token.empty() || chat_id.empty()) return {false, "Bot token and chat ID are required"};
    ParsedHttpUrl u;
    if (!parse_http_url("https://api.telegram.org/bot" + token + "/sendMessage", u)) {
      return {false, "Invalid Telegram URL"};
    }
    const std::string body = "chat_id=" + url_encode_component(chat_id) + "&text=" +
                             url_encode_component(title + "\n" + message);
    return http_result(http_request(u, "POST", {{"Content-Type", "application/x-www-form-urlencoded"}}, body));
  }
  if (type == "pushover") {
    const std::string user_key = config_string(config, "user_key");
    const std::string app_token = config_string(config, "app_token");
    if (user_key.empty() || app_token.empty()) return {false, "User key and app token are required"};
    ParsedHttpUrl u;
    if (!parse_http_url("https://api.pushover.net/1/messages.json", u)) {
      return {false, "Invalid Pushover URL"};
    }
    const std::string body = "token=" + url_encode_component(app_token) + "&user=" +
                             url_encode_component(user_key) + "&title=" + url_encode_component(title) +
                             "&message=" + url_encode_component(message);
    return http_result(http_request(u, "POST", {{"Content-Type", "application/x-www-form-urlencoded"}}, body));
  }
  if (type == "callmebot") {
    const std::string phone = config_string(config, "phone");
    const std::string apikey = config_string(config, "apikey");
    if (phone.empty() || apikey.empty()) return {false, "Phone number and API key are required"};
    const std::string url = "https://api.callmebot.com/whatsapp.php?phone=" + url_encode_component(phone) +
                            "&text=" + url_encode_component(title + "\n" + message) +
                            "&apikey=" + url_encode_component(apikey);
    ParsedHttpUrl u;
    if (!parse_http_url(url, u)) return {false, "Invalid CallMeBot URL"};
    return http_result(http_request(u, "GET", {}, ""));
  }
  if (type == "homeassistant") {
    std::string base = config_string(config, "base_url");
    if (base.empty()) base = config_string(config, "ha_url");
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::string token = config_string(config, "token");
    if (token.empty()) token = config_string(config, "ha_token");
    if (base.empty() || token.empty()) return {false, "Home Assistant URL and token are required"};
    std::string err;
    if (!safe_provider_url(base, "Home Assistant", err)) return {false, err};
    std::string service = config_string(config, "service");
    if (service.empty()) service = "notify.notify";
    for (char &c : service) {
      if (c == '.') c = '/';
    }
    ParsedHttpUrl u;
    if (!parse_http_url(base + "/api/services/" + service, u)) return {false, "Invalid Home Assistant URL"};
    cJSON *payload = cJSON_CreateObject();
    if (payload == nullptr) return {false, "out of memory"};
    cJSON_AddStringToObject(payload, "title", title.c_str());
    cJSON_AddStringToObject(payload, "message", message.c_str());
    const std::string body = json_text(payload);
    cJSON_Delete(payload);
    return http_result(http_request(
        u, "POST", {{"Content-Type", "application/json"}, {"Authorization", "Bearer " + token}}, body));
  }
  if (type == "notify") return {false, "Notify! delivery is not available on this device"};
  if (!provider_type_valid(type)) return {false, "Unknown provider type: " + type};
  return {false, "Delivery for provider type '" + type + "' is not available on this device"};
}

void log_add_locked(sqlite3 *db, int64_t provider_id, const char *event_type, const std::string &title,
                    const std::string &message, bool success, const std::string &error_message, bool has_printer,
                    int64_t printer_id) {
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO notification_logs (provider_id, event_type, title, message, success, error_message, printer_id, "
      "printer_name, created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, NULL, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
  sqlite3_bind_int64(st, 1, provider_id);
  sqlite3_bind_text(st, 2, event_type, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 3, title.c_str(), static_cast<int>(title.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 4, message.c_str(), static_cast<int>(message.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 5, success ? 1 : 0);
  bind_text_or_null(st, 6, error_message);
  if (has_printer) sqlite3_bind_int64(st, 7, printer_id);
  else sqlite3_bind_null(st, 7);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

void test_message_locked(sqlite3 *db, std::string &title, std::string &body) {
  std::string title_t, body_t;
  if (!load_template_row_locked(db, "test", title_t, body_t)) {
    if (!find_default_template("test", title_t, body_t)) {
      title_t = "Bambuddy Test";
      body_t = "This is a test notification. If you see this, notifications are working!";
    }
  }
  std::map<std::string, std::string> vars;
  vars["app_name"] = "Bambuddy";
  render_template(title_t, body_t, vars, title, body);
}

cJSON *test_result_json(bool success, const std::string &message, int *status) {
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) {
    cJSON_AddBoolToObject(obj, "success", success);
    cJSON_AddStringToObject(obj, "message", message.c_str());
  }
  if (status != nullptr) *status = 200;
  return obj;
}

void mark_provider_status_locked(sqlite3 *db, int64_t id, bool success, const std::string &detail) {
  sqlite3_stmt *st = nullptr;
  const char *sql = success
                        ? "UPDATE notification_providers SET last_success = CURRENT_TIMESTAMP, "
                          "updated_at = CURRENT_TIMESTAMP WHERE id = ?1;"
                        : "UPDATE notification_providers SET last_error = ?2, last_error_at = CURRENT_TIMESTAMP, "
                          "updated_at = CURRENT_TIMESTAMP WHERE id = ?1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
  sqlite3_bind_int64(st, 1, id);
  if (!success) sqlite3_bind_text(st, 2, detail.c_str(), static_cast<int>(detail.size()), SQLITE_TRANSIENT);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

// ---- SQL arg helpers -------------------------------------------------------

struct SqlArg {
  enum Kind { Text, Int, Null } kind = Null;
  std::string text;
  int64_t integer = 0;
  static SqlArg of_text(const std::string &s) { return {Text, s, 0}; }
  static SqlArg of_int(int64_t i) { return {Int, "", i}; }
  static SqlArg of_null() { return {Null, "", 0}; }
};

void bind_args(sqlite3_stmt *st, const std::vector<SqlArg> &args) {
  int idx = 1;
  for (const auto &a : args) {
    if (a.kind == SqlArg::Text) sqlite3_bind_text(st, idx, a.text.c_str(), static_cast<int>(a.text.size()), SQLITE_TRANSIENT);
    else if (a.kind == SqlArg::Int) sqlite3_bind_int64(st, idx, a.integer);
    else sqlite3_bind_null(st, idx);
    idx++;
  }
}

std::string scope_log_sql(const Scope &scope, std::vector<SqlArg> &args) {
  if (scope.unrestricted) return "";
  if (scope.ids.empty()) return "1 = 0";
  std::string marks;
  for (size_t i = 0; i < scope.ids.size(); ++i) {
    if (i > 0) marks += ",";
    marks += "?";
  }
  for (int64_t id : scope.ids) args.push_back(SqlArg::of_int(id));
  for (int64_t id : scope.ids) args.push_back(SqlArg::of_int(id));
  return "(l.printer_id IN (" + marks + ") OR (l.printer_id IS NULL AND p.printer_id IN (" + marks + ")))";
}

}  // namespace
}  // namespace bamauth

// ============================================================================
// Initialization
// ============================================================================

extern "C" {

esp_err_t bam_notifications_init(const char *data_dir) {
  (void)data_dir;
  using namespace bamauth;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    ESP_LOGW("bam_notif", "Notification init skipped: database not ready");
    return ESP_ERR_INVALID_STATE;
  }
  DbLock lock;
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS notification_providers ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL, provider_type VARCHAR(50) NOT NULL, "
      "enabled BOOLEAN DEFAULT 1, config TEXT NOT NULL, attach_photo BOOLEAN DEFAULT 1, photo_skip_events JSON, "
      "on_print_start BOOLEAN DEFAULT 0, on_print_complete BOOLEAN DEFAULT 1, on_print_failed BOOLEAN DEFAULT 1, "
      "on_print_stopped BOOLEAN DEFAULT 1, on_print_progress BOOLEAN DEFAULT 0, "
      "on_print_missing_spool_assignment BOOLEAN DEFAULT 0, on_billing_charge_failed BOOLEAN DEFAULT 1, "
      "on_printer_offline BOOLEAN DEFAULT 0, on_printer_error BOOLEAN DEFAULT 0, "
      "on_ai_failure_detection BOOLEAN DEFAULT 0, on_filament_low BOOLEAN DEFAULT 0, "
      "on_maintenance_due BOOLEAN DEFAULT 0, on_ams_humidity_high BOOLEAN DEFAULT 0, "
      "on_ams_temperature_high BOOLEAN DEFAULT 0, on_ams_drying_complete BOOLEAN DEFAULT 0, "
      "on_ams_drying_suspended BOOLEAN DEFAULT 1, on_ams_ht_humidity_high BOOLEAN DEFAULT 0, "
      "on_ams_ht_temperature_high BOOLEAN DEFAULT 0, on_ha_sensor_alert BOOLEAN DEFAULT 0, "
      "on_location_ha_sensor_alert BOOLEAN DEFAULT 0, on_plate_not_empty BOOLEAN DEFAULT 1, "
      "on_plate_clear_required BOOLEAN DEFAULT 0, on_plate_changer_empty BOOLEAN DEFAULT 1, "
      "on_print_confirm_request BOOLEAN DEFAULT 1, telegram_verdict_mode VARCHAR(16) DEFAULT 'buttons', "
      "on_bed_cooled BOOLEAN DEFAULT 0, on_first_layer_complete BOOLEAN DEFAULT 0, "
      "on_print_pause_upcoming BOOLEAN DEFAULT 0, on_print_paused BOOLEAN DEFAULT 0, "
      "on_app_message BOOLEAN DEFAULT 0, on_stock_reorder_alert BOOLEAN DEFAULT 0, "
      "on_stock_break_alert BOOLEAN DEFAULT 0, on_queue_job_added BOOLEAN DEFAULT 0, "
      "on_queue_job_assigned BOOLEAN DEFAULT 0, on_queue_job_started BOOLEAN DEFAULT 0, "
      "on_queue_job_waiting BOOLEAN DEFAULT 1, on_queue_job_skipped BOOLEAN DEFAULT 1, "
      "on_queue_job_failed BOOLEAN DEFAULT 1, on_queue_completed BOOLEAN DEFAULT 0, "
      "on_filament_out_of_stock BOOLEAN DEFAULT 0, quiet_hours_enabled BOOLEAN DEFAULT 0, "
      "quiet_hours_start VARCHAR(5), quiet_hours_end VARCHAR(5), daily_digest_enabled BOOLEAN DEFAULT 0, "
      "daily_digest_time VARCHAR(5), printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL, "
      "last_success DATETIME, last_error TEXT, last_error_at DATETIME, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE TABLE IF NOT EXISTS notification_logs ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, provider_id INTEGER NOT NULL REFERENCES notification_providers (id) "
      "ON DELETE CASCADE, event_type VARCHAR(50) NOT NULL, title VARCHAR(255) NOT NULL, message TEXT NOT NULL, "
      "success BOOLEAN DEFAULT 1, error_message TEXT, printer_id INTEGER, printer_name VARCHAR(100), "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_notification_logs_provider_id ON notification_logs (provider_id);",
      "CREATE INDEX IF NOT EXISTS ix_notification_logs_created_at ON notification_logs (created_at);",
      "CREATE TABLE IF NOT EXISTS notification_templates ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, event_type VARCHAR(50) NOT NULL UNIQUE, name VARCHAR(100) NOT NULL, "
      "title_template TEXT NOT NULL, body_template TEXT NOT NULL, is_default BOOLEAN DEFAULT 1, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE TABLE IF NOT EXISTS user_email_preferences ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE, "
      "notify_print_start BOOLEAN NOT NULL DEFAULT 1, notify_print_complete BOOLEAN NOT NULL DEFAULT 1, "
      "notify_print_failed BOOLEAN NOT NULL DEFAULT 1, notify_print_stopped BOOLEAN NOT NULL DEFAULT 1, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '27') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 27 THEN '27' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) {
      ESP_LOGE("bam_notif", "Notification schema init failed");
      return ESP_FAIL;
    }
  }
  // Seed default notification templates from the embedded upstream JSON.
  cJSON *root = defaults_root();
  const cJSON *templates = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "templates") : nullptr;
  if (cJSON_IsArray(templates)) {
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, templates) {
      if (!cJSON_IsObject(item)) continue;
      const cJSON *et = cJSON_GetObjectItemCaseSensitive(item, "event_type");
      const cJSON *nm = cJSON_GetObjectItemCaseSensitive(item, "name");
      const cJSON *tt = cJSON_GetObjectItemCaseSensitive(item, "title_template");
      const cJSON *bt = cJSON_GetObjectItemCaseSensitive(item, "body_template");
      if (!cJSON_IsString(et) || !cJSON_IsString(nm) || !cJSON_IsString(tt) || !cJSON_IsString(bt)) continue;
      sqlite3_stmt *st = nullptr;
      const char *sql =
          "INSERT OR IGNORE INTO notification_templates (event_type, name, title_template, body_template, "
          "is_default, created_at, updated_at) VALUES (?1, ?2, ?3, ?4, 1, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) continue;
      sqlite3_bind_text(st, 1, et->valuestring, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, nm->valuestring, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 3, tt->valuestring, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 4, bt->valuestring, -1, SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  s_notifications_initialized = true;
  ESP_LOGI("bam_notif", "Notification tables ready (schema v27)");
  return ESP_OK;
}

// ============================================================================
// Providers
// ============================================================================

cJSON *bam_notifications_providers_list_json(const bam_auth_caller_t *caller, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  const Scope scope = compute_scope(caller);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return error_json(503, kStorageNotReadyDetail, status);
    }
    const std::string sql = "SELECT " + provider_columns() + " FROM notification_providers ORDER BY created_at DESC, id DESC;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(arr);
      return error_json(500, "Failed to load providers", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      Provider p;
      load_provider_row(st, p);
      if (!provider_visible(p, scope)) continue;
      cJSON *item = provider_to_json(p);
      if (item != nullptr) cJSON_AddItemToArray(arr, item);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_notifications_provider_get_json(const bam_auth_caller_t *caller, int64_t provider_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  const Scope scope = compute_scope(caller);
  Provider p;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr || !get_provider_locked(db, provider_id, p)) {
      return error_json(404, "Notification provider not found", status);
    }
  }
  if (!provider_visible(p, scope)) return error_json(404, "Notification provider not found", status);
  if (status != nullptr) *status = 200;
  return provider_to_json(p);
}

cJSON *bam_notifications_provider_create_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  Provider p = default_provider();
  cJSON *config = nullptr;
  bool config_present = false, printer_present = false;
  std::string err;
  int code = apply_provider_fields(body, p, true, &config, &config_present, &printer_present, err);
  if (code != 0) {
    if (config != nullptr) cJSON_Delete(config);
    return error_json(code, err.c_str(), status);
  }
  const Scope scope = compute_scope(caller);
  auto fail_with = [&](int c, const char *detail) {
    if (config != nullptr) cJSON_Delete(config);
    return error_json(c, detail, status);
  };
  if (!scope.unrestricted) {
    if (!p.has_printer) return fail_with(400, "Choose one of your printers for this provider");
    if (std::find(scope.ids.begin(), scope.ids.end(), p.printer_id) == scope.ids.end()) {
      return fail_with(404, "Printer not found");
    }
  }
  if (has_placeholder(config)) {
    return fail_with(400, "Enter the secret values; nothing is stored for this provider yet");
  }
  if (p.type == "notify" && !validate_notify_config(config, err)) return fail_with(422, err.c_str());
  p.config_json = json_text(config);
  cJSON_Delete(config);
  config = nullptr;
  cJSON *out = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return fail_with(503, kStorageNotReadyDetail);
    if (p.has_printer && !printer_exists_locked(db, p.printer_id)) {
      return fail_with(400, ("Unknown printer: " + std::to_string(p.printer_id)).c_str());
    }
    if (!save_provider_locked(db, p, true)) return fail_with(500, "Failed to save provider");
    Provider fresh;
    if (!get_provider_locked(db, p.id, fresh)) return fail_with(500, "Failed to load provider");
    out = provider_to_json(fresh);
  }
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_provider_update_json(const bam_auth_caller_t *caller, int64_t provider_id,
                                              const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return error_json(422, "Invalid request", status);
  const Scope scope = compute_scope(caller);
  Provider existing;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr || !get_provider_locked(db, provider_id, existing)) {
      return error_json(404, "Notification provider not found", status);
    }
  }
  if (!provider_visible(existing, scope)) return error_json(404, "Notification provider not found", status);

  Provider p = existing;
  cJSON *incoming_config = nullptr;
  bool config_present = false, printer_present = false;
  std::string err;
  int code = apply_provider_fields(body, p, false, &incoming_config, &config_present, &printer_present, err);
  if (code != 0) {
    if (incoming_config != nullptr) cJSON_Delete(incoming_config);
    return error_json(code, err.c_str(), status);
  }
  auto fail_with = [&](int c, const char *detail) {
    if (incoming_config != nullptr) cJSON_Delete(incoming_config);
    return error_json(c, detail, status);
  };
  if (printer_present && !scope.unrestricted) {
    if (!p.has_printer) return fail_with(400, "Choose one of your printers for this provider");
    if (std::find(scope.ids.begin(), scope.ids.end(), p.printer_id) == scope.ids.end()) {
      return fail_with(404, "Printer not found");
    }
  }
  const std::string old_type = existing.type;
  const std::string new_type = p.type;
  cJSON *stored_config = parse_json_text(existing.config_json);
  if (!cJSON_IsObject(stored_config)) {
    if (stored_config != nullptr) cJSON_Delete(stored_config);
    stored_config = cJSON_CreateObject();
  }
  if (new_type != old_type && !config_present) {
    cJSON_Delete(stored_config);
    return fail_with(400, "A new provider type needs its own configuration");
  }
  if (config_present) {
    std::string merged;
    code = merge_config(old_type, stored_config, new_type, incoming_config, merged, err);
    if (code != 0) {
      cJSON_Delete(stored_config);
      return fail_with(code, err.c_str());
    }
    p.config_json = merged;
  }
  if (new_type == "notify") {
    cJSON *cfg = config_present ? parse_json_text(p.config_json) : cJSON_Duplicate(stored_config, 1);
    if (!validate_notify_config(cfg, err)) {
      if (cfg != nullptr) cJSON_Delete(cfg);
      cJSON_Delete(stored_config);
      return fail_with(422, err.c_str());
    }
    if (cfg != nullptr) cJSON_Delete(cfg);
  }
  cJSON_Delete(stored_config);
  if (incoming_config != nullptr) cJSON_Delete(incoming_config);

  cJSON *out = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
    if (p.has_printer && !printer_exists_locked(db, p.printer_id)) {
      return error_json(400, ("Unknown printer: " + std::to_string(p.printer_id)).c_str(), status);
    }
    Provider fresh_check;
    if (!get_provider_locked(db, provider_id, fresh_check)) {
      return error_json(404, "Notification provider not found", status);
    }
    if (!save_provider_locked(db, p, false)) return error_json(500, "Failed to save provider", status);
    Provider fresh;
    if (!get_provider_locked(db, provider_id, fresh)) return error_json(500, "Failed to load provider", status);
    out = provider_to_json(fresh);
  }
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_provider_delete_json(const bam_auth_caller_t *caller, int64_t provider_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  const Scope scope = compute_scope(caller);
  std::string name;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    Provider p;
    if (db == nullptr || !get_provider_locked(db, provider_id, p)) {
      return error_json(404, "Notification provider not found", status);
    }
    if (!provider_visible(p, scope)) return error_json(404, "Notification provider not found", status);
    name = p.name;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM notification_logs WHERE provider_id = ?1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, provider_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM notification_providers WHERE id = ?1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, provider_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) {
    cJSON_AddStringToObject(obj, "message", ("Notification provider '" + name + "' deleted").c_str());
  }
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_notifications_provider_test_json(const bam_auth_caller_t *caller, int64_t provider_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  const Scope scope = compute_scope(caller);
  Provider p;
  std::string title, message;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr || !get_provider_locked(db, provider_id, p)) {
      return error_json(404, "Notification provider not found", status);
    }
    if (!provider_visible(p, scope)) return error_json(404, "Notification provider not found", status);
    test_message_locked(db, title, message);
  }
  cJSON *config = parse_json_text(p.config_json);
  if (!cJSON_IsObject(config)) {
    if (config != nullptr) cJSON_Delete(config);
    config = cJSON_CreateObject();
  }
  auto result = deliver_notification(p.type, config, title, message);
  cJSON_Delete(config);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    mark_provider_status_locked(db, provider_id, result.first, result.second);
    log_add_locked(db, provider_id, "test", title, message, result.first, result.first ? "" : result.second,
                   p.has_printer, p.printer_id);
  }
  return test_result_json(result.first, result.second, status);
}

cJSON *bam_notifications_test_config_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return error_json(422, "Invalid request", status);
  const cJSON *type_j = cJSON_GetObjectItemCaseSensitive(body, "provider_type");
  const cJSON *config_j = cJSON_GetObjectItemCaseSensitive(body, "config");
  if (!cJSON_IsString(type_j) || type_j->valuestring == nullptr || !provider_type_valid(type_j->valuestring) ||
      !cJSON_IsObject(config_j)) {
    return error_json(422, "Invalid request", status);
  }
  const cJSON *attach_j = cJSON_GetObjectItemCaseSensitive(body, "attach_photo");
  if (attach_j != nullptr && !cJSON_IsNull(attach_j) && !cJSON_IsBool(attach_j)) {
    return error_json(422, "Invalid request", status);
  }
  const cJSON *pid_j = cJSON_GetObjectItemCaseSensitive(body, "provider_id");
  bool has_provider = false;
  int64_t provider_id = 0;
  if (pid_j != nullptr && !cJSON_IsNull(pid_j)) {
    if (!cJSON_IsNumber(pid_j) || pid_j->valuedouble != std::floor(pid_j->valuedouble)) {
      return error_json(422, "Invalid request", status);
    }
    has_provider = true;
    provider_id = static_cast<int64_t>(pid_j->valuedouble);
  }
  const std::string provider_type = type_j->valuestring;
  cJSON *config = cJSON_Duplicate(config_j, 1);
  if (config == nullptr) return error_json(500, "out of memory", status);
  auto fail = [&](int c, const char *detail) {
    cJSON_Delete(config);
    return error_json(c, detail, status);
  };
  if (!has_provider) {
    if (has_placeholder(config)) return fail(400, "Enter the secret values; nothing is stored for this provider yet");
  } else {
    if (caller != nullptr && !bam_auth_caller_has_permission(caller, "notifications:update")) {
      return fail(403, "Testing a saved provider requires notifications:update");
    }
    const Scope scope = compute_scope(caller);
    Provider p;
    std::string stored_json;
    bool found = false;
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      if (db != nullptr && get_provider_locked(db, provider_id, p) && provider_visible(p, scope)) {
        found = true;
        stored_json = p.config_json;
      }
    }
    if (!found) return fail(404, "Notification provider not found");
    cJSON *stored = parse_json_text(stored_json);
    if (!cJSON_IsObject(stored)) {
      if (stored != nullptr) cJSON_Delete(stored);
      stored = cJSON_CreateObject();
    }
    std::string merged, err;
    const int code = merge_config(p.type, stored, provider_type, config, merged, err);
    cJSON_Delete(stored);
    if (code != 0) return fail(code, err.c_str());
    cJSON_Delete(config);
    config = parse_json_text(merged);
    if (!cJSON_IsObject(config)) {
      if (config != nullptr) cJSON_Delete(config);
      config = cJSON_CreateObject();
    }
  }
  std::string err;
  if (provider_type == "notify" && !validate_notify_config(config, err)) return fail(422, err.c_str());
  std::string title, message;
  {
    DbLock lock;
    test_message_locked(bam_storage_db(), title, message);
  }
  auto result = deliver_notification(provider_type, config, title, message);
  cJSON_Delete(config);
  return test_result_json(result.first, result.second, status);
}

cJSON *bam_notifications_test_all_json(const bam_auth_caller_t *caller, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  const Scope scope = compute_scope(caller);
  struct Item {
    int64_t id = 0;
    std::string name, type, config, title, message;
    bool has_printer = false;
    int64_t printer_id = 0;
  };
  std::vector<Item> items;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
    std::string title, message;
    test_message_locked(db, title, message);
    const std::string sql = "SELECT " + provider_columns() + " FROM notification_providers WHERE enabled = 1 ORDER BY id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return error_json(500, "Failed to load providers", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      Provider p;
      load_provider_row(st, p);
      if (!provider_visible(p, scope)) continue;
      items.push_back({p.id, p.name, p.type, p.config_json, title, message, p.has_printer, p.printer_id});
    }
    sqlite3_finalize(st);
  }
  cJSON *results = cJSON_CreateArray();
  int success_count = 0;
  for (const auto &item : items) {
    cJSON *config = parse_json_text(item.config);
    if (!cJSON_IsObject(config)) {
      if (config != nullptr) cJSON_Delete(config);
      config = cJSON_CreateObject();
    }
    auto result = deliver_notification(item.type, config, item.title, item.message);
    cJSON_Delete(config);
    if (result.first) success_count++;
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      mark_provider_status_locked(db, item.id, result.first, result.second);
      log_add_locked(db, item.id, "test", item.title, item.message, result.first,
                     result.first ? "" : result.second, item.has_printer, item.printer_id);
    }
    cJSON *entry = cJSON_CreateObject();
    if (entry != nullptr) {
      cJSON_AddNumberToObject(entry, "provider_id", static_cast<double>(item.id));
      cJSON_AddStringToObject(entry, "provider_name", item.name.c_str());
      cJSON_AddStringToObject(entry, "provider_type", item.type.c_str());
      cJSON_AddBoolToObject(entry, "success", result.first);
      cJSON_AddStringToObject(entry, "message", result.second.c_str());
      cJSON_AddItemToArray(results, entry);
    }
  }
  cJSON *out = cJSON_CreateObject();
  if (out == nullptr) {
    cJSON_Delete(results);
    return nullptr;
  }
  cJSON_AddNumberToObject(out, "tested", static_cast<double>(items.size()));
  cJSON_AddNumberToObject(out, "success", success_count);
  cJSON_AddNumberToObject(out, "failed", static_cast<double>(items.size()) - success_count);
  cJSON_AddItemToObject(out, "results", results);
  if (status != nullptr) *status = 200;
  return out;
}

// ============================================================================
// Logs
// ============================================================================

cJSON *bam_notifications_logs_list_json(const bam_auth_caller_t *caller, int limit, int offset, bool has_provider,
                                        int64_t provider_id, const char *event_type, int success_filter, int days,
                                        int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 500 || offset < 0 || days < 1 || days > 90) {
    return error_json(422, "Invalid request", status);
  }
  const Scope scope = compute_scope(caller);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return error_json(503, kStorageNotReadyDetail, status);
    }
    std::vector<SqlArg> args;
    std::vector<std::string> where;
    where.push_back("l.created_at >= datetime('now', ?)");
    args.push_back(SqlArg::of_text("-" + std::to_string(days) + " days"));
    const std::string scoped = scope_log_sql(scope, args);
    if (!scoped.empty()) where.push_back(scoped);
    if (has_provider) {
      where.push_back("l.provider_id = ?");
      args.push_back(SqlArg::of_int(provider_id));
    }
    if (event_type != nullptr && event_type[0] != '\0') {
      where.push_back("l.event_type = ?");
      args.push_back(SqlArg::of_text(event_type));
    }
    if (success_filter >= 0) {
      where.push_back("l.success = ?");
      args.push_back(SqlArg::of_int(success_filter != 0 ? 1 : 0));
    }
    std::string sql =
        "SELECT l.id, l.provider_id, l.event_type, l.title, l.message, l.success, l.error_message, l.printer_id, "
        "l.printer_name, l.created_at, p.name, p.provider_type, p.printer_id, p.id "
        "FROM notification_logs l LEFT JOIN notification_providers p ON p.id = l.provider_id WHERE ";
    for (size_t i = 0; i < where.size(); ++i) {
      if (i > 0) sql += " AND ";
      sql += where[i];
    }
    sql += " ORDER BY l.created_at DESC, l.id DESC LIMIT ? OFFSET ?;";
    args.push_back(SqlArg::of_int(limit));
    args.push_back(SqlArg::of_int(offset));
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(arr);
      return error_json(500, "Failed to load logs", status);
    }
    bind_args(st, args);
    while (sqlite3_step(st) == SQLITE_ROW) {
      bool hidden = false;
      if (!scope.unrestricted) {
        const bool has_pid = col_has(st, 13);
        if (!has_pid) {
          hidden = true;
        } else {
          const bool has_pprinter = col_has(st, 12);
          const int64_t pprinter = has_pprinter ? sqlite3_column_int64(st, 12) : 0;
          hidden = !has_pprinter ||
                   std::find(scope.ids.begin(), scope.ids.end(), pprinter) == scope.ids.end();
        }
      }
      cJSON *o = cJSON_CreateObject();
      if (o == nullptr) continue;
      cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
      cJSON_AddNumberToObject(o, "provider_id", static_cast<double>(sqlite3_column_int64(st, 1)));
      if (hidden) cJSON_AddNullToObject(o, "provider_name");
      else cJSON_AddStringToObject(o, "provider_name", col_str(st, 10).c_str());
      if (hidden) cJSON_AddNullToObject(o, "provider_type");
      else cJSON_AddStringToObject(o, "provider_type", col_str(st, 11).c_str());
      cJSON_AddStringToObject(o, "event_type", col_str(st, 2).c_str());
      cJSON_AddStringToObject(o, "title", col_str(st, 3).c_str());
      cJSON_AddStringToObject(o, "message", col_str(st, 4).c_str());
      cJSON_AddBoolToObject(o, "success", sqlite3_column_int(st, 5) != 0);
      if (hidden || col_str(st, 6).empty()) cJSON_AddNullToObject(o, "error_message");
      else cJSON_AddStringToObject(o, "error_message", col_str(st, 6).c_str());
      if (col_has(st, 7)) cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(sqlite3_column_int64(st, 7)));
      else cJSON_AddNullToObject(o, "printer_id");
      if (col_str(st, 8).empty()) cJSON_AddNullToObject(o, "printer_name");
      else cJSON_AddStringToObject(o, "printer_name", col_str(st, 8).c_str());
      cJSON_AddStringToObject(o, "created_at", to_iso_datetime(col_str(st, 9)).c_str());
      cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_notifications_logs_stats_json(const bam_auth_caller_t *caller, int days, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (days < 1 || days > 90) return error_json(422, "Invalid request", status);
  const Scope scope = compute_scope(caller);
  int total = 0, success_count = 0;
  cJSON *by_event = cJSON_CreateObject();
  cJSON *by_provider = cJSON_CreateObject();
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(by_event);
      cJSON_Delete(by_provider);
      return error_json(503, kStorageNotReadyDetail, status);
    }
    std::vector<SqlArg> args;
    std::vector<std::string> where;
    where.push_back("l.created_at >= datetime('now', ?)");
    args.push_back(SqlArg::of_text("-" + std::to_string(days) + " days"));
    const std::string scoped = scope_log_sql(scope, args);
    if (!scoped.empty()) where.push_back(scoped);
    std::string base = " FROM notification_logs l LEFT JOIN notification_providers p ON p.id = l.provider_id WHERE ";
    for (size_t i = 0; i < where.size(); ++i) {
      if (i > 0) base += " AND ";
      base += where[i];
    }
    sqlite3_stmt *st = nullptr;
    auto run_count = [&](const std::string &extra, bool is_success, int &out) {
      const std::string sql = "SELECT COUNT(*)" + base + extra + ";";
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
      bind_args(st, args);
      if (sqlite3_step(st) == SQLITE_ROW) out = sqlite3_column_int(st, 0);
      sqlite3_finalize(st);
    };
    run_count("", false, total);
    run_count(" AND l.success = 1", true, success_count);
    const std::string event_sql = "SELECT l.event_type, COUNT(*)" + base + " GROUP BY l.event_type;";
    if (sqlite3_prepare_v2(db, event_sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      bind_args(st, args);
      while (sqlite3_step(st) == SQLITE_ROW) {
        cJSON_AddNumberToObject(by_event, col_str(st, 0).c_str(), sqlite3_column_int(st, 1));
      }
      sqlite3_finalize(st);
    }
    const std::string provider_sql =
        "SELECT p.name, p.printer_id, COUNT(*)" + base + " GROUP BY p.id;";
    if (sqlite3_prepare_v2(db, provider_sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      bind_args(st, args);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::string name = col_str(st, 0);
        const bool visible = scope.unrestricted ||
                             (col_has(st, 1) &&
                              std::find(scope.ids.begin(), scope.ids.end(), sqlite3_column_int64(st, 1)) !=
                                  scope.ids.end());
        const std::string key = (visible && !name.empty()) ? name : "Other";
        const cJSON *existing = cJSON_GetObjectItemCaseSensitive(by_provider, key.c_str());
        const int prev = cJSON_IsNumber(existing) ? static_cast<int>(existing->valuedouble) : 0;
        if (existing != nullptr) cJSON_DeleteItemFromObjectCaseSensitive(by_provider, key.c_str());
        cJSON_AddNumberToObject(by_provider, key.c_str(), prev + sqlite3_column_int(st, 2));
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *out = cJSON_CreateObject();
  if (out == nullptr) {
    cJSON_Delete(by_event);
    cJSON_Delete(by_provider);
    return nullptr;
  }
  cJSON_AddNumberToObject(out, "total", total);
  cJSON_AddNumberToObject(out, "success_count", success_count);
  cJSON_AddNumberToObject(out, "failure_count", total - success_count);
  cJSON_AddItemToObject(out, "by_event_type", by_event);
  cJSON_AddItemToObject(out, "by_provider", by_provider);
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_logs_clear_json(const bam_auth_caller_t *caller, int older_than_days, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (older_than_days < 1) return error_json(422, "Invalid request", status);
  const Scope scope = compute_scope(caller);
  int deleted = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
    std::vector<SqlArg> args;
    std::string sql = "DELETE FROM notification_logs WHERE created_at < datetime('now', ?)";
    args.push_back(SqlArg::of_text("-" + std::to_string(older_than_days) + " days"));
    if (!scope.unrestricted) {
      if (scope.ids.empty()) {
        sql += " AND 1 = 0";
      } else {
        std::string marks;
        for (size_t i = 0; i < scope.ids.size(); ++i) {
          if (i > 0) marks += ",";
          marks += "?";
        }
        sql += " AND printer_id IN (" + marks + ")";
        for (int64_t id : scope.ids) args.push_back(SqlArg::of_int(id));
      }
    }
    sql += ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return error_json(500, "Failed to clear logs", status);
    }
    bind_args(st, args);
    if (sqlite3_step(st) == SQLITE_DONE) deleted = sqlite3_changes(db);
    sqlite3_finalize(st);
  }
  cJSON *out = cJSON_CreateObject();
  if (out != nullptr) {
    cJSON_AddNumberToObject(out, "deleted", deleted);
    cJSON_AddStringToObject(out, "message",
                            ("Deleted " + std::to_string(deleted) + " logs older than " +
                             std::to_string(older_than_days) + " days").c_str());
  }
  if (status != nullptr) *status = 200;
  return out;
}

// ============================================================================
// App messages
// ============================================================================

cJSON *bam_notifications_app_channels_json(const bam_auth_caller_t *caller, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  const Scope scope = compute_scope(caller);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return error_json(503, kStorageNotReadyDetail, status);
    }
    const std::string sql = "SELECT " + provider_columns() +
                            " FROM notification_providers WHERE enabled = 1 AND on_app_message = 1 ORDER BY name;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(arr);
      return error_json(500, "Failed to load providers", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      Provider p;
      load_provider_row(st, p);
      if (!provider_visible(p, scope)) continue;
      cJSON *o = cJSON_CreateObject();
      if (o != nullptr) {
        cJSON_AddStringToObject(o, "name", p.name.c_str());
        cJSON_AddStringToObject(o, "provider_type", p.type.c_str());
        cJSON_AddItemToArray(arr, o);
      }
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_notifications_app_message_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return error_json(422, "Invalid request", status);
  const cJSON *title_j = cJSON_GetObjectItemCaseSensitive(body, "title");
  const cJSON *msg_j = cJSON_GetObjectItemCaseSensitive(body, "message");
  if (!cJSON_IsString(title_j) || title_j->valuestring == nullptr || !cJSON_IsString(msg_j) ||
      msg_j->valuestring == nullptr) {
    return error_json(422, "Invalid request", status);
  }
  const std::string title = trim_copy(title_j->valuestring);
  const std::string message = trim_copy(msg_j->valuestring);
  if (title.empty() || message.empty() || title.size() > 120 || message.size() > 2000) {
    return error_json(422, "Invalid request", status);
  }
  const cJSON *url_j = cJSON_GetObjectItemCaseSensitive(body, "url");
  std::string url;
  if (url_j != nullptr && !cJSON_IsNull(url_j)) {
    if (!cJSON_IsString(url_j) || url_j->valuestring == nullptr || std::strlen(url_j->valuestring) > 500) {
      return error_json(422, "Invalid request", status);
    }
    url = trim_copy(url_j->valuestring);
    if (!url.empty()) {
      std::string lower = to_lower_ascii(url);
      if ((lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) ||
          url.find_first_of(" \t\r\n") != std::string::npos) {
        return error_json(422, "Invalid request", status);
      }
    }
  }
  std::string sender_key = "anonymous", sender_name = "app";
  if (caller != nullptr) {
    if (caller->via_api_key && caller->api_key_id > 0) {
      sender_key = "key:" + std::to_string(caller->api_key_id);
      sender_name = "api-key-" + std::to_string(caller->api_key_id);
    } else if (caller->user_id > 0) {
      sender_key = "user:" + std::to_string(caller->user_id);
      sender_name = caller->username[0] != '\0' ? caller->username : "user";
    }
  }
  const int64_t now = now_utc();
  auto &times = s_app_message_times[sender_key];
  times.erase(std::remove_if(times.begin(), times.end(), [&](int64_t t) { return now - t >= 60; }), times.end());
  if (times.size() >= 20) return error_json(429, "Too many messages; try again in a minute", status);
  times.push_back(now);

  const Scope scope = compute_scope(caller);
  struct Channel {
    int64_t id = 0;
    std::string name, type, config, title, message;
    bool has_printer = false;
    int64_t printer_id = 0;
  };
  std::vector<Channel> channels;
  std::string text = "[" + sender_name + "] " + title + "\n" + message + (url.empty() ? "" : "\n" + url);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
    const std::string sql = "SELECT " + provider_columns() +
                            " FROM notification_providers WHERE enabled = 1 AND on_app_message = 1 ORDER BY id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return error_json(500, "Failed to load providers", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      Provider p;
      load_provider_row(st, p);
      if (!provider_visible(p, scope)) continue;
      channels.push_back({p.id, p.name, p.type, p.config_json, title, text, p.has_printer, p.printer_id});
    }
    sqlite3_finalize(st);
  }
  int delivered = 0;
  for (const auto &ch : channels) {
    cJSON *config = parse_json_text(ch.config);
    if (!cJSON_IsObject(config)) {
      if (config != nullptr) cJSON_Delete(config);
      config = cJSON_CreateObject();
    }
    auto result = deliver_notification(ch.type, config, ch.title, ch.message);
    cJSON_Delete(config);
    if (result.first) delivered++;
    {
      DbLock lock;
      log_add_locked(bam_storage_db(), ch.id, "app_message", ch.title, ch.message, result.first,
                     result.first ? "" : result.second, ch.has_printer, ch.printer_id);
    }
  }
  cJSON *out = cJSON_CreateObject();
  if (out != nullptr) cJSON_AddNumberToObject(out, "channels", delivered);
  if (status != nullptr) *status = 200;
  return out;
}

// ============================================================================
// Templates
// ============================================================================

static cJSON *template_row_json(sqlite3_stmt *st) {
  using namespace bamauth;
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
  cJSON_AddStringToObject(o, "event_type", col_str(st, 1).c_str());
  cJSON_AddStringToObject(o, "name", col_str(st, 2).c_str());
  cJSON_AddStringToObject(o, "title_template", col_str(st, 3).c_str());
  cJSON_AddStringToObject(o, "body_template", col_str(st, 4).c_str());
  cJSON_AddBoolToObject(o, "is_default", sqlite3_column_int(st, 5) != 0);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(col_str(st, 6)).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(col_str(st, 7)).c_str());
  return o;
}

static bool get_template_row_locked(sqlite3 *db, int64_t id, cJSON **out, std::string *event_type) {
  using namespace bamauth;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, event_type, name, title_template, body_template, is_default, created_at, updated_at "
      "FROM notification_templates WHERE id = ?1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    found = true;
    if (out != nullptr) *out = template_row_json(st);
    if (event_type != nullptr) *event_type = col_str(st, 1);
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *bam_notifications_templates_list_json(int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    cJSON_Delete(arr);
    return error_json(503, kStorageNotReadyDetail, status);
  }
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, event_type, name, title_template, body_template, is_default, created_at, updated_at "
      "FROM notification_templates ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    cJSON_Delete(arr);
    return error_json(500, "Failed to load templates", status);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    cJSON *item = template_row_json(st);
    if (item != nullptr) cJSON_AddItemToArray(arr, item);
  }
  sqlite3_finalize(st);
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_notifications_template_get_json(int64_t template_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  cJSON *out = nullptr;
  if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
  if (!get_template_row_locked(db, template_id, &out, nullptr)) {
    return error_json(404, "Template not found", status);
  }
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_template_update_json(int64_t template_id, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return error_json(422, "Invalid request", status);
  std::string title_template, body_template;
  bool has_title = false, has_body = false;
  const cJSON *tt = cJSON_GetObjectItemCaseSensitive(body, "title_template");
  const cJSON *bt = cJSON_GetObjectItemCaseSensitive(body, "body_template");
  if (tt != nullptr && !cJSON_IsNull(tt)) {
    if (!cJSON_IsString(tt) || tt->valuestring == nullptr || tt->valuestring[0] == '\0' ||
        std::strlen(tt->valuestring) > 200) {
      return error_json(422, "Invalid request", status);
    }
    title_template = tt->valuestring;
    has_title = true;
  }
  if (bt != nullptr && !cJSON_IsNull(bt)) {
    if (!cJSON_IsString(bt) || bt->valuestring == nullptr || bt->valuestring[0] == '\0' ||
        std::strlen(bt->valuestring) > 2000) {
      return error_json(422, "Invalid request", status);
    }
    body_template = bt->valuestring;
    has_body = true;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
  if (!get_template_row_locked(db, template_id, nullptr, nullptr)) {
    return error_json(404, "Template not found", status);
  }
  if (has_title || has_body) {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE notification_templates SET title_template = CASE WHEN ?1 THEN ?2 ELSE title_template END, "
        "body_template = CASE WHEN ?3 THEN ?4 ELSE body_template END, updated_at = CURRENT_TIMESTAMP WHERE id = ?5;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_json(500, "Failed to update template", status);
    }
    sqlite3_bind_int(st, 1, has_title ? 1 : 0);
    sqlite3_bind_text(st, 2, title_template.c_str(), static_cast<int>(title_template.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 3, has_body ? 1 : 0);
    sqlite3_bind_text(st, 4, body_template.c_str(), static_cast<int>(body_template.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 5, template_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  cJSON *out = nullptr;
  if (!get_template_row_locked(db, template_id, &out, nullptr)) {
    return error_json(404, "Template not found", status);
  }
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_template_reset_json(int64_t template_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
  std::string event_type;
  if (!get_template_row_locked(db, template_id, nullptr, &event_type)) {
    return error_json(404, "Template not found", status);
  }
  std::string title_t, body_t;
  if (!find_default_template(event_type, title_t, body_t)) {
    return error_json(500, "Default template not found", status);
  }
  sqlite3_stmt *st = nullptr;
  const char *sql = "UPDATE notification_templates SET title_template = ?1, body_template = ?2, "
                    "updated_at = CURRENT_TIMESTAMP WHERE id = ?3;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return error_json(500, "Failed to reset template", status);
  }
  sqlite3_bind_text(st, 1, title_t.c_str(), static_cast<int>(title_t.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, body_t.c_str(), static_cast<int>(body_t.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 3, template_id);
  sqlite3_step(st);
  sqlite3_finalize(st);
  cJSON *out = nullptr;
  if (!get_template_row_locked(db, template_id, &out, nullptr)) {
    return error_json(404, "Template not found", status);
  }
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_template_variables_json(int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  cJSON *root = defaults_root();
  if (!cJSON_IsObject(root)) return error_json(500, "Defaults unavailable", status);
  const cJSON *variables = cJSON_GetObjectItemCaseSensitive(root, "event_variables");
  const cJSON *names = cJSON_GetObjectItemCaseSensitive(root, "event_names");
  const cJSON *photo = cJSON_GetObjectItemCaseSensitive(root, "photo_capable_events");
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr || !cJSON_IsObject(variables)) {
    if (arr != nullptr) cJSON_Delete(arr);
    return error_json(500, "Defaults unavailable", status);
  }
  const cJSON *entry = nullptr;
  cJSON_ArrayForEach(entry, variables) {
    if (entry->string == nullptr) continue;
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) continue;
    cJSON_AddStringToObject(o, "event_type", entry->string);
    const cJSON *name_j = cJSON_IsObject(names) ? cJSON_GetObjectItemCaseSensitive(names, entry->string) : nullptr;
    cJSON_AddStringToObject(o, "event_name",
                            cJSON_IsString(name_j) && name_j->valuestring != nullptr ? name_j->valuestring
                                                                                    : entry->string);
    cJSON_AddItemToObject(o, "variables", cJSON_Duplicate(entry, 1));
    bool supports_photo = false;
    if (cJSON_IsArray(photo)) {
      const cJSON *p = nullptr;
      cJSON_ArrayForEach(p, photo) {
        if (cJSON_IsString(p) && p->valuestring != nullptr && std::strcmp(p->valuestring, entry->string) == 0) {
          supports_photo = true;
          break;
        }
      }
    }
    cJSON_AddBoolToObject(o, "supports_photo", supports_photo);
    cJSON_AddItemToArray(arr, o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_notifications_template_preview_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return error_json(422, "Invalid request", status);
  const cJSON *event = cJSON_GetObjectItemCaseSensitive(body, "event_type");
  const cJSON *tt = cJSON_GetObjectItemCaseSensitive(body, "title_template");
  const cJSON *bt = cJSON_GetObjectItemCaseSensitive(body, "body_template");
  if (!cJSON_IsString(event) || !cJSON_IsString(tt) || !cJSON_IsString(bt)) {
    return error_json(422, "Invalid request", status);
  }
  std::map<std::string, std::string> vars;
  cJSON *root = defaults_root();
  const cJSON *samples = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "sample_data") : nullptr;
  const cJSON *sample = cJSON_IsObject(samples) ? cJSON_GetObjectItemCaseSensitive(samples, event->valuestring) : nullptr;
  if (cJSON_IsObject(sample)) {
    const cJSON *v = nullptr;
    cJSON_ArrayForEach(v, sample) {
      if (v->string != nullptr) vars[v->string] = value_text(v);
    }
  }
  std::string title, message;
  render_template(tt->valuestring != nullptr ? tt->valuestring : "", bt->valuestring != nullptr ? bt->valuestring : "",
                  vars, title, message);
  cJSON *out = cJSON_CreateObject();
  if (out != nullptr) {
    cJSON_AddStringToObject(out, "title", title.c_str());
    cJSON_AddStringToObject(out, "body", message.c_str());
  }
  if (status != nullptr) *status = 200;
  return out;
}

// ============================================================================
// User email preferences
// ============================================================================

cJSON *bam_notifications_user_prefs_get_json(const bam_auth_caller_t *caller, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  bool start = true, complete = true, failed = true, stopped = true;
  if (caller != nullptr && caller->auth_enabled) {
    if (caller->user_id <= 0) return error_json(401, "Authentication required", status);
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT notify_print_start, notify_print_complete, notify_print_failed, notify_print_stopped "
        "FROM user_email_preferences WHERE user_id = ?1;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, caller->user_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
        start = sqlite3_column_int(st, 0) != 0;
        complete = sqlite3_column_int(st, 1) != 0;
        failed = sqlite3_column_int(st, 2) != 0;
        stopped = sqlite3_column_int(st, 3) != 0;
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *out = cJSON_CreateObject();
  if (out != nullptr) {
    cJSON_AddBoolToObject(out, "notify_print_start", start);
    cJSON_AddBoolToObject(out, "notify_print_complete", complete);
    cJSON_AddBoolToObject(out, "notify_print_failed", failed);
    cJSON_AddBoolToObject(out, "notify_print_stopped", stopped);
  }
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_notifications_user_prefs_put_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_notifications_initialized) return error_json(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return error_json(422, "Invalid request", status);
  const char *keys[] = {"notify_print_start", "notify_print_complete", "notify_print_failed",
                        "notify_print_stopped"};
  for (const char *key : keys) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(body, key);
    if (!cJSON_IsBool(item)) return error_json(422, "Invalid request", status);
  }
  if (caller == nullptr || !caller->auth_enabled) {
    return error_json(400, "Authentication must be enabled to save user notification preferences", status);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return error_json(503, kStorageNotReadyDetail, status);
  UserRow user;
  if (caller->user_id <= 0 || !load_user_by_id_locked(caller->user_id, user) || !user.is_active) {
    return error_json(401, "Authentication required", status);
  }
  if (!user.has_email || user.email.empty()) {
    return error_json(400, "User must have an email address to receive notifications", status);
  }
  const char *sql =
      "INSERT INTO user_email_preferences (user_id, notify_print_start, notify_print_complete, "
      "notify_print_failed, notify_print_stopped, created_at, updated_at) "
      "VALUES (?1, ?2, ?3, ?4, ?5, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
      "ON CONFLICT(user_id) DO UPDATE SET notify_print_start=excluded.notify_print_start, "
      "notify_print_complete=excluded.notify_print_complete, notify_print_failed=excluded.notify_print_failed, "
      "notify_print_stopped=excluded.notify_print_stopped, updated_at=CURRENT_TIMESTAMP;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return error_json(500, "Failed to save preferences", status);
  }
  sqlite3_bind_int64(st, 1, caller->user_id);
  for (int i = 0; i < 4; ++i) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(body, keys[i]);
    sqlite3_bind_int(st, 2 + i, cJSON_IsTrue(item) ? 1 : 0);
  }
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return error_json(500, "Failed to save preferences", status);
  cJSON *out = cJSON_CreateObject();
  if (out != nullptr) {
    for (const char *key : keys) {
      cJSON_AddBoolToObject(out, key, cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, key)));
    }
  }
  if (status != nullptr) *status = 200;
  return out;
}

}  // extern "C"
