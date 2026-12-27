// Phase 2c finance core (schema v24: cost centers, wallets, ledger).

#include "bam_finance.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "bam_storage.h"

using namespace bamauth;

namespace {

const char *kCenterSelect =
    "SELECT id, code, name, is_active, is_private, owner_user_id, total_budget, monthly_budget, created_at, "
    "updated_at FROM cost_centers";

struct CenterRow {
  int64_t id = 0, owner_user_id = 0;
  bool is_active = true, is_private = false;
  bool has_owner = false, has_total = false, has_monthly = false;
  double total_budget = 0, monthly_budget = 0;
  std::string code, name, created_at, updated_at;
};

bool col_has(sqlite3_stmt *st, int i) { return sqlite3_column_type(st, i) != SQLITE_NULL; }
std::string col_text(sqlite3_stmt *st, int i) {
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                      : std::string();
}

void load_center(sqlite3_stmt *st, CenterRow &c) {
  c = CenterRow{};
  c.id = sqlite3_column_int64(st, 0);
  c.code = col_text(st, 1);
  c.name = col_text(st, 2);
  c.is_active = sqlite3_column_int(st, 3) != 0;
  c.is_private = sqlite3_column_int(st, 4) != 0;
  c.has_owner = col_has(st, 5);
  c.owner_user_id = sqlite3_column_int64(st, 5);
  c.has_total = col_has(st, 6);
  c.total_budget = sqlite3_column_double(st, 6);
  c.has_monthly = col_has(st, 7);
  c.monthly_budget = sqlite3_column_double(st, 7);
  c.created_at = col_text(st, 8);
  c.updated_at = col_text(st, 9);
}

bool fetch_center_locked(sqlite3 *db, int64_t id, CenterRow *out) {
  const std::string sql = std::string(kCenterSelect) + " WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_center(st, *out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *status_error(int code, const char *detail, int *status) {
  if (status != nullptr) *status = code;
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "detail", detail);
  return o;
}

const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
bool json_is_int(const cJSON *it) {
  return it != nullptr && cJSON_IsNumber(it) && std::isfinite(it->valuedouble) &&
         std::floor(it->valuedouble) == it->valuedouble && std::fabs(it->valuedouble) <= 9.0e15;
}

void add_nullable_num(cJSON *o, const char *key, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, key, v); else cJSON_AddNullToObject(o, key);
}

bool setting_get_locked(sqlite3 *db, const char *key, std::string *out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    *out = col_text(st, 0);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

std::string finance_currency_locked(sqlite3 *db) {
  std::string cur;
  if (setting_get_locked(db, "currency", &cur) && !cur.empty()) return cur;
  return "USD";
}

void finance_ensure_defaults_locked(sqlite3 *db, int64_t uid, const std::string &username) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_wallets (user_id, balance) VALUES (?1, 0);", -1, &st,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, uid);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  st = nullptr;
  int64_t pc_id = 0;
  if (sqlite3_prepare_v2(db, "SELECT id FROM cost_centers WHERE is_private = 1 AND owner_user_id = ?1 "
                             "ORDER BY id LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, uid);
    if (sqlite3_step(st) == SQLITE_ROW) pc_id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  if (pc_id <= 0) {
    st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO cost_centers (code, name, is_active, is_private, owner_user_id, created_at, "
                           "updated_at) VALUES (?1, ?2, 1, 1, ?3, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);",
                           -1, &st, nullptr) == SQLITE_OK) {
      const std::string code = random_hex(6);
      sqlite3_bind_text(st, 1, code.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, username.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 3, uid);
      if (sqlite3_step(st) == SQLITE_DONE) pc_id = sqlite3_last_insert_rowid(db);
      sqlite3_finalize(st);
    }
  } else {
    st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE cost_centers SET name = ?1, is_active = 1, updated_at = CURRENT_TIMESTAMP "
                               "WHERE id = ?2;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, username.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 2, pc_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  if (pc_id > 0) {
    st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO cost_center_members (cost_center_id, user_id, can_print) "
                               "VALUES (?1, ?2, 1);", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, pc_id);
      sqlite3_bind_int64(st, 2, uid);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
}

void finance_sync_all_defaults_locked(sqlite3 *db) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, username FROM users ORDER BY id;", -1, &st, nullptr) != SQLITE_OK) return;
  std::vector<std::pair<int64_t, std::string>> users;
  while (sqlite3_step(st) == SQLITE_ROW) {
    users.push_back({sqlite3_column_int64(st, 0), col_text(st, 1)});
  }
  sqlite3_finalize(st);
  for (const auto &u : users) finance_ensure_defaults_locked(db, u.first, u.second);
}

int days_in_month(int year, int month) {
  static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int d = mdays[(month - 1) % 12];
  if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) d = 29;
  return d;
}

std::string budget_window_start_locked(sqlite3 *db) {
  int desired_day = 1;
  std::string raw_day;
  if (setting_get_locked(db, "finance_budget_reset_day", &raw_day)) {
    const int parsed = atoi(raw_day.c_str());
    if (parsed >= 1 && parsed <= 31) desired_day = parsed;
  }
  // Timezone setting: firmware has no tzdata; everything is computed in UTC.
  const time_t now = time(nullptr);
  struct tm tmv = {};
  gmtime_r(&now, &tmv);
  int year = tmv.tm_year + 1900;
  const int month = tmv.tm_mon + 1;
  int cur_reset = std::min(std::max(1, desired_day), days_in_month(year, month));
  int y = year, m = month;
  if (tmv.tm_mday < cur_reset) {
    m = month - 1;
    if (m == 0) {
      m = 12;
      y -= 1;
    }
    cur_reset = std::min(std::max(1, desired_day), days_in_month(y, m));
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d 00:00:00", y, m, cur_reset);
  return buf;
}

struct CenterUsage {
  double total_usage = 0, month_usage = 0, total_balance = 0, reserved = 0;
};

void load_center_usage_locked(sqlite3 *db, int64_t cc_id, CenterUsage *out) {
  *out = CenterUsage{};
  const std::string window = budget_window_start_locked(db);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT COALESCE(SUM(CASE WHEN amount < 0 THEN -amount ELSE 0 END), 0), "
                         "COALESCE(SUM(CASE WHEN amount < 0 AND created_at >= ?1 THEN -amount ELSE 0 END), 0), "
                         "COALESCE(SUM(amount), 0) FROM wallet_transactions "
                         "WHERE is_voided = 0 AND cost_center_id = ?2;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, window.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, cc_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      out->total_usage = sqlite3_column_double(st, 0);
      out->month_usage = sqlite3_column_double(st, 1);
      out->total_balance = sqlite3_column_double(st, 2);
    }
    sqlite3_finalize(st);
  }
  st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(amount), 0) FROM budget_reservations "
                             "WHERE status = 'active' AND cost_center_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cc_id);
    if (sqlite3_step(st) == SQLITE_ROW) out->reserved = sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
  }
  st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT COALESCE(SUM(q.estimated_cost), 0) FROM print_queue q "
                         "WHERE q.status IN ('pending', 'printing') AND q.cost_center_id = ?1 "
                         "AND NOT EXISTS (SELECT 1 FROM budget_reservations br WHERE br.status = 'active' "
                         "AND br.source_type = 'print_queue' AND br.source_id = q.id);",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cc_id);
    if (sqlite3_step(st) == SQLITE_ROW) out->reserved += sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
  }
}

cJSON *center_summary_locked(sqlite3 *db, const CenterRow &c, bool can_print) {
  CenterUsage usage;
  load_center_usage_locked(db, c.id, &usage);
  std::string mode = "none";
  bool has_limit = false;
  double limit = 0, used = 0;
  if (c.has_monthly) {
    mode = "monthly";
    has_limit = true;
    limit = c.monthly_budget;
    used = usage.month_usage;
  } else if (c.has_total) {
    mode = "total";
    has_limit = true;
    limit = c.total_budget;
    used = usage.total_usage;
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(c.id));
  cJSON_AddStringToObject(o, "name", c.name.c_str());
  cJSON_AddBoolToObject(o, "is_private", c.is_private);
  add_nullable_num(o, "owner_user_id", c.has_owner, static_cast<double>(c.owner_user_id));
  cJSON_AddBoolToObject(o, "is_active", c.is_active);
  cJSON_AddNumberToObject(o, "total_balance", usage.total_balance);
  add_nullable_num(o, "total_budget", c.has_total, c.total_budget);
  add_nullable_num(o, "monthly_budget", c.has_monthly, c.monthly_budget);
  cJSON_AddStringToObject(o, "budget_mode", mode.c_str());
  add_nullable_num(o, "budget_limit", has_limit, limit);
  add_nullable_num(o, "budget_used", has_limit, used);
  if (has_limit) {
    const double avail = std::max(0.0, limit - used - usage.reserved);
    cJSON_AddNumberToObject(o, "budget_available", avail);
  } else {
    cJSON_AddNullToObject(o, "budget_available");
  }
  cJSON_AddBoolToObject(o, "can_print", can_print);
  return o;
}

cJSON *balance_json_locked(sqlite3 *db, int64_t user_id) {
  const std::string currency = finance_currency_locked(db);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "user_id", static_cast<double>(user_id));
  sqlite3_stmt *st = nullptr;
  bool found = false;
  double balance = 0;
  std::string updated_raw;
  bool has_updated = false;
  if (sqlite3_prepare_v2(db, "SELECT balance, updated_at FROM user_wallets WHERE user_id = ?1 LIMIT 1;", -1, &st,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, user_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      found = true;
      balance = sqlite3_column_double(st, 0);
      has_updated = col_has(st, 1);
      updated_raw = col_text(st, 1);
    }
    sqlite3_finalize(st);
  }
  if (!found) {
    st = nullptr;
    double sum = 0;
    if (sqlite3_prepare_v2(db,
                           "SELECT COALESCE(SUM(t.amount), 0) FROM wallet_transactions t "
                           "LEFT JOIN cost_centers c ON c.id = t.cost_center_id "
                           "WHERE t.user_id = ?1 AND t.is_voided = 0 AND (t.cost_center_id IS NULL OR "
                           "(c.is_private = 1 AND c.owner_user_id = ?1));", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      if (sqlite3_step(st) == SQLITE_ROW) sum = sqlite3_column_double(st, 0);
      sqlite3_finalize(st);
    }
    balance = std::round(sum * 100.0) / 100.0;
  }
  cJSON_AddNumberToObject(o, "balance", balance);
  cJSON_AddStringToObject(o, "currency", currency.c_str());
  if (found && has_updated && !updated_raw.empty()) {
    cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(updated_raw).c_str());
  } else {
    cJSON_AddNullToObject(o, "updated_at");
  }
  return o;
}

cJSON *member_json_locked(sqlite3 *db, int64_t member_id) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, cost_center_id, user_id, can_print, created_at "
                             "FROM cost_center_members WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
    return nullptr;
  }
  sqlite3_bind_int64(st, 1, member_id);
  cJSON *o = nullptr;
  if (sqlite3_step(st) == SQLITE_ROW) {
    o = cJSON_CreateObject();
    if (o != nullptr) {
      cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
      cJSON_AddNumberToObject(o, "cost_center_id", static_cast<double>(sqlite3_column_int64(st, 1)));
      cJSON_AddNumberToObject(o, "user_id", static_cast<double>(sqlite3_column_int64(st, 2)));
      cJSON_AddBoolToObject(o, "can_print", sqlite3_column_int(st, 3) != 0);
      cJSON_AddStringToObject(o, "created_at", to_iso_datetime(col_text(st, 4)).c_str());
    }
  }
  sqlite3_finalize(st);
  return o;
}

bool parse_opt_money(const cJSON *body, const char *key, bool *has, double *out, bool *ok) {
  *has = false;
  *out = 0;
  const cJSON *it = field(body, key);
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!cJSON_IsNumber(it)) {
    *ok = false;
    return false;
  }
  const double v = it->valuedouble;
  if (v < 0) {
    *ok = false;
    return false;
  }
  *has = true;
  *out = v;
  return true;
}

}  // namespace

esp_err_t bam_finance_init(const char *data_dir) {
  (void)data_dir;
  if (bam_storage_db() == nullptr) return ESP_ERR_INVALID_STATE;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS cost_centers ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, code VARCHAR(32) NOT NULL UNIQUE, name VARCHAR(150) NOT NULL, "
      "is_active BOOLEAN NOT NULL DEFAULT 1, is_private BOOLEAN NOT NULL DEFAULT 0, "
      "owner_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL, total_budget REAL, monthly_budget REAL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_cost_centers_code ON cost_centers (code);",
      "CREATE INDEX IF NOT EXISTS ix_cost_centers_name ON cost_centers (name);",
      "CREATE TABLE IF NOT EXISTS cost_center_members ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "cost_center_id INTEGER NOT NULL REFERENCES cost_centers (id) ON DELETE CASCADE, "
      "user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE, "
      "can_print BOOLEAN NOT NULL DEFAULT 1, created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "UNIQUE (cost_center_id, user_id));",
      "CREATE INDEX IF NOT EXISTS ix_cost_center_members_cost_center_id ON cost_center_members (cost_center_id);",
      "CREATE INDEX IF NOT EXISTS ix_cost_center_members_user_id ON cost_center_members (user_id);",
      "CREATE TABLE IF NOT EXISTS user_wallets ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE, "
      "balance REAL NOT NULL DEFAULT 0, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_user_wallets_user_id ON user_wallets (user_id);",
      "CREATE TABLE IF NOT EXISTS wallet_transactions ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "cost_center_id INTEGER REFERENCES cost_centers (id) ON DELETE SET NULL, "
      "transaction_type VARCHAR(40) NOT NULL CHECK (transaction_type IN ('print_charge', 'deposit', 'withdraw', "
      "'manual_adjustment')), amount REAL NOT NULL, balance_after REAL, description TEXT, "
      "created_by_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL, print_run_id VARCHAR(100), "
      "print_archive_id INTEGER, print_queue_id INTEGER, is_voided BOOLEAN NOT NULL DEFAULT 0, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_wallet_transactions_user_id ON wallet_transactions (user_id);",
      "CREATE INDEX IF NOT EXISTS ix_wallet_transactions_cost_center_id ON wallet_transactions (cost_center_id);",
      "CREATE INDEX IF NOT EXISTS ix_wallet_transactions_created_at ON wallet_transactions (created_at);",
      "CREATE TABLE IF NOT EXISTS budget_reservations ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "cost_center_id INTEGER NOT NULL REFERENCES cost_centers (id) ON DELETE CASCADE, amount REAL NOT NULL, "
      "status VARCHAR(20) NOT NULL DEFAULT 'active', source_type VARCHAR(50) NOT NULL, source_id INTEGER, "
      "print_archive_id INTEGER, created_at DATETIME DEFAULT CURRENT_TIMESTAMP, released_at DATETIME);",
      "CREATE INDEX IF NOT EXISTS ix_budget_reservations_cost_center_id ON budget_reservations (cost_center_id);",
      "CREATE INDEX IF NOT EXISTS ix_budget_reservations_status ON budget_reservations (status);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '24') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 24 THEN '24' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) return ESP_FAIL;
  }
  finance_sync_all_defaults_locked(db);
  return ESP_OK;
}

cJSON *bam_finance_me_balance_json(int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  UserRow user;
  if (!load_user_by_id_locked(user_id, user)) return status_error(404, "User not found", status);
  finance_ensure_defaults_locked(db, user_id, user.username);
  cJSON *resp = balance_json_locked(db, user_id);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_user_balance_json(int64_t target_user_id, int *status) {
  return bam_finance_me_balance_json(target_user_id, status);
}

cJSON *bam_finance_my_cost_centers_json(int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  UserRow user;
  if (!load_user_by_id_locked(user_id, user)) return status_error(404, "User not found", status);
  finance_ensure_defaults_locked(db, user_id, user.username);
  const std::string sql =
      "SELECT id, code, name, is_active, is_private, owner_user_id, total_budget, monthly_budget, created_at, "
      "updated_at FROM cost_centers c WHERE c.is_active = 1 AND ((c.is_private = 1 AND c.owner_user_id = ?1) OR "
      "EXISTS (SELECT 1 FROM cost_center_members m WHERE m.cost_center_id = c.id AND m.user_id = ?1)) "
      "ORDER BY c.is_private DESC, c.name ASC, c.id ASC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Cost center query failed", status);
  }
  sqlite3_bind_int64(st, 1, user_id);
  std::vector<CenterRow> rows;
  while (sqlite3_step(st) == SQLITE_ROW) {
    CenterRow c;
    load_center(st, c);
    rows.push_back(c);
  }
  sqlite3_finalize(st);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return status_error(500, "out of memory", status);
  for (const auto &c : rows) {
    bool can_print = c.is_private && c.has_owner && c.owner_user_id == user_id;
    if (!can_print) {
      sqlite3_stmt *ms = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT can_print FROM cost_center_members WHERE cost_center_id = ?1 AND "
                                 "user_id = ?2 LIMIT 1;", -1, &ms, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(ms, 1, c.id);
        sqlite3_bind_int64(ms, 2, user_id);
        if (sqlite3_step(ms) == SQLITE_ROW) can_print = sqlite3_column_int(ms, 0) != 0;
        sqlite3_finalize(ms);
      }
    }
    cJSON *o = center_summary_locked(db, c, can_print);
    if (o != nullptr) cJSON_AddItemToArray(arr, o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_finance_cost_centers_list_json(bool include_inactive, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  finance_sync_all_defaults_locked(db);
  std::string sql = std::string(kCenterSelect);
  if (!include_inactive) sql += " WHERE is_active = 1";
  sql += " ORDER BY is_private DESC, name ASC, id ASC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Cost center query failed", status);
  }
  std::vector<CenterRow> rows;
  while (sqlite3_step(st) == SQLITE_ROW) {
    CenterRow c;
    load_center(st, c);
    rows.push_back(c);
  }
  sqlite3_finalize(st);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return status_error(500, "out of memory", status);
  for (const auto &c : rows) {
    cJSON *o = center_summary_locked(db, c, true);
    if (o != nullptr) cJSON_AddItemToArray(arr, o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_finance_cost_center_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  const std::string raw_name = name_j->valuestring;
  if (raw_name.empty() || raw_name.size() > 150) return status_error(422, "Invalid request", status);
  bool has_total = false, has_monthly = false, ok = true;
  double total_budget = 0, monthly_budget = 0;
  parse_opt_money(body, "total_budget", &has_total, &total_budget, &ok);
  parse_opt_money(body, "monthly_budget", &has_monthly, &monthly_budget, &ok);
  if (!ok) return status_error(422, "Invalid request", status);
  bool is_active = true;
  const cJSON *act = field(body, "is_active");
  if (act != nullptr) {
    if (!cJSON_IsBool(act)) return status_error(422, "Invalid request", status);
    is_active = cJSON_IsTrue(act);
  }
  if (has_monthly) has_total = false;
  else if (has_total) has_monthly = false;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO cost_centers (code, name, is_active, is_private, owner_user_id, total_budget, monthly_budget, "
      "created_at, updated_at) VALUES (?1, ?2, ?3, 0, NULL, ?4, ?5, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Cost center creation failed", status);
  }
  const std::string code = random_hex(6);
  const std::string name = trim_copy(raw_name);
  sqlite3_bind_text(st, 1, code.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 3, is_active ? 1 : 0);
  if (has_total) sqlite3_bind_double(st, 4, total_budget); else sqlite3_bind_null(st, 4);
  if (has_monthly) sqlite3_bind_double(st, 5, monthly_budget); else sqlite3_bind_null(st, 5);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Cost center creation failed", status);
  CenterRow fresh;
  if (!fetch_center_locked(db, sqlite3_last_insert_rowid(db), &fresh)) {
    return status_error(500, "Cost center creation failed", status);
  }
  cJSON *resp = center_summary_locked(db, fresh, true);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_cost_center_get_json(int64_t cost_center_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  finance_sync_all_defaults_locked(db);
  CenterRow c;
  if (!fetch_center_locked(db, cost_center_id, &c)) return status_error(404, "Cost center not found", status);
  cJSON *o = center_summary_locked(db, c, true);
  if (o == nullptr) return status_error(500, "out of memory", status);
  cJSON *members = cJSON_CreateArray();
  cJSON_AddItemToObject(o, "members", members);
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT id, cost_center_id, user_id, can_print, created_at FROM cost_center_members "
                    "WHERE cost_center_id = ?1 ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cost_center_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
      cJSON *m = cJSON_CreateObject();
      if (m == nullptr) continue;
      cJSON_AddNumberToObject(m, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
      cJSON_AddNumberToObject(m, "cost_center_id", static_cast<double>(sqlite3_column_int64(st, 1)));
      cJSON_AddNumberToObject(m, "user_id", static_cast<double>(sqlite3_column_int64(st, 2)));
      cJSON_AddBoolToObject(m, "can_print", sqlite3_column_int(st, 3) != 0);
      cJSON_AddStringToObject(m, "created_at", to_iso_datetime(col_text(st, 4)).c_str());
      cJSON_AddItemToArray(members, m);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_finance_cost_center_update_json(int64_t cost_center_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  bool has_name = false, has_active = false;
  std::string name;
  bool is_active = true;
  const cJSON *it = field(body, "name");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    name = it->valuestring;
    if (name.empty() || name.size() > 150) return status_error(422, "Invalid request", status);
    has_name = true;
  }
  it = field(body, "is_active");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
    has_active = true;
    is_active = cJSON_IsTrue(it);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  CenterRow c;
  if (!fetch_center_locked(db, cost_center_id, &c)) return status_error(404, "Cost center not found", status);
  if (c.is_private) {
    return status_error(400, "Private cost centers cannot be deactivated or renamed; set their budget to 0 to "
                             "prevent printing", status);
  }
  const std::string new_name = has_name ? trim_copy(name) : c.name;
  const bool new_active = has_active ? is_active : c.is_active;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE cost_centers SET name = ?1, is_active = ?2, updated_at = CURRENT_TIMESTAMP "
                             "WHERE id = ?3;", -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Cost center update failed", status);
  }
  sqlite3_bind_text(st, 1, new_name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 2, new_active ? 1 : 0);
  sqlite3_bind_int64(st, 3, cost_center_id);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Cost center update failed", status);
  CenterRow fresh;
  if (!fetch_center_locked(db, cost_center_id, &fresh)) return status_error(404, "Cost center not found", status);
  cJSON *resp = center_summary_locked(db, fresh, true);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_cost_center_budgets_json(int64_t cost_center_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  bool has_total = false, has_monthly = false, ok = true;
  double total_budget = 0, monthly_budget = 0;
  parse_opt_money(body, "total_budget", &has_total, &total_budget, &ok);
  parse_opt_money(body, "monthly_budget", &has_monthly, &monthly_budget, &ok);
  if (!ok) return status_error(422, "Invalid request", status);
  if (has_monthly) has_total = false;
  else if (has_total) has_monthly = false;
  else {
    has_total = false;
    has_monthly = false;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  CenterRow c;
  if (!fetch_center_locked(db, cost_center_id, &c)) return status_error(404, "Cost center not found", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE cost_centers SET total_budget = ?1, monthly_budget = ?2, "
                             "updated_at = CURRENT_TIMESTAMP WHERE id = ?3;", -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Cost center update failed", status);
  }
  if (has_total) sqlite3_bind_double(st, 1, total_budget); else sqlite3_bind_null(st, 1);
  if (has_monthly) sqlite3_bind_double(st, 2, monthly_budget); else sqlite3_bind_null(st, 2);
  sqlite3_bind_int64(st, 3, cost_center_id);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Cost center update failed", status);
  CenterRow fresh;
  if (!fetch_center_locked(db, cost_center_id, &fresh)) return status_error(404, "Cost center not found", status);
  cJSON *resp = center_summary_locked(db, fresh, true);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_cost_center_member_upsert_json(int64_t cost_center_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *uid_j = field(body, "user_id");
  if (!json_is_int(uid_j)) return status_error(422, "Invalid request", status);
  const int64_t uid = static_cast<int64_t>(uid_j->valuedouble);
  bool can_print = true;
  const cJSON *cp = field(body, "can_print");
  if (cp != nullptr) {
    if (!cJSON_IsBool(cp)) return status_error(422, "Invalid request", status);
    can_print = cJSON_IsTrue(cp);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  CenterRow center;
  if (!fetch_center_locked(db, cost_center_id, &center)) return status_error(404, "Cost center not found", status);
  if (center.is_private) return status_error(400, "Private cost center memberships cannot be modified", status);
  {
    sqlite3_stmt *us = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id = ?1 LIMIT 1;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, uid);
      exists = sqlite3_step(us) == SQLITE_ROW;
      sqlite3_finalize(us);
    }
    if (!exists) return status_error(404, "User not found", status);
  }
  int64_t member_id = 0;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id FROM cost_center_members WHERE cost_center_id = ?1 AND user_id = ?2 LIMIT 1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cost_center_id);
    sqlite3_bind_int64(st, 2, uid);
    if (sqlite3_step(st) == SQLITE_ROW) member_id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  st = nullptr;
  if (member_id <= 0) {
    if (sqlite3_prepare_v2(db, "INSERT INTO cost_center_members (cost_center_id, user_id, can_print, created_at) "
                               "VALUES (?1, ?2, ?3, CURRENT_TIMESTAMP);", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Membership update failed", status);
    }
    sqlite3_bind_int64(st, 1, cost_center_id);
    sqlite3_bind_int64(st, 2, uid);
    sqlite3_bind_int(st, 3, can_print ? 1 : 0);
    const bool done = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!done) return status_error(500, "Membership update failed", status);
    member_id = sqlite3_last_insert_rowid(db);
  } else {
    if (sqlite3_prepare_v2(db, "UPDATE cost_center_members SET can_print = ?1 WHERE id = ?2;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return status_error(500, "Membership update failed", status);
    }
    sqlite3_bind_int(st, 1, can_print ? 1 : 0);
    sqlite3_bind_int64(st, 2, member_id);
    const bool done = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!done) return status_error(500, "Membership update failed", status);
  }
  cJSON *resp = member_json_locked(db, member_id);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_cost_center_delete_json(int64_t cost_center_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  CenterRow center;
  if (!fetch_center_locked(db, cost_center_id, &center)) return status_error(404, "Cost center not found", status);
  if (center.is_private) return status_error(400, "Private cost centers cannot be deleted", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM wallet_transactions WHERE cost_center_id = ?1 AND is_voided = 0 LIMIT 1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cost_center_id);
    const bool has_tx = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (has_tx) return status_error(400, "Cost center cannot be deleted while transactions reference it", status);
  }
  st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM budget_reservations WHERE cost_center_id = ?1 AND status = 'active' "
                             "LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cost_center_id);
    const bool active_res = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (active_res) {
      return status_error(400, "Cost center cannot be deleted while active budget reservations reference it", status);
    }
  }
  const char *cleanup[] = {
      "UPDATE wallet_transactions SET cost_center_id = NULL WHERE cost_center_id = ?1;",
      "DELETE FROM budget_reservations WHERE cost_center_id = ?1;",
      "DELETE FROM cost_center_members WHERE cost_center_id = ?1;",
      "DELETE FROM cost_centers WHERE id = ?1;",
  };
  for (const char *sql : cleanup) {
    st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Cost center delete failed", status);
    }
    sqlite3_bind_int64(st, 1, cost_center_id);
    const bool done = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!done) return status_error(500, "Cost center delete failed", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "success");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_finance_cost_center_member_remove_json(int64_t cost_center_id, int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  CenterRow center;
  if (!fetch_center_locked(db, cost_center_id, &center)) return status_error(404, "Cost center not found", status);
  if (center.is_private) return status_error(400, "Private cost center memberships cannot be modified", status);
  int64_t member_id = 0;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id FROM cost_center_members WHERE cost_center_id = ?1 AND user_id = ?2 LIMIT 1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cost_center_id);
    sqlite3_bind_int64(st, 2, user_id);
    if (sqlite3_step(st) == SQLITE_ROW) member_id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  if (member_id <= 0) return status_error(404, "Membership not found", status);
  st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM cost_center_members WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Membership delete failed", status);
  }
  sqlite3_bind_int64(st, 1, member_id);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Membership delete failed", status);
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "success");
  if (status != nullptr) *status = 200;
  return o;
}
