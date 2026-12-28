// Phase 2 core domain: printers, inventory locations and spool inventory.
// Subset of the upstream SQLAlchemy models/routes (printers.py, inventory.py,
// location_service.py); see docs/DOMAIN.md for the exact contract/deviations.

#include "bam_domain.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <vector>

#include "bam_auth_internal.h"

namespace {

using namespace bamauth;

constexpr const char *kDomainTag = "bam_domain";

// ---- small JSON field helpers ----------------------------------------------

const cJSON *field(const cJSON *obj, const char *key) { return cJSON_GetObjectItemCaseSensitive(obj, key); }

bool is_json_int(const cJSON *item) {
  return cJSON_IsNumber(item) && std::isfinite(item->valuedouble) && std::floor(item->valuedouble) == item->valuedouble;
}

bool parse_datetime_input(const std::string &raw, std::string *out_sqlite);

// Non-null string field. `present` is only set when a string was supplied;
// `was_null` reports an explicit JSON null. Wrong type/too long -> false.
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

bool read_bool_field(const cJSON *body, const char *key, bool *out, bool *present = nullptr) {
  const cJSON *it = field(body, key);
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!cJSON_IsBool(it)) return false;
  *out = cJSON_IsTrue(it);
  if (present != nullptr) *present = true;
  return true;
}

bool read_int_field(const cJSON *body, const char *key, int64_t *out, bool *present, bool *was_null = nullptr) {
  const cJSON *it = field(body, key);
  if (it == nullptr) return true;
  if (cJSON_IsNull(it)) {
    if (was_null != nullptr) *was_null = true;
    return true;
  }
  if (!is_json_int(it)) return false;
  *out = static_cast<int64_t>(it->valuedouble);
  if (present != nullptr) *present = true;
  return true;
}

bool read_num_field(const cJSON *body, const char *key, double *out, bool *present, bool *was_null = nullptr) {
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

bool read_dt_field(const cJSON *body, const char *key, std::string *out_sqlite, bool *present, bool *was_null = nullptr) {
  std::string raw;
  bool raw_present = false;
  if (!read_str_field(body, key, &raw, &raw_present, was_null, 64)) return false;
  if (!raw_present) return true;
  if (!parse_datetime_input(raw, out_sqlite)) return false;
  if (present != nullptr) *present = true;
  return true;
}

bool parse_datetime_input(const std::string &raw, std::string *out_sqlite) {
  if (raw.size() < 19) return false;
  int64_t epoch = 0;
  if (!parse_sqlite_datetime_utc(raw.c_str(), &epoch)) return false;
  const char tail = raw.size() > 19 ? raw[19] : '\0';
  if (tail != '\0' && tail != '.' && tail != 'Z' && tail != '+' && tail != '-' && tail != ' ') return false;
  *out_sqlite = format_sqlite_datetime_utc(epoch);
  return true;
}

inline std::string col_text(sqlite3_stmt *st, int idx) {
  const unsigned char *t = sqlite3_column_text(st, idx);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, idx)))
                      : std::string();
}

inline bool col_has(sqlite3_stmt *st, int idx) { return sqlite3_column_type(st, idx) != SQLITE_NULL; }

inline cJSON *status_error(int code, const char *detail, int *status) {
  return error_body(code, detail, status, nullptr, false);
}

inline bool exec_ok(const char *sql) { return exec_sql_locked(sql); }

// ============================================================================
// Printers
// ============================================================================

constexpr const char *kPrinterCols =
    "id, name, serial_number, ip_address, access_code, model, location, nozzle_count, is_active, auto_archive, "
    "print_hours_offset, wear_cost_per_hour, dispatch_priority, runtime_seconds, print_count, filament_grams_total, "
    "external_camera_url, external_camera_type, external_camera_enabled, external_camera_snapshot_url, "
    "camera_rotation, camera_light_auto, plate_detection_enabled, plate_capacity, plates_remaining, "
    "plate_changer_show_count, require_plate_clear, created_at, updated_at";

struct PrinterRow {
  int64_t id = 0;
  std::string name, serial_number, ip_address, access_code, model, location;
  bool has_model = false, has_location = false;
  int64_t nozzle_count = 1;
  bool is_active = true, auto_archive = true;
  double print_hours_offset = 0.0;
  bool has_wear = false;
  double wear_cost_per_hour = 0.0;
  bool has_dispatch = false;
  int64_t dispatch_priority = 0;
  int64_t runtime_seconds = 0, print_count = 0;
  double filament_grams_total = 0.0;
  std::string external_camera_url, external_camera_type, external_camera_snapshot_url;
  bool has_ext_url = false, has_ext_type = false, has_ext_snap = false;
  bool external_camera_enabled = false;
  int64_t camera_rotation = 0;
  bool camera_light_auto = false;
  bool plate_detection_enabled = false;
  bool has_plate_capacity = false, has_plates_remaining = false;
  int64_t plate_capacity = 0, plates_remaining = 0;
  bool plate_changer_show_count = true;
  bool has_require_plate_clear = false, require_plate_clear = false;
  std::string created_at, updated_at;
};

void load_printer_row(sqlite3_stmt *st, PrinterRow &p) {
  p = PrinterRow{};
  p.id = sqlite3_column_int64(st, 0);
  p.name = col_text(st, 1);
  p.serial_number = col_text(st, 2);
  p.ip_address = col_text(st, 3);
  p.access_code = col_text(st, 4);
  p.has_model = col_has(st, 5);
  p.model = col_text(st, 5);
  p.has_location = col_has(st, 6);
  p.location = col_text(st, 6);
  p.nozzle_count = sqlite3_column_int64(st, 7);
  p.is_active = sqlite3_column_int(st, 8) != 0;
  p.auto_archive = sqlite3_column_int(st, 9) != 0;
  p.print_hours_offset = sqlite3_column_double(st, 10);
  p.has_wear = col_has(st, 11);
  p.wear_cost_per_hour = sqlite3_column_double(st, 11);
  p.has_dispatch = col_has(st, 12);
  p.dispatch_priority = sqlite3_column_int64(st, 12);
  p.runtime_seconds = sqlite3_column_int64(st, 13);
  p.print_count = sqlite3_column_int64(st, 14);
  p.filament_grams_total = sqlite3_column_double(st, 15);
  p.has_ext_url = col_has(st, 16);
  p.external_camera_url = col_text(st, 16);
  p.has_ext_type = col_has(st, 17);
  p.external_camera_type = col_text(st, 17);
  p.external_camera_enabled = sqlite3_column_int(st, 18) != 0;
  p.has_ext_snap = col_has(st, 19);
  p.external_camera_snapshot_url = col_text(st, 19);
  p.camera_rotation = sqlite3_column_int64(st, 20);
  p.camera_light_auto = sqlite3_column_int(st, 21) != 0;
  p.plate_detection_enabled = sqlite3_column_int(st, 22) != 0;
  p.has_plate_capacity = col_has(st, 23);
  p.plate_capacity = sqlite3_column_int64(st, 23);
  p.has_plates_remaining = col_has(st, 24);
  p.plates_remaining = sqlite3_column_int64(st, 24);
  p.plate_changer_show_count = sqlite3_column_int(st, 25) != 0;
  p.has_require_plate_clear = col_has(st, 26);
  p.require_plate_clear = sqlite3_column_int(st, 26) != 0;
  p.created_at = col_text(st, 27);
  p.updated_at = col_text(st, 28);
}

void add_nullable_text(cJSON *obj, const char *name, bool has, const std::string &value) {
  if (has) {
    cJSON_AddStringToObject(obj, name, value.c_str());
  } else {
    cJSON_AddNullToObject(obj, name);
  }
}

void add_nullable_number(cJSON *obj, const char *name, bool has, double value) {
  if (has) {
    cJSON_AddNumberToObject(obj, name, value);
  } else {
    cJSON_AddNullToObject(obj, name);
  }
}

cJSON *printer_to_json(const PrinterRow &p, bool include_secret) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "name", p.name.c_str());
  cJSON_AddStringToObject(o, "serial_number", p.serial_number.c_str());
  cJSON_AddStringToObject(o, "ip_address", p.ip_address.c_str());
  if (include_secret) cJSON_AddStringToObject(o, "access_code", p.access_code.c_str());
  add_nullable_text(o, "model", p.has_model, p.model);
  add_nullable_text(o, "location", p.has_location, p.location);
  cJSON_AddBoolToObject(o, "auto_archive", p.auto_archive);
  add_nullable_text(o, "external_camera_url", p.has_ext_url, p.external_camera_url);
  add_nullable_text(o, "external_camera_type", p.has_ext_type, p.external_camera_type);
  cJSON_AddBoolToObject(o, "external_camera_enabled", p.external_camera_enabled);
  add_nullable_text(o, "external_camera_snapshot_url", p.has_ext_snap, p.external_camera_snapshot_url);
  cJSON_AddNumberToObject(o, "camera_rotation", static_cast<double>(p.camera_rotation));
  cJSON_AddBoolToObject(o, "camera_light_auto", p.camera_light_auto);
  cJSON_AddNullToObject(o, "wled_config");
  cJSON_AddNumberToObject(o, "id", static_cast<double>(p.id));
  cJSON_AddBoolToObject(o, "is_active", p.is_active);
  cJSON_AddNumberToObject(o, "nozzle_count", static_cast<double>(p.nozzle_count));
  cJSON_AddBoolToObject(o, "supports_nozzle_flow_type", true);
  cJSON_AddNumberToObject(o, "print_hours_offset", p.print_hours_offset);
  add_nullable_number(o, "wear_cost_per_hour", p.has_wear, p.wear_cost_per_hour);
  if (p.has_dispatch) {
    cJSON_AddNumberToObject(o, "dispatch_priority", static_cast<double>(p.dispatch_priority));
  } else {
    cJSON_AddNullToObject(o, "dispatch_priority");
  }
  if (p.has_require_plate_clear) {
    cJSON_AddBoolToObject(o, "require_plate_clear", p.require_plate_clear);
  } else {
    cJSON_AddNullToObject(o, "require_plate_clear");
  }
  cJSON_AddBoolToObject(o, "plate_detection_enabled", p.plate_detection_enabled);
  cJSON_AddNullToObject(o, "plate_detection_roi");
  if (p.has_plate_capacity) {
    cJSON_AddNumberToObject(o, "plate_capacity", static_cast<double>(p.plate_capacity));
  } else {
    cJSON_AddNullToObject(o, "plate_capacity");
  }
  if (p.has_plates_remaining) {
    cJSON_AddNumberToObject(o, "plates_remaining", static_cast<double>(p.plates_remaining));
  } else {
    cJSON_AddNullToObject(o, "plates_remaining");
  }
  cJSON_AddBoolToObject(o, "plate_changer_show_count", p.plate_changer_show_count);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(p.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(p.updated_at).c_str());
  return o;
}

bool load_printer_by_id_locked(int64_t id, PrinterRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kPrinterCols + " FROM printers WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_printer_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool write_printer_locked(PrinterRow &p, bool insert, int64_t *new_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const char *sql_insert =
      "INSERT INTO printers (name, serial_number, ip_address, access_code, model, location, nozzle_count, is_active, "
      "auto_archive, print_hours_offset, wear_cost_per_hour, dispatch_priority, runtime_seconds, print_count, "
      "filament_grams_total, external_camera_url, external_camera_type, external_camera_enabled, "
      "external_camera_snapshot_url, camera_rotation, camera_light_auto, plate_detection_enabled, plate_capacity, "
      "plates_remaining, plate_changer_show_count, require_plate_clear, created_at, updated_at) VALUES "
      "(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25,?26,"
      "CURRENT_TIMESTAMP,CURRENT_TIMESTAMP);";
  const char *sql_update =
      "UPDATE printers SET name=?1, ip_address=?2, access_code=?3, model=?4, location=?5, nozzle_count=?6, "
      "is_active=?7, auto_archive=?8, print_hours_offset=?9, wear_cost_per_hour=?10, dispatch_priority=?11, "
      "runtime_seconds=?12, print_count=?13, filament_grams_total=?14, external_camera_url=?15, "
      "external_camera_type=?16, external_camera_enabled=?17, external_camera_snapshot_url=?18, camera_rotation=?19, "
      "camera_light_auto=?20, plate_detection_enabled=?21, plate_capacity=?22, plates_remaining=?23, "
      "plate_changer_show_count=?24, require_plate_clear=?25, updated_at=CURRENT_TIMESTAMP WHERE id=?26;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, insert ? sql_insert : sql_update, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, p.name.c_str(), static_cast<int>(p.name.size()), SQLITE_TRANSIENT);
  if (insert) {
    sqlite3_bind_text(st, 2, p.serial_number.c_str(), static_cast<int>(p.serial_number.size()), SQLITE_TRANSIENT);
  }
  const int off = insert ? 2 : 1;  // update omits serial_number
  sqlite3_bind_text(st, 2 + off, p.ip_address.c_str(), static_cast<int>(p.ip_address.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3 + off, p.access_code.c_str(), static_cast<int>(p.access_code.size()), SQLITE_TRANSIENT);
  if (p.has_model) {
    sqlite3_bind_text(st, 4 + off, p.model.c_str(), static_cast<int>(p.model.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 4 + off);
  }
  if (p.has_location) {
    sqlite3_bind_text(st, 5 + off, p.location.c_str(), static_cast<int>(p.location.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 5 + off);
  }
  sqlite3_bind_int64(st, 6 + off, p.nozzle_count);
  sqlite3_bind_int(st, 7 + off, p.is_active ? 1 : 0);
  sqlite3_bind_int(st, 8 + off, p.auto_archive ? 1 : 0);
  sqlite3_bind_double(st, 9 + off, p.print_hours_offset);
  if (p.has_wear) {
    sqlite3_bind_double(st, 10 + off, p.wear_cost_per_hour);
  } else {
    sqlite3_bind_null(st, 10 + off);
  }
  if (p.has_dispatch) {
    sqlite3_bind_int64(st, 11 + off, p.dispatch_priority);
  } else {
    sqlite3_bind_null(st, 11 + off);
  }
  sqlite3_bind_int64(st, 12 + off, p.runtime_seconds);
  sqlite3_bind_int64(st, 13 + off, p.print_count);
  sqlite3_bind_double(st, 14 + off, p.filament_grams_total);
  if (p.has_ext_url) {
    sqlite3_bind_text(st, 15 + off, p.external_camera_url.c_str(), static_cast<int>(p.external_camera_url.size()),
                      SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 15 + off);
  }
  if (p.has_ext_type) {
    sqlite3_bind_text(st, 16 + off, p.external_camera_type.c_str(), static_cast<int>(p.external_camera_type.size()),
                      SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 16 + off);
  }
  sqlite3_bind_int(st, 17 + off, p.external_camera_enabled ? 1 : 0);
  if (p.has_ext_snap) {
    sqlite3_bind_text(st, 18 + off, p.external_camera_snapshot_url.c_str(),
                      static_cast<int>(p.external_camera_snapshot_url.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 18 + off);
  }
  sqlite3_bind_int64(st, 19 + off, p.camera_rotation);
  sqlite3_bind_int(st, 20 + off, p.camera_light_auto ? 1 : 0);
  sqlite3_bind_int(st, 21 + off, p.plate_detection_enabled ? 1 : 0);
  if (p.has_plate_capacity) {
    sqlite3_bind_int64(st, 22 + off, p.plate_capacity);
  } else {
    sqlite3_bind_null(st, 22 + off);
  }
  if (p.has_plates_remaining) {
    sqlite3_bind_int64(st, 23 + off, p.plates_remaining);
  } else {
    sqlite3_bind_null(st, 23 + off);
  }
  sqlite3_bind_int(st, 24 + off, p.plate_changer_show_count ? 1 : 0);
  if (p.has_require_plate_clear) {
    sqlite3_bind_int(st, 25 + off, p.require_plate_clear ? 1 : 0);
  } else {
    sqlite3_bind_null(st, 25 + off);
  }
  if (!insert) sqlite3_bind_int64(st, 26, p.id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  if (ok && insert && new_id != nullptr) *new_id = sqlite3_last_insert_rowid(db);
  sqlite3_finalize(st);
  return ok;
}

// ============================================================================
// Locations
// ============================================================================

struct LocationRow {
  int64_t id = 0;
  std::string name, name_key;
  bool has_identifier = false;
  std::string identifier;
  std::string created_at, updated_at;
  int64_t spool_count = 0;
};

void load_location_row(sqlite3_stmt *st, LocationRow &loc) {
  loc = LocationRow{};
  loc.id = sqlite3_column_int64(st, 0);
  loc.name = col_text(st, 1);
  loc.name_key = col_text(st, 2);
  loc.has_identifier = col_has(st, 3);
  loc.identifier = col_text(st, 3);
  loc.created_at = col_text(st, 4);
  loc.updated_at = col_text(st, 5);
}

constexpr const char *kLocationCols = "id, name, name_key, identifier, created_at, updated_at";

bool load_location_by_id_locked(int64_t id, LocationRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kLocationCols + " FROM locations WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_location_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool load_location_by_key_locked(const std::string &name_key, LocationRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kLocationCols + " FROM locations WHERE name_key = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, name_key.c_str(), static_cast<int>(name_key.size()), SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_location_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

int64_t count_spools_at_location_locked(int64_t location_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return 0;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT count(*) FROM spool WHERE location_id = ?1 AND archived_at IS NULL;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return 0;
  sqlite3_bind_int64(st, 1, location_id);
  int64_t count = 0;
  if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return count;
}

cJSON *location_to_json(const LocationRow &loc) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(loc.id));
  cJSON_AddStringToObject(o, "name", loc.name.c_str());
  add_nullable_text(o, "identifier", loc.has_identifier, loc.identifier);
  cJSON_AddNumberToObject(o, "spool_count", static_cast<double>(loc.spool_count));
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(loc.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(loc.updated_at).c_str());
  return o;
}

std::string location_key(const std::string &name) { return to_lower_ascii(trim_copy(name)); }

// ============================================================================
// Spools
// ============================================================================

constexpr const char *kSpoolCols =
    "id, material, subtype, color_name, rgba, extra_colors, effect_type, brand, label_weight, core_weight, "
    "core_weight_catalog_id, weight_used, weight_used_baseline, weight_locked, last_scale_weight, last_weighed_at, "
    "slicer_filament, slicer_filament_name, nozzle_temp_min, nozzle_temp_max, note, added_full, category, "
    "low_stock_threshold_pct, material_number, cost_per_kg, storage_location, location_id, last_used, last_dried_at, "
    "last_dried_temp, last_dried_hours, encode_time, tag_uid, tray_uuid, data_origin, tag_type, archived_at, "
    "created_at, updated_at";

struct SpoolRow {
  int64_t id = 0;
  std::string material, subtype, color_name, rgba, extra_colors, effect_type, brand;
  int64_t label_weight = 1000, core_weight = 250;
  bool has_core_catalog = false;
  int64_t core_weight_catalog_id = 0;
  double weight_used = 0.0, weight_used_baseline = 0.0;
  bool weight_locked = false;
  bool has_last_scale = false;
  int64_t last_scale_weight = 0;
  bool has_last_weighed = false;
  std::string last_weighed_at;
  std::string slicer_filament, slicer_filament_name;
  bool has_nozzle_min = false, has_nozzle_max = false;
  int64_t nozzle_temp_min = 0, nozzle_temp_max = 0;
  std::string note;
  bool has_added_full = false, added_full = false;
  std::string category;
  bool has_low_stock = false;
  int64_t low_stock_threshold_pct = 0;
  std::string material_number;
  bool has_cost = false;
  double cost_per_kg = 0.0;
  std::string storage_location;
  bool has_location_id = false;
  int64_t location_id = 0;
  bool has_last_used = false;
  std::string last_used;
  bool has_last_dried = false;
  std::string last_dried_at;
  bool has_last_dried_temp = false;
  int64_t last_dried_temp = 0;
  bool has_last_dried_hours = false;
  double last_dried_hours = 0.0;
  bool has_encode_time = false;
  std::string encode_time;
  std::string tag_uid, tray_uuid, data_origin, tag_type;
  bool has_archived = false;
  std::string archived_at;
  std::string created_at, updated_at;
};

void load_spool_row(sqlite3_stmt *st, SpoolRow &s) {
  s = SpoolRow{};
  s.id = sqlite3_column_int64(st, 0);
  s.material = col_text(st, 1);
  s.subtype = col_text(st, 2);
  s.color_name = col_text(st, 3);
  s.rgba = col_text(st, 4);
  s.extra_colors = col_text(st, 5);
  s.effect_type = col_text(st, 6);
  s.brand = col_text(st, 7);
  s.label_weight = sqlite3_column_int64(st, 8);
  s.core_weight = sqlite3_column_int64(st, 9);
  s.has_core_catalog = col_has(st, 10);
  s.core_weight_catalog_id = sqlite3_column_int64(st, 10);
  s.weight_used = sqlite3_column_double(st, 11);
  s.weight_used_baseline = sqlite3_column_double(st, 12);
  s.weight_locked = sqlite3_column_int(st, 13) != 0;
  s.has_last_scale = col_has(st, 14);
  s.last_scale_weight = sqlite3_column_int64(st, 14);
  s.has_last_weighed = col_has(st, 15);
  s.last_weighed_at = col_text(st, 15);
  s.slicer_filament = col_text(st, 16);
  s.slicer_filament_name = col_text(st, 17);
  s.has_nozzle_min = col_has(st, 18);
  s.nozzle_temp_min = sqlite3_column_int64(st, 18);
  s.has_nozzle_max = col_has(st, 19);
  s.nozzle_temp_max = sqlite3_column_int64(st, 19);
  s.note = col_text(st, 20);
  s.has_added_full = col_has(st, 21);
  s.added_full = sqlite3_column_int(st, 21) != 0;
  s.category = col_text(st, 22);
  s.has_low_stock = col_has(st, 23);
  s.low_stock_threshold_pct = sqlite3_column_int64(st, 23);
  s.material_number = col_text(st, 24);
  s.has_cost = col_has(st, 25);
  s.cost_per_kg = sqlite3_column_double(st, 25);
  s.storage_location = col_text(st, 26);
  s.has_location_id = col_has(st, 27);
  s.location_id = sqlite3_column_int64(st, 27);
  s.has_last_used = col_has(st, 28);
  s.last_used = col_text(st, 28);
  s.has_last_dried = col_has(st, 29);
  s.last_dried_at = col_text(st, 29);
  s.has_last_dried_temp = col_has(st, 30);
  s.last_dried_temp = sqlite3_column_int64(st, 30);
  s.has_last_dried_hours = col_has(st, 31);
  s.last_dried_hours = sqlite3_column_double(st, 31);
  s.has_encode_time = col_has(st, 32);
  s.encode_time = col_text(st, 32);
  s.tag_uid = col_text(st, 33);
  s.tray_uuid = col_text(st, 34);
  s.data_origin = col_text(st, 35);
  s.tag_type = col_text(st, 36);
  s.has_archived = col_has(st, 37);
  s.archived_at = col_text(st, 37);
  s.created_at = col_text(st, 38);
  s.updated_at = col_text(st, 39);
}

cJSON *spool_to_json(const SpoolRow &s) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "material", s.material.c_str());
  cJSON_AddStringToObject(o, "subtype", s.subtype.c_str());
  cJSON_AddStringToObject(o, "color_name", s.color_name.c_str());
  if (!s.rgba.empty()) {
    cJSON_AddStringToObject(o, "rgba", s.rgba.c_str());
  } else {
    cJSON_AddNullToObject(o, "rgba");
  }
  cJSON_AddStringToObject(o, "extra_colors", s.extra_colors.c_str());
  cJSON_AddStringToObject(o, "effect_type", s.effect_type.c_str());
  cJSON_AddStringToObject(o, "brand", s.brand.c_str());
  cJSON_AddNumberToObject(o, "label_weight", static_cast<double>(s.label_weight));
  cJSON_AddNumberToObject(o, "core_weight", static_cast<double>(s.core_weight));
  if (s.has_core_catalog) {
    cJSON_AddNumberToObject(o, "core_weight_catalog_id", static_cast<double>(s.core_weight_catalog_id));
  } else {
    cJSON_AddNullToObject(o, "core_weight_catalog_id");
  }
  cJSON_AddNumberToObject(o, "weight_used", s.weight_used);
  cJSON_AddNumberToObject(o, "weight_used_baseline", s.weight_used_baseline);
  cJSON_AddStringToObject(o, "slicer_filament", s.slicer_filament.c_str());
  cJSON_AddStringToObject(o, "slicer_filament_name", s.slicer_filament_name.c_str());
  add_nullable_number(o, "nozzle_temp_min", s.has_nozzle_min, static_cast<double>(s.nozzle_temp_min));
  add_nullable_number(o, "nozzle_temp_max", s.has_nozzle_max, static_cast<double>(s.nozzle_temp_max));
  cJSON_AddStringToObject(o, "note", s.note.c_str());
  cJSON_AddStringToObject(o, "tag_uid", s.tag_uid.c_str());
  cJSON_AddStringToObject(o, "tray_uuid", s.tray_uuid.c_str());
  cJSON_AddStringToObject(o, "data_origin", s.data_origin.c_str());
  cJSON_AddStringToObject(o, "tag_type", s.tag_type.c_str());
  add_nullable_number(o, "cost_per_kg", s.has_cost, s.cost_per_kg);
  cJSON_AddBoolToObject(o, "weight_locked", s.weight_locked);
  add_nullable_number(o, "last_scale_weight", s.has_last_scale, static_cast<double>(s.last_scale_weight));
  if (s.has_last_weighed) {
    cJSON_AddStringToObject(o, "last_weighed_at", to_iso_datetime(s.last_weighed_at).c_str());
  } else {
    cJSON_AddNullToObject(o, "last_weighed_at");
  }
  cJSON_AddStringToObject(o, "category", s.category.c_str());
  add_nullable_number(o, "low_stock_threshold_pct", s.has_low_stock, static_cast<double>(s.low_stock_threshold_pct));
  cJSON_AddStringToObject(o, "material_number", s.material_number.c_str());
  cJSON_AddStringToObject(o, "storage_location", s.storage_location.c_str());
  if (s.has_location_id) {
    cJSON_AddNumberToObject(o, "location_id", static_cast<double>(s.location_id));
  } else {
    cJSON_AddNullToObject(o, "location_id");
  }
  cJSON_AddNumberToObject(o, "id", static_cast<double>(s.id));
  if (s.has_added_full) {
    cJSON_AddBoolToObject(o, "added_full", s.added_full);
  } else {
    cJSON_AddNullToObject(o, "added_full");
  }
  if (s.has_last_used) {
    cJSON_AddStringToObject(o, "last_used", to_iso_datetime(s.last_used).c_str());
  } else {
    cJSON_AddNullToObject(o, "last_used");
  }
  if (s.has_last_dried) {
    cJSON_AddStringToObject(o, "last_dried_at", to_iso_datetime(s.last_dried_at).c_str());
  } else {
    cJSON_AddNullToObject(o, "last_dried_at");
  }
  add_nullable_number(o, "last_dried_temp", s.has_last_dried_temp, static_cast<double>(s.last_dried_temp));
  add_nullable_number(o, "last_dried_hours", s.has_last_dried_hours, s.last_dried_hours);
  if (s.has_encode_time) {
    cJSON_AddStringToObject(o, "encode_time", to_iso_datetime(s.encode_time).c_str());
  } else {
    cJSON_AddNullToObject(o, "encode_time");
  }
  if (s.has_archived) {
    cJSON_AddStringToObject(o, "archived_at", to_iso_datetime(s.archived_at).c_str());
  } else {
    cJSON_AddNullToObject(o, "archived_at");
  }
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(s.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(s.updated_at).c_str());
  cJSON_AddArrayToObject(o, "k_profiles");
  cJSON_AddArrayToObject(o, "suppliers");
  return o;
}

bool load_spool_by_id_locked(int64_t id, SpoolRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kSpoolCols + " FROM spool WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_spool_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

inline void bind_opt_text(sqlite3_stmt *st, int idx, bool has, const std::string &value) {
  if (has) {
    sqlite3_bind_text(st, idx, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, idx);
  }
}

bool write_spool_locked(SpoolRow &s, bool insert, int64_t *new_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const char *sql_insert =
      "INSERT INTO spool (material, subtype, color_name, rgba, extra_colors, effect_type, brand, label_weight, "
      "core_weight, core_weight_catalog_id, weight_used, weight_used_baseline, weight_locked, last_scale_weight, "
      "last_weighed_at, slicer_filament, slicer_filament_name, nozzle_temp_min, nozzle_temp_max, note, added_full, "
      "category, low_stock_threshold_pct, material_number, cost_per_kg, storage_location, location_id, last_used, "
      "last_dried_at, last_dried_temp, last_dried_hours, encode_time, tag_uid, tray_uuid, data_origin, tag_type, "
      "archived_at, created_at, updated_at) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,"
      "?19,?20,?21,?22,?23,?24,?25,?26,?27,?28,?29,?30,?31,?32,?33,?34,?35,?36,?37,CURRENT_TIMESTAMP,CURRENT_TIMESTAMP);";
  const char *sql_update =
      "UPDATE spool SET material=?1, subtype=?2, color_name=?3, rgba=?4, extra_colors=?5, effect_type=?6, brand=?7, "
      "label_weight=?8, core_weight=?9, core_weight_catalog_id=?10, weight_used=?11, weight_used_baseline=?12, "
      "weight_locked=?13, last_scale_weight=?14, last_weighed_at=?15, slicer_filament=?16, slicer_filament_name=?17, "
      "nozzle_temp_min=?18, nozzle_temp_max=?19, note=?20, added_full=?21, category=?22, low_stock_threshold_pct=?23, "
      "material_number=?24, cost_per_kg=?25, storage_location=?26, location_id=?27, last_used=?28, last_dried_at=?29, "
      "last_dried_temp=?30, last_dried_hours=?31, encode_time=?32, tag_uid=?33, tray_uuid=?34, data_origin=?35, "
      "tag_type=?36, archived_at=?37, updated_at=CURRENT_TIMESTAMP WHERE id=?38;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, insert ? sql_insert : sql_update, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, s.material.c_str(), static_cast<int>(s.material.size()), SQLITE_TRANSIENT);
  bind_opt_text(st, 2, !s.subtype.empty(), s.subtype);
  bind_opt_text(st, 3, !s.color_name.empty(), s.color_name);
  bind_opt_text(st, 4, !s.rgba.empty(), s.rgba);
  bind_opt_text(st, 5, !s.extra_colors.empty(), s.extra_colors);
  bind_opt_text(st, 6, !s.effect_type.empty(), s.effect_type);
  bind_opt_text(st, 7, !s.brand.empty(), s.brand);
  sqlite3_bind_int64(st, 8, s.label_weight);
  sqlite3_bind_int64(st, 9, s.core_weight);
  if (s.has_core_catalog) {
    sqlite3_bind_int64(st, 10, s.core_weight_catalog_id);
  } else {
    sqlite3_bind_null(st, 10);
  }
  sqlite3_bind_double(st, 11, s.weight_used);
  sqlite3_bind_double(st, 12, s.weight_used_baseline);
  sqlite3_bind_int(st, 13, s.weight_locked ? 1 : 0);
  if (s.has_last_scale) {
    sqlite3_bind_int64(st, 14, s.last_scale_weight);
  } else {
    sqlite3_bind_null(st, 14);
  }
  bind_opt_text(st, 15, s.has_last_weighed, s.last_weighed_at);
  bind_opt_text(st, 16, !s.slicer_filament.empty(), s.slicer_filament);
  bind_opt_text(st, 17, !s.slicer_filament_name.empty(), s.slicer_filament_name);
  if (s.has_nozzle_min) {
    sqlite3_bind_int64(st, 18, s.nozzle_temp_min);
  } else {
    sqlite3_bind_null(st, 18);
  }
  if (s.has_nozzle_max) {
    sqlite3_bind_int64(st, 19, s.nozzle_temp_max);
  } else {
    sqlite3_bind_null(st, 19);
  }
  bind_opt_text(st, 20, !s.note.empty(), s.note);
  if (s.has_added_full) {
    sqlite3_bind_int(st, 21, s.added_full ? 1 : 0);
  } else {
    sqlite3_bind_null(st, 21);
  }
  bind_opt_text(st, 22, !s.category.empty(), s.category);
  if (s.has_low_stock) {
    sqlite3_bind_int64(st, 23, s.low_stock_threshold_pct);
  } else {
    sqlite3_bind_null(st, 23);
  }
  bind_opt_text(st, 24, !s.material_number.empty(), s.material_number);
  if (s.has_cost) {
    sqlite3_bind_double(st, 25, s.cost_per_kg);
  } else {
    sqlite3_bind_null(st, 25);
  }
  bind_opt_text(st, 26, !s.storage_location.empty(), s.storage_location);
  if (s.has_location_id) {
    sqlite3_bind_int64(st, 27, s.location_id);
  } else {
    sqlite3_bind_null(st, 27);
  }
  bind_opt_text(st, 28, s.has_last_used, s.last_used);
  bind_opt_text(st, 29, s.has_last_dried, s.last_dried_at);
  if (s.has_last_dried_temp) {
    sqlite3_bind_int64(st, 30, s.last_dried_temp);
  } else {
    sqlite3_bind_null(st, 30);
  }
  if (s.has_last_dried_hours) {
    sqlite3_bind_double(st, 31, s.last_dried_hours);
  } else {
    sqlite3_bind_null(st, 31);
  }
  bind_opt_text(st, 32, s.has_encode_time, s.encode_time);
  bind_opt_text(st, 33, !s.tag_uid.empty(), s.tag_uid);
  bind_opt_text(st, 34, !s.tray_uuid.empty(), s.tray_uuid);
  bind_opt_text(st, 35, !s.data_origin.empty(), s.data_origin);
  bind_opt_text(st, 36, !s.tag_type.empty(), s.tag_type);
  bind_opt_text(st, 37, s.has_archived, s.archived_at);
  if (!insert) sqlite3_bind_int64(st, 38, s.id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  if (ok && insert && new_id != nullptr) *new_id = sqlite3_last_insert_rowid(db);
  sqlite3_finalize(st);
  return ok;
}

// Normalizes extra_colors (upstream normalize_extra_colors) -> false on bad input.
bool normalize_extra_colors(const std::string &raw, std::string *out) {
  out->clear();
  std::vector<std::string> tokens;
  size_t start = 0;
  while (start <= raw.size()) {
    const size_t comma = raw.find(',', start);
    std::string token = trim_copy(comma == std::string::npos ? raw.substr(start) : raw.substr(start, comma - start));
    if (!token.empty()) {
      if (token[0] == '#') token.erase(0, 1);
      token = to_lower_ascii(token);
      if (token.size() != 6 && token.size() != 8) return false;
      for (char c : token) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
      }
      tokens.push_back(token);
    }
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  if (tokens.empty()) return true;
  if (tokens.size() > 8) return false;
  for (size_t i = 0; i < tokens.size(); i++) {
    if (i > 0) *out += ',';
    *out += tokens[i];
  }
  return true;
}

bool normalize_effect_type(const std::string &raw, std::string *out) {
  std::string t = to_lower_ascii(trim_copy(raw));
  for (char &c : t) {
    if (c == '_' || c == ' ') c = '-';
  }
  static const char *const kAllowed[] = {"sparkle", "wood",  "marble",   "glow",      "matte",      "silk",
                                         "galaxy",  "rainbow", "metal",  "translucent", "gradient", "dual-color",
                                         "tri-color", "multicolor", nullptr};
  if (t.empty()) {
    out->clear();
    return true;
  }
  for (const char *const *a = kAllowed; *a != nullptr; a++) {
    if (t == *a) {
      *out = t;
      return true;
    }
  }
  return false;
}

bool is_valid_rgba(const std::string &raw) {
  if (raw.size() != 8) return false;
  for (char c : raw) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

// Resolves location_id / storage_location for spool create/update, mirroring
// upstream resolve_spool_location_fields: location_id wins; storage_location is
// resolved by name and auto-creates a Location row when absent (needed for
// free-text shelf locations such as "Billy-01 Row 2 Col 5"). Returns false
// with error detail for an unknown location_id or failed insert.
bool resolve_spool_location_locked(const cJSON *body, SpoolRow &s, bool *was_present, std::string *error) {
  const cJSON *loc_j = field(body, "location_id");
  if (loc_j != nullptr) {
    *was_present = true;
    if (cJSON_IsNull(loc_j)) {
      s.has_location_id = false;
      s.location_id = 0;
      s.storage_location.clear();
      return true;
    }
    if (!is_json_int(loc_j) || static_cast<int64_t>(loc_j->valuedouble) <= 0) {
      *error = "Invalid request";
      return false;
    }
    const int64_t wanted = static_cast<int64_t>(loc_j->valuedouble);
    LocationRow loc;
    if (!load_location_by_id_locked(wanted, loc)) {
      *error = "Location " + std::to_string(wanted) + " not found";
      return false;
    }
    s.has_location_id = true;
    s.location_id = loc.id;
    s.storage_location = loc.name;
    return true;
  }
  const cJSON *storage_j = field(body, "storage_location");
  if (storage_j != nullptr) {
    *was_present = true;
    if (cJSON_IsNull(storage_j) || !cJSON_IsString(storage_j) || storage_j->valuestring == nullptr) {
      if (!cJSON_IsNull(storage_j) && !cJSON_IsString(storage_j)) {
        *error = "Invalid request";
        return false;
      }
      s.has_location_id = false;
      s.location_id = 0;
      s.storage_location.clear();
      return true;
    }
    const std::string raw = trim_copy(storage_j->valuestring);
    if (raw.empty()) {
      s.has_location_id = false;
      s.location_id = 0;
      s.storage_location.clear();
      return true;
    }
    LocationRow loc;
    const std::string key = location_key(raw);
    if (!load_location_by_key_locked(key, loc)) {
      sqlite3 *db = bam_storage_db();
      if (db == nullptr) {
        *error = "Failed to create location";
        return false;
      }
      sqlite3_stmt *st = nullptr;
      const char *sql =
          "INSERT INTO locations (name, name_key, identifier, created_at, updated_at) "
          "VALUES (?1, ?2, NULL, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        *error = "Failed to create location";
        return false;
      }
      sqlite3_bind_text(st, 1, raw.c_str(), static_cast<int>(raw.size()), SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
      const bool ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!ok) {
        *error = "Failed to create location";
        return false;
      }
      const int64_t created_id = sqlite3_last_insert_rowid(db);
      if (!load_location_by_id_locked(created_id, loc)) {
        *error = "Failed to create location";
        return false;
      }
    }
    s.has_location_id = true;
    s.location_id = loc.id;
    s.storage_location = loc.name;
  }
  return true;
}

// ---- filaments (Phase 2b catalog) -----------------------------------------

constexpr const char *kFilamentCols =
    "id, name, type, brand, color, color_hex, cost_per_kg, spool_weight_g, currency, density, print_temp_min, "
    "print_temp_max, bed_temp_min, bed_temp_max, created_at, updated_at";

struct FilamentRow {
  int64_t id = 0;
  std::string name, type, brand, color, color_hex, currency = "USD";
  bool has_brand = false, has_color = false, has_color_hex = false;
  double cost_per_kg = 25.0, spool_weight_g = 1000.0;
  bool has_density = false;
  double density = 0.0;
  bool has_print_min = false, has_print_max = false, has_bed_min = false, has_bed_max = false;
  int64_t print_temp_min = 0, print_temp_max = 0, bed_temp_min = 0, bed_temp_max = 0;
  std::string created_at, updated_at;
};

void load_filament_row(sqlite3_stmt *st, FilamentRow &f) {
  f = FilamentRow{};
  f.id = sqlite3_column_int64(st, 0);
  f.name = col_text(st, 1);
  f.type = col_text(st, 2);
  f.has_brand = col_has(st, 3);
  f.brand = col_text(st, 3);
  f.has_color = col_has(st, 4);
  f.color = col_text(st, 4);
  f.has_color_hex = col_has(st, 5);
  f.color_hex = col_text(st, 5);
  f.cost_per_kg = sqlite3_column_double(st, 6);
  f.spool_weight_g = sqlite3_column_double(st, 7);
  f.currency = col_text(st, 8);
  if (f.currency.empty()) f.currency = "USD";
  f.has_density = col_has(st, 9);
  f.density = sqlite3_column_double(st, 9);
  f.has_print_min = col_has(st, 10);
  f.print_temp_min = sqlite3_column_int64(st, 10);
  f.has_print_max = col_has(st, 11);
  f.print_temp_max = sqlite3_column_int64(st, 11);
  f.has_bed_min = col_has(st, 12);
  f.bed_temp_min = sqlite3_column_int64(st, 12);
  f.has_bed_max = col_has(st, 13);
  f.bed_temp_max = sqlite3_column_int64(st, 13);
  f.created_at = col_text(st, 14);
  f.updated_at = col_text(st, 15);
}

bool load_filament_by_id_locked(int64_t id, FilamentRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kFilamentCols + " FROM filaments WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_filament_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *filament_to_json(const FilamentRow &f) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "name", f.name.c_str());
  cJSON_AddStringToObject(o, "type", f.type.c_str());
  add_nullable_text(o, "brand", f.has_brand, f.brand);
  add_nullable_text(o, "color", f.has_color, f.color);
  add_nullable_text(o, "color_hex", f.has_color_hex, f.color_hex);
  cJSON_AddNumberToObject(o, "cost_per_kg", f.cost_per_kg);
  cJSON_AddNumberToObject(o, "spool_weight_g", f.spool_weight_g);
  cJSON_AddStringToObject(o, "currency", f.currency.c_str());
  add_nullable_number(o, "density", f.has_density, f.density);
  add_nullable_number(o, "print_temp_min", f.has_print_min, static_cast<double>(f.print_temp_min));
  add_nullable_number(o, "print_temp_max", f.has_print_max, static_cast<double>(f.print_temp_max));
  add_nullable_number(o, "bed_temp_min", f.has_bed_min, static_cast<double>(f.bed_temp_min));
  add_nullable_number(o, "bed_temp_max", f.has_bed_max, static_cast<double>(f.bed_temp_max));
  cJSON_AddNumberToObject(o, "id", static_cast<double>(f.id));
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(f.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(f.updated_at).c_str());
  return o;
}

bool valid_color_hex(const std::string &s) {
  if (s.size() != 7 || s[0] != '#') return false;
  for (size_t i = 1; i < s.size(); i++) {
    if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
  }
  return true;
}

bool write_filament_locked(FilamentRow &f, bool insert, int64_t *new_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const char *sql_insert =
      "INSERT INTO filaments (name, type, brand, color, color_hex, cost_per_kg, spool_weight_g, currency, density, "
      "print_temp_min, print_temp_max, bed_temp_min, bed_temp_max, created_at, updated_at) "
      "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,CURRENT_TIMESTAMP,CURRENT_TIMESTAMP);";
  const char *sql_update =
      "UPDATE filaments SET name=?1, type=?2, brand=?3, color=?4, color_hex=?5, cost_per_kg=?6, spool_weight_g=?7, "
      "currency=?8, density=?9, print_temp_min=?10, print_temp_max=?11, bed_temp_min=?12, bed_temp_max=?13, "
      "updated_at=CURRENT_TIMESTAMP WHERE id=?14;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, insert ? sql_insert : sql_update, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, f.name.c_str(), static_cast<int>(f.name.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, f.type.c_str(), static_cast<int>(f.type.size()), SQLITE_TRANSIENT);
  bind_opt_text(st, 3, f.has_brand, f.brand);
  bind_opt_text(st, 4, f.has_color, f.color);
  bind_opt_text(st, 5, f.has_color_hex, f.color_hex);
  sqlite3_bind_double(st, 6, f.cost_per_kg);
  sqlite3_bind_double(st, 7, f.spool_weight_g);
  sqlite3_bind_text(st, 8, f.currency.c_str(), static_cast<int>(f.currency.size()), SQLITE_TRANSIENT);
  if (f.has_density) {
    sqlite3_bind_double(st, 9, f.density);
  } else {
    sqlite3_bind_null(st, 9);
  }
  if (f.has_print_min) {
    sqlite3_bind_int64(st, 10, f.print_temp_min);
  } else {
    sqlite3_bind_null(st, 10);
  }
  if (f.has_print_max) {
    sqlite3_bind_int64(st, 11, f.print_temp_max);
  } else {
    sqlite3_bind_null(st, 11);
  }
  if (f.has_bed_min) {
    sqlite3_bind_int64(st, 12, f.bed_temp_min);
  } else {
    sqlite3_bind_null(st, 12);
  }
  if (f.has_bed_max) {
    sqlite3_bind_int64(st, 13, f.bed_temp_max);
  } else {
    sqlite3_bind_null(st, 13);
  }
  if (!insert) sqlite3_bind_int64(st, 14, f.id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  if (ok && insert && new_id != nullptr) *new_id = sqlite3_last_insert_rowid(db);
  sqlite3_finalize(st);
  return ok;
}

// ---- spool assignments (Phase 2b) -----------------------------------------

struct AssignmentRow {
  int64_t id = 0, spool_id = 0, printer_id = 0, ams_id = 0, tray_id = 0;
  bool has_fp_color = false, has_fp_type = false;
  std::string fp_color, fp_type;
  std::string created_at;
};

void load_assignment_row(sqlite3_stmt *st, AssignmentRow &a) {
  a = AssignmentRow{};
  a.id = sqlite3_column_int64(st, 0);
  a.spool_id = sqlite3_column_int64(st, 1);
  a.printer_id = sqlite3_column_int64(st, 2);
  a.ams_id = sqlite3_column_int64(st, 3);
  a.tray_id = sqlite3_column_int64(st, 4);
  a.has_fp_color = col_has(st, 5);
  a.fp_color = col_text(st, 5);
  a.has_fp_type = col_has(st, 6);
  a.fp_type = col_text(st, 6);
  a.created_at = col_text(st, 7);
}

constexpr const char *kAssignmentCols =
    "id, spool_id, printer_id, ams_id, tray_id, fingerprint_color, fingerprint_type, created_at";

cJSON *assignment_to_json_locked(const AssignmentRow &a) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(a.id));
  cJSON_AddNumberToObject(o, "spool_id", static_cast<double>(a.spool_id));
  cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(a.printer_id));
  std::string printer_name, printer_model;
  bool has_printer = false;
  PrinterRow printer;
  if (load_printer_by_id_locked(a.printer_id, printer)) {
    has_printer = true;
    printer_name = printer.name;
    if (printer.has_model) printer_model = printer.model;
  }
  if (has_printer) {
    cJSON_AddStringToObject(o, "printer_name", printer_name.c_str());
  } else {
    cJSON_AddNullToObject(o, "printer_name");
  }
  cJSON_AddNumberToObject(o, "ams_id", static_cast<double>(a.ams_id));
  cJSON_AddNumberToObject(o, "tray_id", static_cast<double>(a.tray_id));
  add_nullable_text(o, "fingerprint_color", a.has_fp_color, a.fp_color);
  add_nullable_text(o, "fingerprint_type", a.has_fp_type, a.fp_type);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(a.created_at).c_str());
  SpoolRow spool;
  if (load_spool_by_id_locked(a.spool_id, spool)) {
    cJSON_AddItemToObject(o, "spool", spool_to_json(spool));
  } else {
    cJSON_AddNullToObject(o, "spool");
  }
  cJSON_AddBoolToObject(o, "configured", false);
  cJSON_AddBoolToObject(o, "pending_config", false);
  cJSON_AddBoolToObject(o, "printer_offline", true);
  cJSON_AddNullToObject(o, "ams_label");
  if (has_printer && printer.has_model) {
    cJSON_AddStringToObject(o, "printer_model", printer_model.c_str());
  } else {
    cJSON_AddNullToObject(o, "printer_model");
  }
  return o;
}

struct FreedSlot {
  int64_t printer_id = 0;
  int64_t ams_id = 0;
  int64_t tray_id = 0;
};

std::vector<FreedSlot> load_slots_for_spool_locked(int64_t spool_id, int64_t except_printer_id,
                                                   int64_t except_ams_id, int64_t except_tray_id) {
  std::vector<FreedSlot> slots;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return slots;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT printer_id, ams_id, tray_id FROM spool_assignment WHERE spool_id = ?1 ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return slots;
  sqlite3_bind_int64(st, 1, spool_id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    FreedSlot slot;
    slot.printer_id = sqlite3_column_int64(st, 0);
    slot.ams_id = sqlite3_column_int64(st, 1);
    slot.tray_id = sqlite3_column_int64(st, 2);
    if (slot.printer_id == except_printer_id && slot.ams_id == except_ams_id && slot.tray_id == except_tray_id) {
      continue;
    }
    slots.push_back(slot);
  }
  sqlite3_finalize(st);
  return slots;
}

void delete_assignments_for_spool_locked(int64_t spool_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM spool_assignment WHERE spool_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, spool_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

void delete_assignments_for_printer_locked(int64_t printer_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM spool_assignment WHERE printer_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, printer_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

// ---- printer locations (Phase 2b, mirrors upstream #2962) ------------------

constexpr const char *kDuplicateLocationDetail = "A location with this name already exists";

struct PrinterLocationRow {
  int64_t id = 0;
  std::string name, icon, color, created_at, updated_at;
  bool has_icon = false, has_color = false;
};

struct PrinterLocationEntry {
  bool has_id = false;
  int64_t id = 0;
  std::string name, icon, color;
  bool has_icon = false, has_color = false;
  int64_t printer_count = 0;
};

bool valid_location_icon(const std::string &s) {
  if (s.empty() || s.size() > 50) return false;
  for (char c : s) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (!((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '-')) return false;
  }
  return true;
}

// Reads an optional style field (icon/color): an explicit key is "present"
// even when null/blank (which clears the value); non-blank values must pass
// `validate`. Returns false on wrong type or invalid pattern.
bool read_style_field(const cJSON *body, const char *key, bool *present, std::string *value,
                      bool (*validate)(const std::string &)) {
  const cJSON *it = field(body, key);
  if (it == nullptr) return true;
  *present = true;
  value->clear();
  if (cJSON_IsNull(it)) return true;
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string raw = it->valuestring;
  if (trim_copy(raw).empty()) return true;
  if (!validate(raw)) return false;
  *value = raw;
  return true;
}

struct ResolvedPrinterScope {
  bool restricted = false;
  std::vector<int64_t> ids;  // sorted when restricted
};

ResolvedPrinterScope resolve_printer_scope_locked(const bam_auth_caller_t *caller) {
  ResolvedPrinterScope out;
  bool unrestricted = false;
  std::vector<int64_t> ids;
  if (!bam_auth_printer_scope_ids_locked(caller, &unrestricted, &ids)) {
    out.restricted = true;  // fail closed
    return out;
  }
  if (unrestricted) return out;
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  out.restricted = true;
  out.ids = std::move(ids);
  return out;
}

bool scope_allows_id(const ResolvedPrinterScope &scope, int64_t printer_id) {
  if (!scope.restricted) return true;
  return std::binary_search(scope.ids.begin(), scope.ids.end(), printer_id);
}

constexpr const char *kLocationScopeDetail =
    "This location also holds printers you can't access, so only someone who can see them all may change it.";

cJSON *ensure_location_all_in_scope_locked(const ResolvedPrinterScope &scope,
                                           const std::vector<std::string> &names, int *status) {
  if (!scope.restricted || names.empty()) return nullptr;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return nullptr;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT id FROM printers WHERE location = ?1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return nullptr;
  bool blocked = false;
  for (const auto &name : names) {
    if (name.empty()) continue;
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
      if (!scope_allows_id(scope, sqlite3_column_int64(st, 0))) {
        blocked = true;
        break;
      }
    }
    if (blocked) break;
  }
  sqlite3_finalize(st);
  if (!blocked) return nullptr;
  return status_error(403, kLocationScopeDetail, status);
}

std::map<std::string, int64_t> printer_location_counts_locked(const ResolvedPrinterScope *scope = nullptr) {
  std::map<std::string, int64_t> counts;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return counts;
  if (scope != nullptr && scope->restricted) {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT id, location FROM printers WHERE location IS NOT NULL AND trim(location) <> '';";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return counts;
    while (sqlite3_step(st) == SQLITE_ROW) {
      if (!scope_allows_id(*scope, sqlite3_column_int64(st, 0))) continue;
      counts[col_text(st, 1)]++;
    }
    sqlite3_finalize(st);
    return counts;
  }
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT location, count(*) FROM printers WHERE location IS NOT NULL AND trim(location) <> '' "
      "GROUP BY location;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return counts;
  while (sqlite3_step(st) == SQLITE_ROW) counts[col_text(st, 0)] = sqlite3_column_int64(st, 1);
  sqlite3_finalize(st);
  return counts;
}

void load_printer_location_row(sqlite3_stmt *st, PrinterLocationRow &out) {
  out = PrinterLocationRow{};
  out.id = sqlite3_column_int64(st, 0);
  out.name = col_text(st, 1);
  out.has_icon = col_has(st, 2);
  out.icon = col_text(st, 2);
  out.has_color = col_has(st, 3);
  out.color = col_text(st, 3);
  out.created_at = col_text(st, 4);
  out.updated_at = col_text(st, 5);
}

bool load_printer_location_by_name_locked(const std::string &name, PrinterLocationRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, name, icon, color, created_at, updated_at FROM printer_locations WHERE name = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_printer_location_row(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

std::vector<PrinterLocationRow> load_printer_locations_locked() {
  std::vector<PrinterLocationRow> rows;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return rows;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT id, name, icon, color, created_at, updated_at FROM printer_locations ORDER BY id;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return rows;
  while (sqlite3_step(st) == SQLITE_ROW) {
    PrinterLocationRow r;
    load_printer_location_row(st, r);
    rows.push_back(r);
  }
  sqlite3_finalize(st);
  return rows;
}

bool printer_location_name_taken_locked(const std::string &name, const std::string &ignore) {
  const std::string key = to_lower_ascii(name);
  for (const auto &r : load_printer_locations_locked()) {
    if (r.name != ignore && to_lower_ascii(r.name) == key) return true;
  }
  for (const auto &kv : printer_location_counts_locked()) {
    if (kv.first != ignore && to_lower_ascii(kv.first) == key) return true;
  }
  return false;
}

bool printer_location_conflicts_locked(const std::string &name) {
  PrinterLocationRow row;
  if (load_printer_location_by_name_locked(name, row)) return false;
  if (printer_location_counts_locked().count(name) != 0) return false;
  return printer_location_name_taken_locked(name, "");
}

// Natural order: digit runs compare numerically, text case-insensitively.
bool natural_location_less(const std::string &a, const std::string &b) {
  size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    const bool da = std::isdigit(static_cast<unsigned char>(a[i])) != 0;
    const bool db = std::isdigit(static_cast<unsigned char>(b[j])) != 0;
    if (da && db) {
      size_t i2 = i, j2 = j;
      while (i2 < a.size() && std::isdigit(static_cast<unsigned char>(a[i2]))) i2++;
      while (j2 < b.size() && std::isdigit(static_cast<unsigned char>(b[j2]))) j2++;
      size_t ia = i, jb = j;
      while (ia < i2 && a[ia] == '0') ia++;
      while (jb < j2 && b[jb] == '0') jb++;
      const size_t la = i2 - ia, lb = j2 - jb;
      if (la != lb) return la < lb;
      for (size_t k = 0; k < la; k++) {
        if (a[ia + k] != b[jb + k]) return a[ia + k] < b[jb + k];
      }
      i = i2;
      j = j2;
      continue;
    }
    const unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i])));
    const unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[j])));
    if (ca != cb) return ca < cb;
    i++;
    j++;
  }
  return (a.size() - i) < (b.size() - j);
}

// Sorted names of groups granted any of `names` (group_locations).
std::vector<std::string> location_grantees_locked(const std::vector<std::string> &names) {
  std::vector<std::string> out;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return out;
  for (const auto &name : names) {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT DISTINCT g.name FROM group_locations gl JOIN groups g ON g.id = gl.group_id "
        "WHERE gl.location = ?1;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) continue;
    sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) out.push_back(col_text(st, 0));
    sqlite3_finalize(st);
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

// Moving printers into/out of a granted location changes group access; only
// an admin may do that while auth is enabled (upstream #1727).
cJSON *check_location_access_change_locked(const std::vector<std::string> &grantees, const bam_auth_caller_t *caller,
                                           int *status) {
  if (grantees.empty() || !is_auth_enabled_locked()) return nullptr;
  if (caller != nullptr && caller->has_user && caller->is_admin) return nullptr;
  std::string names;
  for (size_t i = 0; i < grantees.size(); i++) {
    if (i != 0) names += ", ";
    names += grantees[i];
  }
  const std::string detail = "This changes which printers the groups " + names +
                             " can access through their locations. Only an admin can do that.";
  return status_error(403, detail.c_str(), status);
}

cJSON *printer_location_to_json(const PrinterLocationEntry &e) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  if (e.has_id) {
    cJSON_AddNumberToObject(o, "id", static_cast<double>(e.id));
  } else {
    cJSON_AddNullToObject(o, "id");
  }
  cJSON_AddStringToObject(o, "name", e.name.c_str());
  add_nullable_text(o, "icon", e.has_icon, e.icon);
  add_nullable_text(o, "color", e.has_color, e.color);
  cJSON_AddNumberToObject(o, "printer_count", static_cast<double>(e.printer_count));
  return o;
}

bam_domain_event_cb_t s_event_cb = nullptr;

// Takes ownership of `obj`.
void emit_event_json(cJSON *obj) {
  if (obj == nullptr) return;
  if (s_event_cb != nullptr) {
    char *text = cJSON_PrintUnformatted(obj);
    if (text != nullptr) {
      s_event_cb(text);
      cJSON_free(text);
    }
  }
  cJSON_Delete(obj);
}

void emit_inventory_changed() {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return;
  cJSON_AddStringToObject(o, "type", "inventory_changed");
  emit_event_json(o);
}

void emit_spool_assignment_changed(int64_t printer_id, int64_t ams_id, int64_t tray_id) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return;
  cJSON_AddStringToObject(o, "type", "spool_assignment_changed");
  cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(printer_id));
  cJSON_AddNumberToObject(o, "ams_id", static_cast<double>(ams_id));
  cJSON_AddNumberToObject(o, "tray_id", static_cast<double>(tray_id));
  emit_event_json(o);
}

void emit_printer_locations_changed() {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return;
  cJSON_AddStringToObject(o, "type", "printer_locations_changed");
  emit_event_json(o);
}

void emit_printer_plates_changed(int64_t printer_id, bool has_remaining, int64_t remaining, bool has_capacity,
                                 int64_t capacity) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return;
  cJSON_AddStringToObject(o, "type", "printer_plates_changed");
  cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(printer_id));
  cJSON *data = cJSON_AddObjectToObject(o, "data");
  if (data != nullptr) {
    if (has_remaining) {
      cJSON_AddNumberToObject(data, "plates_remaining", static_cast<double>(remaining));
    } else {
      cJSON_AddNullToObject(data, "plates_remaining");
    }
    if (has_capacity) {
      cJSON_AddNumberToObject(data, "plate_capacity", static_cast<double>(capacity));
    } else {
      cJSON_AddNullToObject(data, "plate_capacity");
    }
  }
  emit_event_json(o);
}

void emit_freed_slots(const std::vector<FreedSlot> &freed) {
  for (const auto &slot : freed) emit_spool_assignment_changed(slot.printer_id, slot.ams_id, slot.tray_id);
}

}  // namespace

extern "C" {

void bam_domain_set_event_callback(bam_domain_event_cb_t callback) { s_event_cb = callback; }

esp_err_t bam_domain_init(void) {
  if (bam_storage_db() == nullptr) return ESP_ERR_INVALID_STATE;
  DbLock lock;
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS printers ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(100) NOT NULL, "
      "serial_number VARCHAR(50) NOT NULL UNIQUE, "
      "ip_address VARCHAR(253) NOT NULL, "
      "access_code VARCHAR(20) NOT NULL, "
      "model VARCHAR(50), "
      "location VARCHAR(100), "
      "nozzle_count INTEGER DEFAULT 1, "
      "is_active BOOLEAN DEFAULT 1, "
      "auto_archive BOOLEAN DEFAULT 1, "
      "print_hours_offset REAL DEFAULT 0, "
      "wear_cost_per_hour REAL, "
      "dispatch_priority INTEGER, "
      "runtime_seconds INTEGER DEFAULT 0, "
      "print_count INTEGER DEFAULT 0, "
      "filament_grams_total REAL DEFAULT 0, "
      "external_camera_url VARCHAR(500), "
      "external_camera_type VARCHAR(20), "
      "external_camera_enabled BOOLEAN DEFAULT 0, "
      "external_camera_snapshot_url VARCHAR(500), "
      "camera_rotation INTEGER DEFAULT 0, "
      "camera_light_auto BOOLEAN DEFAULT 0, "
      "plate_detection_enabled BOOLEAN DEFAULT 0, "
      "plate_capacity INTEGER, "
      "plates_remaining INTEGER, "
      "plate_changer_show_count BOOLEAN DEFAULT 1, "
      "require_plate_clear BOOLEAN, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_printers_serial_number ON printers (serial_number);",
      "CREATE INDEX IF NOT EXISTS ix_printers_name ON printers (name);",

      "CREATE TABLE IF NOT EXISTS locations ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(255) NOT NULL UNIQUE, "
      "name_key VARCHAR(255) NOT NULL UNIQUE, "
      "identifier VARCHAR(100), "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_locations_name_key ON locations (name_key);",

      "CREATE TABLE IF NOT EXISTS spool ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "material VARCHAR(50) NOT NULL, "
      "subtype VARCHAR(50), "
      "color_name VARCHAR(100), "
      "rgba VARCHAR(8), "
      "extra_colors VARCHAR(255), "
      "effect_type VARCHAR(20), "
      "brand VARCHAR(100), "
      "label_weight INTEGER DEFAULT 1000, "
      "core_weight INTEGER DEFAULT 250, "
      "core_weight_catalog_id INTEGER, "
      "weight_used REAL DEFAULT 0, "
      "weight_used_baseline REAL DEFAULT 0, "
      "weight_locked BOOLEAN DEFAULT 0, "
      "last_scale_weight INTEGER, "
      "last_weighed_at DATETIME, "
      "slicer_filament VARCHAR(50), "
      "slicer_filament_name VARCHAR(100), "
      "nozzle_temp_min INTEGER, "
      "nozzle_temp_max INTEGER, "
      "note VARCHAR(500), "
      "added_full BOOLEAN, "
      "category VARCHAR(50), "
      "low_stock_threshold_pct INTEGER, "
      "material_number VARCHAR(64), "
      "cost_per_kg REAL, "
      "storage_location VARCHAR(255), "
      "location_id INTEGER REFERENCES locations (id) ON DELETE SET NULL, "
      "last_used DATETIME, "
      "last_dried_at DATETIME, "
      "last_dried_temp INTEGER, "
      "last_dried_hours REAL, "
      "encode_time DATETIME, "
      "tag_uid VARCHAR(32), "
      "tray_uuid VARCHAR(32), "
      "data_origin VARCHAR(20), "
      "tag_type VARCHAR(20), "
      "archived_at DATETIME, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_spool_location_id ON spool (location_id);",
      // Phase 2b: filament catalog + AMS slot assignments, schema_version -> '6'.
      "CREATE TABLE IF NOT EXISTS filaments ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(100) NOT NULL, "
      "type VARCHAR(50) NOT NULL, "
      "brand VARCHAR(100), "
      "color VARCHAR(50), "
      "color_hex VARCHAR(7), "
      "cost_per_kg REAL DEFAULT 25.0, "
      "spool_weight_g REAL DEFAULT 1000.0, "
      "currency VARCHAR(3) DEFAULT 'USD', "
      "density REAL, "
      "print_temp_min INTEGER, "
      "print_temp_max INTEGER, "
      "bed_temp_min INTEGER, "
      "bed_temp_max INTEGER, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE TABLE IF NOT EXISTS spool_assignment ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "spool_id INTEGER NOT NULL REFERENCES spool (id) ON DELETE CASCADE, "
      "printer_id INTEGER NOT NULL REFERENCES printers (id) ON DELETE CASCADE, "
      "ams_id INTEGER NOT NULL, "
      "tray_id INTEGER NOT NULL, "
      "fingerprint_color VARCHAR(8), "
      "fingerprint_type VARCHAR(50), "
      "assigned_by_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "UNIQUE (printer_id, ams_id, tray_id));",
      "CREATE INDEX IF NOT EXISTS ix_spool_assignment_spool_id ON spool_assignment (spool_id);",
      "CREATE INDEX IF NOT EXISTS ix_spool_assignment_printer_id ON spool_assignment (printer_id);",
      // Phase 2b: printer locations (styled groups unioned with printers.location), schema_version -> '7'.
      "CREATE TABLE IF NOT EXISTS printer_locations ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(100) NOT NULL UNIQUE, "
      "icon VARCHAR(50), "
      "color VARCHAR(7), "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      // Phase 2c: external sidebar links + badges, schema_version -> '9'.
      "CREATE TABLE IF NOT EXISTS external_links ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(50) NOT NULL, url VARCHAR(500) NOT NULL, "
      "icon VARCHAR(50) DEFAULT 'link', custom_icon VARCHAR(255), open_in_new_tab BOOLEAN DEFAULT 0, "
      "sort_order INTEGER DEFAULT 0, created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE TABLE IF NOT EXISTS external_link_badges ("
      "link_id INTEGER PRIMARY KEY REFERENCES external_links (id) ON DELETE CASCADE, count INTEGER DEFAULT 0, "
      "updated_at DATETIME NOT NULL);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '9') "
      "ON CONFLICT(key) DO UPDATE SET value='9';",
  };
  for (const char *sql : stmts) {
    if (!exec_ok(sql)) {
      ESP_LOGE(kDomainTag, "Domain schema init failed");
      return ESP_FAIL;
    }
  }
  ESP_LOGI(kDomainTag, "Domain tables ready (printers, locations, spool; schema v5)");
  return ESP_OK;
}

// ---- Printers --------------------------------------------------------------

cJSON *bam_printers_list_json(const bam_auth_caller_t *caller, bool include_secrets, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<int64_t> ids;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id FROM printers ORDER BY name, id;", -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const int64_t id = sqlite3_column_int64(st, 0);
        if (scope_allows_id(scope, id)) ids.push_back(id);
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (int64_t id : ids) {
    PrinterRow row;
    bool found = false;
    {
      DbLock lock;
      found = load_printer_by_id_locked(id, row);
    }
    if (found) cJSON_AddItemToArray(arr, printer_to_json(row, include_secrets));
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_printers_get_json(int64_t printer_id, const bam_auth_caller_t *caller, bool include_secrets,
                             int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  PrinterRow row;
  {
    DbLock lock;
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    if (!scope_allows_id(scope, printer_id) || !load_printer_by_id_locked(printer_id, row)) {
      return status_error(404, "Printer not found", status);
    }
  }
  cJSON *obj = printer_to_json(row, include_secrets);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_printers_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  PrinterRow p;
  std::string name, serial, ip, access, location_raw;
  bool name_p = false, serial_p = false, ip_p = false, access_p = false, location_p = false, location_null = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 100) ||
      !read_str_field(body, "serial_number", &serial, &serial_p, nullptr, 50) ||
      !read_str_field(body, "ip_address", &ip, &ip_p, nullptr, 253) ||
      !read_str_field(body, "access_code", &access, &access_p, nullptr, 20) ||
      !read_str_field(body, "location", &location_raw, &location_p, &location_null, 4096)) {
    return status_error(422, "Invalid request", status);
  }
  if (!name_p || !serial_p || !ip_p || !access_p || name.empty() || serial.empty() || ip.empty() || access.empty()) {
    return status_error(422, "Invalid request", status);
  }
  // normalize_location_name: trimmed, blank folds to no location, at most 100 chars.
  if (location_p) {
    const std::string loc = trim_copy(location_raw);
    if (loc.size() > 100) return status_error(422, "Invalid request", status);
    if (!loc.empty()) {
      p.location = loc;
      p.has_location = true;
    }
  }
  p.name = name;
  p.serial_number = serial;
  p.ip_address = ip;
  p.access_code = access;

  if (!read_str_field(body, "model", &p.model, &p.has_model, nullptr, 50) ||
      !read_bool_field(body, "auto_archive", &p.auto_archive) ||
      !read_str_field(body, "external_camera_url", &p.external_camera_url, &p.has_ext_url, nullptr, 500) ||
      !read_str_field(body, "external_camera_type", &p.external_camera_type, &p.has_ext_type, nullptr, 20) ||
      !read_bool_field(body, "external_camera_enabled", &p.external_camera_enabled) ||
      !read_str_field(body, "external_camera_snapshot_url", &p.external_camera_snapshot_url, &p.has_ext_snap, nullptr,
                      500) ||
      !read_bool_field(body, "camera_light_auto", &p.camera_light_auto) ||
      !read_bool_field(body, "plate_detection_enabled", &p.plate_detection_enabled) ||
      !read_bool_field(body, "plate_changer_show_count", &p.plate_changer_show_count) ||
      !read_bool_field(body, "require_plate_clear", &p.require_plate_clear, &p.has_require_plate_clear)) {
    return status_error(422, "Invalid request", status);
  }
  if (!read_int_field(body, "camera_rotation", &p.camera_rotation, nullptr) ||
      !read_int_field(body, "plate_capacity", &p.plate_capacity, &p.has_plate_capacity) ||
      !read_int_field(body, "plates_remaining", &p.plates_remaining, &p.has_plates_remaining)) {
    return status_error(422, "Invalid request", status);
  }
  if (p.has_plate_capacity && (p.plate_capacity < 1 || p.plate_capacity > 999)) {
    return status_error(422, "Invalid request", status);
  }
  if (p.has_plates_remaining && (p.plates_remaining < 0 || p.plates_remaining > 999)) {
    return status_error(422, "Invalid request", status);
  }
  if (p.has_plate_capacity && p.has_plates_remaining && p.plates_remaining > p.plate_capacity) {
    return status_error(400, "plates_remaining cannot exceed plate_capacity", status);
  }

  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM printers WHERE serial_number = ?1 LIMIT 1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_text(st, 1, p.serial_number.c_str(), static_cast<int>(p.serial_number.size()), SQLITE_TRANSIENT);
      const bool exists = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
      if (exists) return status_error(400, "Printer with this serial number already exists", status);
    }
    if (!write_printer_locked(p, true, &new_id)) return status_error(500, "Failed to create printer", status);
  }
  ESP_LOGI(kDomainTag, "Created printer id=%lld name=%s", static_cast<long long>(new_id), p.name.c_str());
  return bam_printers_get_json(new_id, nullptr, true, status);
}

cJSON *bam_printers_update_json(int64_t printer_id, const bam_auth_caller_t *caller, const cJSON *body,
                                int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  PrinterRow p;
  bool had_location_before = false;
  std::string location_before;
  {
    DbLock lock;
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    if (!scope_allows_id(scope, printer_id) || !load_printer_by_id_locked(printer_id, p)) {
      return status_error(404, "Printer not found", status);
    }
    had_location_before = p.has_location;
    location_before = p.location;
  }
  std::string name, ip, access, model, location, ext_url, ext_type, ext_snap;
  bool name_p = false, ip_p = false, access_p = false, model_p = false, location_p = false, location_null = false;
  bool ext_url_p = false, ext_type_p = false, ext_snap_p = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 100) ||
      !read_str_field(body, "ip_address", &ip, &ip_p, nullptr, 253) ||
      !read_str_field(body, "access_code", &access, &access_p, nullptr, 20) ||
      !read_str_field(body, "model", &model, &model_p, nullptr, 50) ||
      !read_str_field(body, "location", &location, &location_p, &location_null, 4096) ||
      !read_str_field(body, "external_camera_url", &ext_url, &ext_url_p, nullptr, 500) ||
      !read_str_field(body, "external_camera_type", &ext_type, &ext_type_p, nullptr, 20) ||
      !read_str_field(body, "external_camera_snapshot_url", &ext_snap, &ext_snap_p, nullptr, 500) ||
      !read_bool_field(body, "is_active", &p.is_active) ||
      !read_bool_field(body, "auto_archive", &p.auto_archive) ||
      !read_bool_field(body, "external_camera_enabled", &p.external_camera_enabled) ||
      !read_bool_field(body, "camera_light_auto", &p.camera_light_auto) ||
      !read_bool_field(body, "plate_detection_enabled", &p.plate_detection_enabled) ||
      !read_bool_field(body, "plate_changer_show_count", &p.plate_changer_show_count) ||
      !read_bool_field(body, "require_plate_clear", &p.require_plate_clear, &p.has_require_plate_clear)) {
    return status_error(422, "Invalid request", status);
  }
  double hours_offset_dummy = p.print_hours_offset;
  double wear_dummy = p.wear_cost_per_hour;
  int64_t dispatch_dummy = p.dispatch_priority;
  bool hours_p = false, wear_p = false, dispatch_p = false;
  bool capacity_p = false, remaining_p = false;
  int64_t new_capacity = p.plate_capacity, new_remaining = p.plates_remaining;
  if (!read_num_field(body, "print_hours_offset", &hours_offset_dummy, &hours_p) ||
      !read_num_field(body, "wear_cost_per_hour", &wear_dummy, &wear_p) ||
      !read_int_field(body, "dispatch_priority", &dispatch_dummy, &dispatch_p) ||
      !read_int_field(body, "camera_rotation", &p.camera_rotation, nullptr) ||
      !read_int_field(body, "plate_capacity", &new_capacity, &capacity_p) ||
      !read_int_field(body, "plates_remaining", &new_remaining, &remaining_p)) {
    return status_error(422, "Invalid request", status);
  }
  if (name_p) {
    if (name.empty()) return status_error(422, "Invalid request", status);
    p.name = name;
  }
  if (ip_p) {
    if (ip.empty()) return status_error(422, "Invalid request", status);
    p.ip_address = ip;
  }
  if (access_p) {
    if (access.empty()) return status_error(422, "Invalid request", status);
    p.access_code = access;
  }
  if (model_p) {
    p.model = model;
    p.has_model = true;
  }
  if (location_null) {
    p.location.clear();
    p.has_location = false;
  } else if (location_p) {
    const std::string loc = trim_copy(location);
    if (loc.size() > 100) return status_error(422, "Invalid request", status);
    p.location = loc;
    p.has_location = !loc.empty();
  }
  if (ext_url_p) {
    p.external_camera_url = ext_url;
    p.has_ext_url = true;
  }
  if (ext_type_p) {
    p.external_camera_type = ext_type;
    p.has_ext_type = true;
  }
  if (ext_snap_p) {
    p.external_camera_snapshot_url = ext_snap;
    p.has_ext_snap = true;
  }
  if (hours_p) p.print_hours_offset = hours_offset_dummy;
  if (wear_p) {
    if (wear_dummy < 0 || wear_dummy > 100000) return status_error(422, "Invalid request", status);
    p.wear_cost_per_hour = wear_dummy;
    p.has_wear = true;
  }
  if (dispatch_p) {
    if (dispatch_dummy < 0 || dispatch_dummy > 100000) return status_error(422, "Invalid request", status);
    p.dispatch_priority = dispatch_dummy;
    p.has_dispatch = true;
  }
  if (capacity_p) {
    if (new_capacity < 1 || new_capacity > 999) return status_error(422, "Invalid request", status);
    p.plate_capacity = new_capacity;
    p.has_plate_capacity = true;
    // Turning the changer on starts full when no remaining count is supplied.
    if (!remaining_p && !p.has_plates_remaining) {
      p.plates_remaining = new_capacity;
      p.has_plates_remaining = true;
    }
  }
  if (remaining_p) {
    if (new_remaining < 0 || new_remaining > 999) return status_error(422, "Invalid request", status);
    p.plates_remaining = new_remaining;
    p.has_plates_remaining = true;
  }
  if (p.has_plate_capacity && p.has_plates_remaining && p.plates_remaining > p.plate_capacity) {
    return status_error(400, "plates_remaining cannot exceed plate_capacity", status);
  }
  std::vector<std::string> move_check_names;
  bool location_changed = false;
  if (location_p || location_null) {
    const std::string before = had_location_before ? location_before : "";
    const std::string after = p.has_location ? p.location : "";
    if (after != before) {
      location_changed = true;
      if (had_location_before && !location_before.empty()) move_check_names.push_back(location_before);
      if (p.has_location && !p.location.empty()) move_check_names.push_back(p.location);
    }
  }

  {
    DbLock lock;
    if (location_changed) {
      const auto grantees = location_grantees_locked(move_check_names);
      if (!grantees.empty() && is_auth_enabled_locked() &&
          !(caller != nullptr && caller->has_user && caller->is_admin)) {
        return status_error(403,
                            "Moving this printer to another location changes which groups can access it. "
                            "Only an admin can do that.",
                            status);
      }
    }
    if (!write_printer_locked(p, false, nullptr)) return status_error(500, "Failed to update printer", status);
  }
  if (capacity_p || remaining_p) {
    emit_printer_plates_changed(printer_id, p.has_plates_remaining, p.plates_remaining, p.has_plate_capacity,
                                p.plate_capacity);
  }
  return bam_printers_get_json(printer_id, nullptr, true, status);
}

cJSON *bam_printers_delete_json(int64_t printer_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    PrinterRow row;
    if (!scope_allows_id(scope, printer_id) || !load_printer_by_id_locked(printer_id, row)) {
      return status_error(404, "Printer not found", status);
    }
    sqlite3_stmt *st = nullptr;
    const char *del_group = "DELETE FROM group_printers WHERE printer_id = ?1;";
    if (sqlite3_prepare_v2(db, del_group, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM printers WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete printer", status);
    }
    delete_assignments_for_printer_locked(printer_id);
    sqlite3_bind_int64(st, 1, printer_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete printer", status);
  }
  bam_auth_drop_printers_from_api_keys(&printer_id, 1);
  ESP_LOGI(kDomainTag, "Deleted printer id=%lld", static_cast<long long>(printer_id));
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "message", "Printer deleted successfully");
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- Inventory locations ---------------------------------------------------

cJSON *bam_locations_list_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<LocationRow> rows;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const std::string sql = std::string("SELECT ") + kLocationCols + " FROM locations;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to list locations", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      LocationRow loc;
      load_location_row(st, loc);
      loc.spool_count = count_spools_at_location_locked(loc.id);
      rows.push_back(loc);
    }
    sqlite3_finalize(st);
  }
  std::sort(rows.begin(), rows.end(), [](const LocationRow &a, const LocationRow &b) {
    const std::string al = to_lower_ascii(a.name);
    const std::string bl = to_lower_ascii(b.name);
    return al == bl ? a.id < b.id : al < bl;
  });
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (const auto &loc : rows) cJSON_AddItemToArray(arr, location_to_json(loc));
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_locations_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::string name, identifier;
  bool name_p = false, ident_p = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 255) ||
      !read_str_field(body, "identifier", &identifier, &ident_p, nullptr, 100)) {
    return status_error(422, "Invalid request", status);
  }
  if (!name_p) return status_error(422, "Invalid request", status);
  name = trim_copy(name);
  if (name.empty()) return status_error(422, "Invalid request", status);
  const std::string key = location_key(name);
  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    LocationRow existing;
    if (load_location_by_key_locked(key, existing)) {
      return status_error(409, "A location with this name already exists", status);
    }
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "INSERT INTO locations (name, name_key, identifier, created_at, updated_at) "
        "VALUES (?1, ?2, ?3, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to create location", status);
    }
    sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    if (ident_p && !identifier.empty()) {
      sqlite3_bind_text(st, 3, identifier.c_str(), static_cast<int>(identifier.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 3);
    }
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to create location", status);
    new_id = sqlite3_last_insert_rowid(db);
  }
  LocationRow created;
  {
    DbLock lock;
    if (!load_location_by_id_locked(new_id, created)) return status_error(500, "Failed to create location", status);
    created.spool_count = 0;
  }
  emit_inventory_changed();
  cJSON *obj = location_to_json(created);
  if (obj != nullptr && status != nullptr) *status = 201;
  return obj;
}

cJSON *bam_locations_update_json(int64_t location_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::string name, identifier;
  bool name_p = false, ident_p = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 255) ||
      !read_str_field(body, "identifier", &identifier, &ident_p, nullptr, 100)) {
    return status_error(422, "Invalid request", status);
  }
  const std::string trimmed_name = trim_copy(name);
  if (name_p && trimmed_name.empty()) return status_error(422, "Invalid request", status);

  LocationRow loc;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (!load_location_by_id_locked(location_id, loc)) return status_error(404, "Location not found", status);
    std::string new_name = loc.name;
    std::string new_key = loc.name_key;
    if (name_p && trimmed_name != loc.name) {
      new_key = location_key(trimmed_name);
      LocationRow other;
      if (load_location_by_key_locked(new_key, other) && other.id != loc.id) {
        return status_error(409, "A location with this name already exists", status);
      }
      new_name = trimmed_name;
    }
    if (ident_p && identifier.empty()) loc.has_identifier = false;
    if (ident_p && !identifier.empty()) {
      loc.identifier = identifier;
      loc.has_identifier = true;
    }
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE locations SET name = ?1, name_key = ?2, identifier = ?3, updated_at = CURRENT_TIMESTAMP WHERE id = ?4;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to update location", status);
    }
    sqlite3_bind_text(st, 1, new_name.c_str(), static_cast<int>(new_name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, new_key.c_str(), static_cast<int>(new_key.size()), SQLITE_TRANSIENT);
    if (loc.has_identifier) {
      sqlite3_bind_text(st, 3, loc.identifier.c_str(), static_cast<int>(loc.identifier.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 3);
    }
    sqlite3_bind_int64(st, 4, loc.id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update location", status);
    if (new_name != loc.name) {
      // Rename cascades to the denormalized storage_location on assigned spools.
      if (sqlite3_prepare_v2(db, "UPDATE spool SET storage_location = ?1, updated_at = CURRENT_TIMESTAMP WHERE location_id = ?2;",
                             -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, new_name.c_str(), static_cast<int>(new_name.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, loc.id);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
    }
    if (!load_location_by_id_locked(location_id, loc)) return status_error(500, "Failed to update location", status);
    loc.spool_count = count_spools_at_location_locked(loc.id);
  }
  emit_inventory_changed();
  cJSON *obj = location_to_json(loc);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_locations_delete_json(int64_t location_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    LocationRow loc;
    if (!load_location_by_id_locked(location_id, loc)) return status_error(404, "Location not found", status);
    if (count_spools_at_location_locked(location_id) > 0) {
      return status_error(409, "Location has spools assigned and cannot be deleted", status);
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM locations WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete location", status);
    }
    sqlite3_bind_int64(st, 1, location_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete location", status);
  }
  emit_inventory_changed();
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "status", "deleted");
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- Inventory spools ------------------------------------------------------

cJSON *bam_spools_list_json(bool include_archived, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<SpoolRow> rows;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    std::string sql = std::string("SELECT ") + kSpoolCols + " FROM spool ";
    if (!include_archived) sql += "WHERE archived_at IS NULL ";
    sql += "ORDER BY material, brand, color_name, id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to list spools", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      SpoolRow s;
      load_spool_row(st, s);
      rows.push_back(s);
    }
    sqlite3_finalize(st);
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (const auto &s : rows) cJSON_AddItemToArray(arr, spool_to_json(s));
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_spools_get_json(int64_t spool_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  SpoolRow s;
  {
    DbLock lock;
    if (!load_spool_by_id_locked(spool_id, s)) return status_error(404, "Spool not found", status);
  }
  cJSON *obj = spool_to_json(s);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_spools_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  SpoolRow s;
  std::string material;
  bool material_p = false;
  if (!read_str_field(body, "material", &material, &material_p, nullptr, 50)) {
    return status_error(422, "Invalid request", status);
  }
  if (!material_p || material.empty()) return status_error(422, "Invalid request", status);
  s.material = material;

  std::string rgba, extra_raw, effect_raw, material_number;
  bool rgba_p = false, extra_p = false, effect_p = false, matnum_p = false;
  if (!read_str_field(body, "subtype", &s.subtype, nullptr, nullptr, 50) ||
      !read_str_field(body, "color_name", &s.color_name, nullptr, nullptr, 100) ||
      !read_str_field(body, "rgba", &rgba, &rgba_p, nullptr, 8) ||
      !read_str_field(body, "extra_colors", &extra_raw, &extra_p, nullptr, 255) ||
      !read_str_field(body, "effect_type", &effect_raw, &effect_p, nullptr, 50) ||
      !read_str_field(body, "brand", &s.brand, nullptr, nullptr, 100) ||
      !read_bool_field(body, "weight_locked", &s.weight_locked) ||
      !read_str_field(body, "slicer_filament", &s.slicer_filament, nullptr, nullptr, 50) ||
      !read_str_field(body, "slicer_filament_name", &s.slicer_filament_name, nullptr, nullptr, 100) ||
      !read_str_field(body, "note", &s.note, nullptr, nullptr, 500) ||
      !read_bool_field(body, "added_full", &s.added_full, &s.has_added_full) ||
      !read_str_field(body, "category", &s.category, nullptr, nullptr, 50) ||
      !read_str_field(body, "material_number", &material_number, &matnum_p, nullptr, 64) ||
      !read_str_field(body, "tag_uid", &s.tag_uid, nullptr, nullptr, 32) ||
      !read_str_field(body, "tray_uuid", &s.tray_uuid, nullptr, nullptr, 32) ||
      !read_str_field(body, "data_origin", &s.data_origin, nullptr, nullptr, 20) ||
      !read_str_field(body, "tag_type", &s.tag_type, nullptr, nullptr, 20)) {
    return status_error(422, "Invalid request", status);
  }
  if (!read_int_field(body, "label_weight", &s.label_weight, nullptr) ||
      !read_int_field(body, "core_weight", &s.core_weight, nullptr) ||
      !read_int_field(body, "core_weight_catalog_id", &s.core_weight_catalog_id, &s.has_core_catalog) ||
      !read_int_field(body, "nozzle_temp_min", &s.nozzle_temp_min, &s.has_nozzle_min) ||
      !read_int_field(body, "nozzle_temp_max", &s.nozzle_temp_max, &s.has_nozzle_max) ||
      !read_int_field(body, "low_stock_threshold_pct", &s.low_stock_threshold_pct, &s.has_low_stock) ||
      !read_num_field(body, "weight_used", &s.weight_used, nullptr) ||
      !read_num_field(body, "weight_used_baseline", &s.weight_used_baseline, nullptr) ||
      !read_num_field(body, "cost_per_kg", &s.cost_per_kg, &s.has_cost)) {
    return status_error(422, "Invalid request", status);
  }
  if (s.weight_used < 0 || (s.has_cost && s.cost_per_kg < 0)) return status_error(422, "Invalid request", status);
  if (s.has_low_stock && (s.low_stock_threshold_pct < 1 || s.low_stock_threshold_pct > 99)) {
    return status_error(422, "Invalid request", status);
  }
  if (rgba_p) {
    if (rgba.empty()) {
      s.rgba.clear();
    } else if (!is_valid_rgba(rgba)) {
      return status_error(422, "Invalid request", status);
    } else {
      s.rgba = rgba;
    }
  }
  if (extra_p) {
    if (!normalize_extra_colors(extra_raw, &s.extra_colors)) return status_error(422, "Invalid request", status);
  }
  if (effect_p) {
    if (!normalize_effect_type(effect_raw, &s.effect_type)) return status_error(422, "Invalid request", status);
  }
  if (matnum_p) s.material_number = trim_copy(material_number);
  bool last_dried_p = false;
  std::string last_dried;
  if (!read_dt_field(body, "last_dried_at", &last_dried, &last_dried_p)) {
    return status_error(422, "Invalid request", status);
  }
  if (last_dried_p) {
    s.has_last_dried = true;
    s.last_dried_at = last_dried;
  }

  // Used weight entered on creation is locked (upstream _lock_entered_weight).
  const cJSON *locked_j = field(body, "weight_locked");
  if (s.weight_used > 0 && (locked_j == nullptr || cJSON_IsNull(locked_j))) s.weight_locked = true;

  int64_t new_id = 0;
  std::string loc_error;
  {
    DbLock lock;
    if (!resolve_spool_location_locked(body, s, nullptr, &loc_error)) {
      if (loc_error == "Invalid request") return status_error(422, "Invalid request", status);
      return status_error(400, loc_error.c_str(), status);
    }
    if (!write_spool_locked(s, true, &new_id)) return status_error(500, "Failed to create spool", status);
  }
  ESP_LOGI(kDomainTag, "Created spool id=%lld material=%s", static_cast<long long>(new_id), s.material.c_str());
  emit_inventory_changed();
  return bam_spools_get_json(new_id, status);
}

cJSON *bam_spools_update_json(int64_t spool_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  SpoolRow s;
  {
    DbLock lock;
    if (!load_spool_by_id_locked(spool_id, s)) return status_error(404, "Spool not found", status);
  }

  std::string material, rgba, extra_raw, effect_raw, material_number;
  bool material_p = false, rgba_p = false, extra_p = false, effect_p = false, matnum_p = false;
  if (!read_str_field(body, "material", &material, &material_p, nullptr, 50) ||
      !read_str_field(body, "subtype", &s.subtype, nullptr, nullptr, 50) ||
      !read_str_field(body, "color_name", &s.color_name, nullptr, nullptr, 100) ||
      !read_str_field(body, "rgba", &rgba, &rgba_p, nullptr, 8) ||
      !read_str_field(body, "extra_colors", &extra_raw, &extra_p, nullptr, 255) ||
      !read_str_field(body, "effect_type", &effect_raw, &effect_p, nullptr, 50) ||
      !read_str_field(body, "brand", &s.brand, nullptr, nullptr, 100) ||
      !read_str_field(body, "slicer_filament", &s.slicer_filament, nullptr, nullptr, 50) ||
      !read_str_field(body, "slicer_filament_name", &s.slicer_filament_name, nullptr, nullptr, 100) ||
      !read_str_field(body, "note", &s.note, nullptr, nullptr, 500) ||
      !read_str_field(body, "category", &s.category, nullptr, nullptr, 50) ||
      !read_str_field(body, "material_number", &material_number, &matnum_p, nullptr, 64) ||
      !read_str_field(body, "tag_uid", &s.tag_uid, nullptr, nullptr, 32) ||
      !read_str_field(body, "tray_uuid", &s.tray_uuid, nullptr, nullptr, 32) ||
      !read_str_field(body, "data_origin", &s.data_origin, nullptr, nullptr, 20) ||
      !read_str_field(body, "tag_type", &s.tag_type, nullptr, nullptr, 20) ||
      !read_bool_field(body, "weight_locked", &s.weight_locked) ||
      !read_bool_field(body, "added_full", &s.added_full, &s.has_added_full)) {
    return status_error(422, "Invalid request", status);
  }
  if (material_p) {
    if (material.empty()) return status_error(422, "Invalid request", status);
    s.material = material;
  }
  bool weight_used_p = false;
  if (!read_int_field(body, "label_weight", &s.label_weight, nullptr) ||
      !read_int_field(body, "core_weight", &s.core_weight, nullptr) ||
      !read_int_field(body, "core_weight_catalog_id", &s.core_weight_catalog_id, &s.has_core_catalog) ||
      !read_int_field(body, "nozzle_temp_min", &s.nozzle_temp_min, &s.has_nozzle_min) ||
      !read_int_field(body, "nozzle_temp_max", &s.nozzle_temp_max, &s.has_nozzle_max) ||
      !read_int_field(body, "low_stock_threshold_pct", &s.low_stock_threshold_pct, &s.has_low_stock) ||
      !read_num_field(body, "weight_used", &s.weight_used, &weight_used_p) ||
      !read_num_field(body, "weight_used_baseline", &s.weight_used_baseline, nullptr) ||
      !read_num_field(body, "cost_per_kg", &s.cost_per_kg, &s.has_cost)) {
    return status_error(422, "Invalid request", status);
  }
  if (s.has_cost && s.cost_per_kg < 0) return status_error(422, "Invalid request", status);
  if (s.has_low_stock && (s.low_stock_threshold_pct < 1 || s.low_stock_threshold_pct > 99)) {
    return status_error(422, "Invalid request", status);
  }
  if (rgba_p) {
    if (rgba.empty()) {
      s.rgba.clear();
    } else if (!is_valid_rgba(rgba)) {
      return status_error(422, "Invalid request", status);
    } else {
      s.rgba = rgba;
    }
  }
  if (extra_p && !normalize_extra_colors(extra_raw, &s.extra_colors)) {
    return status_error(422, "Invalid request", status);
  }
  if (effect_p && !normalize_effect_type(effect_raw, &s.effect_type)) {
    return status_error(422, "Invalid request", status);
  }
  if (matnum_p) s.material_number = trim_copy(material_number);
  const cJSON *locked_j = field(body, "weight_locked");
  if (weight_used_p && (locked_j == nullptr || cJSON_IsNull(locked_j))) s.weight_locked = true;

  bool last_dried_p = false;
  std::string last_dried;
  if (!read_dt_field(body, "last_dried_at", &last_dried, &last_dried_p)) {
    return status_error(422, "Invalid request", status);
  }
  if (last_dried_p) {
    // A hand-set drying date is not the AMS cycle the temperature/hours describe.
    s.has_last_dried = true;
    s.last_dried_at = last_dried;
    s.has_last_dried_temp = false;
    s.last_dried_temp = 0;
    s.has_last_dried_hours = false;
    s.last_dried_hours = 0.0;
  }

  std::string loc_error;
  {
    DbLock lock;
    if (!resolve_spool_location_locked(body, s, nullptr, &loc_error)) {
      if (loc_error == "Invalid request") return status_error(422, "Invalid request", status);
      return status_error(400, loc_error.c_str(), status);
    }
    if (!write_spool_locked(s, false, nullptr)) return status_error(500, "Failed to update spool", status);
  }
  emit_inventory_changed();
  return bam_spools_get_json(spool_id, status);
}

cJSON *bam_spools_delete_json(int64_t spool_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<FreedSlot> freed;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    SpoolRow s;
    if (!load_spool_by_id_locked(spool_id, s)) return status_error(404, "Spool not found", status);
    freed = load_slots_for_spool_locked(spool_id, 0, 0, 0);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM spool WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete spool", status);
    }
    delete_assignments_for_spool_locked(spool_id);
    sqlite3_bind_int64(st, 1, spool_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete spool", status);
  }
  ESP_LOGI(kDomainTag, "Deleted spool id=%lld", static_cast<long long>(spool_id));
  emit_inventory_changed();
  emit_freed_slots(freed);
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "status", "deleted");
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- /api/v1/filament-catalog (Phase 2b) -----------------------------------

cJSON *bam_filaments_list_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const std::string sql = std::string("SELECT ") + kFilamentCols + " FROM filaments ORDER BY type, name, id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        FilamentRow f;
        load_filament_row(st, f);
        cJSON_AddItemToArray(arr, filament_to_json(f));
      }
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_filaments_get_json(int64_t filament_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  FilamentRow f;
  {
    DbLock lock;
    if (!load_filament_by_id_locked(filament_id, f)) return status_error(404, "Filament not found", status);
  }
  cJSON *obj = filament_to_json(f);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_filaments_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  FilamentRow f;
  std::string name, type, color_hex, currency;
  bool name_p = false, type_p = false, hex_p = false, currency_p = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 100) ||
      !read_str_field(body, "type", &type, &type_p, nullptr, 50) ||
      !read_str_field(body, "brand", &f.brand, &f.has_brand, nullptr, 100) ||
      !read_str_field(body, "color", &f.color, &f.has_color, nullptr, 50) ||
      !read_str_field(body, "color_hex", &color_hex, &hex_p, nullptr, 7) ||
      !read_str_field(body, "currency", &currency, &currency_p, nullptr, 8) ||
      !read_num_field(body, "cost_per_kg", &f.cost_per_kg, nullptr) ||
      !read_num_field(body, "spool_weight_g", &f.spool_weight_g, nullptr) ||
      !read_num_field(body, "density", &f.density, &f.has_density) ||
      !read_int_field(body, "print_temp_min", &f.print_temp_min, &f.has_print_min) ||
      !read_int_field(body, "print_temp_max", &f.print_temp_max, &f.has_print_max) ||
      !read_int_field(body, "bed_temp_min", &f.bed_temp_min, &f.has_bed_min) ||
      !read_int_field(body, "bed_temp_max", &f.bed_temp_max, &f.has_bed_max)) {
    return status_error(422, "Invalid request", status);
  }
  if (!name_p || name.empty() || !type_p || type.empty()) return status_error(422, "Invalid request", status);
  f.name = name;
  f.type = type;
  if (hex_p) {
    if (!valid_color_hex(color_hex)) return status_error(422, "Invalid request", status);
    f.color_hex = color_hex;
    f.has_color_hex = true;
  }
  if (currency_p) {
    if (currency.empty()) return status_error(422, "Invalid request", status);
    f.currency = currency;
  }
  int64_t new_id = 0;
  {
    DbLock lock;
    if (!write_filament_locked(f, true, &new_id)) return status_error(500, "Failed to create filament", status);
  }
  return bam_filaments_get_json(new_id, status);
}

cJSON *bam_filaments_update_json(int64_t filament_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  FilamentRow f;
  {
    DbLock lock;
    if (!load_filament_by_id_locked(filament_id, f)) return status_error(404, "Filament not found", status);
  }
  std::string name, type, brand, color, color_hex, currency;
  bool name_p = false, type_p = false, brand_p = false, brand_null = false, color_p = false, color_null = false;
  bool hex_p = false, hex_null = false, currency_p = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 100) ||
      !read_str_field(body, "type", &type, &type_p, nullptr, 50) ||
      !read_str_field(body, "brand", &brand, &brand_p, &brand_null, 100) ||
      !read_str_field(body, "color", &color, &color_p, &color_null, 50) ||
      !read_str_field(body, "color_hex", &color_hex, &hex_p, &hex_null, 7) ||
      !read_str_field(body, "currency", &currency, &currency_p, nullptr, 8)) {
    return status_error(422, "Invalid request", status);
  }
  double cost = 0.0, weight = 0.0, density = 0.0;
  bool cost_p = false, weight_p = false, density_p = false, density_null = false;
  int64_t pmin = 0, pmax = 0, bmin = 0, bmax = 0;
  bool pmin_p = false, pmax_p = false, bmin_p = false, bmax_p = false;
  bool pmin_null = false, pmax_null = false, bmin_null = false, bmax_null = false;
  if (!read_num_field(body, "cost_per_kg", &cost, &cost_p) || !read_num_field(body, "spool_weight_g", &weight, &weight_p) ||
      !read_num_field(body, "density", &density, &density_p, &density_null) ||
      !read_int_field(body, "print_temp_min", &pmin, &pmin_p, &pmin_null) ||
      !read_int_field(body, "print_temp_max", &pmax, &pmax_p, &pmax_null) ||
      !read_int_field(body, "bed_temp_min", &bmin, &bmin_p, &bmin_null) ||
      !read_int_field(body, "bed_temp_max", &bmax, &bmax_p, &bmax_null)) {
    return status_error(422, "Invalid request", status);
  }
  if (name_p) {
    if (name.empty()) return status_error(422, "Invalid request", status);
    f.name = name;
  }
  if (type_p) {
    if (type.empty()) return status_error(422, "Invalid request", status);
    f.type = type;
  }
  if (brand_null) {
    f.has_brand = false;
    f.brand.clear();
  } else if (brand_p) {
    f.brand = brand;
    f.has_brand = true;
  }
  if (color_null) {
    f.has_color = false;
    f.color.clear();
  } else if (color_p) {
    f.color = color;
    f.has_color = true;
  }
  if (hex_null) {
    f.has_color_hex = false;
    f.color_hex.clear();
  } else if (hex_p) {
    if (!valid_color_hex(color_hex)) return status_error(422, "Invalid request", status);
    f.color_hex = color_hex;
    f.has_color_hex = true;
  }
  if (currency_p) {
    if (currency.empty()) return status_error(422, "Invalid request", status);
    f.currency = currency;
  }
  if (cost_p) f.cost_per_kg = cost;
  if (weight_p) f.spool_weight_g = weight;
  if (density_null) {
    f.has_density = false;
    f.density = 0.0;
  } else if (density_p) {
    f.density = density;
    f.has_density = true;
  }
  if (pmin_null) {
    f.has_print_min = false;
    f.print_temp_min = 0;
  } else if (pmin_p) {
    f.print_temp_min = pmin;
    f.has_print_min = true;
  }
  if (pmax_null) {
    f.has_print_max = false;
    f.print_temp_max = 0;
  } else if (pmax_p) {
    f.print_temp_max = pmax;
    f.has_print_max = true;
  }
  if (bmin_null) {
    f.has_bed_min = false;
    f.bed_temp_min = 0;
  } else if (bmin_p) {
    f.bed_temp_min = bmin;
    f.has_bed_min = true;
  }
  if (bmax_null) {
    f.has_bed_max = false;
    f.bed_temp_max = 0;
  } else if (bmax_p) {
    f.bed_temp_max = bmax;
    f.has_bed_max = true;
  }
  {
    DbLock lock;
    if (!write_filament_locked(f, false, nullptr)) return status_error(500, "Failed to update filament", status);
  }
  return bam_filaments_get_json(filament_id, status);
}

cJSON *bam_filaments_delete_json(int64_t filament_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    FilamentRow f;
    if (!load_filament_by_id_locked(filament_id, f)) return status_error(404, "Filament not found", status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM filaments WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete filament", status);
    }
    sqlite3_bind_int64(st, 1, filament_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete filament", status);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "status", "deleted");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_filaments_by_type_json(const char *type_substr, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string needle = to_lower_ascii(type_substr != nullptr ? type_substr : "");
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const std::string sql = std::string("SELECT ") + kFilamentCols +
                            " FROM filaments WHERE instr(lower(type), ?1) > 0 ORDER BY name, id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, needle.c_str(), static_cast<int>(needle.size()), SQLITE_TRANSIENT);
      while (sqlite3_step(st) == SQLITE_ROW) {
        FilamentRow f;
        load_filament_row(st, f);
        cJSON_AddItemToArray(arr, filament_to_json(f));
      }
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_filaments_calculate_cost_json(int64_t filament_id, double weight_grams, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (!std::isfinite(weight_grams)) return status_error(422, "Invalid request", status);
  FilamentRow f;
  {
    DbLock lock;
    if (!load_filament_by_id_locked(filament_id, f)) return status_error(404, "Filament not found", status);
  }
  const double cost = std::round((weight_grams / 1000.0) * f.cost_per_kg * 100.0) / 100.0;
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "filament_id", static_cast<double>(f.id));
  cJSON_AddStringToObject(o, "filament_name", f.name.c_str());
  cJSON_AddNumberToObject(o, "weight_grams", weight_grams);
  cJSON_AddNumberToObject(o, "cost", cost);
  cJSON_AddStringToObject(o, "currency", f.currency.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_filaments_seed_defaults_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  struct DefaultFilament {
    const char *name;
    const char *type;
    const char *brand;  // nullptr = no brand
    double cost_per_kg;
    int print_min, print_max, bed_min, bed_max;
    double density;
  };
  static const DefaultFilament kDefaults[] = {
      {"Generic PLA", "PLA", nullptr, 20.0, 190, 220, 50, 60, 1.24},
      {"Generic PETG", "PETG", nullptr, 25.0, 230, 250, 70, 80, 1.27},
      {"Generic ABS", "ABS", nullptr, 22.0, 230, 260, 90, 110, 1.04},
      {"Generic TPU", "TPU", nullptr, 35.0, 220, 250, 40, 60, 1.21},
      {"Generic ASA", "ASA", nullptr, 28.0, 240, 260, 90, 110, 1.07},
      {"Bambu PLA Basic", "PLA", "Bambu Lab", 20.0, 190, 220, 35, 55, 1.24},
      {"Bambu PLA Matte", "PLA", "Bambu Lab", 25.0, 190, 220, 35, 55, 1.24},
      {"Bambu PETG Basic", "PETG", "Bambu Lab", 25.0, 250, 270, 70, 80, 1.27},
      {"Bambu ABS", "ABS", "Bambu Lab", 30.0, 260, 280, 90, 100, 1.04},
  };
  int created = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    for (const auto &d : kDefaults) {
      sqlite3_stmt *st = nullptr;
      bool exists = false;
      if (sqlite3_prepare_v2(db, "SELECT 1 FROM filaments WHERE name = ?1 AND type = ?2 LIMIT 1;", -1, &st, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_text(st, 1, d.name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, d.type, -1, SQLITE_TRANSIENT);
        exists = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
      }
      if (exists) continue;
      FilamentRow f;
      f.name = d.name;
      f.type = d.type;
      if (d.brand != nullptr) {
        f.brand = d.brand;
        f.has_brand = true;
      }
      f.cost_per_kg = d.cost_per_kg;
      f.spool_weight_g = 1000.0;
      f.currency = "USD";
      f.has_density = true;
      f.density = d.density;
      f.has_print_min = f.has_print_max = f.has_bed_min = f.has_bed_max = true;
      f.print_temp_min = d.print_min;
      f.print_temp_max = d.print_max;
      f.bed_temp_min = d.bed_min;
      f.bed_temp_max = d.bed_max;
      if (write_filament_locked(f, true, nullptr)) created++;
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "created", created);
  char msg[96];
  snprintf(msg, sizeof(msg), "Created %d default filaments", created);
  cJSON_AddStringToObject(o, "message", msg);
  if (status != nullptr) *status = 200;
  return o;
}

// ---- spool lifecycle (Phase 2b) --------------------------------------------

cJSON *bam_spools_archive_json(int64_t spool_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<FreedSlot> freed;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    SpoolRow s;
    if (!load_spool_by_id_locked(spool_id, s)) return status_error(404, "Spool not found", status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE spool SET archived_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP "
                           "WHERE id = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to archive spool", status);
    }
    sqlite3_bind_int64(st, 1, spool_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to archive spool", status);
    freed = load_slots_for_spool_locked(spool_id, 0, 0, 0);
    delete_assignments_for_spool_locked(spool_id);  // archiving releases its AMS slots
  }
  emit_inventory_changed();
  emit_freed_slots(freed);
  return bam_spools_get_json(spool_id, status);
}

cJSON *bam_spools_restore_json(int64_t spool_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    SpoolRow s;
    if (!load_spool_by_id_locked(spool_id, s)) return status_error(404, "Spool not found", status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE spool SET archived_at = NULL, updated_at = CURRENT_TIMESTAMP WHERE id = ?1;", -1,
                           &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to restore spool", status);
    }
    sqlite3_bind_int64(st, 1, spool_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to restore spool", status);
  }
  emit_inventory_changed();
  return bam_spools_get_json(spool_id, status);
}

cJSON *bam_spools_reset_consumed_json(int64_t spool_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    SpoolRow s;
    if (!load_spool_by_id_locked(spool_id, s)) return status_error(404, "Spool not found", status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE spool SET weight_used_baseline = weight_used, updated_at = CURRENT_TIMESTAMP "
                           "WHERE id = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to reset consumed counter", status);
    }
    sqlite3_bind_int64(st, 1, spool_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to reset consumed counter", status);
  }
  emit_inventory_changed();
  return bam_spools_get_json(spool_id, status);
}

// ---- /api/v1/inventory/assignments (Phase 2b) -------------------------------

cJSON *bam_assignments_list_json(const bam_auth_caller_t *caller, bool has_printer_filter, int64_t printer_id,
                                 int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    std::string where;
    if (has_printer_filter) where = "printer_id = " + std::to_string(printer_id);
    if (scope.restricted) {
      std::string in_clause;
      if (scope.ids.empty()) {
        in_clause = "1 = 0";
      } else {
        in_clause = "printer_id IN (";
        for (size_t i = 0; i < scope.ids.size(); i++) {
          if (i != 0) in_clause += ",";
          in_clause += std::to_string(scope.ids[i]);
        }
        in_clause += ")";
      }
      where = where.empty() ? in_clause : where + " AND " + in_clause;
    }
    std::string sql = std::string("SELECT ") + kAssignmentCols + " FROM spool_assignment ";
    if (!where.empty()) sql += "WHERE " + where + " ";
    sql += "ORDER BY id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        AssignmentRow a;
        load_assignment_row(st, a);
        cJSON_AddItemToArray(arr, assignment_to_json_locked(a));
      }
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_assignments_create_json(const bam_auth_caller_t *caller, int64_t assigned_by_user_id, const cJSON *body,
                                   int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  int64_t spool_id = 0, printer_id = 0, ams_id = 0, tray_id = 0;
  bool spool_p = false, printer_p = false, ams_p = false, tray_p = false, move = false;
  if (!read_int_field(body, "spool_id", &spool_id, &spool_p) || !read_int_field(body, "printer_id", &printer_id, &printer_p) ||
      !read_int_field(body, "ams_id", &ams_id, &ams_p) || !read_int_field(body, "tray_id", &tray_id, &tray_p) ||
      !read_bool_field(body, "move", &move)) {
    return status_error(422, "Invalid request", status);
  }
  if (!spool_p || !printer_p || !ams_p || !tray_p || spool_id <= 0 || printer_id <= 0) {
    return status_error(422, "Invalid request", status);
  }

  cJSON *result = nullptr;
  std::vector<FreedSlot> vacated;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    PrinterRow printer;
    if (!scope_allows_id(scope, printer_id) || !load_printer_by_id_locked(printer_id, printer)) {
      return status_error(404, "Printer not found", status);
    }
    SpoolRow spool;
    if (!load_spool_by_id_locked(spool_id, spool)) return status_error(404, "Spool not found", status);
    if (spool.has_archived) return status_error(400, "Cannot assign an archived spool", status);
    if (!exec_ok("BEGIN IMMEDIATE;")) return status_error(500, "Failed to assign spool", status);
    bool ok = true;
    sqlite3_stmt *st = nullptr;
    if (move) {
      const auto all_slots = load_slots_for_spool_locked(spool_id, printer_id, ams_id, tray_id);
      for (const auto &slot : all_slots) {
        if (scope.restricted && !scope_allows_id(scope, slot.printer_id)) continue;  // out-of-scope keep their slot
        vacated.push_back(slot);
      }
      if (!scope.restricted) {
        if (sqlite3_prepare_v2(db, "DELETE FROM spool_assignment WHERE spool_id = ?1;", -1, &st, nullptr) !=
            SQLITE_OK) {
          ok = false;
        } else {
          sqlite3_bind_int64(st, 1, spool_id);
          ok = sqlite3_step(st) == SQLITE_DONE;
          sqlite3_finalize(st);
        }
      } else {
        for (const auto &slot : vacated) {
          if (sqlite3_prepare_v2(db,
                                 "DELETE FROM spool_assignment WHERE printer_id = ?1 AND ams_id = ?2 AND tray_id = ?3;",
                                 -1, &st, nullptr) != SQLITE_OK) {
            ok = false;
            break;
          }
          sqlite3_bind_int64(st, 1, slot.printer_id);
          sqlite3_bind_int64(st, 2, slot.ams_id);
          sqlite3_bind_int64(st, 3, slot.tray_id);
          ok = sqlite3_step(st) == SQLITE_DONE;
          sqlite3_finalize(st);
          if (!ok) break;
        }
      }
    }
    if (ok) {
      const char *sql =
          "INSERT INTO spool_assignment (spool_id, printer_id, ams_id, tray_id, fingerprint_color, fingerprint_type, "
          "assigned_by_user_id, created_at) VALUES (?1, ?2, ?3, ?4, NULL, NULL, ?5, CURRENT_TIMESTAMP) "
          "ON CONFLICT(printer_id, ams_id, tray_id) DO UPDATE SET spool_id = excluded.spool_id, "
          "fingerprint_color = NULL, fingerprint_type = NULL, assigned_by_user_id = excluded.assigned_by_user_id, "
          "created_at = CURRENT_TIMESTAMP;";
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
      } else {
        sqlite3_bind_int64(st, 1, spool_id);
        sqlite3_bind_int64(st, 2, printer_id);
        sqlite3_bind_int64(st, 3, ams_id);
        sqlite3_bind_int64(st, 4, tray_id);
        if (assigned_by_user_id > 0) {
          sqlite3_bind_int64(st, 5, assigned_by_user_id);
        } else {
          sqlite3_bind_null(st, 5);
        }
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
      }
    }
    if (ok) {
      const std::string sel = std::string("SELECT ") + kAssignmentCols +
                              " FROM spool_assignment WHERE printer_id = ?1 AND ams_id = ?2 AND tray_id = ?3 LIMIT 1;";
      if (sqlite3_prepare_v2(db, sel.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, printer_id);
        sqlite3_bind_int64(st, 2, ams_id);
        sqlite3_bind_int64(st, 3, tray_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
          AssignmentRow a;
          load_assignment_row(st, a);
          result = assignment_to_json_locked(a);
        }
        sqlite3_finalize(st);
      }
    }
    if (ok && result != nullptr) {
      ok = exec_ok("COMMIT;");
      if (!ok) exec_ok("ROLLBACK;");
    } else {
      exec_ok("ROLLBACK;");
    }
    if (!ok || result == nullptr) {
      if (result != nullptr) cJSON_Delete(result);
      return status_error(500, "Failed to assign spool", status);
    }
  }
  emit_freed_slots(vacated);
  emit_spool_assignment_changed(printer_id, ams_id, tray_id);
  if (status != nullptr) *status = 200;
  return result;
}

cJSON *bam_assignments_delete_json(const bam_auth_caller_t *caller, int64_t printer_id, int64_t ams_id,
                                   int64_t tray_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    if (!scope_allows_id(scope, printer_id)) return status_error(404, "Printer not found", status);
    sqlite3_stmt *st = nullptr;
    const char *sql = "DELETE FROM spool_assignment WHERE printer_id = ?1 AND ams_id = ?2 AND tray_id = ?3;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to unassign spool", status);
    }
    sqlite3_bind_int64(st, 1, printer_id);
    sqlite3_bind_int64(st, 2, ams_id);
    sqlite3_bind_int64(st, 3, tray_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
    if (sqlite3_changes(db) == 0) return status_error(404, "Assignment not found", status);
  }
  emit_spool_assignment_changed(printer_id, ams_id, tray_id);
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "status", "deleted");
  if (status != nullptr) *status = 200;
  return obj;
}

// ---- /api/v1/printer-locations (Phase 2b) ----------------------------------

cJSON *bam_printer_locations_list_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<PrinterLocationEntry> entries;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    const auto counts = printer_location_counts_locked(&scope);
    std::set<std::string> seen;
    for (const auto &row : load_printer_locations_locked()) {
      if (scope.restricted && counts.find(row.name) == counts.end()) continue;
      PrinterLocationEntry e;
      e.has_id = true;
      e.id = row.id;
      e.name = row.name;
      e.has_icon = row.has_icon;
      e.icon = row.icon;
      e.has_color = row.has_color;
      e.color = row.color;
      const auto it = counts.find(row.name);
      if (it != counts.end()) e.printer_count = it->second;
      seen.insert(row.name);
      entries.push_back(e);
    }
    for (const auto &kv : counts) {
      if (seen.count(kv.first) != 0) continue;
      PrinterLocationEntry e;
      e.name = kv.first;
      e.printer_count = kv.second;
      entries.push_back(e);
    }
  }
  std::sort(entries.begin(), entries.end(), [](const PrinterLocationEntry &a, const PrinterLocationEntry &b) {
    if (natural_location_less(a.name, b.name)) return true;
    if (natural_location_less(b.name, a.name)) return false;
    return a.name < b.name;
  });
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (const auto &e : entries) cJSON_AddItemToArray(arr, printer_location_to_json(e));
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_printer_locations_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  if (!cJSON_IsString(name_j) || name_j->valuestring == nullptr) return status_error(422, "Invalid request", status);
  const std::string name = trim_copy(name_j->valuestring);
  if (name.empty() || name.size() > 100) return status_error(422, "Invalid request", status);
  std::string icon, color;
  bool icon_p = false, color_p = false;
  if (!read_style_field(body, "icon", &icon_p, &icon, valid_location_icon) ||
      !read_style_field(body, "color", &color_p, &color, valid_color_hex)) {
    return status_error(422, "Invalid request", status);
  }
  PrinterLocationEntry entry;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterLocationRow existing;
    if (load_printer_location_by_name_locked(name, existing) || printer_location_conflicts_locked(name)) {
      return status_error(409, kDuplicateLocationDetail, status);
    }
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "INSERT INTO printer_locations (name, icon, color, created_at, updated_at) "
        "VALUES (?1, ?2, ?3, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to create location", status);
    }
    sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    if (!icon.empty()) {
      sqlite3_bind_text(st, 2, icon.c_str(), static_cast<int>(icon.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 2);
    }
    if (!color.empty()) {
      sqlite3_bind_text(st, 3, color.c_str(), static_cast<int>(color.size()), SQLITE_TRANSIENT);
    } else {
      sqlite3_bind_null(st, 3);
    }
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(409, kDuplicateLocationDetail, status);
    entry.has_id = true;
    entry.id = sqlite3_last_insert_rowid(db);
    entry.name = name;
    entry.has_icon = !icon.empty();
    entry.icon = icon;
    entry.has_color = !color.empty();
    entry.color = color;
    const auto counts = printer_location_counts_locked();
    const auto it = counts.find(name);
    entry.printer_count = it != counts.end() ? it->second : 0;
  }
  emit_printer_locations_changed();
  cJSON *obj = printer_location_to_json(entry);
  if (obj != nullptr && status != nullptr) *status = 201;
  return obj;
}

cJSON *bam_printer_locations_update_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  // IgnoresNullForRequiredColumns: null/absent name fails validation.
  if (name_j == nullptr || cJSON_IsNull(name_j) || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  const std::string name = trim_copy(name_j->valuestring);
  if (name.empty()) return status_error(422, "Invalid request", status);
  bool has_new_name = false;
  std::string new_name;
  const cJSON *nn_j = field(body, "new_name");
  if (nn_j != nullptr && !cJSON_IsNull(nn_j)) {
    if (!cJSON_IsString(nn_j) || nn_j->valuestring == nullptr) return status_error(422, "Invalid request", status);
    new_name = trim_copy(nn_j->valuestring);
    if (new_name.empty() || new_name.size() > 100) return status_error(422, "Invalid request", status);
    has_new_name = true;
  }
  std::string icon, color;
  bool icon_p = false, color_p = false;
  if (!read_style_field(body, "icon", &icon_p, &icon, valid_location_icon) ||
      !read_style_field(body, "color", &color_p, &color, valid_color_hex)) {
    return status_error(422, "Invalid request", status);
  }
  PrinterLocationEntry entry;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    PrinterLocationRow row;
    const bool has_row = load_printer_location_by_name_locked(name, row);
    if (!has_row && printer_location_counts_locked().count(name) == 0) {
      return status_error(404, "Location not found", status);
    }
    if (scope.restricted && printer_location_counts_locked(&scope).count(name) == 0) {
      return status_error(404, "Location not found", status);
    }
    if (cJSON *scope_err = ensure_location_all_in_scope_locked(scope, std::vector<std::string>{name}, status)) {
      return scope_err;
    }
    std::string final_name = name;
    if (has_new_name && new_name != name) {
      if (printer_location_name_taken_locked(new_name, name)) {
        return status_error(409, kDuplicateLocationDetail, status);
      }
      cJSON *access_err = check_location_access_change_locked(location_grantees_locked({new_name}), caller, status);
      if (access_err != nullptr) return access_err;
      if (!exec_ok("BEGIN IMMEDIATE;")) return status_error(500, "Failed to update location", status);
      bool ok = true;
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db,
                             "UPDATE printers SET location = ?1, updated_at = CURRENT_TIMESTAMP "
                             "WHERE location = ?2;",
                             -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
      } else {
        sqlite3_bind_text(st, 1, new_name.c_str(), static_cast<int>(new_name.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
      }
      // Carry the groups' grants along to the new name (#1727).
      std::vector<int64_t> holders;
      if (ok) {
        if (sqlite3_prepare_v2(db, "SELECT group_id FROM group_locations WHERE location = ?1;", -1, &st, nullptr) !=
            SQLITE_OK) {
          ok = false;
        } else {
          sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
          while (sqlite3_step(st) == SQLITE_ROW) holders.push_back(sqlite3_column_int64(st, 0));
          sqlite3_finalize(st);
        }
      }
      if (ok && !holders.empty()) {
        if (sqlite3_prepare_v2(db, "DELETE FROM group_locations WHERE location = ?1;", -1, &st, nullptr) !=
            SQLITE_OK) {
          ok = false;
        } else {
          sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
          ok = sqlite3_step(st) == SQLITE_DONE;
          sqlite3_finalize(st);
        }
      }
      if (ok && !holders.empty()) {
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO group_locations (group_id, location) VALUES (?1, ?2);",
                               -1, &st, nullptr) != SQLITE_OK) {
          ok = false;
        } else {
          for (int64_t gid : holders) {
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            sqlite3_bind_int64(st, 1, gid);
            sqlite3_bind_text(st, 2, new_name.c_str(), static_cast<int>(new_name.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_DONE) {
              ok = false;
              break;
            }
          }
          sqlite3_finalize(st);
        }
      }
      ok = ok && exec_ok("COMMIT;");
      if (!ok) {
        exec_ok("ROLLBACK;");
        return status_error(500, "Failed to update location", status);
      }
      final_name = new_name;
    }
    bool has_icon = has_row ? row.has_icon : false;
    std::string final_icon = has_row ? row.icon : "";
    if (icon_p) {
      has_icon = !icon.empty();
      final_icon = icon;
    }
    bool has_color = has_row ? row.has_color : false;
    std::string final_color = has_row ? row.color : "";
    if (color_p) {
      has_color = !color.empty();
      final_color = color;
    }
    sqlite3_stmt *st = nullptr;
    int64_t row_id = has_row ? row.id : 0;
    if (has_row) {
      const char *sql =
          "UPDATE printer_locations SET name = ?1, icon = ?2, color = ?3, updated_at = CURRENT_TIMESTAMP "
          "WHERE id = ?4;";
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        return status_error(500, "Failed to update location", status);
      }
      sqlite3_bind_text(st, 1, final_name.c_str(), static_cast<int>(final_name.size()), SQLITE_TRANSIENT);
      if (has_icon) sqlite3_bind_text(st, 2, final_icon.c_str(), static_cast<int>(final_icon.size()), SQLITE_TRANSIENT);
      else sqlite3_bind_null(st, 2);
      if (has_color) sqlite3_bind_text(st, 3, final_color.c_str(), static_cast<int>(final_color.size()), SQLITE_TRANSIENT);
      else sqlite3_bind_null(st, 3);
      sqlite3_bind_int64(st, 4, row_id);
      const bool ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!ok) return status_error(500, "Failed to update location", status);
    } else {
      const char *sql =
          "INSERT INTO printer_locations (name, icon, color, created_at, updated_at) "
          "VALUES (?1, ?2, ?3, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        return status_error(500, "Failed to update location", status);
      }
      sqlite3_bind_text(st, 1, final_name.c_str(), static_cast<int>(final_name.size()), SQLITE_TRANSIENT);
      if (has_icon) sqlite3_bind_text(st, 2, final_icon.c_str(), static_cast<int>(final_icon.size()), SQLITE_TRANSIENT);
      else sqlite3_bind_null(st, 2);
      if (has_color) sqlite3_bind_text(st, 3, final_color.c_str(), static_cast<int>(final_color.size()), SQLITE_TRANSIENT);
      else sqlite3_bind_null(st, 3);
      const bool ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!ok) return status_error(409, kDuplicateLocationDetail, status);
      row_id = sqlite3_last_insert_rowid(db);
    }
    entry.has_id = true;
    entry.id = row_id;
    entry.name = final_name;
    entry.has_icon = has_icon;
    entry.icon = final_icon;
    entry.has_color = has_color;
    entry.color = final_color;
    const auto counts = printer_location_counts_locked();
    const auto it = counts.find(final_name);
    entry.printer_count = it != counts.end() ? it->second : 0;
  }
  emit_printer_locations_changed();
  cJSON *obj = printer_location_to_json(entry);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_printer_locations_delete_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *names_j = field(body, "names");
  if (!cJSON_IsArray(names_j)) return status_error(422, "Invalid request", status);
  const int n = cJSON_GetArraySize(names_j);
  if (n < 1 || n > 500) return status_error(422, "Invalid request", status);
  std::vector<std::string> names;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, names_j) {
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    const std::string v = trim_copy(it->valuestring);
    if (v.empty()) return status_error(422, "Invalid request", status);
    if (std::find(names.begin(), names.end(), v) == names.end()) names.push_back(v);
  }
  int deleted = 0, ungrouped = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    std::vector<std::string> selected = names;
    if (scope.restricted) {
      const auto scoped_counts = printer_location_counts_locked(&scope);
      selected.clear();
      for (const auto &n : names) {
        if (scoped_counts.count(n) != 0) selected.push_back(n);
      }
    }
    if (cJSON *scope_err = ensure_location_all_in_scope_locked(scope, selected, status)) return scope_err;
    cJSON *access_err = check_location_access_change_locked(location_grantees_locked(selected), caller, status);
    if (access_err != nullptr) return access_err;
    const auto counts = printer_location_counts_locked();
    std::set<std::string> row_names;
    for (const auto &row : load_printer_locations_locked()) row_names.insert(row.name);
    if (!exec_ok("BEGIN IMMEDIATE;")) return status_error(500, "Failed to delete location", status);
    bool ok = true;
    for (const auto &name : selected) {
      if (row_names.count(name) != 0 || counts.count(name) != 0) deleted++;
      sqlite3_stmt *st = nullptr;
      if (!ok || sqlite3_prepare_v2(db,
                                    "UPDATE printers SET location = NULL, updated_at = CURRENT_TIMESTAMP "
                                    "WHERE location = ?1;",
                                    -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
        break;
      }
      sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
      ok = sqlite3_step(st) == SQLITE_DONE;
      if (ok) ungrouped += sqlite3_changes(db);
      sqlite3_finalize(st);
      if (!ok || sqlite3_prepare_v2(db, "DELETE FROM printer_locations WHERE name = ?1;", -1, &st, nullptr) !=
                     SQLITE_OK) {
        ok = false;
        break;
      }
      sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
      ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!ok || sqlite3_prepare_v2(db, "DELETE FROM group_locations WHERE location = ?1;", -1, &st, nullptr) !=
                     SQLITE_OK) {
        ok = false;
        break;
      }
      sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
      ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!ok) break;
    }
    if (ok) ok = exec_ok("COMMIT;");
    if (!ok) {
      exec_ok("ROLLBACK;");
      return status_error(500, "Failed to delete location", status);
    }
  }
  emit_printer_locations_changed();
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) {
    cJSON_AddNumberToObject(obj, "deleted", deleted);
    cJSON_AddNumberToObject(obj, "printers_ungrouped", ungrouped);
  }
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_printer_locations_assign_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *ids_j = field(body, "printer_ids");
  if (!cJSON_IsArray(ids_j)) return status_error(422, "Invalid request", status);
  const int n = cJSON_GetArraySize(ids_j);
  if (n < 1 || n > 1000) return status_error(422, "Invalid request", status);
  std::vector<int64_t> ids;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, ids_j) {
    if (!is_json_int(it)) return status_error(422, "Invalid request", status);
    const int64_t v = static_cast<int64_t>(it->valuedouble);
    if (std::find(ids.begin(), ids.end(), v) == ids.end()) ids.push_back(v);
  }
  const cJSON *loc_j = field(body, "location");
  bool has_location = false;
  std::string location;
  if (loc_j != nullptr && !cJSON_IsNull(loc_j)) {
    if (!cJSON_IsString(loc_j) || loc_j->valuestring == nullptr) return status_error(422, "Invalid request", status);
    location = trim_copy(loc_j->valuestring);
    if (location.size() > 100) return status_error(422, "Invalid request", status);
    has_location = !location.empty();
  }
  int moved = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (has_location && printer_location_conflicts_locked(location)) {
      return status_error(409, kDuplicateLocationDetail, status);
    }
    const ResolvedPrinterScope scope = resolve_printer_scope_locked(caller);
    std::vector<int64_t> missing;
    std::vector<PrinterRow> found;
    for (int64_t id : ids) {
      PrinterRow p;
      if (scope_allows_id(scope, id) && load_printer_by_id_locked(id, p)) {
        found.push_back(p);
      } else {
        missing.push_back(id);
      }
    }
    if (!missing.empty()) {
      std::sort(missing.begin(), missing.end());
      std::string detail = "Printer not found: ";
      for (size_t i = 0; i < missing.size(); i++) {
        if (i != 0) detail += ", ";
        detail += std::to_string(missing[i]);
      }
      return status_error(404, detail.c_str(), status);
    }
    const std::string target = has_location ? location : "";
    bool has_leaving = false;
    std::vector<std::string> leaving;
    for (const auto &p : found) {
      const std::string cur = (p.has_location && !trim_copy(p.location).empty()) ? p.location : "";
      if (cur != target) {
        has_leaving = true;
        if (!cur.empty()) leaving.push_back(cur);
      }
    }
    if (has_leaving) {
      // A granted target counts too: moving printers into it changes access (#1727).
      if (has_location) leaving.push_back(target);
      std::sort(leaving.begin(), leaving.end());
      leaving.erase(std::unique(leaving.begin(), leaving.end()), leaving.end());
      cJSON *access_err = check_location_access_change_locked(location_grantees_locked(leaving), caller, status);
      if (access_err != nullptr) return access_err;
    }
    if (!exec_ok("BEGIN IMMEDIATE;")) return status_error(500, "Failed to assign location", status);
    bool ok = true;
    for (int64_t id : ids) {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE printers SET location = ?1, updated_at = CURRENT_TIMESTAMP WHERE id = ?2;",
                             -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
        break;
      }
      if (has_location) {
        sqlite3_bind_text(st, 1, location.c_str(), static_cast<int>(location.size()), SQLITE_TRANSIENT);
      } else {
        sqlite3_bind_null(st, 1);
      }
      sqlite3_bind_int64(st, 2, id);
      ok = sqlite3_step(st) == SQLITE_DONE;
      if (ok) moved += sqlite3_changes(db);
      sqlite3_finalize(st);
      if (!ok) break;
    }
    if (ok) ok = exec_ok("COMMIT;");
    if (!ok) {
      exec_ok("ROLLBACK;");
      return status_error(500, "Failed to assign location", status);
    }
  }
  emit_printer_locations_changed();
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddNumberToObject(obj, "moved", moved);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

// ---- /api/v1/external-links (Phase 2c core) --------------------------------

struct ExternalLinkRow {
  int64_t id = 0, sort_order = 0;
  std::string name, url, icon = "link", created_at, updated_at;
  bool has_custom_icon = false, open_in_new_tab = false;
  std::string custom_icon;
};

constexpr const char *kLinkCols =
    "id, name, url, icon, custom_icon, open_in_new_tab, sort_order, created_at, updated_at";

bool load_link_row_locked(int64_t id, ExternalLinkRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kLinkCols + " FROM external_links WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    out = ExternalLinkRow{};
    out.id = sqlite3_column_int64(st, 0);
    out.name = col_text(st, 1);
    out.url = col_text(st, 2);
    out.icon = col_text(st, 3);
    out.has_custom_icon = col_has(st, 4);
    out.custom_icon = col_text(st, 4);
    out.open_in_new_tab = sqlite3_column_int(st, 5) != 0;
    out.sort_order = sqlite3_column_int64(st, 6);
    out.created_at = col_text(st, 7);
    out.updated_at = col_text(st, 8);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *link_to_json(const ExternalLinkRow &l) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "name", l.name.c_str());
  cJSON_AddStringToObject(o, "url", l.url.c_str());
  cJSON_AddStringToObject(o, "icon", l.icon.c_str());
  cJSON_AddBoolToObject(o, "open_in_new_tab", l.open_in_new_tab);
  cJSON_AddNumberToObject(o, "id", static_cast<double>(l.id));
  add_nullable_text(o, "custom_icon", l.has_custom_icon, l.custom_icon);
  cJSON_AddNumberToObject(o, "sort_order", static_cast<double>(l.sort_order));
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(l.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(l.updated_at).c_str());
  cJSON_AddNullToObject(o, "badge_count");
  return o;
}

bool valid_external_url(const std::string &url) {
  return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

cJSON *external_links_list_locked(int *status) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  sqlite3 *db = bam_storage_db();
  const std::string sql = std::string("SELECT ") + kLinkCols + " FROM external_links ORDER BY sort_order, id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      ExternalLinkRow l;
      l.id = sqlite3_column_int64(st, 0);
      l.name = col_text(st, 1);
      l.url = col_text(st, 2);
      l.icon = col_text(st, 3);
      l.has_custom_icon = col_has(st, 4);
      l.custom_icon = col_text(st, 4);
      l.open_in_new_tab = sqlite3_column_int(st, 5) != 0;
      l.sort_order = sqlite3_column_int64(st, 6);
      l.created_at = col_text(st, 7);
      l.updated_at = col_text(st, 8);
      cJSON_AddItemToArray(arr, link_to_json(l));
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_external_links_list_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  return external_links_list_locked(status);
}

cJSON *bam_external_links_get_json(int64_t link_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  ExternalLinkRow l;
  {
    DbLock lock;
    if (!load_link_row_locked(link_id, l)) return status_error(404, "External link not found", status);
  }
  cJSON *o = link_to_json(l);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_external_links_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::string name, url, icon;
  bool name_p = false, url_p = false, icon_p = false;
  bool open_new = false;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 50) ||
      !read_str_field(body, "url", &url, &url_p, nullptr, 500) ||
      !read_str_field(body, "icon", &icon, &icon_p, nullptr, 50) ||
      !read_bool_field(body, "open_in_new_tab", &open_new)) {
    return status_error(422, "Invalid request", status);
  }
  if (!name_p || name.empty() || !url_p || url.empty() || !valid_external_url(url)) {
    return status_error(422, "Invalid request", status);
  }
  if (!icon_p) icon = "link";
  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    sqlite3_stmt *st = nullptr;
    int64_t next_order = 0;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(sort_order) + 1, 0) FROM external_links;", -1, &st, nullptr) ==
        SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) next_order = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    const char *sql =
        "INSERT INTO external_links (name, url, icon, open_in_new_tab, sort_order, created_at, updated_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to create external link", status);
    }
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, icon.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, open_new ? 1 : 0);
    sqlite3_bind_int64(st, 5, next_order);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to create external link", status);
    new_id = sqlite3_last_insert_rowid(db);
  }
  return bam_external_links_get_json(new_id, status);
}

cJSON *bam_external_links_update_json(int64_t link_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  ExternalLinkRow l;
  {
    DbLock lock;
    if (!load_link_row_locked(link_id, l)) return status_error(404, "External link not found", status);
  }
  std::string name, url, icon;
  bool name_p = false, url_p = false, icon_p = false, open_p = false;
  bool open_new = l.open_in_new_tab;
  if (!read_str_field(body, "name", &name, &name_p, nullptr, 50) ||
      !read_str_field(body, "url", &url, &url_p, nullptr, 500) ||
      !read_str_field(body, "icon", &icon, &icon_p, nullptr, 50) ||
      !read_bool_field(body, "open_in_new_tab", &open_new, &open_p)) {
    return status_error(422, "Invalid request", status);
  }
  if (name_p) {
    if (name.empty()) return status_error(422, "Invalid request", status);
    l.name = name;
  }
  if (url_p) {
    if (url.empty() || !valid_external_url(url)) return status_error(422, "Invalid request", status);
    l.url = url;
  }
  if (icon_p) l.icon = icon;
  if (open_p) l.open_in_new_tab = open_new;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "UPDATE external_links SET name = ?1, url = ?2, icon = ?3, open_in_new_tab = ?4, "
        "updated_at = CURRENT_TIMESTAMP WHERE id = ?5;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to update external link", status);
    }
    sqlite3_bind_text(st, 1, l.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, l.url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, l.icon.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, l.open_in_new_tab ? 1 : 0);
    sqlite3_bind_int64(st, 5, l.id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update external link", status);
  }
  return bam_external_links_get_json(link_id, status);
}

cJSON *bam_external_links_delete_json(int64_t link_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::string name;
  {
    DbLock lock;
    ExternalLinkRow l;
    if (!load_link_row_locked(link_id, l)) return status_error(404, "External link not found", status);
    name = l.name;
    if (!exec_ok(("DELETE FROM external_links WHERE id = " + std::to_string(link_id) + ";").c_str())) {
      return status_error(500, "Failed to delete external link", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "message", ("External link '" + name + "' deleted").c_str());
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_external_links_reorder_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *ids = field(body, "ids");
  if (!cJSON_IsArray(ids)) return status_error(422, "Invalid request", status);
  std::vector<int64_t> order;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, ids) {
    if (!is_json_int(it)) return status_error(422, "Invalid request", status);
    order.push_back(static_cast<int64_t>(it->valuedouble));
  }
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE external_links SET sort_order = ?1 WHERE id = ?2;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return status_error(500, "Failed to reorder external links", status);
    }
    for (size_t i = 0; i < order.size(); i++) {
      sqlite3_reset(st);
      sqlite3_bind_int64(st, 1, static_cast<int64_t>(i));
      sqlite3_bind_int64(st, 2, order[i]);
      sqlite3_step(st);
    }
    sqlite3_finalize(st);
    return external_links_list_locked(status);
  }
}

}  // extern "C"
