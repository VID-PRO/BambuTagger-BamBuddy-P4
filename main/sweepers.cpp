#include "sweepers.h"

#include <ctime>
#include <string>

#include "bam_archives.h"
#include "bam_auth.h"
#include "bam_library.h"
#include "bam_storage.h"
#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sqlite3.h"

namespace {

constexpr const char *kTag = "sweepers";
constexpr int kSweepIntervalSeconds = 15 * 60;
constexpr int kAutoPurgeThrottleSeconds = 24 * 60 * 60;

std::string setting_get(const char *key) {
  std::string out;
  bam_storage_lock();
  sqlite3 *db = bam_storage_db();
  if (db != nullptr) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(st, 0);
        if (text != nullptr) {
          out.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
        }
      }
      sqlite3_finalize(st);
    }
  }
  bam_storage_unlock();
  return out;
}

void setting_set(const char *key, const std::string &value) {
  bam_storage_lock();
  sqlite3 *db = bam_storage_db();
  if (db != nullptr) {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "INSERT INTO settings (key, value, created_at, updated_at) "
        "VALUES (?1, ?2, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  bam_storage_unlock();
}

bool setting_bool(const char *key, bool fallback) {
  std::string v = setting_get(key);
  if (v.empty()) return fallback;
  for (char &c : v) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (v == "true") return true;
  if (v == "false") return false;
  return fallback;
}

int setting_int(const char *key, int fallback, int min_v, int max_v) {
  const std::string raw = setting_get(key);
  if (raw.empty()) return fallback;
  char *end = nullptr;
  const long parsed = std::strtol(raw.c_str(), &end, 10);
  if (end == raw.c_str() || *end != '\0') return fallback;
  if (parsed < min_v) return min_v;
  if (parsed > max_v) return max_v;
  return static_cast<int>(parsed);
}

int64_t parse_utc_time(const std::string &raw) {
  if (raw.size() < 19) return 0;
  int Y = 0, M = 0, D = 0, h = 0, m = 0, s = 0;
  if (std::sscanf(raw.c_str(), "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6 &&
      std::sscanf(raw.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6) {
    return 0;
  }
  if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31 || h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 60) {
    return 0;
  }
  static const int kDaysBeforeMonth[] = {0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  int64_t days = 0;
  for (int y = 1970; y < Y; ++y) {
    const bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    days += leap ? 366 : 365;
  }
  days += kDaysBeforeMonth[M] + (D - 1);
  const bool leap = (Y % 4 == 0 && Y % 100 != 0) || (Y % 400 == 0);
  if (leap && M > 2) days += 1;
  return days * 86400LL + h * 3600LL + m * 60LL + s;
}

std::string iso_utc_now(int64_t epoch) {
  time_t t = static_cast<time_t>(epoch);
  struct tm tmv = {};
  gmtime_r(&t, &tmv);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);
  return std::string(buf);
}

void run_library_auto_purge() {
  if (!setting_bool("library_auto_purge_enabled", false)) return;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  const int64_t last = parse_utc_time(setting_get("library_auto_purge_last_run"));
  if (last > 0 && now - last < kAutoPurgeThrottleSeconds) return;
  const int days = setting_int("library_auto_purge_days", 90, 7, 3650);
  const bool include_never = setting_bool("library_auto_purge_include_never_printed", true);
  cJSON *body = cJSON_CreateObject();
  if (body == nullptr) return;
  cJSON_AddNumberToObject(body, "older_than_days", days);
  cJSON_AddBoolToObject(body, "include_never_printed", include_never);
  int status = 500;
  cJSON *resp = bam_library_purge_execute_json(body, &status);
  cJSON_Delete(body);
  if (resp != nullptr) {
    if (status == 200) {
      const cJSON *moved = cJSON_GetObjectItemCaseSensitive(resp, "moved_to_trash");
      if (cJSON_IsNumber(moved) && moved->valuedouble > 0) {
        ESP_LOGI(kTag, "Library auto-purge moved %d file(s) to trash (threshold=%d days)",
                 static_cast<int>(moved->valuedouble), days);
      }
      setting_set("library_auto_purge_last_run", iso_utc_now(now));
    }
    cJSON_Delete(resp);
  }
}

void run_archive_auto_purge() {
  if (!setting_bool("archive_auto_purge_enabled", false)) return;
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  const int64_t last = parse_utc_time(setting_get("archive_auto_purge_last_run"));
  if (last > 0 && now - last < kAutoPurgeThrottleSeconds) return;
  const int days = setting_int("archive_auto_purge_days", 365, 7, 3650);
  const bool purge_stats = setting_bool("archive_auto_purge_stats", false);
  cJSON *body = cJSON_CreateObject();
  if (body == nullptr) return;
  cJSON_AddNumberToObject(body, "older_than_days", days);
  cJSON_AddBoolToObject(body, "purge_stats", purge_stats);
  int status = 500;
  cJSON *resp = bam_archives_purge_execute_json(body, &status);
  cJSON_Delete(body);
  if (resp != nullptr) {
    if (status == 200) {
      const cJSON *deleted = cJSON_GetObjectItemCaseSensitive(resp, "deleted");
      if (cJSON_IsNumber(deleted) && deleted->valuedouble > 0) {
        ESP_LOGI(kTag, "Archive auto-purge %s %d archive(s) (threshold=%d days)",
                 purge_stats ? "hard-deleted" : "soft-deleted", static_cast<int>(deleted->valuedouble), days);
      }
      setting_set("archive_auto_purge_last_run", iso_utc_now(now));
    }
    cJSON_Delete(resp);
  }
}

void sweeper_task(void *arg) {
  (void)arg;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(kSweepIntervalSeconds * 1000));
    bam_sweepers_run_once();
  }
}

}  // namespace

void bam_sweepers_run_once(void) {
  if (!bam_storage_ready()) return;
  bam_auth_sweep_prune();
  const int retention = setting_int("library_trash_retention_days", 30, 1, 365);
  int status = 500;
  cJSON *trash = bam_library_trash_sweep_retention_json(retention, &status);
  if (trash != nullptr) {
    const cJSON *deleted = cJSON_GetObjectItemCaseSensitive(trash, "deleted");
    if (cJSON_IsNumber(deleted) && deleted->valuedouble > 0) {
      ESP_LOGI(kTag, "Library trash sweeper hard-deleted %d row(s) past %d-day retention",
               static_cast<int>(deleted->valuedouble), retention);
    }
    cJSON_Delete(trash);
  }
  run_library_auto_purge();
  run_archive_auto_purge();
}

void bam_sweepers_start(void) {
  static bool started = false;
  if (started) return;
  started = true;
  xTaskCreate(sweeper_task, "sweepers", 6144, nullptr, 1, nullptr);
}
