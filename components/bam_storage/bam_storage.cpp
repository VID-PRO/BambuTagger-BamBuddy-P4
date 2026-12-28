#include "bam_storage.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_sqlite3.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sqlite3.h"

namespace {

constexpr const char *TAG = "bam_storage";

esp_sqlite3_t *s_db = nullptr;
SemaphoreHandle_t s_mutex = nullptr;
bam_storage_status_t s_status = {};

constexpr const char *SCHEMA_VERSION = "1";

enum class SettingKind { Bool, Float, Int, String, Enum };

struct SettingDef {
  const char *key;
  SettingKind kind;
  const char *default_value;
  const char *const *allowed;
  double min_value;
  double max_value;
  size_t max_len;
};

const char *const kEnergyTrackingModes[] = {"total", "print", nullptr};
const char *const kEnergyPriceSources[] = {"fixed", "homeassistant", nullptr};
const char *const kLdapSecurityModes[] = {"starttls", "ldaps", nullptr};

// Phase-1 subset of upstream AppSettings (backend/app/schemas/settings.py).
// Values are stored as text in the upstream-compatible `settings` table.
const SettingDef kSettingDefs[] = {
    {"auto_archive", SettingKind::Bool, "true", nullptr, 0, 0, 0},
    {"save_thumbnails", SettingKind::Bool, "true", nullptr, 0, 0, 0},
    {"capture_finish_photo", SettingKind::Bool, "true", nullptr, 0, 0, 0},
    {"finish_photo_restore_plate", SettingKind::Bool, "true", nullptr, 0, 0, 0},
    {"delete_timelapse_from_printer", SettingKind::Bool, "false", nullptr, 0, 0, 0},
    {"default_filament_cost", SettingKind::Float, "25.0", nullptr, 0.0, 1000000.0, 0},
    {"currency", SettingKind::String, "USD", nullptr, 0, 0, 8},
    {"energy_cost_per_kwh", SettingKind::Float, "0.15", nullptr, 0.0, 1000000.0, 0},
    {"energy_tracking_mode", SettingKind::Enum, "total", kEnergyTrackingModes, 0, 0, 0},
    {"energy_price_source", SettingKind::Enum, "fixed", kEnergyPriceSources, 0, 0, 0},
    {"pause_warning_minutes", SettingKind::Int, "5", nullptr, 0, 1440, 0},
    {"ams_humidity_good", SettingKind::Int, "40", nullptr, 0, 100, 0},
    {"ams_humidity_fair", SettingKind::Int, "60", nullptr, 0, 100, 0},
    {"language", SettingKind::String, "en", nullptr, 0, 0, 16},
    {"ldap_enabled", SettingKind::Bool, "false", nullptr, 0, 0, 0},
    {"ldap_server_url", SettingKind::String, "", nullptr, 0, 0, 500},
    {"ldap_bind_dn", SettingKind::String, "", nullptr, 0, 0, 255},
    {"ldap_bind_password", SettingKind::String, "", nullptr, 0, 0, 256},
    {"ldap_search_base", SettingKind::String, "", nullptr, 0, 0, 255},
    {"ldap_user_filter", SettingKind::String, "(sAMAccountName={username})", nullptr, 0, 0, 255},
    {"ldap_security", SettingKind::Enum, "starttls", kLdapSecurityModes, 0, 0, 0},
    {"ldap_auto_provision", SettingKind::Bool, "false", nullptr, 0, 0, 0},
    {"ldap_default_group", SettingKind::String, "", nullptr, 0, 0, 100},
    {"ldap_group_mapping", SettingKind::String, "", nullptr, 0, 0, 2000},
    {nullptr, SettingKind::String, nullptr, nullptr, 0, 0, 0},
};

const SettingDef *find_setting_def(const char *key) {
  for (const SettingDef *d = kSettingDefs; d->key != nullptr; d++) {
    if (strcmp(d->key, key) == 0) return d;
  }
  return nullptr;
}

void set_error(char *error, size_t error_len, const char *msg) {
  if (error != nullptr && error_len > 0) snprintf(error, error_len, "%s", msg ? msg : "");
}

bool enum_allowed(const SettingDef &def, const char *value) {
  if (def.allowed == nullptr) return true;
  for (const char *const *p = def.allowed; *p != nullptr; p++) {
    if (strcmp(*p, value) == 0) return true;
  }
  return false;
}

// Validates a stored/string representation and adds it to a JSON object.
bool add_setting_from_text(cJSON *obj, const SettingDef &def, const char *text) {
  if (text == nullptr) return false;
  if (def.kind == SettingKind::Bool) {
    if (strcmp(text, "true") == 0 || strcmp(text, "True") == 0) {
      cJSON_AddBoolToObject(obj, def.key, true);
      return true;
    }
    if (strcmp(text, "false") == 0 || strcmp(text, "False") == 0) {
      cJSON_AddBoolToObject(obj, def.key, false);
      return true;
    }
    return false;
  }
  if (def.kind == SettingKind::Int) {
    char *end = nullptr;
    const long v = strtol(text, &end, 10);
    if (end == text || *end != '\0' || v < def.min_value || v > def.max_value) return false;
    cJSON_AddNumberToObject(obj, def.key, (double) v);
    return true;
  }
  if (def.kind == SettingKind::Float) {
    char *end = nullptr;
    const double v = strtod(text, &end);
    if (end == text || *end != '\0' || !std::isfinite(v) || v < def.min_value || v > def.max_value) {
      return false;
    }
    cJSON_AddNumberToObject(obj, def.key, v);
    return true;
  }
  if (strlen(text) > def.max_len && def.max_len > 0) return false;
  if (def.kind == SettingKind::Enum && !enum_allowed(def, text)) return false;
  cJSON_AddStringToObject(obj, def.key, text);
  return true;
}

// Converts a JSON value from an update patch to the stored text form.
bool validate_setting_value(const SettingDef &def, const cJSON *value, char *out, size_t out_len,
                            char *error, size_t error_len) {
  char msg[160];
  if (value == nullptr || cJSON_IsNull(value)) {
    snprintf(msg, sizeof(msg), "%s: null is not supported by the Phase-1 subset", def.key);
    set_error(error, error_len, msg);
    return false;
  }
  if (def.kind == SettingKind::Bool) {
    if (!cJSON_IsBool(value)) {
      snprintf(msg, sizeof(msg), "%s must be a boolean", def.key);
      set_error(error, error_len, msg);
      return false;
    }
    snprintf(out, out_len, "%s", cJSON_IsTrue(value) ? "true" : "false");
    return true;
  }
  if (def.kind == SettingKind::Int) {
    if (!cJSON_IsNumber(value)) {
      snprintf(msg, sizeof(msg), "%s must be an integer", def.key);
      set_error(error, error_len, msg);
      return false;
    }
    const double v = value->valuedouble;
    if (!std::isfinite(v) || std::floor(v) != v || v < def.min_value || v > def.max_value) {
      snprintf(msg, sizeof(msg), "%s is out of range (%g..%g)", def.key, def.min_value, def.max_value);
      set_error(error, error_len, msg);
      return false;
    }
    snprintf(out, out_len, "%d", (int) v);
    return true;
  }
  if (def.kind == SettingKind::Float) {
    if (!cJSON_IsNumber(value)) {
      snprintf(msg, sizeof(msg), "%s must be a number", def.key);
      set_error(error, error_len, msg);
      return false;
    }
    const double v = value->valuedouble;
    if (!std::isfinite(v) || v < def.min_value || v > def.max_value) {
      snprintf(msg, sizeof(msg), "%s is out of range (%g..%g)", def.key, def.min_value, def.max_value);
      set_error(error, error_len, msg);
      return false;
    }
    snprintf(out, out_len, "%.10g", v);
    return true;
  }
  if (!cJSON_IsString(value) || value->valuestring == nullptr) {
    snprintf(msg, sizeof(msg), "%s must be a string", def.key);
    set_error(error, error_len, msg);
    return false;
  }
  const size_t len = strlen(value->valuestring);
  if (def.max_len > 0 && len > def.max_len) {
    snprintf(msg, sizeof(msg), "%s must not exceed %u characters", def.key, (unsigned) def.max_len);
    set_error(error, error_len, msg);
    return false;
  }
  if (def.kind == SettingKind::Enum && !enum_allowed(def, value->valuestring)) {
    snprintf(msg, sizeof(msg), "%s has an unsupported value", def.key);
    set_error(error, error_len, msg);
    return false;
  }
  snprintf(out, out_len, "%s", value->valuestring);
  return true;
}

sqlite3 *handle() { return s_db != nullptr ? esp_sqlite3_handle(s_db) : nullptr; }

esp_err_t exec_sql(const char *sql) {
  if (s_db == nullptr) return ESP_ERR_INVALID_STATE;
  esp_err_t err = esp_sqlite3_exec(s_db, sql);
  if (err != ESP_OK) ESP_LOGE(TAG, "SQL failed (%s): %s", esp_err_to_name(err), sql);
  return err;
}

bool query_single_int(const char *sql, int fallback, int *out) {
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(handle(), sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  bool ok = false;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    *out = sqlite3_column_int(stmt, 0);
    ok = true;
  } else {
    *out = fallback;
  }
  sqlite3_finalize(stmt);
  return ok;
}

bool query_single_text(const char *sql, char *out, size_t out_len) {
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(handle(), sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
  bool ok = false;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const unsigned char *txt = sqlite3_column_text(stmt, 0);
    if (txt != nullptr) {
      snprintf(out, out_len, "%s", reinterpret_cast<const char *>(txt));
      ok = true;
    }
  }
  sqlite3_finalize(stmt);
  return ok;
}

void refresh_status_locked() {
  if (s_db == nullptr) {
    s_status.ready = false;
    return;
  }
  s_status.ready = true;
  s_status.journal_mode[0] = '\0';
  query_single_text("PRAGMA journal_mode;", s_status.journal_mode, sizeof(s_status.journal_mode));
  s_status.schema_version = 0;
  query_single_int("SELECT CAST(value AS INTEGER) FROM bam_meta WHERE key='schema_version';", 0,
                   &s_status.schema_version);
  s_status.table_count = 0;
  query_single_int("SELECT count(*) FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%';",
                   0, &s_status.table_count);
  struct stat st = {};
  s_status.size_bytes = (stat(s_status.path, &st) == 0) ? (uint64_t) st.st_size : 0;
  s_status.memory_used = sqlite3_memory_used();
}

esp_err_t create_schema() {
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS settings ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "key VARCHAR(100) NOT NULL UNIQUE, "
      "value TEXT NOT NULL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_settings_key ON settings (key);",
      "CREATE TABLE IF NOT EXISTS bam_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);",
      "INSERT OR IGNORE INTO bam_meta (key, value) VALUES ('schema_version', '1');",
  };
  for (const char *sql : stmts) {
    esp_err_t err = exec_sql(sql);
    if (err != ESP_OK) return err;
  }
  return ESP_OK;
}

}  // namespace

extern "C" {

esp_err_t bam_storage_init(const char *db_path) {
  if (s_mutex == nullptr) {
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == nullptr) return ESP_ERR_NO_MEM;
  }
  memset(&s_status, 0, sizeof(s_status));
  if (db_path == nullptr || db_path[0] == '\0') {
    snprintf(s_status.error, sizeof(s_status.error), "no database path");
    return ESP_ERR_INVALID_ARG;
  }
  snprintf(s_status.path, sizeof(s_status.path), "%s", db_path);
  snprintf(s_status.sqlite_version, sizeof(s_status.sqlite_version), "%s", esp_sqlite3_version());

  if (s_db != nullptr) {
    // Already opened (e.g. re-init after an SD remount in a later phase).
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    refresh_status_locked();
    xSemaphoreGive(s_mutex);
    return ESP_OK;
  }

  esp_err_t err = esp_sqlite3_init();
  if (err != ESP_OK) {
    snprintf(s_status.error, sizeof(s_status.error), "esp_sqlite3_init: %s", esp_err_to_name(err));
    ESP_LOGE(TAG, "SQLite init failed: %s", esp_err_to_name(err));
    return err;
  }

  esp_sqlite3_config_t cfg;
  esp_sqlite3_config_init(&cfg);
  cfg.path = s_status.path;
  cfg.read_only = false;
  cfg.create = true;
  cfg.busy_timeout_ms = 5000;
  cfg.cache_size_kib = 1024;  // 1 MiB page cache (PSRAM-preferred allocator)
  cfg.page_size = 4096;
  // SD card on FATFS: use rollback journal + FULL sync; WAL is avoided here.
  cfg.journal_mode = ESP_SQLITE3_JOURNAL_DELETE;
  cfg.synchronous = ESP_SQLITE3_SYNC_FULL;
  cfg.foreign_keys = true;
  cfg.temp_store_memory = true;
  cfg.defensive = true;
  cfg.auto_optimize = false;

  err = esp_sqlite3_open(&cfg, &s_db);
  if (err != ESP_OK || s_db == nullptr) {
    s_db = nullptr;
    snprintf(s_status.error, sizeof(s_status.error), "open %s: %s", cfg.path, esp_err_to_name(err));
    ESP_LOGE(TAG, "SQLite open failed for %s: %s", cfg.path, esp_err_to_name(err));
    return err != ESP_OK ? err : ESP_FAIL;
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  err = create_schema();
  refresh_status_locked();
  if (err != ESP_OK) {
    snprintf(s_status.error, sizeof(s_status.error), "schema: %s", esp_err_to_name(err));
    s_status.ready = false;
  }
  xSemaphoreGive(s_mutex);
  if (err != ESP_OK) return err;
  ESP_LOGI(TAG, "SQLite %s ready at %s (%s journal, schema v%d, %d tables, %llu bytes)",
           s_status.sqlite_version, s_status.path, s_status.journal_mode, s_status.schema_version,
           s_status.table_count, (unsigned long long) s_status.size_bytes);
  return ESP_OK;
}

bool bam_storage_ready() { return s_db != nullptr; }

sqlite3 *bam_storage_db(void) { return s_db != nullptr ? esp_sqlite3_handle(s_db) : nullptr; }

void bam_storage_lock(void) {
  if (s_mutex != nullptr) xSemaphoreTake(s_mutex, portMAX_DELAY);
}

void bam_storage_unlock(void) {
  if (s_mutex != nullptr) xSemaphoreGive(s_mutex);
}

void bam_storage_status(bam_storage_status_t *out) {
  if (out == nullptr) return;
  if (s_mutex != nullptr) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_mutex);
  } else {
    *out = s_status;
  }
}

cJSON *bam_settings_get_json(void) {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  for (const SettingDef *d = kSettingDefs; d->key != nullptr; d++) {
    add_setting_from_text(obj, *d, d->default_value);
  }
  if (s_db == nullptr || s_mutex == nullptr) return obj;

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  sqlite3_stmt *stmt = nullptr;
  if (sqlite3_prepare_v2(handle(), "SELECT key, value FROM settings;", -1, &stmt, nullptr) == SQLITE_OK) {
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *key = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
      const char *val = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
      if (key == nullptr || val == nullptr) continue;
      const SettingDef *def = find_setting_def(key);
      if (def == nullptr) continue;
      // Replace default with stored value only if it parses cleanly.
      cJSON *tmp = cJSON_CreateObject();
      if (tmp != nullptr && add_setting_from_text(tmp, *def, val)) {
        cJSON *item = cJSON_DetachItemFromObjectCaseSensitive(tmp, def->key);
        if (item != nullptr) {
          cJSON_DeleteItemFromObjectCaseSensitive(obj, def->key);
          cJSON_AddItemToObject(obj, def->key, item);
        }
      }
      cJSON_Delete(tmp);
    }
    sqlite3_finalize(stmt);
  }
  xSemaphoreGive(s_mutex);
  // Write-only secret: the stored LDAP bind password is never returned.
  cJSON_DeleteItemFromObjectCaseSensitive(obj, "ldap_bind_password");
  cJSON_AddStringToObject(obj, "ldap_bind_password", "");
  return obj;
}

bool bam_settings_apply_json(const cJSON *patch, char *error, size_t error_len) {
  set_error(error, error_len, "");
  if (s_db == nullptr || s_mutex == nullptr) {
    set_error(error, error_len, "database not ready (microSD missing or database open failed)");
    return false;
  }
  if (!cJSON_IsObject(patch)) {
    set_error(error, error_len, "settings update must be a JSON object");
    return false;
  }

  xSemaphoreTake(s_mutex, portMAX_DELAY);
  if (exec_sql("BEGIN IMMEDIATE;") != ESP_OK) {
    xSemaphoreGive(s_mutex);
    set_error(error, error_len, "database is busy");
    return false;
  }

  bool ok = true;
  cJSON *item = nullptr;
  cJSON_ArrayForEach(item, const_cast<cJSON *>(patch)) {
    const char *key = item->string;
    if (key == nullptr) continue;
    const SettingDef *def = find_setting_def(key);
    if (def == nullptr) continue;  // partial subset: ignore settings not ported yet
    if (strcmp(key, "ldap_bind_password") == 0 && cJSON_IsString(item) && item->valuestring != nullptr &&
        item->valuestring[0] == '\0') {
      continue;  // empty field keeps the stored password
    }

    char stored[2048];
    if (!validate_setting_value(*def, item, stored, sizeof(stored), error, error_len)) {
      ok = false;
      break;
    }
    sqlite3_stmt *stmt = nullptr;
    const char *sql =
        "INSERT INTO settings (key, value, created_at, updated_at) "
        "VALUES (?1, ?2, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP;";
    if (sqlite3_prepare_v2(handle(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
      set_error(error, error_len, "could not prepare settings upsert");
      ok = false;
      break;
    }
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, stored, -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
      set_error(error, error_len, "failed to write setting");
      ok = false;
      break;
    }
  }

  if (ok) {
    if (exec_sql("COMMIT;") != ESP_OK) {
      set_error(error, error_len, "failed to commit settings");
      ok = false;
      exec_sql("ROLLBACK;");
    }
  } else {
    exec_sql("ROLLBACK;");
  }
  if (ok) refresh_status_locked();
  xSemaphoreGive(s_mutex);
  return ok;
}

}  // extern "C"
