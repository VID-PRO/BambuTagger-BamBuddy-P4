// Phase 2c finance core (schema v24: cost centers, wallets, ledger).

#include "bam_finance.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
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


// ---- wallet transactions / ledger helpers -----------------------------------

struct TxRow {
  int64_t id = 0, user_id = 0, cost_center_id = 0, created_by_user_id = 0, print_archive_id = 0, print_queue_id = 0;
  bool has_user = false, has_cc = false, has_balance = false, has_desc = false, has_created_by = false,
       has_print_run = false, has_archive = false, has_queue = false, has_created_at = false;
  double amount = 0, balance_after = 0;
  std::string transaction_type, description, print_run_id, created_at;
};

double round_money(double v) { return std::round(v * 100.0) / 100.0; }

void load_tx_row(sqlite3_stmt *st, TxRow &r) {
  r = TxRow{};
  int i = 0;
  r.id = sqlite3_column_int64(st, i++);
  r.has_user = col_has(st, i); r.user_id = sqlite3_column_int64(st, i++);
  r.has_cc = col_has(st, i); r.cost_center_id = sqlite3_column_int64(st, i++);
  r.transaction_type = col_text(st, i++);
  r.amount = sqlite3_column_double(st, i++);
  r.has_balance = col_has(st, i); r.balance_after = sqlite3_column_double(st, i++);
  r.has_desc = col_has(st, i); r.description = col_text(st, i++);
  r.has_created_by = col_has(st, i); r.created_by_user_id = sqlite3_column_int64(st, i++);
  r.has_print_run = col_has(st, i); r.print_run_id = col_text(st, i++);
  r.has_archive = col_has(st, i); r.print_archive_id = sqlite3_column_int64(st, i++);
  r.has_queue = col_has(st, i); r.print_queue_id = sqlite3_column_int64(st, i++);
  r.has_created_at = col_has(st, i); r.created_at = col_text(st, i++);
}

const char *kTxSelect =
    "SELECT id, user_id, cost_center_id, transaction_type, amount, balance_after, description, "
    "created_by_user_id, print_run_id, print_archive_id, print_queue_id, created_at FROM wallet_transactions";

bool fetch_tx_locked(sqlite3 *db, int64_t id, TxRow *out) {
  const std::string sql = std::string(kTxSelect) + " WHERE id = ?1 AND is_voided = 0 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_tx_row(st, *out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *tx_json(const TxRow &r, bool override_balance = false, double balance_override = 0) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(r.id));
  add_nullable_num(o, "user_id", r.has_user, static_cast<double>(r.user_id));
  add_nullable_num(o, "cost_center_id", r.has_cc, static_cast<double>(r.cost_center_id));
  cJSON_AddStringToObject(o, "transaction_type", r.transaction_type.c_str());
  cJSON_AddNumberToObject(o, "amount", r.amount);
  if (override_balance) cJSON_AddNumberToObject(o, "balance_after", balance_override);
  else add_nullable_num(o, "balance_after", r.has_balance, r.balance_after);
  if (r.has_desc) cJSON_AddStringToObject(o, "description", r.description.c_str());
  else cJSON_AddNullToObject(o, "description");
  add_nullable_num(o, "created_by_user_id", r.has_created_by, static_cast<double>(r.created_by_user_id));
  if (r.has_print_run) cJSON_AddStringToObject(o, "print_run_id", r.print_run_id.c_str());
  else cJSON_AddNullToObject(o, "print_run_id");
  add_nullable_num(o, "print_archive_id", r.has_archive, static_cast<double>(r.print_archive_id));
  add_nullable_num(o, "print_queue_id", r.has_queue, static_cast<double>(r.print_queue_id));
  if (r.has_created_at) cJSON_AddStringToObject(o, "created_at", to_iso_datetime(r.created_at).c_str());
  else cJSON_AddNullToObject(o, "created_at");
  return o;
}

bool finance_parse_iso_datetime(const std::string &raw, std::string *out) {
  const std::string s = trim_copy(raw);
  if (s.size() < 19) return false;
  if (s[4] != '-' || s[7] != '-' || s[13] != ':' || s[16] != ':') return false;
  if (s[10] != 'T' && s[10] != 't' && s[10] != ' ') return false;
  auto digits = [&s](size_t pos, size_t n, int *v) -> bool {
    int x = 0;
    for (size_t i = 0; i < n; i++) {
      const char c = s[pos + i];
      if (c < '0' || c > '9') return false;
      x = x * 10 + (c - '0');
    }
    *v = x;
    return true;
  };
  int y = 0, mo = 0, d = 0, hh = 0, mi = 0, ss = 0;
  if (!digits(0, 4, &y) || !digits(5, 2, &mo) || !digits(8, 2, &d) || !digits(11, 2, &hh) ||
      !digits(14, 2, &mi) || !digits(17, 2, &ss)) {
    return false;
  }
  if (mo < 1 || mo > 12 || d < 1 || d > days_in_month(y, mo) || hh > 23 || mi > 59 || ss > 59) return false;
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, hh, mi, ss);
  *out = buf;
  return true;
}

double personal_balance_locked(sqlite3 *db, int64_t uid) {
  sqlite3_stmt *st = nullptr;
  double sum = 0;
  if (sqlite3_prepare_v2(db,
                         "SELECT COALESCE(SUM(t.amount), 0) FROM wallet_transactions t "
                         "LEFT JOIN cost_centers c ON c.id = t.cost_center_id "
                         "WHERE t.user_id = ?1 AND t.is_voided = 0 AND (t.cost_center_id IS NULL OR "
                         "(c.is_private = 1 AND c.owner_user_id = ?1));", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, uid);
    if (sqlite3_step(st) == SQLITE_ROW) sum = sqlite3_column_double(st, 0);
    sqlite3_finalize(st);
  }
  return round_money(sum);
}

void sync_wallet_locked(sqlite3 *db, int64_t uid) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_wallets (user_id, balance) VALUES (?1, 0);", -1, &st,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, uid);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  const double bal = personal_balance_locked(db, uid);
  st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE user_wallets SET balance = ?1, updated_at = CURRENT_TIMESTAMP "
                             "WHERE user_id = ?2;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_double(st, 1, bal);
    sqlite3_bind_int64(st, 2, uid);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

bool is_personal_cc_locked(sqlite3 *db, int64_t uid, bool has_cc, int64_t cc_id) {
  if (!has_cc) return true;
  sqlite3_stmt *st = nullptr;
  bool personal = false;
  if (sqlite3_prepare_v2(db, "SELECT is_private, owner_user_id FROM cost_centers WHERE id = ?1 LIMIT 1;", -1, &st,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, cc_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
      personal = sqlite3_column_int(st, 0) != 0 && col_has(st, 1) && sqlite3_column_int64(st, 1) == uid;
    }
    sqlite3_finalize(st);
  }
  return personal;
}

int repair_ledger_locked(sqlite3 *db) {
  struct CenterInfo { bool is_private = false; bool has_owner = false; int64_t owner = 0; };
  std::map<int64_t, CenterInfo> centers;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, is_private, owner_user_id FROM cost_centers;", -1, &st, nullptr) ==
      SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      CenterInfo ci;
      ci.is_private = sqlite3_column_int(st, 1) != 0;
      ci.has_owner = col_has(st, 2);
      ci.owner = sqlite3_column_int64(st, 2);
      centers[sqlite3_column_int64(st, 0)] = ci;
    }
    sqlite3_finalize(st);
  }
  std::map<int64_t, double> cc_running, user_personal;
  int updated = 0;
  st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, user_id, cost_center_id, amount, balance_after FROM wallet_transactions "
                             "WHERE is_voided = 0 ORDER BY created_at ASC, id ASC;", -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      const int64_t tx_id = sqlite3_column_int64(st, 0);
      const bool has_uid = col_has(st, 1);
      const int64_t uid = has_uid ? sqlite3_column_int64(st, 1) : 0;
      const bool has_cc = col_has(st, 2);
      const int64_t cid = has_cc ? sqlite3_column_int64(st, 2) : 0;
      const double amount = sqlite3_column_double(st, 3);
      const bool has_stored = col_has(st, 4);
      const double stored = sqlite3_column_double(st, 4);
      bool affects_personal = false;
      if (has_uid) {
        if (!has_cc) affects_personal = true;
        else {
          const auto it = centers.find(cid);
          if (it != centers.end() && it->second.is_private && it->second.has_owner && it->second.owner == uid) {
            affects_personal = true;
          }
        }
      }
      double new_balance = 0;
      if (!has_cc) {
        if (!has_uid) continue;
        new_balance = round_money(user_personal[uid] + amount);
        user_personal[uid] = new_balance;
      } else {
        new_balance = round_money(cc_running[cid] + amount);
        cc_running[cid] = new_balance;
        if (affects_personal && has_uid) {
          user_personal[uid] = round_money(user_personal[uid] + amount);
        }
      }
      if (!has_stored || round_money(stored) != new_balance) {
        sqlite3_stmt *up = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE wallet_transactions SET balance_after = ?1 WHERE id = ?2;", -1, &up,
                               nullptr) == SQLITE_OK) {
          sqlite3_bind_double(up, 1, new_balance);
          sqlite3_bind_int64(up, 2, tx_id);
          sqlite3_step(up);
          sqlite3_finalize(up);
        }
        updated++;
      }
    }
    sqlite3_finalize(st);
  }
  std::vector<std::pair<int64_t, double>> wallets;
  st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT user_id, balance FROM user_wallets;", -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      wallets.push_back({sqlite3_column_int64(st, 0), sqlite3_column_double(st, 1)});
    }
    sqlite3_finalize(st);
  }
  for (const auto &w : wallets) {
    const double desired = round_money(user_personal.count(w.first) != 0 ? user_personal[w.first] : 0.0);
    if (round_money(w.second) != desired) {
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE user_wallets SET balance = ?1, updated_at = CURRENT_TIMESTAMP "
                                 "WHERE user_id = ?2;", -1, &up, nullptr) == SQLITE_OK) {
        sqlite3_bind_double(up, 1, desired);
        sqlite3_bind_int64(up, 2, w.first);
        sqlite3_step(up);
        sqlite3_finalize(up);
      }
      updated++;
    }
  }
  return updated;
}

cJSON *tx_list_page_locked(sqlite3 *db, const std::string &where_sql, const std::vector<double> &binds_num,
                           const std::vector<int64_t> &binds_int, int64_t limit, int64_t offset, int *total_out) {
  (void)binds_num;
  sqlite3_stmt *cnt = nullptr;
  if (total_out != nullptr) {
    *total_out = 0;
    const std::string csql = "SELECT COUNT(*) FROM wallet_transactions WHERE " + where_sql + ";";
    if (sqlite3_prepare_v2(db, csql.c_str(), -1, &cnt, nullptr) == SQLITE_OK) {
      int bi = 1;
      for (int64_t v : binds_int) sqlite3_bind_int64(cnt, bi++, v);
      if (sqlite3_step(cnt) == SQLITE_ROW) *total_out = static_cast<int>(sqlite3_column_int64(cnt, 0));
      sqlite3_finalize(cnt);
    }
  }
  const std::string sql = std::string(kTxSelect) + " WHERE " + where_sql +
                          " ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?;";
  sqlite3_stmt *st = nullptr;
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return arr;
  int bi = 1;
  for (int64_t v : binds_int) sqlite3_bind_int64(st, bi++, v);
  sqlite3_bind_int64(st, bi++, limit);
  sqlite3_bind_int64(st, bi++, offset);
  while (sqlite3_step(st) == SQLITE_ROW) {
    TxRow r;
    load_tx_row(st, r);
    cJSON *o = tx_json(r);
    if (o != nullptr) cJSON_AddItemToArray(arr, o);
  }
  sqlite3_finalize(st);
  return arr;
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

cJSON *bam_finance_my_transactions_json(int64_t user_id, int64_t limit, int64_t offset, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  UserRow user;
  if (!load_user_by_id_locked(user_id, user)) return status_error(404, "User not found", status);
  finance_ensure_defaults_locked(db, user_id, user.username);
  int total = 0;
  cJSON *items = tx_list_page_locked(db, "user_id = ?1 AND is_voided = 0", {}, {user_id}, limit, offset, &total);
  if (items == nullptr) return status_error(500, "out of memory", status);
  std::map<int64_t, double> running_balances;
  double running = 0;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT t.id, t.amount FROM wallet_transactions t "
                         "LEFT JOIN cost_centers c ON c.id = t.cost_center_id "
                         "WHERE t.user_id = ?1 AND t.is_voided = 0 AND (t.cost_center_id IS NULL OR "
                         "(c.is_private = 1 AND c.owner_user_id = ?1)) ORDER BY t.created_at ASC, t.id ASC;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, user_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
      running = round_money(running + sqlite3_column_double(st, 1));
      running_balances[sqlite3_column_int64(st, 0)] = running;
    }
    sqlite3_finalize(st);
  }
  for (int i = 0; i < cJSON_GetArraySize(items); i++) {
    cJSON *item = cJSON_GetArrayItem(items, i);
    const cJSON *idj = cJSON_GetObjectItemCaseSensitive(item, "id");
    if (!cJSON_IsNumber(idj)) continue;
    const int64_t tid = static_cast<int64_t>(idj->valuedouble);
    const auto it = running_balances.find(tid);
    if (it != running_balances.end()) {
      cJSON *old = cJSON_GetObjectItemCaseSensitive(item, "balance_after");
      if (old != nullptr) {
        cJSON_ReplaceItemInObjectCaseSensitive(item, "balance_after",
                                               cJSON_CreateNumber(it->second));
      }
    }
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    cJSON_Delete(items);
    return status_error(500, "out of memory", status);
  }
  cJSON_AddItemToObject(root, "items", items);
  cJSON_AddNumberToObject(root, "total", total);
  cJSON_AddNumberToObject(root, "limit", static_cast<double>(limit));
  cJSON_AddNumberToObject(root, "offset", static_cast<double>(offset));
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_finance_all_transactions_json(int64_t limit, int64_t offset, bool has_user_id, int64_t user_id,
                                         int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  if (has_user_id) {
    sqlite3_stmt *us = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id = ?1 LIMIT 1;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, user_id);
      exists = sqlite3_step(us) == SQLITE_ROW;
      sqlite3_finalize(us);
    }
    if (!exists) return status_error(404, "User not found", status);
  }
  int total = 0;
  cJSON *items = has_user_id
                     ? tx_list_page_locked(db, "user_id = ?1 AND is_voided = 0", {}, {user_id}, limit, offset, &total)
                     : tx_list_page_locked(db, "is_voided = 0", {}, {}, limit, offset, &total);
  if (items == nullptr) return status_error(500, "out of memory", status);
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    cJSON_Delete(items);
    return status_error(500, "out of memory", status);
  }
  cJSON_AddItemToObject(root, "items", items);
  cJSON_AddNumberToObject(root, "total", total);
  cJSON_AddNumberToObject(root, "limit", static_cast<double>(limit));
  cJSON_AddNumberToObject(root, "offset", static_cast<double>(offset));
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_finance_user_transactions_json(int64_t user_id, int64_t limit, int64_t offset, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  {
    sqlite3_stmt *us = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id = ?1 LIMIT 1;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, user_id);
      exists = sqlite3_step(us) == SQLITE_ROW;
      sqlite3_finalize(us);
    }
    if (!exists) return status_error(404, "User not found", status);
  }
  cJSON *arr = tx_list_page_locked(db, "user_id = ?1 AND is_voided = 0", {}, {user_id}, limit, offset, nullptr);
  if (arr == nullptr) return status_error(500, "out of memory", status);
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_finance_delete_transaction_json(int64_t transaction_id, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  TxRow row;
  if (!fetch_tx_locked(db, transaction_id, &row)) return status_error(404, "Transaction not found", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE wallet_transactions SET is_voided = 1 WHERE id = ?1;", -1, &st, nullptr) ==
      SQLITE_OK) {
    sqlite3_bind_int64(st, 1, transaction_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  repair_ledger_locked(db);
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "success");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_finance_update_transaction_json(int64_t transaction_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  bool has_user = false, has_amount = false, has_desc = false, cc_present = false, has_cc = false;
  int64_t user_id = 0, cc_id = 0;
  double amount = 0;
  std::string desc;
  const cJSON *it = field(body, "user_id");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_user = true;
    user_id = static_cast<int64_t>(it->valuedouble);
  }
  it = field(body, "cost_center_id");
  if (it != nullptr) {
    cc_present = true;
    if (!cJSON_IsNull(it)) {
      if (!json_is_int(it)) return status_error(422, "Invalid request", status);
      has_cc = true;
      cc_id = static_cast<int64_t>(it->valuedouble);
    }
  }
  it = field(body, "amount");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsNumber(it)) return status_error(422, "Invalid request", status);
    has_amount = true;
    amount = it->valuedouble;
  }
  it = field(body, "description");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_desc = true;
    desc = it->valuestring;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  TxRow row;
  if (!fetch_tx_locked(db, transaction_id, &row)) return status_error(404, "Transaction not found", status);
  if (has_user) {
    sqlite3_stmt *us = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id = ?1 LIMIT 1;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, user_id);
      exists = sqlite3_step(us) == SQLITE_ROW;
      sqlite3_finalize(us);
    }
    if (!exists) return status_error(404, "User not found", status);
    row.has_user = true;
    row.user_id = user_id;
  }
  if (cc_present) {
    if (has_cc) {
      sqlite3_stmt *cs = nullptr;
      bool exists = false;
      if (sqlite3_prepare_v2(db, "SELECT 1 FROM cost_centers WHERE id = ?1 LIMIT 1;", -1, &cs, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(cs, 1, cc_id);
        exists = sqlite3_step(cs) == SQLITE_ROW;
        sqlite3_finalize(cs);
      }
      if (!exists) return status_error(404, "Cost center not found", status);
      row.has_cc = true;
      row.cost_center_id = cc_id;
    } else {
      row.has_cc = false;
      row.cost_center_id = 0;
    }
  }
  if (has_amount) row.amount = amount;
  if (has_desc) {
    if (desc.size() < 12 || desc.compare(desc.size() - 12, 12, "(Admin edit)") != 0) {
      desc += " (Admin edit)";
    }
    row.has_desc = true;
    row.description = desc;
  }
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE wallet_transactions SET user_id = ?1, cost_center_id = ?2, amount = ?3, "
                             "description = ?4 WHERE id = ?5;", -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Transaction update failed", status);
  }
  if (row.has_user) sqlite3_bind_int64(st, 1, row.user_id); else sqlite3_bind_null(st, 1);
  if (row.has_cc) sqlite3_bind_int64(st, 2, row.cost_center_id); else sqlite3_bind_null(st, 2);
  sqlite3_bind_double(st, 3, row.amount);
  if (row.has_desc) sqlite3_bind_text(st, 4, row.description.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 4);
  sqlite3_bind_int64(st, 5, transaction_id);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Transaction update failed", status);
  repair_ledger_locked(db);
  TxRow fresh;
  if (!fetch_tx_locked(db, transaction_id, &fresh)) return status_error(404, "Transaction not found", status);
  cJSON *resp = tx_json(fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_manual_print_json(const cJSON *body, int64_t actor_user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *uid_j = field(body, "user_id");
  const cJSON *cc_j = field(body, "cost_center_id");
  const cJSON *amt_j = field(body, "amount");
  if (!json_is_int(uid_j) || !json_is_int(cc_j) || !cJSON_IsNumber(amt_j) || amt_j->valuedouble <= 0) {
    return status_error(422, "Invalid request", status);
  }
  bool has_desc = false;
  std::string desc;
  const cJSON *it = field(body, "description");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_desc = true;
    desc = it->valuestring;
  }
  std::string created_at;
  bool has_created = false;
  it = field(body, "created_at");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr ||
        !finance_parse_iso_datetime(it->valuestring, &created_at)) {
      return status_error(422, "Invalid request", status);
    }
    has_created = true;
  }
  if (!has_created) created_at = format_sqlite_datetime_utc(now_utc());
  const int64_t user_id = static_cast<int64_t>(uid_j->valuedouble);
  const int64_t cc_id = static_cast<int64_t>(cc_j->valuedouble);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  finance_sync_all_defaults_locked(db);
  {
    sqlite3_stmt *us = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id = ?1 LIMIT 1;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, user_id);
      exists = sqlite3_step(us) == SQLITE_ROW;
      sqlite3_finalize(us);
    }
    if (!exists) return status_error(404, "User not found", status);
  }
  CenterRow center;
  if (!fetch_center_locked(db, cc_id, &center)) return status_error(404, "Cost center not found", status);
  const double amount = -std::fabs(amt_j->valuedouble);
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount, description, "
      "created_by_user_id, created_at) VALUES (?1, ?2, 'manual_adjustment', ?3, ?4, ?5, ?6);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Transaction creation failed", status);
  }
  sqlite3_bind_int64(st, 1, user_id);
  sqlite3_bind_int64(st, 2, cc_id);
  sqlite3_bind_double(st, 3, amount);
  const std::string final_desc = has_desc ? desc : "Manual print charge";
  sqlite3_bind_text(st, 4, final_desc.c_str(), -1, SQLITE_TRANSIENT);
  if (actor_user_id > 0) sqlite3_bind_int64(st, 5, actor_user_id); else sqlite3_bind_null(st, 5);
  sqlite3_bind_text(st, 6, created_at.c_str(), -1, SQLITE_TRANSIENT);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Transaction creation failed", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  repair_ledger_locked(db);
  TxRow fresh;
  if (!fetch_tx_locked(db, new_id, &fresh)) return status_error(500, "Transaction creation failed", status);
  cJSON *resp = tx_json(fresh);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_finance_adjust_balance_json(int64_t target_user_id, int64_t actor_user_id, bool withdraw,
                                       const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *amt_j = field(body, "amount");
  if (!cJSON_IsNumber(amt_j) || amt_j->valuedouble <= 0) return status_error(422, "Invalid request", status);
  bool has_desc = false;
  std::string desc;
  const cJSON *it = field(body, "description");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    has_desc = true;
    desc = it->valuestring;
  }
  bool has_cc = false;
  int64_t cc_id = 0;
  it = field(body, "cost_center_id");
  if (it != nullptr && !cJSON_IsNull(it)) {
    if (!json_is_int(it)) return status_error(422, "Invalid request", status);
    has_cc = true;
    cc_id = static_cast<int64_t>(it->valuedouble);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  finance_sync_all_defaults_locked(db);
  {
    sqlite3_stmt *us = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE id = ?1 LIMIT 1;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, target_user_id);
      exists = sqlite3_step(us) == SQLITE_ROW;
      sqlite3_finalize(us);
    }
    if (!exists) return status_error(404, "User not found", status);
  }
  if (has_cc) {
    CenterRow center;
    if (!fetch_center_locked(db, cc_id, &center)) return status_error(404, "Cost center not found", status);
  }
  const double tx_amount = withdraw ? -amt_j->valuedouble : amt_j->valuedouble;
  const char *tx_type = withdraw ? "withdraw" : "deposit";
  double wallet_balance = 0;
  {
    sqlite3_stmt *ws = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT balance FROM user_wallets WHERE user_id = ?1 LIMIT 1;", -1, &ws, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(ws, 1, target_user_id);
      if (sqlite3_step(ws) == SQLITE_ROW) wallet_balance = sqlite3_column_double(ws, 0);
      sqlite3_finalize(ws);
    }
  }
  const bool affects_personal = is_personal_cc_locked(db, target_user_id, has_cc, cc_id);
  double balance_after = 0;
  if (!has_cc) {
    const double new_balance = wallet_balance + tx_amount;
    if (tx_amount < 0 && new_balance < 0) return status_error(400, "Insufficient balance for withdrawal", status);
    balance_after = new_balance;
  } else {
    double current_cc = 0;
    sqlite3_stmt *cs = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(SUM(amount), 0) FROM wallet_transactions "
                               "WHERE cost_center_id = ?1 AND is_voided = 0;", -1, &cs, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(cs, 1, cc_id);
      if (sqlite3_step(cs) == SQLITE_ROW) current_cc = sqlite3_column_double(cs, 0);
      sqlite3_finalize(cs);
    }
    const double new_balance = current_cc + tx_amount;
    if (tx_amount < 0 && new_balance < 0) {
      return status_error(400, "Insufficient cost center balance for withdrawal", status);
    }
    balance_after = new_balance;
    if (tx_amount < 0 && affects_personal && wallet_balance + tx_amount < 0) {
      return status_error(400, "Insufficient balance for withdrawal", status);
    }
  }
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount, balance_after, "
      "description, created_by_user_id, created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Transaction creation failed", status);
  }
  sqlite3_bind_int64(st, 1, target_user_id);
  if (has_cc) sqlite3_bind_int64(st, 2, cc_id); else sqlite3_bind_null(st, 2);
  sqlite3_bind_text(st, 3, tx_type, -1, SQLITE_TRANSIENT);
  sqlite3_bind_double(st, 4, tx_amount);
  sqlite3_bind_double(st, 5, balance_after);
  if (has_desc) sqlite3_bind_text(st, 6, desc.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
  if (actor_user_id > 0) sqlite3_bind_int64(st, 7, actor_user_id); else sqlite3_bind_null(st, 7);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return status_error(500, "Transaction creation failed", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  sync_wallet_locked(db, target_user_id);
  TxRow tx;
  if (!fetch_tx_locked(db, new_id, &tx)) return status_error(500, "Transaction creation failed", status);
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return status_error(500, "out of memory", status);
  cJSON_AddItemToObject(root, "transaction", tx_json(tx));
  const std::string currency = finance_currency_locked(db);
  cJSON *bal = cJSON_CreateObject();
  cJSON_AddNumberToObject(bal, "user_id", static_cast<double>(target_user_id));
  if (affects_personal) {
    double wbal = 0;
    std::string wupdated;
    bool has_wupdated = false;
    sqlite3_stmt *ws = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT balance, updated_at FROM user_wallets WHERE user_id = ?1 LIMIT 1;", -1, &ws,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(ws, 1, target_user_id);
      if (sqlite3_step(ws) == SQLITE_ROW) {
        wbal = sqlite3_column_double(ws, 0);
        has_wupdated = col_has(ws, 1);
        wupdated = col_text(ws, 1);
      }
      sqlite3_finalize(ws);
    }
    cJSON_AddNumberToObject(bal, "balance", wbal);
    cJSON_AddStringToObject(bal, "currency", currency.c_str());
    if (has_wupdated && !wupdated.empty()) {
      cJSON_AddStringToObject(bal, "updated_at", to_iso_datetime(wupdated).c_str());
    } else {
      cJSON_AddNullToObject(bal, "updated_at");
    }
  } else {
    cJSON_AddNumberToObject(bal, "balance", balance_after);
    cJSON_AddStringToObject(bal, "currency", currency.c_str());
    cJSON_AddStringToObject(bal, "updated_at", to_iso_datetime(tx.created_at).c_str());
  }
  cJSON_AddItemToObject(root, "balance", bal);
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_finance_rebuild_ledger_json(int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Storage not ready", status);
  finance_sync_all_defaults_locked(db);
  const int rebuilt = repair_ledger_locked(db);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return status_error(500, "out of memory", status);
  cJSON_AddStringToObject(o, "status", "success");
  cJSON_AddNumberToObject(o, "transactions_rebuilt", rebuilt);
  char msg[96];
  std::snprintf(msg, sizeof(msg), "Rebuilt %d wallet ledger values", rebuilt);
  cJSON_AddStringToObject(o, "message", msg);
  if (status != nullptr) *status = 200;
  return o;
}
