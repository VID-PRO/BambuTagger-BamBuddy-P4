// Phase 2c maintenance tracking: maintenance types, per-printer tasks, resets
// (history + audit log), log management, summary and print-hours offset.
// Subset of upstream models/maintenance.py + api/routes/maintenance.py;
// see docs/MAINTENANCE.md for the contract and deviations.

#include "bam_maintenance.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "bam_auth_internal.h"

namespace {

using namespace bamauth;

constexpr const char *kMaintTag = "bam_maintenance";
constexpr size_t kNotesMax = 10000;

// Printer scope (#1727) resolved with the storage lock held.
struct MaintScope {
  bool unrestricted = false;
  std::vector<int64_t> ids;

  void load_locked(const bam_auth_caller_t *caller) {
    bool flag = false;
    std::vector<int64_t> raw;
    if (!bam_auth_printer_scope_ids_locked(caller, &flag, &raw)) {
      flag = false;
      raw.clear();
    }
    if (flag) {
      unrestricted = true;
      ids.clear();
      return;
    }
    std::sort(raw.begin(), raw.end());
    raw.erase(std::unique(raw.begin(), raw.end()), raw.end());
    unrestricted = false;
    ids = std::move(raw);
  }
  bool allows_id(int64_t printer_id) const {
    return unrestricted || std::binary_search(ids.begin(), ids.end(), printer_id);
  }
};

const cJSON *field(const cJSON *obj, const char *key) { return cJSON_GetObjectItemCaseSensitive(obj, key); }

bool read_str_field(const cJSON *body, const char *key, std::string *out, bool *present, bool *was_null,
                    size_t max_len) {
  const cJSON *it = field(body, key);
  if (it == nullptr) return true;
  if (cJSON_IsNull(it)) {
    if (was_null != nullptr) *was_null = true;
    return true;
  }
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string value = it->valuestring;
  if (value.size() > max_len) return false;
  *out = value;
  if (present != nullptr) *present = true;
  return true;
}

bool read_bool_field(const cJSON *body, const char *key, bool *out, bool *present) {
  const cJSON *it = field(body, key);
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!cJSON_IsBool(it)) return false;
  *out = cJSON_IsTrue(it);
  if (present != nullptr) *present = true;
  return true;
}

bool read_num_field(const cJSON *body, const char *key, double *out, bool *present, bool *was_null) {
  const cJSON *it = field(body, key);
  if (it == nullptr) return true;
  if (cJSON_IsNull(it)) {
    if (was_null != nullptr) *was_null = true;
    return true;
  }
  if (!cJSON_IsNumber(it) || !std::isfinite(it->valuedouble)) return false;
  *out = it->valuedouble;
  if (present != nullptr) *present = true;
  return true;
}

inline std::string col_str(sqlite3_stmt *st, int idx) {
  const unsigned char *t = sqlite3_column_text(st, idx);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, idx)))
                      : std::string();
}
inline bool col_has(sqlite3_stmt *st, int idx) { return sqlite3_column_type(st, idx) != SQLITE_NULL; }

inline cJSON *status_error(int code, const char *detail, int *status) {
  return error_body(code, detail, status, nullptr, false);
}

bool valid_interval_type(const std::string &v) {
  return v == "hours" || v == "days" || v == "prints" || v == "grams";
}

void add_iso_or_null(cJSON *obj, const char *name, bool has, const std::string &value) {
  if (has && !value.empty()) {
    cJSON_AddStringToObject(obj, name, to_iso_datetime(value).c_str());
  } else {
    cJSON_AddNullToObject(obj, name);
  }
}

void add_nullable_str(cJSON *obj, const char *name, bool has, const std::string &value) {
  if (has) {
    cJSON_AddStringToObject(obj, name, value.c_str());
  } else {
    cJSON_AddNullToObject(obj, name);
  }
}

void add_nullable_num(cJSON *obj, const char *name, bool has, double value) {
  if (has) {
    cJSON_AddNumberToObject(obj, name, value);
  } else {
    cJSON_AddNullToObject(obj, name);
  }
}

// ---- rows ------------------------------------------------------------------

struct TypeRow {
  int64_t id = 0;
  std::string name, description, interval_type = "hours", icon, wiki_url, created_at;
  bool has_description = false, has_icon = false, has_wiki = false, is_system = false, is_deleted = false;
  double default_interval_hours = 100.0;
};

constexpr const char *kTypeCols =
    "id, name, description, default_interval_hours, interval_type, icon, wiki_url, is_system, is_deleted, created_at";

void load_type_row(sqlite3_stmt *st, TypeRow &t) {
  t = TypeRow{};
  t.id = sqlite3_column_int64(st, 0);
  t.name = col_str(st, 1);
  t.has_description = col_has(st, 2);
  t.description = col_str(st, 2);
  t.default_interval_hours = sqlite3_column_double(st, 3);
  t.interval_type = col_str(st, 4);
  if (t.interval_type.empty()) t.interval_type = "hours";
  t.has_icon = col_has(st, 5);
  t.icon = col_str(st, 5);
  t.has_wiki = col_has(st, 6);
  t.wiki_url = col_str(st, 6);
  t.is_system = sqlite3_column_int(st, 7) != 0;
  t.is_deleted = sqlite3_column_int(st, 8) != 0;
  t.created_at = col_str(st, 9);
}

bool load_type_by_id_locked(int64_t id, TypeRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kTypeCols + " FROM maintenance_types WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_type_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *type_to_json(const TypeRow &t) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "name", t.name.c_str());
  add_nullable_str(o, "description", t.has_description, t.description);
  cJSON_AddNumberToObject(o, "default_interval_hours", t.default_interval_hours);
  cJSON_AddStringToObject(o, "interval_type", t.interval_type.c_str());
  add_nullable_str(o, "icon", t.has_icon, t.icon);
  add_nullable_str(o, "wiki_url", t.has_wiki, t.wiki_url);
  cJSON_AddNumberToObject(o, "id", static_cast<double>(t.id));
  cJSON_AddBoolToObject(o, "is_system", t.is_system);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(t.created_at).c_str());
  return o;
}

struct MaintPrinter {
  int64_t id = 0;
  std::string name, model, created_at;
  bool has_model = false, is_active = true;
  int64_t runtime_seconds = 0, print_count = 0;
  double print_hours_offset = 0.0, filament_grams_total = 0.0;
};

bool load_maint_printer_locked(int64_t id, MaintPrinter &p) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, name, model, runtime_seconds, print_hours_offset, print_count, filament_grams_total, is_active, "
      "created_at FROM printers WHERE id = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    p = MaintPrinter{};
    p.id = sqlite3_column_int64(st, 0);
    p.name = col_str(st, 1);
    p.has_model = col_has(st, 2);
    p.model = col_str(st, 2);
    p.runtime_seconds = sqlite3_column_int64(st, 3);
    p.print_hours_offset = sqlite3_column_double(st, 4);
    p.print_count = sqlite3_column_int64(st, 5);
    p.filament_grams_total = sqlite3_column_double(st, 6);
    p.is_active = sqlite3_column_int(st, 7) != 0;
    p.created_at = col_str(st, 8);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

double printer_total_hours(const MaintPrinter &p) {
  return static_cast<double>(p.runtime_seconds) / 3600.0 + p.print_hours_offset;
}

struct ItemRow {
  int64_t id = 0, printer_id = 0, maintenance_type_id = 0;
  bool has_custom_hours = false, has_custom_type = false, enabled = true, has_last_at = false;
  double custom_hours = 0.0, last_performed_hours = 0.0, last_performed_grams = 0.0;
  std::string custom_type, last_performed_at, created_at, updated_at;
  int64_t last_performed_prints = 0;
};

constexpr const char *kItemCols =
    "id, printer_id, maintenance_type_id, custom_interval_hours, custom_interval_type, enabled, last_performed_at, "
    "last_performed_hours, last_performed_prints, last_performed_grams, created_at, updated_at";

void load_item_row(sqlite3_stmt *st, ItemRow &i) {
  i = ItemRow{};
  i.id = sqlite3_column_int64(st, 0);
  i.printer_id = sqlite3_column_int64(st, 1);
  i.maintenance_type_id = sqlite3_column_int64(st, 2);
  i.has_custom_hours = col_has(st, 3);
  i.custom_hours = sqlite3_column_double(st, 3);
  i.has_custom_type = col_has(st, 4);
  i.custom_type = col_str(st, 4);
  i.enabled = sqlite3_column_int(st, 5) != 0;
  i.has_last_at = col_has(st, 6);
  i.last_performed_at = col_str(st, 6);
  i.last_performed_hours = sqlite3_column_double(st, 7);
  i.last_performed_prints = sqlite3_column_int64(st, 8);
  i.last_performed_grams = sqlite3_column_double(st, 9);
  i.created_at = col_str(st, 10);
  i.updated_at = col_str(st, 11);
}

bool load_item_by_id_locked(int64_t id, ItemRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kItemCols + " FROM printer_maintenance WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_item_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *item_response_locked(const ItemRow &it) {
  TypeRow type;
  const bool has_type = load_type_by_id_locked(it.maintenance_type_id, type);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(it.id));
  cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(it.printer_id));
  cJSON_AddNumberToObject(o, "maintenance_type_id", static_cast<double>(it.maintenance_type_id));
  cJSON *t = has_type ? type_to_json(type) : cJSON_CreateObject();
  cJSON_AddItemToObject(o, "maintenance_type", t != nullptr ? t : cJSON_CreateNull());
  add_nullable_num(o, "custom_interval_hours", it.has_custom_hours, it.custom_hours);
  cJSON_AddBoolToObject(o, "enabled", it.enabled);
  add_iso_or_null(o, "last_performed_at", it.has_last_at, it.last_performed_at);
  cJSON_AddNumberToObject(o, "last_performed_hours", it.last_performed_hours);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(it.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(it.updated_at).c_str());
  return o;
}

// ---- default types ---------------------------------------------------------

struct DefaultType {
  const char *name;
  const char *description;
  double hours;
  const char *icon;
};

constexpr DefaultType kDefaults[] = {
    {"Clean Carbon Rods", "Wipe carbon rods with a dry cloth", 100.0, "Sparkles"},
    {"Lubricate Steel Rods", "Apply lubricant to steel rods for smooth motion", 50.0, "Droplet"},
    {"Clean Steel Rods", "Wipe steel rods with a dry cloth", 100.0, "Sparkles"},
    {"Lubricate Linear Rails", "Apply lubricant to linear rails for smooth motion", 50.0, "Droplet"},
    {"Clean Linear Rails", "Wipe linear rails with a dry cloth to remove dust and debris", 100.0, "Sparkles"},
    {"Clean Nozzle/Hotend", "Clean nozzle exterior and perform cold pull if needed", 100.0, "Flame"},
    {"Check Belt Tension", "Verify and adjust belt tension for X/Y axes", 200.0, "Ruler"},
    {"Clean Build Plate", "Deep clean build plate with IPA or soap", 25.0, "Square"},
    {"Check PTFE Tube", "Inspect PTFE tube for wear or discoloration", 500.0, "Cable"},
};

void ensure_default_types_locked() {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  for (const auto &d : kDefaults) {
    sqlite3_stmt *st = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM maintenance_types WHERE is_system = 1 AND name = ?1 LIMIT 1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, d.name, -1, SQLITE_TRANSIENT);
      exists = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
    if (exists) continue;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO maintenance_types (name, description, default_interval_hours, interval_type, "
                           "icon, wiki_url, is_system, is_deleted, created_at) "
                           "VALUES (?1, ?2, ?3, 'hours', ?4, NULL, 1, 0, CURRENT_TIMESTAMP);",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, d.name, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, d.description, -1, SQLITE_TRANSIENT);
      sqlite3_bind_double(st, 3, d.hours);
      sqlite3_bind_text(st, 4, d.icon, -1, SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
}

// ---- status computation ----------------------------------------------------

struct StatusValues {
  double interval_hours = 100.0;
  std::string interval_type = "hours";
  bool enabled = true;
  double hours_since = 0.0, hours_until = 0.0;
  bool has_days = false;
  double days_since = 0.0, days_until = 0.0;
  bool has_count = false;
  double count_since = 0.0, count_until = 0.0;
  bool is_due = false, is_warning = false;
  bool has_last_at = false;
  std::string last_performed_at;
};

StatusValues compute_status(const TypeRow &type, const ItemRow &item, const MaintPrinter &printer, double total_hours,
                            int64_t now_epoch, bool after_reset) {
  StatusValues s;
  const bool custom_hours_used = item.has_custom_hours && item.custom_hours != 0.0;
  s.interval_hours = custom_hours_used ? item.custom_hours : type.default_interval_hours;
  s.interval_type = (item.has_custom_type && !item.custom_type.empty()) ? item.custom_type : type.interval_type;
  if (s.interval_type.empty()) s.interval_type = "hours";
  s.enabled = item.enabled;
  s.has_last_at = item.has_last_at;
  s.last_performed_at = item.has_last_at ? to_iso_datetime(item.last_performed_at) : "";
  const double hours_since = after_reset ? 0.0 : total_hours - item.last_performed_hours;
  s.hours_since = hours_since;
  if (after_reset) {
    s.hours_until = s.interval_type == "hours" ? s.interval_hours : 0.0;
    if (s.interval_type == "days") {
      s.has_days = true;
      s.days_since = 0.0;
      s.days_until = s.interval_hours;
    }
    if (s.interval_type == "prints" || s.interval_type == "grams") {
      s.has_count = true;
      s.count_since = 0.0;
      s.count_until = s.interval_hours;
    }
    s.is_due = false;
    s.is_warning = false;
    return s;
  }
  if (s.interval_type == "prints" || s.interval_type == "grams") {
    s.has_count = true;
    if (s.interval_type == "prints") {
      s.count_since = static_cast<double>(printer.print_count - item.last_performed_prints);
    } else {
      s.count_since = printer.filament_grams_total - item.last_performed_grams;
    }
    s.count_until = s.interval_hours - s.count_since;
    s.is_due = s.count_until <= 0.0;
    s.is_warning = s.count_until <= s.interval_hours * 0.1 && !s.is_due;
    s.hours_until = 0.0;
    return s;
  }
  if (s.interval_type == "days") {
    s.has_days = true;
    if (item.has_last_at) {
      int64_t performed = 0;
      if (parse_sqlite_datetime_utc(item.last_performed_at.c_str(), &performed)) {
        s.days_since = static_cast<double>(now_epoch - performed) / 86400.0;
      } else {
        s.days_since = s.interval_hours + 1.0;
      }
    } else {
      s.days_since = s.interval_hours + 1.0;
    }
    s.days_until = s.interval_hours - s.days_since;
    s.is_due = s.days_until <= 0.0;
    s.is_warning = s.days_until <= s.interval_hours * 0.1 && !s.is_due;
    s.hours_until = 0.0;
    return s;
  }
  s.hours_until = s.interval_hours - hours_since;
  s.is_due = s.hours_until <= 0.0;
  s.is_warning = s.hours_until <= s.interval_hours * 0.1 && !s.is_due;
  return s;
}

cJSON *status_to_json(const MaintPrinter &printer, int64_t item_id, const TypeRow &type, const StatusValues &s,
                      double total_hours) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(item_id));
  cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(printer.id));
  cJSON_AddStringToObject(o, "printer_name", printer.name.c_str());
  add_nullable_str(o, "printer_model", printer.has_model, printer.model);
  cJSON_AddNumberToObject(o, "maintenance_type_id", static_cast<double>(type.id));
  cJSON_AddStringToObject(o, "maintenance_type_name", type.name.c_str());
  add_nullable_str(o, "maintenance_type_icon", type.has_icon, type.icon);
  add_nullable_str(o, "maintenance_type_wiki_url", type.has_wiki, type.wiki_url);
  cJSON_AddBoolToObject(o, "enabled", s.enabled);
  cJSON_AddNumberToObject(o, "interval_hours", s.interval_hours);
  cJSON_AddStringToObject(o, "interval_type", s.interval_type.c_str());
  cJSON_AddNumberToObject(o, "current_hours", total_hours);
  cJSON_AddNumberToObject(o, "hours_since_maintenance", s.hours_since);
  cJSON_AddNumberToObject(o, "hours_until_due", s.hours_until);
  add_nullable_num(o, "days_since_maintenance", s.has_days, s.days_since);
  add_nullable_num(o, "days_until_due", s.has_days, s.days_until);
  add_nullable_num(o, "count_since_maintenance", s.has_count, s.count_since);
  add_nullable_num(o, "count_until_due", s.has_count, s.count_until);
  cJSON_AddBoolToObject(o, "is_due", s.is_due);
  cJSON_AddBoolToObject(o, "is_warning", s.is_warning);
  if (s.has_last_at) {
    cJSON_AddStringToObject(o, "last_performed_at", s.last_performed_at.c_str());
  } else {
    cJSON_AddNullToObject(o, "last_performed_at");
  }
  return o;
}

// Creates the default item row for a system type when missing (like upstream
// _get_or_create_maintenance_item) and returns it with its new id.
ItemRow get_or_create_item_locked(const MaintPrinter &printer, const TypeRow &type) {
  ItemRow item;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return item;
  sqlite3_stmt *st = nullptr;
  const std::string sel = std::string("SELECT ") + kItemCols +
                          " FROM printer_maintenance WHERE printer_id = ?1 AND maintenance_type_id = ?2 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sel.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, printer.id);
    sqlite3_bind_int64(st, 2, type.id);
    if (sqlite3_step(st) == SQLITE_ROW) load_item_row(st, item);
    sqlite3_finalize(st);
  }
  if (item.id > 0) return item;
  if (sqlite3_prepare_v2(db,
                         "INSERT INTO printer_maintenance (printer_id, maintenance_type_id, enabled, "
                         "last_performed_hours, last_performed_prints, last_performed_grams, created_at, updated_at) "
                         "VALUES (?1, ?2, 1, 0.0, ?3, ?4, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, printer.id);
    sqlite3_bind_int64(st, 2, type.id);
    sqlite3_bind_int64(st, 3, printer.print_count);
    sqlite3_bind_double(st, 4, printer.filament_grams_total);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  if (sqlite3_prepare_v2(db, sel.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, printer.id);
    sqlite3_bind_int64(st, 2, type.id);
    if (sqlite3_step(st) == SQLITE_ROW) load_item_row(st, item);
    sqlite3_finalize(st);
  }
  return item;
}

std::vector<ItemRow> load_items_for_printer_locked(int64_t printer_id) {
  std::vector<ItemRow> items;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return items;
  const std::string sql =
      std::string("SELECT ") + kItemCols + " FROM printer_maintenance WHERE printer_id = ?1 ORDER BY id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return items;
  sqlite3_bind_int64(st, 1, printer_id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    ItemRow it;
    load_item_row(st, it);
    items.push_back(it);
  }
  sqlite3_finalize(st);
  return items;
}

cJSON *printer_overview_locked(const MaintPrinter &printer, int *status) {
  const double total_hours = printer_total_hours(printer);
  const int64_t now = now_utc();
  sqlite3 *db = bam_storage_db();
  std::vector<ItemRow> existing = load_items_for_printer_locked(printer.id);
  std::vector<TypeRow> types;
  sqlite3_stmt *st = nullptr;
  const std::string sql = std::string("SELECT ") + kTypeCols + " FROM maintenance_types WHERE is_deleted = 0 ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      TypeRow t;
      load_type_row(st, t);
      types.push_back(t);
    }
    sqlite3_finalize(st);
  }
  cJSON *items = cJSON_CreateArray();
  int due_count = 0, warning_count = 0;
  for (const auto &type : types) {
    ItemRow item;
    bool found = false;
    for (const auto &it : existing) {
      if (it.maintenance_type_id == type.id) {
        item = it;
        found = true;
        break;
      }
    }
    if (!found) {
      if (!type.is_system) continue;
      item = get_or_create_item_locked(printer, type);
      if (item.id == 0) continue;
    }
    const StatusValues sv = compute_status(type, item, printer, total_hours, now, false);
    if (item.enabled) {
      if (sv.is_due) due_count++;
      else if (sv.is_warning) warning_count++;
    }
    cJSON *jo = status_to_json(printer, item.id, type, sv, total_hours);
    if (jo != nullptr) cJSON_AddItemToArray(items, jo);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    cJSON_Delete(items);
    return nullptr;
  }
  cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(printer.id));
  cJSON_AddStringToObject(o, "printer_name", printer.name.c_str());
  add_nullable_str(o, "printer_model", printer.has_model, printer.model);
  cJSON_AddNumberToObject(o, "total_print_hours", total_hours);
  cJSON_AddItemToObject(o, "maintenance_items", items);
  cJSON_AddNumberToObject(o, "due_count", due_count);
  cJSON_AddNumberToObject(o, "warning_count", warning_count);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *history_to_json(sqlite3_stmt *st) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
  cJSON_AddNumberToObject(o, "printer_maintenance_id", static_cast<double>(sqlite3_column_int64(st, 1)));
  cJSON_AddStringToObject(o, "performed_at", to_iso_datetime(col_str(st, 2)).c_str());
  cJSON_AddNumberToObject(o, "hours_at_maintenance", sqlite3_column_double(st, 3));
  add_nullable_str(o, "notes", col_has(st, 4), col_str(st, 4));
  return o;
}

cJSON *log_entry_to_json(sqlite3_stmt *st) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
  if (col_has(st, 1)) cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(sqlite3_column_int64(st, 1)));
  else cJSON_AddNullToObject(o, "printer_id");
  cJSON_AddStringToObject(o, "printer_name", col_str(st, 2).c_str());
  if (col_has(st, 3)) cJSON_AddNumberToObject(o, "maintenance_type_id", static_cast<double>(sqlite3_column_int64(st, 3)));
  else cJSON_AddNullToObject(o, "maintenance_type_id");
  cJSON_AddStringToObject(o, "maintenance_type_name", col_str(st, 4).c_str());
  cJSON_AddNumberToObject(o, "hours_at_maintenance", sqlite3_column_double(st, 5));
  add_nullable_str(o, "notes", col_has(st, 6), col_str(st, 6));
  if (col_has(st, 7)) cJSON_AddNumberToObject(o, "performed_by_id", static_cast<double>(sqlite3_column_int64(st, 7)));
  else cJSON_AddNullToObject(o, "performed_by_id");
  add_nullable_str(o, "performed_by_username", col_has(st, 8), col_str(st, 8));
  cJSON_AddStringToObject(o, "performed_at", to_iso_datetime(col_str(st, 9)).c_str());
  return o;
}

constexpr const char *kLogCols =
    "id, printer_id, printer_name, maintenance_type_id, maintenance_type_name, hours_at_maintenance, notes, "
    "performed_by_id, performed_by_username, performed_at";

bool exec_sql_ok(const char *sql) { return exec_sql_locked(sql); }

bool delete_log_entries_with_conditions_locked(const std::string &where, const std::vector<std::string> &binds,
                                               int *deleted_out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  std::vector<int64_t> history_ids;
  std::string sel_history = "SELECT history_id FROM maintenance_log_entries WHERE " + where + ";";
  if (sqlite3_prepare_v2(db, sel_history.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  for (size_t i = 0; i < binds.size(); i++) sqlite3_bind_text(st, static_cast<int>(i + 1), binds[i].c_str(), -1, SQLITE_TRANSIENT);
  while (sqlite3_step(st) == SQLITE_ROW) {
    if (col_has(st, 0)) history_ids.push_back(sqlite3_column_int64(st, 0));
  }
  sqlite3_finalize(st);
  for (int64_t hid : history_ids) {
    if (sqlite3_prepare_v2(db, "DELETE FROM maintenance_history WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, hid);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  std::string del = "DELETE FROM maintenance_log_entries WHERE " + where + ";";
  if (sqlite3_prepare_v2(db, del.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  for (size_t i = 0; i < binds.size(); i++) sqlite3_bind_text(st, static_cast<int>(i + 1), binds[i].c_str(), -1, SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  if (ok && deleted_out != nullptr) *deleted_out = sqlite3_changes(db);
  sqlite3_finalize(st);
  return ok;
}

}  // namespace

extern "C" {

esp_err_t bam_maintenance_init(void) {
  if (bam_storage_db() == nullptr) return ESP_ERR_INVALID_STATE;
  DbLock lock;
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS maintenance_types ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(100) NOT NULL, "
      "description TEXT, "
      "default_interval_hours REAL NOT NULL DEFAULT 100.0, "
      "interval_type VARCHAR(20) NOT NULL DEFAULT 'hours', "
      "icon VARCHAR(50), "
      "wiki_url VARCHAR(500), "
      "is_system BOOLEAN DEFAULT 0, "
      "is_deleted BOOLEAN DEFAULT 0, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE TABLE IF NOT EXISTS printer_maintenance ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "printer_id INTEGER NOT NULL REFERENCES printers (id) ON DELETE CASCADE, "
      "maintenance_type_id INTEGER NOT NULL REFERENCES maintenance_types (id) ON DELETE CASCADE, "
      "custom_interval_hours REAL, "
      "custom_interval_type VARCHAR(20), "
      "enabled BOOLEAN DEFAULT 1, "
      "last_performed_at DATETIME, "
      "last_performed_hours REAL DEFAULT 0.0, "
      "last_performed_prints INTEGER DEFAULT 0, "
      "last_performed_grams REAL DEFAULT 0.0, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "UNIQUE (printer_id, maintenance_type_id));",
      "CREATE TABLE IF NOT EXISTS maintenance_history ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "printer_maintenance_id INTEGER NOT NULL REFERENCES printer_maintenance (id) ON DELETE CASCADE, "
      "performed_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "hours_at_maintenance REAL DEFAULT 0.0, "
      "notes TEXT);",
      "CREATE INDEX IF NOT EXISTS ix_maintenance_history_item ON maintenance_history (printer_maintenance_id);",
      "CREATE TABLE IF NOT EXISTS maintenance_log_entries ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL, "
      "printer_name VARCHAR(255) NOT NULL, "
      "maintenance_type_id INTEGER REFERENCES maintenance_types (id) ON DELETE SET NULL, "
      "maintenance_type_name VARCHAR(100) NOT NULL, "
      "hours_at_maintenance REAL DEFAULT 0.0, "
      "notes TEXT, "
      "performed_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "performed_by_username VARCHAR(100), "
      "performed_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "history_id INTEGER REFERENCES maintenance_history (id) ON DELETE SET NULL);",
      "CREATE INDEX IF NOT EXISTS ix_maintenance_log_printer ON maintenance_log_entries (printer_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '8') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 8 THEN '8' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  ensure_default_types_locked();
  return ESP_OK;
}

// ---- maintenance types -----------------------------------------------------

cJSON *bam_maintenance_types_list_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    ensure_default_types_locked();
    const std::string sql = std::string("SELECT ") + kTypeCols +
                            " FROM maintenance_types WHERE is_deleted = 0 ORDER BY is_system DESC, name;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(bam_storage_db(), sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        TypeRow t;
        load_type_row(st, t);
        cJSON_AddItemToArray(arr, type_to_json(t));
      }
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_maintenance_types_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::string name, description, interval_type = "hours", icon, wiki;
  bool name_p = false, desc_p = false, desc_null = false, it_p = false, icon_p = false, icon_null = false;
  bool wiki_p = false, wiki_null = false;
  double hours = 100.0;
  bool hours_p = false, hours_null = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 100) ||
      !read_str_field(body, "description", &description, &desc_p, &desc_null, 100000) ||
      !read_str_field(body, "interval_type", &interval_type, &it_p, nullptr, 20) ||
      !read_str_field(body, "icon", &icon, &icon_p, &icon_null, 200) ||
      !read_str_field(body, "wiki_url", &wiki, &wiki_p, &wiki_null, 500) ||
      !read_num_field(body, "default_interval_hours", &hours, &hours_p, &hours_null)) {
    return status_error(422, "Invalid request", status);
  }
  if (!name_p || name.empty() || name.size() > 100) return status_error(422, "Invalid request", status);
  if (it_p && !valid_interval_type(interval_type)) return status_error(422, "Invalid request", status);
  if (hours_p && hours < 1.0) return status_error(422, "Invalid request", status);
  if (hours_null) hours = 100.0;
  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "INSERT INTO maintenance_types (name, description, default_interval_hours, interval_type, icon, wiki_url, "
        "is_system, is_deleted, created_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, 0, 0, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return status_error(500, "Failed to create maintenance type", status);
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    if (desc_p && !desc_null) sqlite3_bind_text(st, 2, description.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 2);
    sqlite3_bind_double(st, 3, hours);
    sqlite3_bind_text(st, 4, interval_type.c_str(), -1, SQLITE_TRANSIENT);
    if (icon_p && !icon_null) sqlite3_bind_text(st, 5, icon.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 5);
    if (wiki_p && !wiki_null) sqlite3_bind_text(st, 6, wiki.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to create maintenance type", status);
    new_id = sqlite3_last_insert_rowid(db);
  }
  TypeRow created;
  {
    DbLock lock;
    if (!load_type_by_id_locked(new_id, created)) return status_error(500, "Failed to create maintenance type", status);
  }
  cJSON *obj = type_to_json(created);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_maintenance_types_update_json(int64_t type_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  TypeRow t;
  {
    DbLock lock;
    if (!load_type_by_id_locked(type_id, t)) return status_error(404, "Maintenance type not found", status);
  }
  std::string name, description, interval_type, icon, wiki;
  bool name_p = false, desc_p = false, desc_null = false, it_p = false, icon_p = false, icon_null = false;
  bool wiki_p = false, wiki_null = false;
  double hours = t.default_interval_hours;
  bool hours_p = false, hours_null = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 100) ||
      !read_str_field(body, "description", &description, &desc_p, &desc_null, 100000) ||
      !read_str_field(body, "interval_type", &interval_type, &it_p, nullptr, 20) ||
      !read_str_field(body, "icon", &icon, &icon_p, &icon_null, 200) ||
      !read_str_field(body, "wiki_url", &wiki, &wiki_p, &wiki_null, 500) ||
      !read_num_field(body, "default_interval_hours", &hours, &hours_p, &hours_null)) {
    return status_error(422, "Invalid request", status);
  }
  if (name_p) {
    if (name.empty() || name.size() > 100) return status_error(422, "Invalid request", status);
  }
  if (t.is_system) {
    const bool name_changed = name_p && name != t.name;
    const bool desc_changed = desc_p && ((desc_null && t.has_description) || (!desc_null && (!t.has_description || description != t.description)));
    if (name_changed || desc_changed) {
      return status_error(400, "The name and description of a default maintenance type can't be changed", status);
    }
  }
  if (it_p && !valid_interval_type(interval_type)) return status_error(422, "Invalid request", status);
  if (hours_p && hours < 1.0) return status_error(422, "Invalid request", status);
  if (name_p) t.name = name;
  if (desc_p) {
    t.has_description = !desc_null;
    t.description = desc_null ? "" : description;
  }
  if (hours_p) t.default_interval_hours = hours;
  if (it_p) t.interval_type = interval_type;
  if (icon_p) {
    t.has_icon = !icon_null;
    t.icon = icon_null ? "" : icon;
  }
  if (wiki_p) {
    t.has_wiki = !wiki_null;
    t.wiki_url = wiki_null ? "" : wiki;
  }
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE maintenance_types SET name = ?1, description = ?2, default_interval_hours = ?3, interval_type = ?4, "
        "icon = ?5, wiki_url = ?6 WHERE id = ?7;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return status_error(500, "Failed to update maintenance type", status);
    sqlite3_bind_text(st, 1, t.name.c_str(), -1, SQLITE_TRANSIENT);
    if (t.has_description) sqlite3_bind_text(st, 2, t.description.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 2);
    sqlite3_bind_double(st, 3, t.default_interval_hours);
    sqlite3_bind_text(st, 4, t.interval_type.c_str(), -1, SQLITE_TRANSIENT);
    if (t.has_icon) sqlite3_bind_text(st, 5, t.icon.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 5);
    if (t.has_wiki) sqlite3_bind_text(st, 6, t.wiki_url.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
    sqlite3_bind_int64(st, 7, t.id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update maintenance type", status);
    if (!load_type_by_id_locked(type_id, t)) return status_error(500, "Failed to update maintenance type", status);
  }
  cJSON *obj = type_to_json(t);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_maintenance_types_delete_json(int64_t type_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    TypeRow t;
    if (!load_type_by_id_locked(type_id, t)) return status_error(404, "Maintenance type not found", status);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    bool ok = false;
    if (t.is_system) {
      if (sqlite3_prepare_v2(db, "UPDATE maintenance_types SET is_deleted = 1 WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, type_id);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
      }
    } else {
      if (sqlite3_prepare_v2(db, "DELETE FROM maintenance_types WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, type_id);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
      }
    }
    if (!ok) return status_error(500, "Failed to delete maintenance type", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "deleted");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_maintenance_types_restore_defaults_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  int restored = 0;
  {
    DbLock lock;
    ensure_default_types_locked();
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE maintenance_types SET is_deleted = 0 WHERE is_system = 1 AND is_deleted = 1;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to restore defaults", status);
    }
    if (sqlite3_step(st) == SQLITE_DONE) restored = sqlite3_changes(db);
    sqlite3_finalize(st);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddNumberToObject(o, "restored", restored);
  if (status != nullptr) *status = 200;
  return o;
}

// ---- printer maintenance ---------------------------------------------------

cJSON *bam_maintenance_printer_overview_json(int64_t printer_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *out = nullptr;
  {
    DbLock lock;
    ensure_default_types_locked();
    MaintScope scope;
    scope.load_locked(caller);
    MaintPrinter printer;
    if (!scope.allows_id(printer_id) || !load_maint_printer_locked(printer_id, printer)) {
      return status_error(404, "Printer not found", status);
    }
    out = printer_overview_locked(printer, status);
  }
  return out;
}

static cJSON *overview_for_all_locked(const bam_auth_caller_t *caller, int *status) {
  ensure_default_types_locked();
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  sqlite3 *db = bam_storage_db();
  sqlite3_stmt *st = nullptr;
  MaintScope scope;
  scope.load_locked(caller);
  std::vector<int64_t> ids;
  if (sqlite3_prepare_v2(db, "SELECT id FROM printers WHERE is_active = 1 ORDER BY id;", -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st, 0);
      if (scope.allows_id(id)) ids.push_back(id);
    }
    sqlite3_finalize(st);
  }
  for (int64_t id : ids) {
    MaintPrinter printer;
    if (!load_maint_printer_locked(id, printer)) continue;
    cJSON *ov = printer_overview_locked(printer, nullptr);
    if (ov != nullptr) cJSON_AddItemToArray(arr, ov);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_maintenance_overview_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  return overview_for_all_locked(caller, status);
}

cJSON *bam_maintenance_item_update_json(int64_t item_id, const bam_auth_caller_t *caller, const cJSON *body,
                                        int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  ItemRow item;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    if (!load_item_by_id_locked(item_id, item) || !scope.allows_id(item.printer_id)) {
      return status_error(404, "Maintenance item not found", status);
    }
  }
  double custom_hours = 0.0;
  bool hours_p = false, hours_null = false, enabled_p = false;
  std::string custom_type;
  bool type_p = false, type_null = false;
  bool enabled = item.enabled;
  if (!read_num_field(body, "custom_interval_hours", &custom_hours, &hours_p, &hours_null) ||
      !read_str_field(body, "custom_interval_type", &custom_type, &type_p, &type_null, 20) ||
      !read_bool_field(body, "enabled", &enabled, &enabled_p)) {
    return status_error(422, "Invalid request", status);
  }
  if (type_p && !type_null && !valid_interval_type(custom_type)) return status_error(422, "Invalid request", status);
  if (hours_p) {
    item.has_custom_hours = true;
    item.custom_hours = custom_hours;
  }
  if (hours_null) {
    item.has_custom_hours = false;
    item.custom_hours = 0.0;
  }
  if (type_p) {
    item.has_custom_type = !type_null;
    item.custom_type = type_null ? "" : custom_type;
  }
  if (enabled_p) item.enabled = enabled;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE printer_maintenance SET custom_interval_hours = ?1, custom_interval_type = ?2, enabled = ?3, "
        "updated_at = CURRENT_TIMESTAMP WHERE id = ?4;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return status_error(500, "Failed to update maintenance item", status);
    if (item.has_custom_hours) sqlite3_bind_double(st, 1, item.custom_hours); else sqlite3_bind_null(st, 1);
    if (item.has_custom_type) sqlite3_bind_text(st, 2, item.custom_type.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 2);
    sqlite3_bind_int(st, 3, item.enabled ? 1 : 0);
    sqlite3_bind_int64(st, 4, item_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update maintenance item", status);
    if (!load_item_by_id_locked(item_id, item)) return status_error(500, "Failed to update maintenance item", status);
  }
  cJSON *obj = nullptr;
  {
    DbLock lock;
    obj = item_response_locked(item);
  }
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_maintenance_assign_json(int64_t printer_id, int64_t type_id, const bam_auth_caller_t *caller,
                                   int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  int64_t new_id = 0;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    MaintPrinter printer;
    if (!scope.allows_id(printer_id) || !load_maint_printer_locked(printer_id, printer)) {
      return status_error(404, "Printer not found", status);
    }
    TypeRow type;
    if (!load_type_by_id_locked(type_id, type)) return status_error(404, "Maintenance type not found", status);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db,
                           "SELECT 1 FROM printer_maintenance WHERE printer_id = ?1 AND maintenance_type_id = ?2 LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer_id);
      sqlite3_bind_int64(st, 2, type_id);
      exists = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
    if (exists) return status_error(400, "Maintenance type already assigned to this printer", status);
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO printer_maintenance (printer_id, maintenance_type_id, enabled, "
                           "last_performed_hours, last_performed_prints, last_performed_grams, created_at, updated_at) "
                           "VALUES (?1, ?2, 1, 0.0, ?3, ?4, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(400, "Maintenance type already assigned to this printer", status);
    }
    sqlite3_bind_int64(st, 1, printer_id);
    sqlite3_bind_int64(st, 2, type_id);
    sqlite3_bind_int64(st, 3, printer.print_count);
    sqlite3_bind_double(st, 4, printer.filament_grams_total);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(400, "Maintenance type already assigned to this printer", status);
    new_id = sqlite3_last_insert_rowid(db);
  }
  ItemRow item;
  {
    DbLock lock;
    if (!load_item_by_id_locked(new_id, item)) return status_error(500, "Failed to assign maintenance type", status);
  }
  cJSON *obj = nullptr;
  {
    DbLock lock;
    obj = item_response_locked(item);
  }
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_maintenance_item_remove_json(int64_t item_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    ItemRow item;
    if (!load_item_by_id_locked(item_id, item) || !scope.allows_id(item.printer_id)) {
      return status_error(404, "Maintenance item not found", status);
    }
    TypeRow type;
    if (load_type_by_id_locked(item.maintenance_type_id, type) && type.is_system) {
      return status_error(400, "Cannot remove system maintenance types", status);
    }
    if (!exec_sql_ok(("DELETE FROM printer_maintenance WHERE id = " + std::to_string(item_id) + ";").c_str())) {
      return status_error(500, "Failed to remove maintenance item", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "removed");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_maintenance_item_perform_json(int64_t item_id, const cJSON *body, const bam_auth_caller_t *caller,
                                         int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::string notes;
  bool has_notes = false;
  if (body != nullptr) {
    if (!cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
    const cJSON *nj = field(body, "notes");
    if (nj != nullptr && !cJSON_IsNull(nj)) {
      if (!cJSON_IsString(nj) || nj->valuestring == nullptr) return status_error(422, "Invalid request", status);
      notes = trim_copy(nj->valuestring);
      if (notes.size() > kNotesMax) return status_error(422, "Invalid request", status);
      has_notes = !notes.empty();
    }
  }
  int64_t item_printer_id = 0;
  cJSON *out = nullptr;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    ItemRow item;
    if (!load_item_by_id_locked(item_id, item) || !scope.allows_id(item.printer_id)) {
      return status_error(404, "Maintenance item not found", status);
    }
    item_printer_id = item.printer_id;
    TypeRow type;
    if (!load_type_by_id_locked(item.maintenance_type_id, type)) return status_error(500, "Maintenance type missing", status);
    MaintPrinter printer;
    if (!load_maint_printer_locked(item.printer_id, printer)) return status_error(500, "Printer missing", status);
    sqlite3 *db = bam_storage_db();
    const double current_hours = printer_total_hours(printer);
    const int64_t now = now_utc();
    const std::string now_s = format_sqlite_datetime_utc(now);
    sqlite3_stmt *st = nullptr;
    int64_t history_id = 0;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO maintenance_history (printer_maintenance_id, performed_at, "
                           "hours_at_maintenance, notes) VALUES (?1, ?2, ?3, ?4);",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to record maintenance", status);
    }
    sqlite3_bind_int64(st, 1, item.id);
    sqlite3_bind_text(st, 2, now_s.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(st, 3, current_hours);
    if (has_notes) sqlite3_bind_text(st, 4, notes.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 4);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (ok) history_id = sqlite3_last_insert_rowid(db);
    // Actor identity: (owner id, username) for JWT users and owned API keys,
    // (NULL, "API key: ...") for ownerless keys, (NULL, NULL) when auth is off.
    bool has_actor_id = false, has_actor_name = false;
    int64_t actor_id = 0;
    std::string actor_name;
    if (caller != nullptr && caller->auth_enabled) {
      if (caller->has_user) {
        has_actor_id = true;
        actor_id = caller->user_id;
        actor_name = caller->username;
        has_actor_name = !actor_name.empty();
      } else if (caller->via_api_key && caller->username[0] != '\0') {
        std::string name = caller->username;
        if (name.rfind("api-key:", 0) == 0) name = name.substr(8);
        actor_name = "API key: " + name;
        if (actor_name.size() > 100) actor_name.resize(100);
        has_actor_name = true;
      }
    }
    if (ok && sqlite3_prepare_v2(db,
                                 "INSERT INTO maintenance_log_entries (printer_id, printer_name, maintenance_type_id, "
                                 "maintenance_type_name, hours_at_maintenance, notes, performed_by_id, "
                                 "performed_by_username, performed_at, history_id) "
                                 "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);",
                                 -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer.id);
      sqlite3_bind_text(st, 2, printer.name.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 3, type.id);
      sqlite3_bind_text(st, 4, type.name.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_double(st, 5, current_hours);
      if (has_notes) sqlite3_bind_text(st, 6, notes.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
      if (has_actor_id) sqlite3_bind_int64(st, 7, actor_id); else sqlite3_bind_null(st, 7);
      if (has_actor_name) sqlite3_bind_text(st, 8, actor_name.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 8);
      sqlite3_bind_text(st, 9, now_s.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 10, history_id);
      ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
    } else {
      ok = false;
    }
    if (ok && sqlite3_prepare_v2(db,
                                 "UPDATE printer_maintenance SET last_performed_at = ?1, last_performed_hours = ?2, "
                                 "last_performed_prints = ?3, last_performed_grams = ?4, updated_at = CURRENT_TIMESTAMP "
                                 "WHERE id = ?5;",
                                 -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, now_s.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_double(st, 2, current_hours);
      sqlite3_bind_int64(st, 3, printer.print_count);
      sqlite3_bind_double(st, 4, printer.filament_grams_total);
      sqlite3_bind_int64(st, 5, item.id);
      ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
    } else {
      ok = false;
    }
    if (!ok) return status_error(500, "Failed to record maintenance", status);
    load_item_by_id_locked(item.id, item);
    const StatusValues sv = compute_status(type, item, printer, current_hours, now, true);
    out = status_to_json(printer, item.id, type, sv, current_hours);
  }
  (void)item_printer_id;
  if (out != nullptr && status != nullptr) *status = 200;
  return out;
}

cJSON *bam_maintenance_item_history_json(int64_t item_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    bool has_item = false;
    int64_t item_printer_id = 0;
    if (sqlite3_prepare_v2(db, "SELECT printer_id FROM printer_maintenance WHERE id = ?1 LIMIT 1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, item_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
        has_item = true;
        item_printer_id = sqlite3_column_int64(st, 0);
      }
      sqlite3_finalize(st);
    }
    if (!has_item) {
      if (status != nullptr) *status = 200;  // upstream returns [] for an unknown item
      return arr;
    }
    if (!scope.allows_id(item_printer_id)) {
      cJSON_Delete(arr);
      return status_error(404, "Maintenance item not found", status);
    }
    const char *sql =
        "SELECT id, printer_maintenance_id, performed_at, hours_at_maintenance, notes FROM maintenance_history "
        "WHERE printer_maintenance_id = ?1 ORDER BY performed_at DESC;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, item_id);
      while (sqlite3_step(st) == SQLITE_ROW) cJSON_AddItemToArray(arr, history_to_json(st));
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

// ---- maintenance log / summary --------------------------------------------

cJSON *bam_maintenance_printer_log_json(int64_t printer_id, int limit, int offset,
                                        const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 500 || offset < 0) return status_error(422, "Invalid request", status);
  cJSON *o = nullptr;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    MaintPrinter printer;
    if (!scope.allows_id(printer_id) || !load_maint_printer_locked(printer_id, printer)) {
      return status_error(404, "Printer not found", status);
    }
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    int64_t total = 0;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM maintenance_log_entries WHERE printer_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer_id);
      if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    cJSON *items = cJSON_CreateArray();
    const std::string sql = std::string("SELECT ") + kLogCols +
                            " FROM maintenance_log_entries WHERE printer_id = ?1 "
                            "ORDER BY performed_at DESC, id DESC LIMIT ?2 OFFSET ?3;";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer_id);
      sqlite3_bind_int(st, 2, limit);
      sqlite3_bind_int(st, 3, offset);
      while (sqlite3_step(st) == SQLITE_ROW) cJSON_AddItemToArray(items, log_entry_to_json(st));
      sqlite3_finalize(st);
    }
    o = cJSON_CreateObject();
    if (o != nullptr) {
      cJSON_AddItemToObject(o, "items", items);
      cJSON_AddNumberToObject(o, "total", static_cast<double>(total));
    } else {
      cJSON_Delete(items);
    }
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_maintenance_log_delete_older_json(bool has_printer, int64_t printer_id, int older_than_days,
                                             const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (older_than_days < 1 || older_than_days > 36500) return status_error(422, "Invalid request", status);
  int deleted = 0;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    MaintPrinter printer;
    if (has_printer && (!scope.allows_id(printer_id) || !load_maint_printer_locked(printer_id, printer))) {
      return status_error(404, "Printer not found", status);
    }
    const int64_t cutoff = now_utc() - static_cast<int64_t>(older_than_days) * 86400;
    const std::string cutoff_s = format_sqlite_datetime_utc(cutoff);
    std::string where;
    std::vector<std::string> binds;
    if (has_printer) {
      where = "printer_id = ?1 AND performed_at < ?2";
      binds.push_back(std::to_string(printer_id));
      binds.push_back(cutoff_s);
    } else if (!scope.unrestricted) {
      where = "performed_at < ?1";
      binds.push_back(cutoff_s);
      if (scope.ids.empty()) {
        where += " AND 1 = 0";
      } else {
        where += " AND printer_id IN (";
        for (size_t i = 0; i < scope.ids.size(); i++) {
          if (i != 0) where += ", ";
          where += "?" + std::to_string(i + 2);
          binds.push_back(std::to_string(scope.ids[i]));
        }
        where += ")";
      }
    } else {
      where = "performed_at < ?1";
      binds.push_back(cutoff_s);
    }
    if (!delete_log_entries_with_conditions_locked(where, binds, &deleted)) {
      return status_error(500, "Failed to delete maintenance log", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddNumberToObject(o, "deleted", deleted);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_maintenance_log_delete_entry_json(int64_t entry_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    int64_t history_id = 0;
    bool has_history = false;
    bool found = false;
    bool has_printer = false;
    int64_t printer_id = 0;
    if (sqlite3_prepare_v2(db, "SELECT history_id, printer_id FROM maintenance_log_entries WHERE id = ?1 LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, entry_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
        found = true;
        has_history = col_has(st, 0);
        if (has_history) history_id = sqlite3_column_int64(st, 0);
        has_printer = col_has(st, 1);
        if (has_printer) printer_id = sqlite3_column_int64(st, 1);
      }
      sqlite3_finalize(st);
    }
    if (!found) return status_error(404, "Maintenance log entry not found", status);
    if (!scope.unrestricted && (!has_printer || !scope.allows_id(printer_id))) {
      return status_error(404, "Maintenance log entry not found", status);
    }
    if (has_history && sqlite3_prepare_v2(db, "DELETE FROM maintenance_history WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, history_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM maintenance_log_entries WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, entry_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "deleted");
    cJSON_AddNumberToObject(o, "id", static_cast<double>(entry_id));
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_maintenance_summary_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  int total_due = 0, total_warning = 0;
  cJSON *issues = cJSON_CreateArray();
  {
    DbLock lock;
    cJSON *overviews = overview_for_all_locked(caller, nullptr);
    if (overviews != nullptr) {
      const cJSON *it = nullptr;
      cJSON_ArrayForEach(it, overviews) {
        const cJSON *due = field(it, "due_count");
        const cJSON *warn = field(it, "warning_count");
        const int d = cJSON_IsNumber(due) ? static_cast<int>(due->valuedouble) : 0;
        const int w = cJSON_IsNumber(warn) ? static_cast<int>(warn->valuedouble) : 0;
        total_due += d;
        total_warning += w;
        if (d > 0 || w > 0) {
          cJSON *entry = cJSON_CreateObject();
          if (entry != nullptr) {
            cJSON_AddNumberToObject(entry, "printer_id", static_cast<double>(field(it, "printer_id")->valuedouble));
            cJSON_AddStringToObject(entry, "printer_name", field(it, "printer_name")->valuestring);
            cJSON_AddNumberToObject(entry, "due_count", d);
            cJSON_AddNumberToObject(entry, "warning_count", w);
            cJSON_AddItemToArray(issues, entry);
          }
        }
      }
      cJSON_Delete(overviews);
    }
  }
  cJSON_AddNumberToObject(o, "total_due", total_due);
  cJSON_AddNumberToObject(o, "total_warning", total_warning);
  cJSON_AddItemToObject(o, "printers_with_issues", issues);
  if (status != nullptr) *status = 200;
  return o;
}

static std::string csv_cell(const std::string &value) {
  bool needs_quotes = false;
  for (char c : value) {
    if (c == ',' || c == '"' || c == '\r' || c == '\n') needs_quotes = true;
  }
  if (!needs_quotes) return value;
  std::string out = "\"";
  for (char c : value) {
    if (c == '"') out += '"';
    out += c;
  }
  out += '"';
  return out;
}

// Mirrors ExportService._spreadsheet_text (leading formula characters are
// prefixed with an apostrophe so spreadsheets keep them as text).
static std::string spreadsheet_text(const std::string &value) {
  if (value.empty()) return value;
  const char first = value[0];
  if (first == '\t' || first == '\r' || first == '\n') return "'" + value;
  size_t i = 0;
  while (i < value.size() && (value[i] == ' ' || value[i] == '\t')) i++;
  if (i < value.size() && (value[i] == '=' || value[i] == '+' || value[i] == '-' || value[i] == '@')) {
    return "'" + value;
  }
  return value;
}

static std::string export_iso_utc(const std::string &sqlite_dt) {
  return sqlite_dt.empty() ? "" : to_iso_datetime(sqlite_dt) + "Z";
}

static std::string export_slug(const std::string &label) {
  std::string out;
  bool last_underscore = false;
  for (unsigned char c : label) {
    const bool keep = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-';
    if (keep) {
      out += static_cast<char>(c);
      last_underscore = false;
    } else if (!last_underscore) {
      out += '_';
      last_underscore = true;
    }
  }
  while (!out.empty() && out.front() == '_') out.erase(out.begin());
  while (!out.empty() && out.back() == '_') out.pop_back();
  return out.empty() ? "printer" : out;
}

static std::string export_timestamp() {
  time_t t = static_cast<time_t>(now_utc());
  struct tm tmv = {};
  gmtime_r(&t, &tmv);
  char buf[24];
  strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmv);
  return buf;
}

cJSON *bam_maintenance_printer_hours_set_json(int64_t printer_id, double total_hours,
                                              const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (!std::isfinite(total_hours)) return status_error(422, "Invalid request", status);
  double runtime_hours = 0.0, offset = 0.0;
  {
    DbLock lock;
    MaintScope scope;
    scope.load_locked(caller);
    MaintPrinter printer;
    if (!scope.allows_id(printer_id) || !load_maint_printer_locked(printer_id, printer)) {
      return status_error(404, "Printer not found", status);
    }
    runtime_hours = static_cast<double>(printer.runtime_seconds) / 3600.0;
    offset = std::max(0.0, total_hours - runtime_hours);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE printers SET print_hours_offset = ?1, updated_at = CURRENT_TIMESTAMP WHERE id = ?2;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to update printer hours", status);
    }
    sqlite3_bind_double(st, 1, offset);
    sqlite3_bind_int64(st, 2, printer_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update printer hours", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(printer_id));
    cJSON_AddNumberToObject(o, "total_hours", total_hours);
    cJSON_AddNumberToObject(o, "runtime_hours", runtime_hours);
    cJSON_AddNumberToObject(o, "offset_hours", offset);
  }
  if (status != nullptr) *status = 200;
  return o;
}

}  // extern "C"

bool bam_maintenance_log_export_csv(bool has_printer, int64_t printer_id, const bam_auth_caller_t *caller,
                                    std::string *csv, std::string *filename, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  if (csv == nullptr || filename == nullptr) {
    if (status != nullptr) *status = 422;
    return false;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    if (status != nullptr) *status = 503;
    return false;
  }
  MaintScope scope;
  scope.load_locked(caller);
  std::string scope_label = "all";
  std::string where_clause;
  std::vector<int64_t> bind_ids;
  if (has_printer) {
    MaintPrinter printer;
    if (!scope.allows_id(printer_id) || !load_maint_printer_locked(printer_id, printer)) {
      if (status != nullptr) *status = 404;
      return false;
    }
    scope_label = printer.name;
    where_clause = "WHERE printer_id = ?1 ";
    bind_ids.push_back(printer_id);
  } else if (!scope.unrestricted) {
    if (scope.ids.empty()) {
      where_clause = "WHERE 1 = 0 ";
    } else {
      where_clause = "WHERE printer_id IN (";
      for (size_t i = 0; i < scope.ids.size(); i++) {
        if (i != 0) where_clause += ",";
        where_clause += "?" + std::to_string(i + 1);
        bind_ids.push_back(scope.ids[i]);
      }
      where_clause += ") ";
    }
  }
  std::string out = "\xEF\xBB\xBF";
  out += "Performed at (UTC),Printer,Task,Performed by,Print hours,Comment\r\n";
  const std::string sql = std::string("SELECT performed_at, printer_name, maintenance_type_name, performed_by_username, "
                                      "hours_at_maintenance, notes FROM maintenance_log_entries ") +
                          where_clause + "ORDER BY performed_at DESC, id DESC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  for (size_t i = 0; i < bind_ids.size(); i++) sqlite3_bind_int64(st, static_cast<int>(i) + 1, bind_ids[i]);
  while (sqlite3_step(st) == SQLITE_ROW) {
    char hours[32];
    snprintf(hours, sizeof(hours), "%.1f", sqlite3_column_double(st, 4));
    const std::string performed = export_iso_utc(col_str(st, 0));
    const std::string printer_name = spreadsheet_text(col_str(st, 1));
    const std::string type_name = spreadsheet_text(col_str(st, 2));
    const std::string actor = col_has(st, 3) ? spreadsheet_text(col_str(st, 3)) : "";
    const std::string notes = col_has(st, 5) ? spreadsheet_text(col_str(st, 5)) : "";
    out += csv_cell(performed) + "," + csv_cell(printer_name) + "," + csv_cell(type_name) + "," + csv_cell(actor) +
           "," + hours + "," + csv_cell(notes) + "\r\n";
  }
  sqlite3_finalize(st);
  *csv = std::move(out);
  *filename = "maintenance_log_" + export_slug(scope_label) + "_" + export_timestamp() + ".csv";
  if (status != nullptr) *status = 200;
  return true;
}
