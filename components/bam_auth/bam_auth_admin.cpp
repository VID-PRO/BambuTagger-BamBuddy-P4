// Phase-1c admin API: API keys (CRUD + authentication + effective permissions),
// users CRUD + own password change, groups CRUD + membership, and the
// permission gate used by main/http_api.cpp. Mirrors upstream:
//   backend/app/api/routes/{api_keys,users,groups}.py
//   backend/app/core/auth.py (permission dependencies, API-key scope map)
//   backend/app/schemas/{api_key,auth,group}.py

#include "bam_auth.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

#include "bam_auth_internal.h"

extern "C" {
extern const char permissions_json_start[] asm("_binary_permissions_json_start");
extern const char permissions_json_end[] asm("_binary_permissions_json_end");
}

namespace bamauth {

namespace {

constexpr const char *kApiKeyCols =
    "id, name, key_prefix, key_hash, user_id, can_queue, can_control_printer, can_read_status, can_manage_library, "
    "can_manage_inventory, can_manage_maintenance, can_manage_archives, can_manage_projects, can_access_cloud, "
    "can_update_energy_cost, can_send_notifications, printer_ids, enabled, last_used, created_at, expires_at";

struct ApiKeyScope {
  std::string perm;
  std::vector<std::string> flags;
};

std::vector<std::string> s_all_permissions;
std::vector<std::string> s_sorted_permissions;
std::vector<ApiKeyScope> s_api_key_scopes;

// ---- JSON helpers ----------------------------------------------------------

const cJSON *field(const cJSON *obj, const char *name) { return cJSON_GetObjectItemCaseSensitive(obj, name); }

bool is_null_or_missing(const cJSON *item) { return item == nullptr || cJSON_IsNull(item); }

// Reads an optional boolean; missing/null leave *out unchanged. Returns false
// on a wrong type.
bool read_optional_bool(const cJSON *body, const char *key, bool *out) {
  const cJSON *it = field(body, key);
  if (is_null_or_missing(it)) return true;
  if (!cJSON_IsBool(it)) return false;
  *out = cJSON_IsTrue(it);
  return true;
}

// Reads an optional string; missing/null leave *out and *present unchanged.
bool read_optional_string(const cJSON *body, const char *key, std::string *out, bool *present, size_t max_len) {
  const cJSON *it = field(body, key);
  if (is_null_or_missing(it)) return true;
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string value = it->valuestring;
  if (value.size() > max_len) return false;
  *out = value;
  if (present != nullptr) *present = true;
  return true;
}

// Reads an optional list of integers. `present` set when a non-null array was given.
bool read_optional_int_list(const cJSON *body, const char *key, std::vector<int64_t> *out, bool *present) {
  const cJSON *it = field(body, key);
  if (is_null_or_missing(it)) return true;
  if (!cJSON_IsArray(it)) return false;
  std::vector<int64_t> values;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, it) {
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) || std::floor(item->valuedouble) != item->valuedouble) {
      return false;
    }
    values.push_back(static_cast<int64_t>(item->valuedouble));
  }
  *out = values;
  if (present != nullptr) *present = true;
  return true;
}

// Reads an optional list of strings. `present` set when a non-null array was given.
bool read_optional_string_list(const cJSON *body, const char *key, std::vector<std::string> *out, bool *present) {
  const cJSON *it = field(body, key);
  if (is_null_or_missing(it)) return true;
  if (!cJSON_IsArray(it)) return false;
  std::vector<std::string> values;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, it) {
    if (!cJSON_IsString(item) || item->valuestring == nullptr) return false;
    values.push_back(item->valuestring);
  }
  *out = values;
  if (present != nullptr) *present = true;
  return true;
}

bool parse_datetime_input(const std::string &raw, std::string *out_sqlite) {
  // Accepts ISO-8601 / SQLite datetimes ("2026-12-31T23:59:59", optional
  // fractional seconds / "Z" / "+00:00"); stored as UTC "YYYY-MM-DD HH:MM:SS".
  if (raw.size() < 19) return false;
  int64_t epoch = 0;
  if (!parse_sqlite_datetime_utc(raw.c_str(), &epoch)) return false;
  const char tail = raw.size() > 19 ? raw[19] : '\0';
  if (tail != '\0' && tail != '.' && tail != 'Z' && tail != '+' && tail != '-' && tail != ' ') return false;
  *out_sqlite = format_sqlite_datetime_utc(epoch);
  return true;
}

std::string join_strings(const std::vector<std::string> &items, const char *sep) {
  std::string out;
  for (size_t i = 0; i < items.size(); i++) {
    if (i > 0) out += sep;
    out += items[i];
  }
  return out;
}

// ---- permission catalog (embedded upstream permissions.json) --------------

struct EmbeddedJson {
  const char *data = nullptr;
  size_t len = 0;
};

EmbeddedJson embedded_permissions() {
  return {permissions_json_start, static_cast<size_t>(permissions_json_end - permissions_json_start)};
}

std::string json_array_to_string(const cJSON *array) {
  char *text = array != nullptr ? cJSON_PrintUnformatted(array) : nullptr;
  if (text == nullptr) return "[]";
  std::string out = text;
  cJSON_free(text);
  return out;
}

bool validate_permissions_list(const std::vector<std::string> &perms, std::vector<std::string> *invalid_out) {
  std::vector<std::string> invalid;
  for (const auto &p : perms) {
    if (!permission_is_valid(p)) invalid.push_back(p);
  }
  if (invalid_out != nullptr) *invalid_out = invalid;
  return invalid.empty();
}

// ---- API keys --------------------------------------------------------------

void load_api_key_row(sqlite3_stmt *st, ApiKeyRow &k) {
  k = ApiKeyRow{};
  const auto text = [&](int idx) -> std::string {
    const unsigned char *t = sqlite3_column_text(st, idx);
    return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, idx)))
                        : std::string();
  };
  k.id = sqlite3_column_int64(st, 0);
  k.name = text(1);
  k.key_prefix = text(2);
  k.key_hash = text(3);
  k.has_owner = sqlite3_column_type(st, 4) != SQLITE_NULL;
  k.user_id = k.has_owner ? sqlite3_column_int64(st, 4) : 0;
  k.can_queue = sqlite3_column_int(st, 5) != 0;
  k.can_control_printer = sqlite3_column_int(st, 6) != 0;
  k.can_read_status = sqlite3_column_int(st, 7) != 0;
  k.can_manage_library = sqlite3_column_int(st, 8) != 0;
  k.can_manage_inventory = sqlite3_column_int(st, 9) != 0;
  k.can_manage_maintenance = sqlite3_column_int(st, 10) != 0;
  k.can_manage_archives = sqlite3_column_int(st, 11) != 0;
  k.can_manage_projects = sqlite3_column_int(st, 12) != 0;
  k.can_access_cloud = sqlite3_column_int(st, 13) != 0;
  k.can_update_energy_cost = sqlite3_column_int(st, 14) != 0;
  k.can_send_notifications = sqlite3_column_int(st, 15) != 0;
  k.has_printer_ids = sqlite3_column_type(st, 16) != SQLITE_NULL;
  k.printer_ids_json = text(16);
  k.enabled = sqlite3_column_int(st, 17) != 0;
  k.has_last_used = sqlite3_column_type(st, 18) != SQLITE_NULL;
  k.last_used = text(18);
  k.created_at = text(19);
  k.has_expires_at = sqlite3_column_type(st, 20) != SQLITE_NULL;
  k.expires_at = text(20);
}

bool load_api_key_by_id_locked(int64_t id, ApiKeyRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kApiKeyCols + " FROM api_keys WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_api_key_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool api_key_expired_locked(const ApiKeyRow &key) {
  if (!key.has_expires_at) return false;
  int64_t expires = 0;
  if (!parse_sqlite_datetime_utc(key.expires_at.c_str(), &expires)) return false;
  return expires < now_utc();
}

const ApiKeyScope *find_api_key_scope(const std::string &perm) {
  for (const auto &s : s_api_key_scopes) {
    if (s.perm == perm) return &s;
  }
  return nullptr;
}

std::string like_escape(const std::string &in) {
  std::string out;
  out.reserve(in.size() * 2);
  for (char c : in) {
    if (c == '\\' || c == '%' || c == '_') out += '\\';
    out += c;
  }
  return out;
}

void drop_api_keys_tokens_for_owner_locked(int64_t user_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  const char *sql = "DELETE FROM auth_ephemeral_tokens WHERE api_key_id IN (SELECT id FROM api_keys WHERE user_id = ?1);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
  sqlite3_bind_int64(st, 1, user_id);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

bool update_api_key_row_locked(const ApiKeyRow &key) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const char *sql =
      "UPDATE api_keys SET name=?1, can_queue=?2, can_control_printer=?3, can_read_status=?4, "
      "can_manage_library=?5, can_manage_inventory=?6, can_manage_maintenance=?7, can_manage_archives=?8, "
      "can_manage_projects=?9, can_access_cloud=?10, can_update_energy_cost=?11, can_send_notifications=?12, "
      "printer_ids=?13, enabled=?14, expires_at=?15 WHERE id=?16;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, key.name.c_str(), static_cast<int>(key.name.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 2, key.can_queue ? 1 : 0);
  sqlite3_bind_int(st, 3, key.can_control_printer ? 1 : 0);
  sqlite3_bind_int(st, 4, key.can_read_status ? 1 : 0);
  sqlite3_bind_int(st, 5, key.can_manage_library ? 1 : 0);
  sqlite3_bind_int(st, 6, key.can_manage_inventory ? 1 : 0);
  sqlite3_bind_int(st, 7, key.can_manage_maintenance ? 1 : 0);
  sqlite3_bind_int(st, 8, key.can_manage_archives ? 1 : 0);
  sqlite3_bind_int(st, 9, key.can_manage_projects ? 1 : 0);
  sqlite3_bind_int(st, 10, key.can_access_cloud ? 1 : 0);
  sqlite3_bind_int(st, 11, key.can_update_energy_cost ? 1 : 0);
  sqlite3_bind_int(st, 12, key.can_send_notifications ? 1 : 0);
  if (key.has_printer_ids) {
    sqlite3_bind_text(st, 13, key.printer_ids_json.c_str(), static_cast<int>(key.printer_ids_json.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 13);
  }
  sqlite3_bind_int(st, 14, key.enabled ? 1 : 0);
  if (key.has_expires_at) {
    sqlite3_bind_text(st, 15, key.expires_at.c_str(), static_cast<int>(key.expires_at.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 15);
  }
  sqlite3_bind_int64(st, 16, key.id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

void add_flag_fields(cJSON *obj, const ApiKeyRow &k) {
  cJSON_AddBoolToObject(obj, "can_queue", k.can_queue);
  cJSON_AddBoolToObject(obj, "can_control_printer", k.can_control_printer);
  cJSON_AddBoolToObject(obj, "can_read_status", k.can_read_status);
  cJSON_AddBoolToObject(obj, "can_manage_library", k.can_manage_library);
  cJSON_AddBoolToObject(obj, "can_manage_inventory", k.can_manage_inventory);
  cJSON_AddBoolToObject(obj, "can_manage_maintenance", k.can_manage_maintenance);
  cJSON_AddBoolToObject(obj, "can_manage_archives", k.can_manage_archives);
  cJSON_AddBoolToObject(obj, "can_manage_projects", k.can_manage_projects);
  cJSON_AddBoolToObject(obj, "can_access_cloud", k.can_access_cloud);
  cJSON_AddBoolToObject(obj, "can_update_energy_cost", k.can_update_energy_cost);
  cJSON_AddBoolToObject(obj, "can_send_notifications", k.can_send_notifications);
}

// ---- groups (DB row + JSON) ------------------------------------------------

struct GroupRow {
  int64_t id = 0;
  std::string name;
  std::string description;
  bool has_description = false;
  std::vector<std::string> permissions;
  bool permissions_valid_json = true;
  bool is_system = false;
  bool restrict_printers = false;
  bool restrict_filaments = false;
  std::string filament_rule_mode = "block";
  std::string filament_rules_json = "[]";
  std::string created_at;
  std::string updated_at;
  std::vector<int64_t> printer_ids;
  std::vector<std::string> locations;
  int user_count = 0;

  bool is_admin_group() const { return name == "Administrators"; }
};

bool load_group_row_locked(sqlite3_stmt *st, GroupRow &g) {
  g = GroupRow{};
  const auto text = [&](int idx) -> std::string {
    const unsigned char *t = sqlite3_column_text(st, idx);
    return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, idx)))
                        : std::string();
  };
  g.id = sqlite3_column_int64(st, 0);
  g.name = text(1);
  g.has_description = sqlite3_column_type(st, 2) != SQLITE_NULL;
  g.description = text(2);
  if (sqlite3_column_type(st, 3) != SQLITE_NULL) {
    const std::string raw = text(3);
    cJSON *arr = cJSON_ParseWithLength(raw.data(), raw.size());
    if (arr != nullptr) {
      if (cJSON_IsArray(arr)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, arr) {
          if (cJSON_IsString(item) && item->valuestring != nullptr) g.permissions.push_back(item->valuestring);
        }
      } else {
        g.permissions_valid_json = false;
      }
      cJSON_Delete(arr);
    }
  }
  g.is_system = sqlite3_column_int(st, 4) != 0;
  g.restrict_printers = sqlite3_column_int(st, 5) != 0;
  g.restrict_filaments = sqlite3_column_int(st, 6) != 0;
  const std::string mode = text(7);
  g.filament_rule_mode = mode.empty() ? "block" : mode;
  g.filament_rules_json = text(8);
  if (g.filament_rules_json.empty()) g.filament_rules_json = "[]";
  g.created_at = text(9);
  g.updated_at = text(10);

  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return true;
  sqlite3_stmt *ps = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT printer_id FROM group_printers WHERE group_id = ?1 ORDER BY printer_id;", -1, &ps,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(ps, 1, g.id);
    while (sqlite3_step(ps) == SQLITE_ROW) g.printer_ids.push_back(sqlite3_column_int64(ps, 0));
    sqlite3_finalize(ps);
  }
  if (sqlite3_prepare_v2(db, "SELECT location FROM group_locations WHERE group_id = ?1 ORDER BY location;", -1, &ps,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(ps, 1, g.id);
    while (sqlite3_step(ps) == SQLITE_ROW) {
      const unsigned char *t = sqlite3_column_text(ps, 0);
      if (t != nullptr) g.locations.emplace_back(reinterpret_cast<const char *>(t));
    }
    sqlite3_finalize(ps);
  }
  if (sqlite3_prepare_v2(db, "SELECT count(*) FROM user_groups WHERE group_id = ?1;", -1, &ps, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(ps, 1, g.id);
    if (sqlite3_step(ps) == SQLITE_ROW) g.user_count = sqlite3_column_int(ps, 0);
    sqlite3_finalize(ps);
  }
  return true;
}

bool load_group_by_id_locked(int64_t id, GroupRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const char *sql =
      "SELECT id, name, description, permissions, is_system, restrict_printers, restrict_filaments, "
      "filament_rule_mode, filament_rules, created_at, updated_at FROM groups WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    found = load_group_row_locked(st, out);
  }
  sqlite3_finalize(st);
  return found;
}

struct GroupUserBrief {
  int64_t id = 0;
  std::string username;
  bool is_active = false;
};

std::vector<GroupUserBrief> load_group_users_locked(int64_t group_id) {
  std::vector<GroupUserBrief> users;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return users;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT u.id, u.username, u.is_active FROM users u JOIN user_groups ug ON ug.user_id = u.id "
      "WHERE ug.group_id = ?1 ORDER BY u.username;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return users;
  sqlite3_bind_int64(st, 1, group_id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    GroupUserBrief u;
    u.id = sqlite3_column_int64(st, 0);
    const unsigned char *t = sqlite3_column_text(st, 1);
    if (t != nullptr) u.username = reinterpret_cast<const char *>(t);
    u.is_active = sqlite3_column_int(st, 2) != 0;
    users.push_back(u);
  }
  sqlite3_finalize(st);
  return users;
}

cJSON *group_to_json_locked(const GroupRow &g, bool include_users) {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddNumberToObject(obj, "id", static_cast<double>(g.id));
  cJSON_AddStringToObject(obj, "name", g.name.c_str());
  if (g.has_description) {
    cJSON_AddStringToObject(obj, "description", g.description.c_str());
  } else {
    cJSON_AddNullToObject(obj, "description");
  }
  cJSON *perms = cJSON_AddArrayToObject(obj, "permissions");
  for (const auto &p : g.permissions) cJSON_AddItemToArray(perms, cJSON_CreateString(p.c_str()));
  cJSON_AddBoolToObject(obj, "is_system", g.is_system);
  cJSON_AddBoolToObject(obj, "restrict_printers", g.restrict_printers);
  cJSON *pids = cJSON_AddArrayToObject(obj, "printer_ids");
  for (int64_t pid : g.printer_ids) cJSON_AddItemToArray(pids, cJSON_CreateNumber(static_cast<double>(pid)));
  cJSON *locs = cJSON_AddArrayToObject(obj, "locations");
  for (const auto &l : g.locations) cJSON_AddItemToArray(locs, cJSON_CreateString(l.c_str()));
  cJSON_AddBoolToObject(obj, "restrict_filaments", g.restrict_filaments);
  cJSON_AddStringToObject(obj, "filament_rule_mode", g.filament_rule_mode.c_str());
  cJSON *rules = cJSON_ParseWithLength(g.filament_rules_json.data(), g.filament_rules_json.size());
  if (rules != nullptr && cJSON_IsArray(rules)) {
    cJSON_AddItemToObject(obj, "filament_rules", rules);
  } else {
    if (rules != nullptr) cJSON_Delete(rules);
    cJSON_AddArrayToObject(obj, "filament_rules");
  }
  cJSON_AddNumberToObject(obj, "user_count", g.user_count);
  cJSON_AddStringToObject(obj, "created_at", to_iso_datetime(g.created_at).c_str());
  cJSON_AddStringToObject(obj, "updated_at", to_iso_datetime(g.updated_at).c_str());
  if (include_users) {
    cJSON *users = cJSON_AddArrayToObject(obj, "users");
    for (const auto &u : load_group_users_locked(g.id)) {
      cJSON *uo = cJSON_CreateObject();
      cJSON_AddNumberToObject(uo, "id", static_cast<double>(u.id));
      cJSON_AddStringToObject(uo, "username", u.username.c_str());
      cJSON_AddBoolToObject(uo, "is_active", u.is_active);
      cJSON_AddItemToArray(users, uo);
    }
  }
  return obj;
}

// Cleans/validates filament rules (upstream clean_rules: trimmed non-empty
// values, material values upper-cased, valid match kinds, duplicates removed
// by (match, upper(value))).
bool clean_filament_rules(const cJSON *rules_in, std::string *out_json, bool *invalid) {
  *invalid = false;
  *out_json = "[]";
  if (rules_in == nullptr || cJSON_IsNull(rules_in)) return true;
  if (!cJSON_IsArray(rules_in)) {
    *invalid = true;
    return false;
  }
  cJSON *cleaned = cJSON_CreateArray();
  std::set<std::pair<std::string, std::string>> seen;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, rules_in) {
    if (!cJSON_IsObject(item)) {
      *invalid = true;
      break;
    }
    const cJSON *match_j = field(item, "match");
    const cJSON *value_j = field(item, "value");
    if (!cJSON_IsString(match_j) || !cJSON_IsString(value_j) || value_j->valuestring == nullptr) {
      *invalid = true;
      break;
    }
    const std::string match = match_j->valuestring;
    if (match != "material" && match != "filament_id") {
      *invalid = true;
      break;
    }
    std::string value = trim_copy(value_j->valuestring);
    if (match == "material") value = to_upper_ascii(value);
    if (value.empty() || value.size() > 64) {
      *invalid = true;
      break;
    }
    if (!seen.insert({match, to_upper_ascii(value)}).second) continue;
    cJSON *rule = cJSON_CreateObject();
    cJSON_AddStringToObject(rule, "match", match.c_str());
    cJSON_AddStringToObject(rule, "value", value.c_str());
    cJSON_AddItemToArray(cleaned, rule);
  }
  if (*invalid) {
    cJSON_Delete(cleaned);
    return false;
  }
  *out_json = json_array_to_string(cleaned);
  cJSON_Delete(cleaned);
  return true;
}

bool clean_locations(const std::vector<std::string> &locations, std::vector<std::string> *out, bool *too_long) {
  *too_long = false;
  std::set<std::string> cleaned;
  for (const auto &raw : locations) {
    const std::string loc = trim_copy(raw);
    if (loc.empty()) continue;
    if (loc.size() > 100) {
      *too_long = true;
      return false;
    }
    cleaned.insert(loc);
  }
  out->assign(cleaned.begin(), cleaned.end());
  return true;
}

void replace_group_locations_locked(int64_t group_id, const std::vector<std::string> &locations) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM group_locations WHERE group_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, group_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  const char *ins_sql = "INSERT OR IGNORE INTO group_locations (group_id, location) VALUES (?1, ?2);";
  for (const auto &loc : locations) {
    if (sqlite3_prepare_v2(db, ins_sql, -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, group_id);
    sqlite3_bind_text(st, 2, loc.c_str(), static_cast<int>(loc.size()), SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

void replace_group_printers_locked(int64_t group_id, const std::vector<int64_t> &printer_ids) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM group_printers WHERE group_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, group_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  std::set<int64_t> ordered(printer_ids.begin(), printer_ids.end());
  const char *ins_sql = "INSERT OR IGNORE INTO group_printers (group_id, printer_id) VALUES (?1, ?2);";
  for (int64_t pid : ordered) {
    if (sqlite3_prepare_v2(db, ins_sql, -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, group_id);
    sqlite3_bind_int64(st, 2, pid);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

// Expects the storage lock to be held. Unknown ids are reported sorted/unique.
bool printers_exist_locked(const std::vector<int64_t> &printer_ids, std::vector<int64_t> *missing) {
  std::set<int64_t> wanted(printer_ids.begin(), printer_ids.end());
  if (missing != nullptr) missing->clear();
  if (wanted.empty()) return true;
  sqlite3 *db = bam_storage_db();
  std::set<int64_t> found;
  if (db != nullptr) {
    std::string sql = "SELECT id FROM printers WHERE id IN (";
    for (size_t i = 0; i < wanted.size(); i++) sql += (i == 0 ? "?" : ",?");
    sql += ");";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      int idx = 1;
      for (int64_t pid : wanted) sqlite3_bind_int64(st, idx++, pid);
      while (sqlite3_step(st) == SQLITE_ROW) found.insert(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
  }
  for (int64_t pid : wanted) {
    if (found.count(pid) == 0 && missing != nullptr) missing->push_back(pid);
  }
  return found.size() == wanted.size();
}

std::string join_ints(const std::vector<int64_t> &ids, const char *sep) {
  std::string out;
  for (size_t i = 0; i < ids.size(); i++) {
    if (i > 0) out += sep;
    out += std::to_string(ids[i]);
  }
  return out;
}

// ---- user helpers ----------------------------------------------------------

// Is there an active admin (by role or Administrators group) other than `user_id`?
bool other_active_admin_locked(int64_t user_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT 1 FROM users u WHERE u.id != ?1 AND u.is_active = 1 AND (u.role = 'admin' OR EXISTS ("
      "SELECT 1 FROM user_groups ug JOIN groups g ON g.id = ug.group_id WHERE ug.user_id = u.id AND g.name = "
      "'Administrators')) LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, user_id);
  const bool found = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return found;
}

// Upstream delete_user: other admins = role='admin' (any state) OR active
// members of the Administrators group.
bool other_admin_for_delete_locked(int64_t user_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT 1 FROM users u WHERE u.id != ?1 AND (u.role = 'admin' OR (u.is_active = 1 AND EXISTS ("
      "SELECT 1 FROM user_groups ug JOIN groups g ON g.id = ug.group_id WHERE ug.user_id = u.id AND g.name = "
      "'Administrators'))) LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, user_id);
  const bool found = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return found;
}

bool is_group_member_locked(int64_t group_id, int64_t user_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM user_groups WHERE group_id = ?1 AND user_id = ?2 LIMIT 1;", -1, &st,
                         nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, group_id);
  sqlite3_bind_int64(st, 2, user_id);
  const bool member = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return member;
}

bool find_group_id_by_name_locked(const char *name, int64_t *id_out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id FROM groups WHERE name = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    *id_out = sqlite3_column_int64(st, 0);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

// Resolves a list of group ids; false when any id does not exist.
bool resolve_group_ids_locked(const std::vector<int64_t> &ids, std::vector<int64_t> *resolved) {
  resolved->clear();
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  for (int64_t id : ids) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM groups WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
      return false;
    }
    sqlite3_bind_int64(st, 1, id);
    const bool exists = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (!exists) return false;
    if (std::find(resolved->begin(), resolved->end(), id) == resolved->end()) resolved->push_back(id);
  }
  return true;
}

void replace_user_groups_locked(int64_t user_id, const std::vector<int64_t> &group_ids) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM user_groups WHERE user_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, user_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  const char *ins_sql = "INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?1, ?2);";
  for (int64_t gid : group_ids) {
    if (sqlite3_prepare_v2(db, ins_sql, -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, user_id);
    sqlite3_bind_int64(st, 2, gid);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

// Upstream _validate_password_complexity (messages preserved).
const char *password_complexity_error(const std::string &password) {
  if (password.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos) {
    return "Password must contain at least one uppercase letter";
  }
  if (password.find_first_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos) {
    return "Password must contain at least one lowercase letter";
  }
  if (password.find_first_of("0123456789") == std::string::npos) {
    return "Password must contain at least one digit";
  }
  bool has_special = false;
  for (char c : password) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!((uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9'))) {
      has_special = true;
      break;
    }
  }
  if (!has_special) return "Password must contain at least one special character";
  return nullptr;
}

std::string bool_list_to_join(const std::vector<std::string> &flags, const char *quote) {
  std::string out;
  for (size_t i = 0; i < flags.size(); i++) {
    if (i > 0) out += " and ";
    out += quote;
    out += flags[i];
    out += quote;
  }
  return out;
}

}  // namespace

// ---- permission catalog (bamauth namespace, declared in internal header) ---

bool permissions_catalog_init() {
  const EmbeddedJson js = embedded_permissions();
  cJSON *root = cJSON_ParseWithLength(js.data, js.len);
  if (root == nullptr) return false;
  s_all_permissions.clear();
  s_api_key_scopes.clear();
  cJSON *all = cJSON_GetObjectItemCaseSensitive(root, "all_permissions");
  if (cJSON_IsArray(all)) {
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, all) {
      if (cJSON_IsString(item) && item->valuestring != nullptr) s_all_permissions.emplace_back(item->valuestring);
    }
  }
  cJSON *scopes = cJSON_GetObjectItemCaseSensitive(root, "api_key_scopes");
  if (cJSON_IsObject(scopes)) {
    cJSON *entry = nullptr;
    cJSON_ArrayForEach(entry, scopes) {
      if (entry->string == nullptr) continue;
      ApiKeyScope scope;
      scope.perm = entry->string;
      if (cJSON_IsArray(entry)) {
        const cJSON *flag = nullptr;
        cJSON_ArrayForEach(flag, entry) {
          if (cJSON_IsString(flag) && flag->valuestring != nullptr) scope.flags.emplace_back(flag->valuestring);
        }
      }
      s_api_key_scopes.push_back(scope);
    }
  }
  cJSON_Delete(root);
  s_sorted_permissions = s_all_permissions;
  std::sort(s_sorted_permissions.begin(), s_sorted_permissions.end());
  return !s_all_permissions.empty();
}

bool permission_is_valid(const std::string &perm) {
  return std::binary_search(s_sorted_permissions.begin(), s_sorted_permissions.end(), perm);
}

cJSON *permissions_catalog_json() {
  const EmbeddedJson js = embedded_permissions();
  cJSON *root = cJSON_ParseWithLength(js.data, js.len);
  if (root == nullptr) return nullptr;
  cJSON *out = cJSON_CreateObject();
  if (out == nullptr) {
    cJSON_Delete(root);
    return nullptr;
  }
  cJSON *categories = cJSON_DetachItemFromObjectCaseSensitive(root, "categories");
  cJSON *all = cJSON_DetachItemFromObjectCaseSensitive(root, "all_permissions");
  cJSON_AddItemToObject(out, "categories", categories != nullptr ? categories : cJSON_CreateArray());
  cJSON_AddItemToObject(out, "all_permissions", all != nullptr ? all : cJSON_CreateArray());
  cJSON_Delete(root);
  return out;
}

bool api_key_flag(const ApiKeyRow &key, const std::string &flag) {
  if (flag == "can_queue") return key.can_queue;
  if (flag == "can_control_printer") return key.can_control_printer;
  if (flag == "can_read_status") return key.can_read_status;
  if (flag == "can_manage_library") return key.can_manage_library;
  if (flag == "can_manage_inventory") return key.can_manage_inventory;
  if (flag == "can_manage_maintenance") return key.can_manage_maintenance;
  if (flag == "can_manage_archives") return key.can_manage_archives;
  if (flag == "can_manage_projects") return key.can_manage_projects;
  if (flag == "can_access_cloud") return key.can_access_cloud;
  if (flag == "can_update_energy_cost") return key.can_update_energy_cost;
  if (flag == "can_send_notifications") return key.can_send_notifications;
  return false;
}

std::string api_key_usable_prefix_locked(int64_t api_key_id) {
  ApiKeyRow key;
  if (!load_api_key_by_id_locked(api_key_id, key) || !key.enabled || api_key_expired_locked(key)) return "";
  return key.key_prefix;
}

bool api_key_token_permission_ok_locked(int64_t api_key_id, const std::string &perm) {
  ApiKeyRow key;
  if (!load_api_key_by_id_locked(api_key_id, key) || !key.enabled || api_key_expired_locked(key)) return false;
  const ApiKeyScope *scope = find_api_key_scope(perm);
  if (scope == nullptr || scope->flags.empty()) return false;
  for (const auto &flag : scope->flags) {
    if (!api_key_flag(key, flag)) return false;
  }
  if (key.has_owner) {
    UserRow owner;
    if (!load_user_by_id_locked(key.user_id, owner) || !owner.is_active || !owner.has_permission(perm)) return false;
  }
  return true;
}

void drop_pending_tokens_locked(const std::string &username) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "DELETE FROM auth_ephemeral_tokens WHERE lower(username) = lower(?1) AND token_type != 'revoked_jti';";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(st, 1, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

void drop_api_key_tokens_locked(int64_t api_key_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM auth_ephemeral_tokens WHERE api_key_id = ?1;", -1, &st, nullptr) !=
      SQLITE_OK) {
    return;
  }
  sqlite3_bind_int64(st, 1, api_key_id);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

ApiKeyStatus api_key_authenticate(const std::string &key_value, ApiKeyRow &out_key, UserRow *owner_out,
                                  bool *has_owner_out) {
  if (has_owner_out != nullptr) *has_owner_out = false;
  if (!s_initialized || key_value.size() < 8 || key_value.size() > 512) return ApiKeyStatus::Invalid;

  // Prefix pre-filter (first 8 chars) before the PBKDF2 verification, like
  // upstream _validate_api_key (key_prefix stores "<first 8>...").
  const std::string lookup = key_value.substr(0, 8);
  const std::string pattern = like_escape(lookup) + "%";
  std::vector<ApiKeyRow> candidates;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return ApiKeyStatus::Invalid;
    const std::string sql =
        std::string("SELECT ") + kApiKeyCols + " FROM api_keys WHERE enabled = 1 AND key_prefix LIKE ?1 ESCAPE '\\'";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return ApiKeyStatus::Invalid;
    sqlite3_bind_text(st, 1, pattern.c_str(), static_cast<int>(pattern.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
      ApiKeyRow row;
      load_api_key_row(st, row);
      candidates.push_back(row);
    }
    sqlite3_finalize(st);
  }

  for (const auto &candidate : candidates) {
    bool matches = false;
    if (s_initialized) {
      const int64_t t0 = esp_timer_get_time();
      matches = password_hash_verify(key_value, candidate.key_hash);
      if (matches) {
        ESP_LOGI(kTag, "API key '%s' verified (%lld ms)", candidate.key_prefix.c_str(),
                 static_cast<long long>((esp_timer_get_time() - t0) / 1000));
      }
    }
    if (!matches) continue;

    // Re-check state under the lock, then record last_used (throttled to 60 s
    // writes) and resolve the owner.
    ApiKeyRow fresh;
    {
      DbLock lock;
      if (!load_api_key_by_id_locked(candidate.id, fresh) || !fresh.enabled) continue;
      if (api_key_expired_locked(fresh)) return ApiKeyStatus::Invalid;
      sqlite3 *db = bam_storage_db();
      if (db != nullptr) {
        sqlite3_stmt *st = nullptr;
        const char *sql =
            "UPDATE api_keys SET last_used = CURRENT_TIMESTAMP WHERE id = ?1 "
            "AND (last_used IS NULL OR last_used <= datetime('now', '-60 seconds'));";
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(st, 1, fresh.id);
          sqlite3_step(st);
          sqlite3_finalize(st);
        }
      }
      if (!fresh.has_last_used) {
        fresh.has_last_used = true;
        fresh.last_used = format_sqlite_datetime_utc(now_utc());
      }
    }
    out_key = fresh;

    if (fresh.has_owner) {
      UserRow owner;
      DbLock lock;
      if (!load_user_by_id_locked(fresh.user_id, owner) || !owner.is_active) return ApiKeyStatus::OwnerInactive;
      if (owner_out != nullptr) *owner_out = owner;
      if (has_owner_out != nullptr) *has_owner_out = true;
    }
    return ApiKeyStatus::Ok;
  }
  return ApiKeyStatus::Invalid;
}

cJSON *api_key_to_json(const ApiKeyRow &key, const char *full_key) {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddNumberToObject(obj, "id", static_cast<double>(key.id));
  cJSON_AddStringToObject(obj, "name", key.name.c_str());
  cJSON_AddStringToObject(obj, "key_prefix", key.key_prefix.c_str());
  if (key.has_owner) {
    cJSON_AddNumberToObject(obj, "user_id", static_cast<double>(key.user_id));
  } else {
    cJSON_AddNullToObject(obj, "user_id");
  }
  add_flag_fields(obj, key);
  if (key.has_printer_ids) {
    cJSON *pids = cJSON_ParseWithLength(key.printer_ids_json.data(), key.printer_ids_json.size());
    if (pids != nullptr && cJSON_IsArray(pids)) {
      cJSON_AddItemToObject(obj, "printer_ids", pids);
    } else {
      if (pids != nullptr) cJSON_Delete(pids);
      cJSON_AddNullToObject(obj, "printer_ids");
    }
  } else {
    cJSON_AddNullToObject(obj, "printer_ids");
  }
  cJSON_AddBoolToObject(obj, "enabled", key.enabled);
  if (key.has_last_used) {
    cJSON_AddStringToObject(obj, "last_used", to_iso_datetime(key.last_used).c_str());
  } else {
    cJSON_AddNullToObject(obj, "last_used");
  }
  cJSON_AddStringToObject(obj, "created_at", to_iso_datetime(key.created_at).c_str());
  if (key.has_expires_at) {
    cJSON_AddStringToObject(obj, "expires_at", to_iso_datetime(key.expires_at).c_str());
  } else {
    cJSON_AddNullToObject(obj, "expires_at");
  }
  if (full_key != nullptr) cJSON_AddStringToObject(obj, "key", full_key);
  return obj;
}

cJSON *api_key_me_json(const ApiKeyRow &key, const UserRow *owner) {
  std::vector<std::string> effective;
  for (const auto &scope : s_api_key_scopes) {
    bool granted = !scope.flags.empty();
    for (const auto &flag : scope.flags) {
      if (!api_key_flag(key, flag)) {
        granted = false;
        break;
      }
    }
    if (!granted) continue;
    if (owner != nullptr && !owner->has_permission(scope.perm)) continue;
    effective.push_back(scope.perm);
  }
  std::sort(effective.begin(), effective.end());

  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddNumberToObject(obj, "id", static_cast<double>(owner != nullptr ? owner->id : 0));
  const std::string username = owner != nullptr ? owner->username : ("api-key:" + key.key_prefix);
  cJSON_AddStringToObject(obj, "username", username.c_str());
  cJSON_AddNullToObject(obj, "email");
  cJSON_AddStringToObject(obj, "role", "user");
  cJSON_AddBoolToObject(obj, "is_active", true);
  cJSON_AddBoolToObject(obj, "is_admin", false);
  cJSON_AddStringToObject(obj, "auth_source", owner != nullptr ? owner->auth_source.c_str() : "local");
  cJSON_AddArrayToObject(obj, "groups");
  cJSON *perms = cJSON_AddArrayToObject(obj, "permissions");
  for (const auto &p : effective) cJSON_AddItemToArray(perms, cJSON_CreateString(p.c_str()));
  add_filament_policies_to_json(obj, owner);
  cJSON_AddStringToObject(obj, "created_at", to_iso_datetime(key.created_at).c_str());
  return obj;
}

}  // namespace bamauth

// ============================================================================
// Authorization gate + admin endpoints (extern "C")
// ============================================================================

namespace {

using namespace bamauth;

bool fail(int code, const char *detail, bool challenge, int *status, bool *www_auth, char *detail_out,
          size_t detail_len) {
  if (status != nullptr) *status = code;
  if (www_auth != nullptr) *www_auth = challenge;
  if (detail_out != nullptr && detail_len > 0) snprintf(detail_out, detail_len, "%s", detail != nullptr ? detail : "");
  return false;
}

std::string api_key_permission_failure(const ApiKeyRow &key, const UserRow *owner, const std::string &perm) {
  const ApiKeyScope *scope = find_api_key_scope(perm);
  if (scope == nullptr || scope->flags.empty()) return "API keys cannot be used for administrative operations";
  std::vector<std::string> missing;
  for (const auto &flag : scope->flags) {
    if (!api_key_flag(key, flag)) missing.push_back(flag);
  }
  if (!missing.empty()) {
    return "API key does not have " + bool_list_to_join(missing, "'") + " permission";
  }
  if (owner != nullptr && !owner->has_permission(perm)) {
    return "API key owner does not have '" + perm + "' permission";
  }
  return "";
}

}  // namespace

extern "C" {

bool bam_auth_authorize(const char *authorization, const char *x_api_key, const char *const *permissions,
                        size_t permission_count, bool require_any, bool require_admin, bam_auth_caller_t *caller_out,
                        int *status, bool *www_auth, char *detail, size_t detail_len) {
  bam_auth_caller_t caller = {};
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (detail != nullptr && detail_len > 0) detail[0] = '\0';
  if (caller_out != nullptr) *caller_out = caller;

  if (!s_initialized) return fail(503, kStorageNotReadyDetail, false, status, www_auth, detail, detail_len);

  bool auth_enabled = false;
  {
    DbLock lock;
    auth_enabled = is_auth_enabled_locked();
  }
  caller.auth_enabled = auth_enabled;
  if (!auth_enabled) {
    if (caller_out != nullptr) *caller_out = caller;
    return true;
  }

  // Resolve credentials: X-API-Key first (invalid falls through), then
  // "Authorization: Bearer <jwt|bb_key>" (mirrors upstream dependencies).
  ApiKeyRow key;
  UserRow owner;
  bool has_owner = false;
  bool via_key = false;
  if (x_api_key != nullptr && x_api_key[0] != '\0') {
    const ApiKeyStatus ks = api_key_authenticate(x_api_key, key, &owner, &has_owner);
    if (ks == ApiKeyStatus::Ok) {
      via_key = true;
    } else if (ks == ApiKeyStatus::OwnerInactive) {
      return fail(403, "API key owner is deactivated or no longer exists", false, status, www_auth, detail, detail_len);
    }
  }

  UserRow user;
  bool have_user = false;
  if (!via_key) {
    std::string token;
    if (!extract_bearer(authorization, token)) {
      return fail(401, "Authentication required", true, status, www_auth, detail, detail_len);
    }
    if (token.rfind("bb_", 0) == 0) {
      const ApiKeyStatus ks = api_key_authenticate(token, key, &owner, &has_owner);
      if (ks == ApiKeyStatus::Ok) {
        via_key = true;
      } else if (ks == ApiKeyStatus::OwnerInactive) {
        return fail(403, "API key owner is deactivated or no longer exists", false, status, www_auth, detail,
                    detail_len);
      } else {
        return fail(401, "Invalid API key", true, status, www_auth, detail, detail_len);
      }
    } else {
      JwtClaims claims;
      if (!jwt_decode_verify(token, claims) || now_utc() >= claims.exp) {
        return fail(401, "Could not validate credentials", true, status, www_auth, detail, detail_len);
      }
      DbLock lock;
      if (is_jti_revoked_locked(claims.jti) || !load_user_by_username_locked(claims.sub, user) || !user.is_active ||
          !token_is_fresh(claims.iat, user)) {
        return fail(401, "Could not validate credentials", true, status, www_auth, detail, detail_len);
      }
      have_user = true;
    }
  }

  if (via_key) {
    caller.via_api_key = true;
    caller.has_api_key = true;
    caller.api_key_id = key.id;
    if (has_owner) {
      caller.has_user = true;
      caller.user_id = owner.id;
      snprintf(caller.username, sizeof(caller.username), "%s", owner.username.c_str());
      caller.is_admin = false;
    } else {
      const std::string name = "api-key:" + key.key_prefix;
      snprintf(caller.username, sizeof(caller.username), "%s", name.c_str());
      caller.is_admin = false;
    }
  } else if (have_user) {
    caller.via_jwt = true;
    caller.has_user = true;
    caller.user_id = user.id;
    snprintf(caller.username, sizeof(caller.username), "%s", user.username.c_str());
    caller.is_admin = user.is_admin();
  }
  if (caller_out != nullptr) *caller_out = caller;

  if (require_admin) {
    if (via_key) {
      return fail(403, "Admin operations require a user role; API keys cannot be admins", false, status, www_auth,
                  detail, detail_len);
    }
    if (!caller.is_admin) {
      return fail(403, "Requires admin role", false, status, www_auth, detail, detail_len);
    }
  }

  if (permission_count == 0 || permissions == nullptr) return true;

  if (via_key) {
    std::string last_failure = "API keys cannot be used for unspecified permissions";
    for (size_t i = 0; i < permission_count; i++) {
      const std::string perm = permissions[i] != nullptr ? permissions[i] : "";
      const std::string failure = api_key_permission_failure(key, has_owner ? &owner : nullptr, perm);
      if (failure.empty()) {
        if (require_any) return true;
        continue;
      }
      if (!require_any) {
        return fail(403, failure.c_str(), false, status, www_auth, detail, detail_len);
      }
      last_failure = failure;
    }
    if (require_any) {
      return fail(403, last_failure.c_str(), false, status, www_auth, detail, detail_len);
    }
    return true;
  }

  // JWT user (admins pass every permission).
  std::vector<std::string> requested;
  for (size_t i = 0; i < permission_count; i++) {
    if (permissions[i] != nullptr) requested.emplace_back(permissions[i]);
  }
  if (require_any) {
    for (const auto &perm : requested) {
      if (user.has_permission(perm)) return true;
    }
  } else {
    bool all = true;
    for (const auto &perm : requested) {
      if (!user.has_permission(perm)) {
        all = false;
        break;
      }
    }
    if (all) return true;
  }
  const std::string message = "Missing required permissions: " + join_strings(requested, ", ");
  return fail(403, message.c_str(), false, status, www_auth, detail, detail_len);
}

// ---- /api/v1/api-keys ------------------------------------------------------

cJSON *bam_api_keys_list_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (!bam_storage_db()) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  std::vector<ApiKeyRow> rows;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    const std::string sql = std::string("SELECT ") + kApiKeyCols + " FROM api_keys ORDER BY created_at DESC, id DESC;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to list API keys", status, nullptr, false);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      ApiKeyRow row;
      load_api_key_row(st, row);
      rows.push_back(row);
    }
    sqlite3_finalize(st);
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (const auto &row : rows) cJSON_AddItemToArray(arr, api_key_to_json(row, nullptr));
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_api_keys_create_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);

  const cJSON *name_j = field(body, "name");
  if (!cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  ApiKeyRow key;
  key.name = name_j->valuestring;
  if (key.name.empty() || key.name.size() > 100) return error_body(422, "Invalid request", status, nullptr, false);

  // Pydantic defaults from upstream schemas/api_key.py APIKeyCreate.
  key.can_queue = true;
  key.can_control_printer = false;
  key.can_read_status = true;
  key.can_manage_library = true;
  key.can_manage_inventory = true;
  key.can_manage_maintenance = true;
  key.can_manage_archives = true;
  key.can_manage_projects = true;
  key.can_access_cloud = false;
  key.can_update_energy_cost = false;
  key.can_send_notifications = false;
  const struct {
    const char *name;
    bool *target;
  } bool_fields[] = {
      {"can_queue", &key.can_queue},
      {"can_control_printer", &key.can_control_printer},
      {"can_read_status", &key.can_read_status},
      {"can_manage_library", &key.can_manage_library},
      {"can_manage_inventory", &key.can_manage_inventory},
      {"can_manage_maintenance", &key.can_manage_maintenance},
      {"can_manage_archives", &key.can_manage_archives},
      {"can_manage_projects", &key.can_manage_projects},
      {"can_access_cloud", &key.can_access_cloud},
      {"can_update_energy_cost", &key.can_update_energy_cost},
      {"can_send_notifications", &key.can_send_notifications},
  };
  for (const auto &f : bool_fields) {
    if (!read_optional_bool(body, f.name, f.target)) return error_body(422, "Invalid request", status, nullptr, false);
  }

  bool printer_ids_present = false;
  std::vector<int64_t> printer_ids;
  if (!read_optional_int_list(body, "printer_ids", &printer_ids, &printer_ids_present)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  key.has_printer_ids = printer_ids_present;
  if (key.has_printer_ids) key.printer_ids_json = "[" + join_ints(printer_ids, ",") + "]";

  bool expires_present = false;
  std::string expires_raw;
  if (!read_optional_string(body, "expires_at", &expires_raw, &expires_present, 64)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (expires_present) {
    if (!parse_datetime_input(expires_raw, &key.expires_at)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    key.has_expires_at = true;
  }

  const bool has_owner = caller != nullptr && caller->has_user && caller->user_id > 0;
  if (key.can_access_cloud && !has_owner) {
    return error_body(400, "can_access_cloud requires authentication to be enabled (per-user cloud tokens)", status,
                      nullptr, false);
  }
  const std::string full_key = "bb_" + random_token_urlsafe(32);
  key.key_prefix = full_key.substr(0, 8) + "...";
  const int64_t t0 = esp_timer_get_time();
  key.key_hash = password_hash_create(full_key);
  if (key.key_hash.empty()) return error_body(500, "Could not create API key", status, nullptr, false);
  ESP_LOGI(kTag, "API key hashed in %lld ms", static_cast<long long>((esp_timer_get_time() - t0) / 1000));

  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    if (!printer_ids.empty()) {
      std::vector<int64_t> missing;
      if (!printers_exist_locked(printer_ids, &missing)) {
        const std::string detail = "Invalid printers: " + join_ints(missing, ", ");
        return error_body(400, detail.c_str(), status, nullptr, false);
      }
    }
    const char *sql =
        "INSERT INTO api_keys (name, key_hash, key_prefix, user_id, can_queue, can_control_printer, can_read_status, "
        "can_manage_library, can_manage_inventory, can_manage_maintenance, can_manage_archives, can_manage_projects, "
        "can_access_cloud, can_update_energy_cost, can_send_notifications, printer_ids, enabled, created_at, "
        "expires_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, 1, "
        "CURRENT_TIMESTAMP, ?17);";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Could not create API key", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, key.name.c_str(), static_cast<int>(key.name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, key.key_hash.c_str(), static_cast<int>(key.key_hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, key.key_prefix.c_str(), static_cast<int>(key.key_prefix.size()), SQLITE_TRANSIENT);
    if (has_owner) {
      sqlite3_bind_int64(st, 4, caller->user_id);
    } else {
      sqlite3_bind_null(st, 4);
    }
    sqlite3_bind_int(st, 5, key.can_queue ? 1 : 0);
    sqlite3_bind_int(st, 6, key.can_control_printer ? 1 : 0);
    sqlite3_bind_int(st, 7, key.can_read_status ? 1 : 0);
    sqlite3_bind_int(st, 8, key.can_manage_library ? 1 : 0);
    sqlite3_bind_int(st, 9, key.can_manage_inventory ? 1 : 0);
    sqlite3_bind_int(st, 10, key.can_manage_maintenance ? 1 : 0);
    sqlite3_bind_int(st, 11, key.can_manage_archives ? 1 : 0);
    sqlite3_bind_int(st, 12, key.can_manage_projects ? 1 : 0);
    sqlite3_bind_int(st, 13, key.can_access_cloud ? 1 : 0);
    sqlite3_bind_int(st, 14, key.can_update_energy_cost ? 1 : 0);
    sqlite3_bind_int(st, 15, key.can_send_notifications ? 1 : 0);
    if (key.has_printer_ids) {
      sqlite3_bind_text(st, 16, key.printer_ids_json.c_str(), static_cast<int>(key.printer_ids_json.size()),
                        SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 16);
    }
    if (key.has_expires_at) {
      sqlite3_bind_text(st, 17, key.expires_at.c_str(), static_cast<int>(key.expires_at.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 17);
    }
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Could not create API key", status, nullptr, false);
    new_id = sqlite3_last_insert_rowid(db);
    if (!load_api_key_by_id_locked(new_id, key)) return error_body(500, "Could not create API key", status, nullptr, false);
  }
  ESP_LOGI(kTag, "Created API key id=%lld prefix=%s owner=%s", static_cast<long long>(key.id), key.key_prefix.c_str(),
           has_owner ? caller->username : "(none)");
  cJSON *obj = api_key_to_json(key, full_key.c_str());
  if (obj != nullptr && status != nullptr) *status = 201;
  return obj;
}

cJSON *bam_api_keys_get_json(int64_t key_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  ApiKeyRow key;
  {
    DbLock lock;
    if (!load_api_key_by_id_locked(key_id, key)) return error_body(404, "API key not found", status, nullptr, false);
  }
  cJSON *obj = api_key_to_json(key, nullptr);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_api_keys_update_json(int64_t key_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);

  ApiKeyRow key;
  {
    DbLock lock;
    if (!load_api_key_by_id_locked(key_id, key)) return error_body(404, "API key not found", status, nullptr, false);
  }

  std::string name;
  if (!read_optional_string(body, "name", &name, nullptr, 100)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  const cJSON *name_j = field(body, "name");
  if (!is_null_or_missing(name_j)) {
    if (!cJSON_IsString(name_j) || name_j->valuestring == nullptr || name_j->valuestring[0] == '\0') {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    key.name = name_j->valuestring;
  }

  const struct {
    const char *name;
    bool *target;
  } bool_fields[] = {
      {"can_queue", &key.can_queue},
      {"can_control_printer", &key.can_control_printer},
      {"can_read_status", &key.can_read_status},
      {"can_manage_library", &key.can_manage_library},
      {"can_manage_inventory", &key.can_manage_inventory},
      {"can_manage_maintenance", &key.can_manage_maintenance},
      {"can_manage_archives", &key.can_manage_archives},
      {"can_manage_projects", &key.can_manage_projects},
      {"can_access_cloud", &key.can_access_cloud},
      {"can_update_energy_cost", &key.can_update_energy_cost},
      {"can_send_notifications", &key.can_send_notifications},
  };
  for (const auto &f : bool_fields) {
    if (!read_optional_bool(body, f.name, f.target)) return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (!read_optional_bool(body, "enabled", &key.enabled)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  const cJSON *cloud_j = field(body, "can_access_cloud");
  if (!is_null_or_missing(cloud_j) && cJSON_IsTrue(cloud_j) && !key.has_owner) {
    return error_body(400, "can_access_cloud requires the API key to have an owner; recreate the key after upgrading",
                      status, nullptr, false);
  }

  bool printer_ids_present = false;
  std::vector<int64_t> printer_ids;
  if (!read_optional_int_list(body, "printer_ids", &printer_ids, &printer_ids_present)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (printer_ids_present) {
    key.has_printer_ids = true;
    key.printer_ids_json = "[" + join_ints(printer_ids, ",") + "]";
  }

  bool expires_present = false;
  std::string expires_raw;
  if (!read_optional_string(body, "expires_at", &expires_raw, &expires_present, 64)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (expires_present) {
    if (!parse_datetime_input(expires_raw, &key.expires_at)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    key.has_expires_at = true;
  }

  {
    DbLock lock;
    if (printer_ids_present && !printer_ids.empty()) {
      std::vector<int64_t> missing;
      if (!printers_exist_locked(printer_ids, &missing)) {
        const std::string detail = "Invalid printers: " + join_ints(missing, ", ");
        return error_body(400, detail.c_str(), status, nullptr, false);
      }
    }
    if (!update_api_key_row_locked(key)) return error_body(500, "Failed to update API key", status, nullptr, false);
    if (!key.enabled || api_key_expired_locked(key)) drop_api_key_tokens_locked(key.id);
    if (!load_api_key_by_id_locked(key.id, key)) return error_body(500, "Failed to update API key", status, nullptr, false);
  }
  cJSON *obj = api_key_to_json(key, nullptr);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_api_keys_delete_json(int64_t key_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  {
    DbLock lock;
    ApiKeyRow key;
    if (!load_api_key_by_id_locked(key_id, key)) return error_body(404, "API key not found", status, nullptr, false);
    drop_api_key_tokens_locked(key_id);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (db == nullptr || sqlite3_prepare_v2(db, "DELETE FROM api_keys WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to delete API key", status, nullptr, false);
    }
    sqlite3_bind_int64(st, 1, key_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to delete API key", status, nullptr, false);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "API key deleted");
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- /api/v1/users ---------------------------------------------------------

cJSON *bam_users_list_json(bool slim, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    if (slim) {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT id, username FROM users ORDER BY username;", -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
          cJSON *o = cJSON_CreateObject();
          cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
          const unsigned char *t = sqlite3_column_text(st, 1);
          cJSON_AddStringToObject(o, "username", t != nullptr ? reinterpret_cast<const char *>(t) : "");
          cJSON_AddItemToArray(arr, o);
        }
        sqlite3_finalize(st);
      }
    } else {
      std::vector<int64_t> ids;
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT id FROM users ORDER BY created_at, id;", -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
      }
      for (int64_t id : ids) {
        UserRow user;
        if (load_user_by_id_locked(id, user)) cJSON_AddItemToArray(arr, user_to_json(user));
      }
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_users_get_json(int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  UserRow user;
  {
    DbLock lock;
    if (!load_user_by_id_locked(user_id, user)) return error_body(404, "User not found", status, nullptr, false);
  }
  cJSON *obj = user_to_json(user);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_users_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);

  std::string username;
  bool username_present = false;
  if (!read_optional_string(body, "username", &username, &username_present, 150) || !username_present) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  std::string password;
  bool password_present = false;
  if (!read_optional_string(body, "password", &password, &password_present, 256)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  std::string email;
  bool email_present = false;
  if (!read_optional_string(body, "email", &email, &email_present, 254)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  std::string role = "user";
  const cJSON *role_j = field(body, "role");
  if (!is_null_or_missing(role_j)) {
    if (!cJSON_IsString(role_j) || role_j->valuestring == nullptr) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    role = role_j->valuestring;
  }
  bool group_ids_present = false;
  std::vector<int64_t> group_ids;
  if (!read_optional_int_list(body, "group_ids", &group_ids, &group_ids_present)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }

  // Password validator on UserCreate/UserUpdate (schema-level -> 422).
  if (password_present) {
    if (const char *err = password_complexity_error(password)) {
      return error_body(422, err, status, nullptr, false);
    }
  }

  bool advanced = false;
  {
    DbLock lock;
    advanced = advanced_auth_enabled_locked();
  }
  if (advanced) {
    return error_body(400, "Advanced authentication is not supported yet", status, nullptr, false);
  }
  if (!password_present || password.empty()) {
    return error_body(400, "Password is required when advanced authentication is disabled", status, nullptr, false);
  }
  if (role != "admin" && role != "user") {
    return error_body(400, "Role must be 'admin' or 'user'", status, nullptr, false);
  }

  const bool has_email = email_present && !email.empty();
  int64_t new_id = 0;
  {
    DbLock lock;
    UserRow existing;
    if (load_user_by_username_locked(username, existing)) {
      return error_body(400, "Username already exists", status, nullptr, false);
    }
    if (has_email) {
      UserRow by_email;
      if (load_user_by_email_locked(email, by_email)) {
        return error_body(400, "Email already exists", status, nullptr, false);
      }
    }
    std::vector<int64_t> groups;
    if (group_ids_present) {
      if (!resolve_group_ids_locked(group_ids, &groups)) {
        return error_body(400, "One or more group IDs are invalid", status, nullptr, false);
      }
    } else if (role == "admin") {
      int64_t admin_group_id = 0;
      if (find_group_id_by_name_locked("Administrators", &admin_group_id)) groups.push_back(admin_group_id);
    }
    // The groups decide; role follows (upstream sync_role_to_groups).
    bool is_admin = false;
    for (int64_t gid : groups) {
      GroupRow g;
      if (load_group_by_id_locked(gid, g) && g.is_admin_group()) is_admin = true;
    }
    const std::string final_role = is_admin ? "admin" : "user";

    const std::string hash = password_hash_create(password);
    if (hash.empty()) return error_body(500, "Failed to create user", status, nullptr, false);

    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, updated_at, "
        "password_changed_at) VALUES (?1, ?2, ?3, ?4, 'local', 1, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP, "
        "CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to create user", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
    if (has_email) {
      sqlite3_bind_text(st, 2, email.c_str(), static_cast<int>(email.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 2);
    }
    sqlite3_bind_text(st, 3, hash.c_str(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, final_role.c_str(), static_cast<int>(final_role.size()), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to create user", status, nullptr, false);
    new_id = sqlite3_last_insert_rowid(db);
    replace_user_groups_locked(new_id, groups);
  }
  ESP_LOGI(kTag, "Created user id=%lld username=%s", static_cast<long long>(new_id), username.c_str());
  cJSON *created = bam_users_get_json(new_id, status);
  if (created != nullptr && status != nullptr) *status = 201;
  return created;
}

cJSON *bam_users_update_json(int64_t user_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);

  std::string username, email, password;
  bool username_present = false, email_present = false, password_present = false;
  if (!read_optional_string(body, "username", &username, &username_present, 150) ||
      !read_optional_string(body, "password", &password, &password_present, 256) ||
      !read_optional_string(body, "email", &email, &email_present, 254)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  std::string role;
  bool role_present = false;
  if (!read_optional_string(body, "role", &role, nullptr, 20)) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *role_j = field(body, "role");
  role_present = !is_null_or_missing(role_j);
  bool is_active = false;
  bool is_active_present = false;
  if (!read_optional_bool(body, "is_active", &is_active)) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *active_j = field(body, "is_active");
  is_active_present = !is_null_or_missing(active_j);
  bool group_ids_present = false;
  std::vector<int64_t> group_ids;
  if (!read_optional_int_list(body, "group_ids", &group_ids, &group_ids_present)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (password_present) {
    if (const char *err = password_complexity_error(password)) return error_body(422, err, status, nullptr, false);
  }

  {
    DbLock lock;
    UserRow user;
    if (!load_user_by_id_locked(user_id, user)) return error_body(404, "User not found", status, nullptr, false);
    if (role_present && role != "admin" && role != "user") {
      return error_body(400, "Role must be 'admin' or 'user'", status, nullptr, false);
    }

    // Group changes (group_ids wins over role, mirroring upstream update_user).
    bool have_new_groups = false;
    std::vector<int64_t> new_groups;
    if (group_ids_present) {
      if (!resolve_group_ids_locked(group_ids, &new_groups)) {
        return error_body(400, "One or more group IDs are invalid", status, nullptr, false);
      }
      have_new_groups = true;
    } else if (role_present) {
      for (const auto &g : user.groups) {
        if (g.name != "Administrators") new_groups.push_back(g.id);
      }
      if (role == "admin") {
        int64_t admin_group_id = 0;
        if (find_group_id_by_name_locked("Administrators", &admin_group_id)) new_groups.push_back(admin_group_id);
      }
      have_new_groups = true;
    }

    const bool stays_active = is_active_present ? is_active : user.is_active;
    bool stays_admin = user.is_admin();
    if (have_new_groups) {
      stays_admin = false;
      for (int64_t gid : new_groups) {
        GroupRow g;
        if (load_group_by_id_locked(gid, g) && g.is_admin_group()) stays_admin = true;
      }
    }
    if (user.is_admin() && user.is_active && !(stays_active && stays_admin)) {
      if (!other_active_admin_locked(user.id)) {
        return error_body(400,
                          !stays_active ? "Cannot deactivate the last admin user"
                                        : "Cannot remove admin rights from the last admin user",
                          status, nullptr, false);
      }
    }

    std::string new_username = user.username;
    bool name_changed = false;
    if (username_present && username != user.username) {
      UserRow other;
      if (load_user_by_username_locked(username, other) && other.id != user.id) {
        return error_body(400, "Username already exists", status, nullptr, false);
      }
      drop_pending_tokens_locked(user.username);
      new_username = username;
      name_changed = true;
    }

    const bool has_email_now = user.has_email;
    std::string new_email = user.email;
    bool email_changed = false;
    bool removing_email = false;
    const cJSON *email_j = field(body, "email");
    if (!is_null_or_missing(email_j)) {
      if (!cJSON_IsString(email_j) || email_j->valuestring == nullptr) return error_body(422, "Invalid request", status, nullptr, false);
      const std::string raw_email = email_j->valuestring;
      if (raw_email.empty()) {
        if (has_email_now) {
          if (advanced_auth_enabled_locked()) {
            return error_body(400, "Email is required when advanced authentication is enabled", status, nullptr, false);
          }
          removing_email = true;
          email_changed = true;
        }
      } else {
        UserRow other;
        if (load_user_by_email_locked(raw_email, other) && other.id != user.id) {
          return error_body(400, "Email already exists", status, nullptr, false);
        }
        new_email = raw_email;
        email_changed = true;
      }
    }

    std::string new_hash = user.password_hash;
    bool password_changed = false;
    if (password_present) {
      if (user.auth_source == "ldap") {
        return error_body(400, "Cannot set password for LDAP users", status, nullptr, false);
      }
      new_hash = password_hash_create(password);
      if (new_hash.empty()) return error_body(500, "Failed to update user", status, nullptr, false);
      drop_pending_tokens_locked(user.username);
      password_changed = true;
    }

    bool deactivated = false;
    if (is_active_present && user.is_active && !is_active) {
      drop_pending_tokens_locked(user.username);
      drop_api_keys_tokens_for_owner_locked(user.id);
      deactivated = true;
    }

    std::string final_role = user.role;
    if (have_new_groups) {
      bool admin_member = false;
      for (int64_t gid : new_groups) {
        GroupRow g;
        if (load_group_by_id_locked(gid, g) && g.is_admin_group()) admin_member = true;
      }
      final_role = admin_member ? "admin" : "user";
    }

    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE users SET username=?1, email=?2, password_hash=?3, role=?4, is_active=?5, "
        "updated_at=CURRENT_TIMESTAMP, password_changed_at=CASE WHEN ?6 THEN CURRENT_TIMESTAMP ELSE password_changed_at END "
        "WHERE id=?7;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to update user", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, new_username.c_str(), static_cast<int>(new_username.size()), SQLITE_TRANSIENT);
    const bool email_final = email_changed ? !removing_email : has_email_now;
    if (email_final) {
      sqlite3_bind_text(st, 2, new_email.c_str(), static_cast<int>(new_email.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 2);
    }
    if (user.has_password_hash || password_changed) {
      sqlite3_bind_text(st, 3, new_hash.c_str(), static_cast<int>(new_hash.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 3);
    }
    sqlite3_bind_text(st, 4, final_role.c_str(), static_cast<int>(final_role.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 5, (is_active_present ? is_active : user.is_active) ? 1 : 0);
    sqlite3_bind_int(st, 6, (name_changed || password_changed) ? 1 : 0);
    sqlite3_bind_int64(st, 7, user.id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to update user", status, nullptr, false);
    if (have_new_groups) replace_user_groups_locked(user.id, new_groups);
    (void) deactivated;
  }
  return bam_users_get_json(user_id, status);
}

cJSON *bam_users_delete_json(const bam_auth_caller_t *caller, int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  {
    DbLock lock;
    UserRow user;
    if (!load_user_by_id_locked(user_id, user)) return error_body(404, "User not found", status, nullptr, false);
    if (user.is_admin() && !other_admin_for_delete_locked(user.id)) {
      return error_body(400, "Cannot delete the last admin user", status, nullptr, false);
    }
    if (caller != nullptr && caller->has_user && caller->user_id == user.id) {
      return error_body(400, "Cannot delete your own account", status, nullptr, false);
    }
    sqlite3 *db = bam_storage_db();
    // API keys owned by the user (SQLite foreign keys do not cascade here).
    std::vector<int64_t> key_ids;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id FROM api_keys WHERE user_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      while (sqlite3_step(st) == SQLITE_ROW) key_ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    for (int64_t key_id : key_ids) drop_api_key_tokens_locked(key_id);
    const char *del_api_keys = "DELETE FROM api_keys WHERE user_id = ?1;";
    if (sqlite3_prepare_v2(db, del_api_keys, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    drop_pending_tokens_locked(user.username);
    const char *del_members = "DELETE FROM user_groups WHERE user_id = ?1;";
    if (sqlite3_prepare_v2(db, del_members, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    const char *del_user = "DELETE FROM users WHERE id = ?1;";
    if (sqlite3_prepare_v2(db, del_user, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to delete user", status, nullptr, false);
    }
    sqlite3_bind_int64(st, 1, user_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to delete user", status, nullptr, false);
  }
  ESP_LOGI(kTag, "Deleted user id=%lld", static_cast<long long>(user_id));
  if (status != nullptr) *status = 204;
  return nullptr;
}

cJSON *bam_users_change_password_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);

  // Upstream get_current_user_optional: no bearer -> 401 without challenge;
  // bad/revoked/API-key token -> 401 "Could not validate credentials".
  std::string token;
  if (!extract_bearer(authorization, token)) {
    return error_body(401, "Authentication required to change password", status, www_auth, false);
  }
  if (token.rfind("bb_", 0) == 0) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }
  JwtClaims claims;
  if (!jwt_decode_verify(token, claims) || now_utc() >= claims.exp) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }

  UserRow user;
  {
    DbLock lock;
    if (is_jti_revoked_locked(claims.jti) || !load_user_by_username_locked(claims.sub, user) || !user.is_active ||
        !token_is_fresh(claims.iat, user)) {
      return error_body(401, "Could not validate credentials", status, www_auth, true);
    }
  }

  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  std::string current_password, new_password;
  bool current_present = false, new_present = false;
  if (!read_optional_string(body, "current_password", &current_password, &current_present, 256) ||
      !read_optional_string(body, "new_password", &new_password, &new_present, 256) || !current_present ||
      !new_present) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  if (new_password.size() < 8) {
    return error_body(422, "String should have at least 8 characters", status, www_auth, false);
  }
  if (const char *err = password_complexity_error(new_password)) {
    return error_body(422, err, status, www_auth, false);
  }
  if (user.auth_source == "ldap") {
    return error_body(400, "Cannot change password for LDAP users - passwords are managed by the LDAP server", status,
                      www_auth, false);
  }
  if (!user.has_password_hash) {
    return error_body(400, "Account has no local password set", status, www_auth, false);
  }

  const std::string bucket = to_lower_ascii(user.username);
  {
    DbLock lock;
    if (rate_limited_locked(bucket, "password_change", kMaxPasswordChangeAttempts)) {
      return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
    }
  }
  if (!password_hash_verify(current_password, user.password_hash)) {
    DbLock lock;
    record_rate_limit_locked(bucket, "password_change");
    return error_body(400, "Current password is incorrect", status, www_auth, false);
  }

  const std::string new_hash = password_hash_create(new_password);
  if (new_hash.empty()) return error_body(500, "Failed to change password", status, www_auth, false);

  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE users SET password_hash = ?1, password_changed_at = CURRENT_TIMESTAMP, "
        "updated_at = CURRENT_TIMESTAMP WHERE id = ?2;";
    if (db == nullptr || sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to change password", status, www_auth, false);
    }
    sqlite3_bind_text(st, 1, new_hash.c_str(), static_cast<int>(new_hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, user.id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to change password", status, www_auth, false);

    drop_pending_tokens_locked(user.username);
    clear_rate_limit_events_locked(bucket, "password_change");

    // Revoke the presented token as well (upstream M-R5-A).
    const char *revoke_sql =
        "INSERT OR IGNORE INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
        "VALUES (?1, 'revoked_jti', ?2, ?3, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, revoke_sql, -1, &st, nullptr) == SQLITE_OK) {
      const std::string expires = format_sqlite_datetime_utc(claims.exp);
      sqlite3_bind_text(st, 1, claims.jti.c_str(), static_cast<int>(claims.jti.size()), SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, user.username.c_str(), static_cast<int>(user.username.size()), SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 3, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    touch_clock_locked();
  }
  ESP_LOGI(kTag, "Password changed for '%s'", user.username.c_str());
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Password changed successfully");
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- /api/v1/groups --------------------------------------------------------

cJSON *bam_groups_permissions_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  cJSON *obj = permissions_catalog_json();
  if (obj == nullptr) return error_body(500, "Permission catalog unavailable", status, nullptr, false);
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_groups_list_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    std::vector<int64_t> ids;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id FROM groups ORDER BY name;", -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    for (int64_t id : ids) {
      GroupRow g;
      if (load_group_by_id_locked(id, g)) cJSON_AddItemToArray(arr, group_to_json_locked(g, false));
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_groups_get_json(int64_t group_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  cJSON *obj = nullptr;
  {
    DbLock lock;
    GroupRow g;
    if (!load_group_by_id_locked(group_id, g)) return error_body(404, "Group not found", status, nullptr, false);
    obj = group_to_json_locked(g, true);
  }
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_groups_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);

  const cJSON *name_j = field(body, "name");
  if (!cJSON_IsString(name_j) || name_j->valuestring == nullptr || name_j->valuestring[0] == '\0' ||
      strlen(name_j->valuestring) > 100) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  const std::string name = name_j->valuestring;
  std::string description;
  bool description_present = false;
  if (!read_optional_string(body, "description", &description, &description_present, 500)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  bool perms_present = false;
  std::vector<std::string> perms;
  if (!read_optional_string_list(body, "permissions", &perms, &perms_present)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  std::vector<std::string> invalid;
  if (!validate_permissions_list(perms, &invalid)) {
    const std::string detail = "Invalid permissions: " + join_strings(invalid, ", ");
    return error_body(400, detail.c_str(), status, nullptr, false);
  }
  bool restrict_printers = false, restrict_filaments = false;
  bool printer_ids_present = false, mode_present = false;
  std::vector<int64_t> printer_ids;
  std::vector<std::string> locations;
  std::string mode = "block";
  std::string rules_json = "[]";
  if (!read_optional_bool(body, "restrict_printers", &restrict_printers) ||
      !read_optional_bool(body, "restrict_filaments", &restrict_filaments) ||
      !read_optional_int_list(body, "printer_ids", &printer_ids, &printer_ids_present) ||
      !read_optional_string_list(body, "locations", &locations, nullptr) ||
      !read_optional_string(body, "filament_rule_mode", &mode, &mode_present, 10)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (mode != "allow" && mode != "block") return error_body(422, "Invalid request", status, nullptr, false);
  bool rules_invalid = false;
  if (!clean_filament_rules(field(body, "filament_rules"), &rules_json, &rules_invalid)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }

  if (restrict_printers && name == "Administrators") {
    return error_body(400, "Administrators always see every printer", status, nullptr, false);
  }
  if (restrict_filaments && name == "Administrators") {
    return error_body(400, "Administrators can always use every filament", status, nullptr, false);
  }
  std::vector<std::string> clean_locs;
  bool loc_too_long = false;
  if (!clean_locations(locations, &clean_locs, &loc_too_long)) {
    return error_body(400, "Location names are at most 100 characters", status, nullptr, false);
  }

  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    if (!printer_ids.empty()) {
      std::vector<int64_t> missing_printers;
      if (!printers_exist_locked(printer_ids, &missing_printers)) {
        const std::string detail = "Invalid printers: " + join_ints(missing_printers, ", ");
        return error_body(400, detail.c_str(), status, nullptr, false);
      }
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM groups WHERE name = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to create group", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    const bool exists = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    if (exists) return error_body(400, "Group name already exists", status, nullptr, false);

    cJSON *perms_arr = cJSON_CreateArray();
    for (const auto &p : perms) cJSON_AddItemToArray(perms_arr, cJSON_CreateString(p.c_str()));
    const std::string perms_json = json_array_to_string(perms_arr);
    cJSON_Delete(perms_arr);

    const char *sql =
        "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, restrict_filaments, "
        "filament_rule_mode, filament_rules, created_at, updated_at) VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6, ?7, "
        "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to create group", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    if (description_present) {
      sqlite3_bind_text(st, 2, description.c_str(), static_cast<int>(description.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 2);
    }
    sqlite3_bind_text(st, 3, perms_json.c_str(), static_cast<int>(perms_json.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, restrict_printers ? 1 : 0);
    sqlite3_bind_int(st, 5, restrict_filaments ? 1 : 0);
    sqlite3_bind_text(st, 6, mode.c_str(), static_cast<int>(mode.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 7, rules_json.c_str(), static_cast<int>(rules_json.size()), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to create group", status, nullptr, false);
    new_id = sqlite3_last_insert_rowid(db);
    if (!printer_ids.empty()) replace_group_printers_locked(new_id, printer_ids);
    if (!clean_locs.empty()) replace_group_locations_locked(new_id, clean_locs);
  }
  cJSON *created = bam_groups_get_json(new_id, status);
  if (created != nullptr && status != nullptr) *status = 201;
  return created;
}

cJSON *bam_groups_update_json(int64_t group_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);

  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    GroupRow g;
    if (!load_group_by_id_locked(group_id, g)) return error_body(404, "Group not found", status, nullptr, false);

    std::string name, description, mode;
    bool name_present = false, description_present = false, mode_present = false;
    if (!read_optional_string(body, "name", &name, &name_present, 100) ||
        !read_optional_string(body, "description", &description, &description_present, 500) ||
        !read_optional_string(body, "filament_rule_mode", &mode, &mode_present, 10)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    if (name_present) {
      if (name.empty()) return error_body(422, "Invalid request", status, nullptr, false);
      if (name != g.name) {
        if (g.is_system) return error_body(400, "Cannot rename system groups", status, nullptr, false);
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM groups WHERE name = ?1 AND id != ?2 LIMIT 1;", -1, &st, nullptr) !=
            SQLITE_OK) {
          return error_body(500, "Failed to update group", status, nullptr, false);
        }
        sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, g.id);
        const bool exists = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (exists) return error_body(400, "Group name already exists", status, nullptr, false);
        g.name = name;
      }
    }
    if (description_present) {
      g.description = description;
      g.has_description = true;
    }
    bool perms_present = false;
    std::vector<std::string> perms;
    if (!read_optional_string_list(body, "permissions", &perms, &perms_present)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    if (perms_present) {
      if (g.is_system) return error_body(400, "Cannot modify permissions of system groups", status, nullptr, false);
      std::vector<std::string> invalid;
      if (!validate_permissions_list(perms, &invalid)) {
        const std::string detail = "Invalid permissions: " + join_strings(invalid, ", ");
        return error_body(400, detail.c_str(), status, nullptr, false);
      }
      g.permissions = perms;
    }
    bool restrict_printers = g.restrict_printers;
    bool restrict_filaments = g.restrict_filaments;
    if (!read_optional_bool(body, "restrict_printers", &restrict_printers) ||
        !read_optional_bool(body, "restrict_filaments", &restrict_filaments)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    if (restrict_printers && g.is_admin_group() && !g.restrict_printers) {
      return error_body(400, "Administrators always see every printer", status, nullptr, false);
    }
    if (restrict_filaments && g.is_admin_group() && !g.restrict_filaments) {
      return error_body(400, "Administrators can always use every filament", status, nullptr, false);
    }
    g.restrict_printers = restrict_printers;
    g.restrict_filaments = restrict_filaments;

    bool printer_ids_present = false;
    std::vector<int64_t> printer_ids;
    if (!read_optional_int_list(body, "printer_ids", &printer_ids, &printer_ids_present)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    if (printer_ids_present) {
      std::vector<int64_t> missing;
      if (!printers_exist_locked(printer_ids, &missing)) {
        const std::string detail = "Invalid printers: " + join_ints(missing, ", ");
        return error_body(400, detail.c_str(), status, nullptr, false);
      }
    }
    bool locations_present = false;
    std::vector<std::string> locations;
    if (!read_optional_string_list(body, "locations", &locations, &locations_present)) {
      return error_body(422, "Invalid request", status, nullptr, false);
    }
    std::vector<std::string> clean_locs;
    if (locations_present) {
      bool too_long = false;
      if (!clean_locations(locations, &clean_locs, &too_long)) {
        return error_body(400, "Location names are at most 100 characters", status, nullptr, false);
      }
    }
    if (mode_present) {
      if (mode != "allow" && mode != "block") return error_body(422, "Invalid request", status, nullptr, false);
      g.filament_rule_mode = mode;
    }
    bool rules_present = !is_null_or_missing(field(body, "filament_rules"));
    if (rules_present) {
      bool invalid = false;
      if (!clean_filament_rules(field(body, "filament_rules"), &g.filament_rules_json, &invalid)) {
        return error_body(422, "Invalid request", status, nullptr, false);
      }
    }

    cJSON *perms_arr = cJSON_CreateArray();
    for (const auto &p : g.permissions) cJSON_AddItemToArray(perms_arr, cJSON_CreateString(p.c_str()));
    const std::string perms_json = json_array_to_string(perms_arr);
    cJSON_Delete(perms_arr);

    const char *sql =
        "UPDATE groups SET name=?1, description=?2, permissions=?3, restrict_printers=?4, restrict_filaments=?5, "
        "filament_rule_mode=?6, filament_rules=?7, updated_at=CURRENT_TIMESTAMP WHERE id=?8;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to update group", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, g.name.c_str(), static_cast<int>(g.name.size()), SQLITE_TRANSIENT);
    if (g.has_description) {
      sqlite3_bind_text(st, 2, g.description.c_str(), static_cast<int>(g.description.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 2);
    }
    sqlite3_bind_text(st, 3, perms_json.c_str(), static_cast<int>(perms_json.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, g.restrict_printers ? 1 : 0);
    sqlite3_bind_int(st, 5, g.restrict_filaments ? 1 : 0);
    sqlite3_bind_text(st, 6, g.filament_rule_mode.c_str(), static_cast<int>(g.filament_rule_mode.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 7, g.filament_rules_json.c_str(), static_cast<int>(g.filament_rules_json.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 8, g.id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to update group", status, nullptr, false);
    if (printer_ids_present) replace_group_printers_locked(g.id, printer_ids);
    if (locations_present) replace_group_locations_locked(g.id, clean_locs);
  }
  return bam_groups_get_json(group_id, status);
}

cJSON *bam_groups_delete_json(int64_t group_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    GroupRow g;
    if (!load_group_by_id_locked(group_id, g)) return error_body(404, "Group not found", status, nullptr, false);
    if (g.is_system) return error_body(400, "Cannot delete system groups", status, nullptr, false);
    const char *stmts[] = {
        "DELETE FROM group_printers WHERE group_id = ?1;",
        "DELETE FROM group_locations WHERE group_id = ?1;",
        "DELETE FROM user_groups WHERE group_id = ?1;",
        "DELETE FROM groups WHERE id = ?1;",
    };
    for (const char *sql : stmts) {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        return error_body(500, "Failed to delete group", status, nullptr, false);
      }
      sqlite3_bind_int64(st, 1, group_id);
      const bool ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!ok) return error_body(500, "Failed to delete group", status, nullptr, false);
    }
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}

cJSON *bam_groups_add_user_json(int64_t group_id, int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    GroupRow g;
    if (!load_group_by_id_locked(group_id, g)) return error_body(404, "Group not found", status, nullptr, false);
    UserRow u;
    if (!load_user_by_id_locked(user_id, u)) return error_body(404, "User not found", status, nullptr, false);
    if (is_group_member_locked(group_id, user_id)) {
      return error_body(400, "User is already in this group", status, nullptr, false);
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?1, ?2);", -1, &st,
                           nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to add user to group", status, nullptr, false);
    }
    sqlite3_bind_int64(st, 1, user_id);
    sqlite3_bind_int64(st, 2, group_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to add user to group", status, nullptr, false);
    if (g.is_admin_group()) {
      if (sqlite3_prepare_v2(db, "UPDATE users SET role='admin', updated_at=CURRENT_TIMESTAMP WHERE id=?1;", -1, &st,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, user_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
    }
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}

cJSON *bam_groups_remove_user_json(int64_t group_id, int64_t user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    GroupRow g;
    if (!load_group_by_id_locked(group_id, g)) return error_body(404, "Group not found", status, nullptr, false);
    UserRow u;
    if (!load_user_by_id_locked(user_id, u)) return error_body(404, "User not found", status, nullptr, false);
    if (!is_group_member_locked(group_id, user_id)) {
      return error_body(400, "User is not in this group", status, nullptr, false);
    }
    if (g.is_admin_group()) {
      if (u.is_active && !other_active_admin_locked(u.id)) {
        return error_body(400, "Cannot remove admin rights from the last admin user", status, nullptr, false);
      }
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM user_groups WHERE user_id = ?1 AND group_id = ?2;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return error_body(500, "Failed to remove user from group", status, nullptr, false);
    }
    sqlite3_bind_int64(st, 1, user_id);
    sqlite3_bind_int64(st, 2, group_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to remove user from group", status, nullptr, false);
    if (g.is_admin_group()) {
      if (sqlite3_prepare_v2(db, "UPDATE users SET role='user', updated_at=CURRENT_TIMESTAMP WHERE id=?1;", -1, &st,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, user_id);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
    }
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}

}  // extern "C"

namespace bamauth {

namespace {

void load_user_printer_scope_locked(int64_t user_id, bool *unrestricted, std::vector<int64_t> *ids) {
  if (unrestricted != nullptr) *unrestricted = false;
  if (ids != nullptr) ids->clear();
  if (user_id <= 0) return;
  UserRow user;
  if (!load_user_by_id_locked(user_id, user) || !user.is_active) return;
  if (user.is_admin()) {
    if (unrestricted != nullptr) *unrestricted = true;
    return;
  }
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  std::vector<int64_t> restricted;
  sqlite3_stmt *st = nullptr;
  const char *gsql =
      "SELECT g.id FROM groups g JOIN user_groups ug ON ug.group_id = g.id "
      "WHERE ug.user_id = ?1 AND g.restrict_printers = 1;";
  if (sqlite3_prepare_v2(db, gsql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, user_id);
    while (sqlite3_step(st) == SQLITE_ROW) restricted.push_back(sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
  }
  if (restricted.empty()) {
    if (unrestricted != nullptr) *unrestricted = true;
    return;
  }
  std::set<int64_t> allowed;
  std::string marks;
  for (size_t i = 0; i < restricted.size(); i++) marks += (i == 0 ? "?" : ",?");
  const auto collect = [&](const std::string &sql) {
    sqlite3_stmt *q = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &q, nullptr) != SQLITE_OK) return;
    int idx = 1;
    for (int64_t gid : restricted) sqlite3_bind_int64(q, idx++, gid);
    while (sqlite3_step(q) == SQLITE_ROW) allowed.insert(sqlite3_column_int64(q, 0));
    sqlite3_finalize(q);
  };
  collect("SELECT DISTINCT printer_id FROM group_printers WHERE group_id IN (" + marks + ");");
  collect("SELECT DISTINCT p.id FROM printers p JOIN group_locations gl ON gl.location = p.location "
          "WHERE gl.group_id IN (" + marks + ");");
  if (ids != nullptr) ids->assign(allowed.begin(), allowed.end());
}

}  // namespace

bool printer_scope_ids_locked_impl(const bam_auth_caller_t *caller, bool *unrestricted,
                                   std::vector<int64_t> *ids) {
  if (unrestricted != nullptr) *unrestricted = false;
  if (ids != nullptr) ids->clear();
  if (caller == nullptr || !caller->auth_enabled) {
    if (unrestricted != nullptr) *unrestricted = true;
    return true;
  }
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return true;
  if (caller->via_api_key) {
    if (!caller->has_api_key || caller->api_key_id <= 0) return true;
    ApiKeyRow key;
    if (!load_api_key_by_id_locked(caller->api_key_id, key)) return true;
    const bool key_unrestricted = !key.has_printer_ids;
    std::set<int64_t> key_ids;
    if (!key_unrestricted) {
      cJSON *arr = cJSON_ParseWithLength(key.printer_ids_json.c_str(),
                                         static_cast<int>(key.printer_ids_json.size()));
      if (arr != nullptr && cJSON_IsArray(arr)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, arr) {
          if (item != nullptr && cJSON_IsNumber(item) && std::isfinite(item->valuedouble) &&
              std::floor(item->valuedouble) == item->valuedouble) {
            key_ids.insert(static_cast<int64_t>(item->valuedouble));
          }
        }
      }
      if (arr != nullptr) cJSON_Delete(arr);
    }
    bool owner_unrestricted = true;
    std::vector<int64_t> owner_ids;
    if (key.has_owner) load_user_printer_scope_locked(key.user_id, &owner_unrestricted, &owner_ids);
    if (key_unrestricted) {
      if (owner_unrestricted) {
        if (unrestricted != nullptr) *unrestricted = true;
        return true;
      }
      if (ids != nullptr) *ids = owner_ids;
      return true;
    }
    if (!owner_unrestricted) {
      const std::set<int64_t> owner_set(owner_ids.begin(), owner_ids.end());
      std::set<int64_t> inter;
      for (int64_t pid : key_ids) {
        if (owner_set.count(pid) != 0) inter.insert(pid);
      }
      key_ids.swap(inter);
    }
    if (ids != nullptr) ids->assign(key_ids.begin(), key_ids.end());
    return true;
  }
  if (caller->via_jwt) {
    if (caller->is_admin) {
      if (unrestricted != nullptr) *unrestricted = true;
      return true;
    }
    load_user_printer_scope_locked(caller->user_id, unrestricted, ids);
    return true;
  }
  return true;
}

bool caller_has_permission_impl(const bam_auth_caller_t *caller, const char *permission) {
  if (caller == nullptr || !caller->auth_enabled) return true;
  if (caller->via_api_key) return false;
  if (caller->is_admin) return true;
  if (permission == nullptr) return false;
  DbLock lock;
  UserRow user;
  if (!load_user_by_id_locked(caller->user_id, user) || !user.is_active) return false;
  return user.is_admin() || user.has_permission(permission);
}

void drop_printers_from_api_keys_impl(const int64_t *printer_ids, size_t count) {
  if (printer_ids == nullptr || count == 0) return;
  const std::set<int64_t> gone(printer_ids, printer_ids + count);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  std::vector<std::pair<int64_t, std::string>> rows;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, printer_ids FROM api_keys WHERE printer_ids IS NOT NULL;", -1, &st,
                         nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char *txt = sqlite3_column_text(st, 1);
      const int len = sqlite3_column_bytes(st, 1);
      rows.emplace_back(sqlite3_column_int64(st, 0),
                        txt != nullptr ? std::string(reinterpret_cast<const char *>(txt), static_cast<size_t>(len))
                                       : std::string());
    }
    sqlite3_finalize(st);
  }
  for (const auto &kv : rows) {
    cJSON *arr = cJSON_ParseWithLength(kv.second.c_str(), static_cast<int>(kv.second.size()));
    if (arr == nullptr) continue;
    if (!cJSON_IsArray(arr)) {
      cJSON_Delete(arr);
      continue;
    }
    std::vector<int64_t> kept;
    bool changed = false;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, arr) {
      if (item == nullptr || !cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) ||
          std::floor(item->valuedouble) != item->valuedouble) {
        continue;
      }
      const int64_t pid = static_cast<int64_t>(item->valuedouble);
      if (gone.count(pid) != 0) changed = true;
      else kept.push_back(pid);
    }
    cJSON_Delete(arr);
    if (!changed) continue;
    std::string updated = "[";
    for (size_t i = 0; i < kept.size(); i++) {
      if (i != 0) updated += ",";
      updated += std::to_string(kept[i]);
    }
    updated += "]";
    sqlite3_stmt *us = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE api_keys SET printer_ids = ?1 WHERE id = ?2;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(us, 1, updated.c_str(), static_cast<int>(updated.size()), SQLITE_TRANSIENT);
      sqlite3_bind_int64(us, 2, kv.first);
      sqlite3_step(us);
      sqlite3_finalize(us);
    }
  }
}

bool printer_scope_for_principal_impl(const char *username, int64_t api_key_id, bool *unrestricted,
                                      std::vector<int64_t> *ids) {
  if (unrestricted != nullptr) *unrestricted = false;
  if (ids != nullptr) ids->clear();
  if (!is_auth_enabled_locked()) {
    if (unrestricted != nullptr) *unrestricted = true;
    return true;
  }
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return true;
  if (api_key_id > 0) {
    ApiKeyRow key;
    if (!load_api_key_by_id_locked(api_key_id, key) || !key.enabled || api_key_expired_locked(key)) return true;
    const bool key_unrestricted = !key.has_printer_ids;
    std::set<int64_t> key_ids;
    if (!key_unrestricted) {
      cJSON *arr = cJSON_ParseWithLength(key.printer_ids_json.c_str(),
                                         static_cast<int>(key.printer_ids_json.size()));
      if (arr != nullptr && cJSON_IsArray(arr)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, arr) {
          if (item != nullptr && cJSON_IsNumber(item) && std::isfinite(item->valuedouble) &&
              std::floor(item->valuedouble) == item->valuedouble) {
            key_ids.insert(static_cast<int64_t>(item->valuedouble));
          }
        }
      }
      if (arr != nullptr) cJSON_Delete(arr);
    }
    bool owner_unrestricted = true;
    std::vector<int64_t> owner_ids;
    if (key.has_owner) {
      UserRow owner;
      if (!load_user_by_id_locked(key.user_id, owner) || !owner.is_active) return true;
      if (!owner.is_admin()) load_user_printer_scope_locked(key.user_id, &owner_unrestricted, &owner_ids);
    }
    if (key_unrestricted) {
      if (owner_unrestricted) {
        if (unrestricted != nullptr) *unrestricted = true;
        return true;
      }
      if (ids != nullptr) *ids = owner_ids;
      return true;
    }
    if (!owner_unrestricted) {
      const std::set<int64_t> owner_set(owner_ids.begin(), owner_ids.end());
      std::set<int64_t> inter;
      for (int64_t pid : key_ids) {
        if (owner_set.count(pid) != 0) inter.insert(pid);
      }
      key_ids.swap(inter);
    }
    if (ids != nullptr) ids->assign(key_ids.begin(), key_ids.end());
    return true;
  }
  if (username != nullptr && username[0] != '\0') {
    UserRow user;
    if (!load_user_by_username_locked(username, user) || !user.is_active) return true;
    if (user.is_admin()) {
      if (unrestricted != nullptr) *unrestricted = true;
      return true;
    }
    load_user_printer_scope_locked(user.id, unrestricted, ids);
    return true;
  }
  return true;
}

bool filament_scope_allows_locked(int64_t user_id, const char *filament_type, const char *filament_id) {
  if (user_id <= 0 || !is_auth_enabled_locked()) return true;
  const std::string ftype = filament_type != nullptr ? filament_type : "";
  const std::string fid = filament_id != nullptr ? filament_id : "";
  const bool identifiable = !trim_copy(ftype).empty() || !trim_copy(fid).empty();
  UserRow user;
  if (!load_user_by_id_locked(user_id, user) || !user.is_active) return !identifiable;
  if (user.is_admin()) return true;
  const std::vector<FilamentPolicyInfo> policies = user_filament_policies(user);
  if (policies.empty()) return true;
  if (!identifiable) return true;
  for (const auto &policy : policies) {
    if (filament_policy_allows(policy, ftype, fid)) return true;
  }
  return false;
}

bool filament_scope_restricted_locked(int64_t user_id) {
  if (user_id <= 0 || !is_auth_enabled_locked()) return false;
  UserRow user;
  if (!load_user_by_id_locked(user_id, user) || !user.is_active) return true;
  return user_has_filament_restrictions(user);
}

}  // namespace bamauth

bool bam_auth_printer_scope_ids_locked(const bam_auth_caller_t *caller, bool *unrestricted,
                                       std::vector<int64_t> *ids) {
  return bamauth::printer_scope_ids_locked_impl(caller, unrestricted, ids);
}

bool bam_auth_printer_scope_ids(const bam_auth_caller_t *caller, bool *unrestricted,
                                std::vector<int64_t> *ids) {
  bamauth::DbLock lock;
  return bamauth::printer_scope_ids_locked_impl(caller, unrestricted, ids);
}

bool bam_auth_caller_has_permission(const bam_auth_caller_t *caller, const char *permission) {
  return bamauth::caller_has_permission_impl(caller, permission);
}

void bam_auth_drop_printers_from_api_keys(const int64_t *printer_ids, size_t count) {
  bamauth::drop_printers_from_api_keys_impl(printer_ids, count);
}

bool bam_auth_printer_scope_ids_for_principal(const char *username, int64_t api_key_id, bool *unrestricted,
                                              std::vector<int64_t> *ids) {
  bamauth::DbLock lock;
  return bamauth::printer_scope_for_principal_impl(username, api_key_id, unrestricted, ids);
}

bool bam_auth_filament_scope_allows(int64_t user_id, const char *filament_type, const char *filament_id) {
  bamauth::DbLock lock;
  return bamauth::filament_scope_allows_locked(user_id, filament_type, filament_id);
}

bool bam_auth_filament_scope_restricted(int64_t user_id) {
  bamauth::DbLock lock;
  return bamauth::filament_scope_restricted_locked(user_id);
}

extern "C" bool bam_auth_authorize_notification_send(const char *authorization, const char *x_api_key,
                                                     bam_auth_caller_t *caller_out, int *status, bool *www_auth,
                                                     char *detail, size_t detail_len) {
  using namespace bamauth;
  bam_auth_caller_t caller = {};
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (detail != nullptr && detail_len > 0) detail[0] = '\0';
  if (caller_out != nullptr) *caller_out = caller;
  if (!s_initialized) return fail(503, kStorageNotReadyDetail, false, status, www_auth, detail, detail_len);

  bool auth_enabled = false;
  {
    DbLock lock;
    auth_enabled = is_auth_enabled_locked();
  }
  caller.auth_enabled = auth_enabled;
  if (!auth_enabled) {
    if (caller_out != nullptr) *caller_out = caller;
    return true;
  }

  ApiKeyRow key;
  UserRow owner;
  bool has_owner = false;
  bool via_key = false;
  if (x_api_key != nullptr && x_api_key[0] != '\0') {
    const ApiKeyStatus ks = api_key_authenticate(x_api_key, key, &owner, &has_owner);
    if (ks == ApiKeyStatus::Ok) {
      via_key = true;
    } else if (ks == ApiKeyStatus::OwnerInactive) {
      return fail(403, "API key owner is deactivated or no longer exists", false, status, www_auth, detail,
                  detail_len);
    }
  }
  UserRow user;
  bool have_user = false;
  if (!via_key) {
    std::string token;
    if (!extract_bearer(authorization, token)) {
      return fail(401, "Authentication required", true, status, www_auth, detail, detail_len);
    }
    if (token.rfind("bb_", 0) == 0) {
      const ApiKeyStatus ks = api_key_authenticate(token, key, &owner, &has_owner);
      if (ks == ApiKeyStatus::Ok) {
        via_key = true;
      } else if (ks == ApiKeyStatus::OwnerInactive) {
        return fail(403, "API key owner is deactivated or no longer exists", false, status, www_auth, detail,
                    detail_len);
      } else {
        return fail(401, "Invalid API key", true, status, www_auth, detail, detail_len);
      }
    } else {
      JwtClaims claims;
      if (!jwt_decode_verify(token, claims) || now_utc() >= claims.exp) {
        return fail(401, "Could not validate credentials", true, status, www_auth, detail, detail_len);
      }
      DbLock lock;
      if (is_jti_revoked_locked(claims.jti) || !load_user_by_username_locked(claims.sub, user) || !user.is_active ||
          !token_is_fresh(claims.iat, user)) {
        return fail(401, "Could not validate credentials", true, status, www_auth, detail, detail_len);
      }
      have_user = true;
    }
  }

  if (via_key) {
    caller.via_api_key = true;
    caller.has_api_key = true;
    caller.api_key_id = key.id;
    if (has_owner) {
      caller.has_user = true;
      caller.user_id = owner.id;
      snprintf(caller.username, sizeof(caller.username), "%s", owner.username.c_str());
      caller.is_admin = false;
    } else {
      const std::string name = "api-key:" + key.key_prefix;
      snprintf(caller.username, sizeof(caller.username), "%s", name.c_str());
      caller.is_admin = false;
    }
    if (!key.can_send_notifications) {
      return fail(403, "API key does not have 'can_send_notifications' permission", false, status, www_auth, detail,
                  detail_len);
    }
    if (has_owner && !owner.has_permission("notifications:update")) {
      return fail(403, "API key owner does not have 'notifications:update' permission", false, status, www_auth,
                  detail, detail_len);
    }
  } else if (have_user) {
    caller.via_jwt = true;
    caller.has_user = true;
    caller.user_id = user.id;
    snprintf(caller.username, sizeof(caller.username), "%s", user.username.c_str());
    caller.is_admin = user.is_admin();
    if (!user.has_permission("notifications:update")) {
      return fail(403, "Missing required permissions: notifications:update", false, status, www_auth, detail,
                  detail_len);
    }
  }
  if (caller_out != nullptr) *caller_out = caller;
  return true;
}
