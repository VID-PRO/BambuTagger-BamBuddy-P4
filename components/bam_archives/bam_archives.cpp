// Phase 2c print archives core (schema v10). Subset of upstream
// models/archive.py + api/routes/archives.py; see docs/ARCHIVES.md.

#include "bam_archives.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "bam_threemf.h"
#include "mbedtls/sha256.h"

using namespace bamauth;

namespace {

constexpr const char *kTag = "bam_archives";
std::string s_data_dir;

constexpr const char *kArchiveCols =
    "id, printer_id, filename, file_path, file_size, content_hash, thumbnail_path, print_name, print_time_seconds, "
    "filament_used_grams, filament_type, filament_color, layer_height, nozzle_diameter, bed_type, sliced_for_model, "
    "status, extra_data, makerworld_url, designer, external_url, is_favorite, tags, notes, cost, failure_reason, "
    "quantity, user_verdict, user_verdict_source, created_by_id, created_at, deleted_at";

struct ArchiveRow {
  int64_t id = 0;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string filename, file_path, thumbnail_path, print_name, filament_type, filament_color, bed_type,
      sliced_for_model, status = "completed", extra_data, makerworld_url, designer, external_url, tags, notes,
      failure_reason, user_verdict, user_verdict_source, created_at, deleted_at;
  bool has_thumbnail = false, has_print_name = false, has_time = false, has_grams = false, has_layer = false,
       has_nozzle = false, has_bed_type = false, has_model = false, has_extra = false, has_tags = false,
       has_notes = false, has_cost = false, has_failure = false, has_creator = false, has_deleted = false,
       is_favorite = false, has_verdict = false, has_verdict_source = false;
  int64_t file_size = 0, print_time_seconds = 0, quantity = 1, created_by_id = 0;
  double filament_used_grams = 0.0, layer_height = 0.0, nozzle_diameter = 0.0, cost = 0.0;
  std::string content_hash;
};

inline std::string col_str(sqlite3_stmt *st, int i) {
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                      : std::string();
}
inline bool col_has(sqlite3_stmt *st, int i) { return sqlite3_column_type(st, i) != SQLITE_NULL; }

void load_archive_row(sqlite3_stmt *st, ArchiveRow &a) {
  a = ArchiveRow{};
  a.id = sqlite3_column_int64(st, 0);
  a.has_printer = col_has(st, 1);
  a.printer_id = sqlite3_column_int64(st, 1);
  a.filename = col_str(st, 2);
  a.file_path = col_str(st, 3);
  a.file_size = sqlite3_column_int64(st, 4);
  a.content_hash = col_str(st, 5);
  a.has_thumbnail = col_has(st, 6);
  a.thumbnail_path = col_str(st, 6);
  a.has_print_name = col_has(st, 7);
  a.print_name = col_str(st, 7);
  a.has_time = col_has(st, 8);
  a.print_time_seconds = sqlite3_column_int64(st, 8);
  a.has_grams = col_has(st, 9);
  a.filament_used_grams = sqlite3_column_double(st, 9);
  a.filament_type = col_str(st, 10);
  a.filament_color = col_str(st, 11);
  a.has_layer = col_has(st, 12);
  a.layer_height = sqlite3_column_double(st, 12);
  a.has_nozzle = col_has(st, 13);
  a.nozzle_diameter = sqlite3_column_double(st, 13);
  a.has_bed_type = col_has(st, 14);
  a.bed_type = col_str(st, 14);
  a.has_model = col_has(st, 15);
  a.sliced_for_model = col_str(st, 15);
  a.status = col_str(st, 16);
  if (a.status.empty()) a.status = "completed";
  a.has_extra = col_has(st, 17);
  a.extra_data = col_str(st, 17);
  a.makerworld_url = col_str(st, 18);
  a.designer = col_str(st, 19);
  a.external_url = col_str(st, 20);
  a.is_favorite = sqlite3_column_int(st, 21) != 0;
  a.has_tags = col_has(st, 22);
  a.tags = col_str(st, 22);
  a.has_notes = col_has(st, 23);
  a.notes = col_str(st, 23);
  a.has_cost = col_has(st, 24);
  a.cost = sqlite3_column_double(st, 24);
  a.has_failure = col_has(st, 25);
  a.failure_reason = col_str(st, 25);
  a.quantity = sqlite3_column_int64(st, 26);
  a.has_verdict = col_has(st, 27);
  a.user_verdict = col_str(st, 27);
  a.has_verdict_source = col_has(st, 28);
  a.user_verdict_source = col_str(st, 28);
  a.has_creator = col_has(st, 29);
  a.created_by_id = sqlite3_column_int64(st, 29);
  a.created_at = col_str(st, 30);
  a.has_deleted = col_has(st, 31);
  a.deleted_at = col_str(st, 31);
}

void nullable_add_str(cJSON *o, const char *k, bool has, const std::string &v) {
  if (has) cJSON_AddStringToObject(o, k, v.c_str()); else cJSON_AddNullToObject(o, k);
}
void nullable_add_num(cJSON *o, const char *k, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, k, v); else cJSON_AddNullToObject(o, k);
}

cJSON *archive_to_json(const ArchiveRow &a) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(a.id));
  if (a.has_printer) cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(a.printer_id));
  else cJSON_AddNullToObject(o, "printer_id");
  cJSON_AddNullToObject(o, "project_id");
  cJSON_AddNullToObject(o, "project_name");
  cJSON_AddStringToObject(o, "filename", a.filename.c_str());
  cJSON_AddStringToObject(o, "file_path", a.file_path.c_str());
  cJSON_AddNumberToObject(o, "file_size", static_cast<double>(a.file_size));
  nullable_add_str(o, "content_hash", !a.content_hash.empty(), a.content_hash);
  nullable_add_str(o, "thumbnail_path", a.has_thumbnail, a.thumbnail_path);
  cJSON_AddNullToObject(o, "timelapse_path");
  cJSON_AddNullToObject(o, "source_3mf_path");
  cJSON_AddNullToObject(o, "f3d_path");
  cJSON_AddNullToObject(o, "duplicates");
  cJSON_AddNumberToObject(o, "duplicate_count", 0);
  cJSON_AddNumberToObject(o, "duplicate_sequence", 0);
  cJSON_AddNullToObject(o, "original_archive_id");
  cJSON_AddNullToObject(o, "object_count");
  nullable_add_str(o, "print_name", a.has_print_name, a.print_name);
  cJSON_AddNullToObject(o, "plate_id");
  nullable_add_num(o, "print_time_seconds", a.has_time, static_cast<double>(a.print_time_seconds));
  cJSON_AddNullToObject(o, "actual_time_seconds");
  cJSON_AddNullToObject(o, "time_accuracy");
  cJSON_AddNullToObject(o, "time_estimate_seconds");
  nullable_add_num(o, "filament_used_grams", a.has_grams, a.filament_used_grams);
  nullable_add_str(o, "filament_type", !a.filament_type.empty(), a.filament_type);
  nullable_add_str(o, "filament_color", !a.filament_color.empty(), a.filament_color);
  nullable_add_num(o, "layer_height", a.has_layer, a.layer_height);
  cJSON_AddNullToObject(o, "total_layers");
  nullable_add_num(o, "nozzle_diameter", a.has_nozzle, a.nozzle_diameter);
  cJSON_AddNullToObject(o, "bed_temperature");
  nullable_add_str(o, "bed_type", a.has_bed_type, a.bed_type);
  cJSON_AddNullToObject(o, "nozzle_temperature");
  nullable_add_str(o, "sliced_for_model", a.has_model, a.sliced_for_model);
  cJSON_AddStringToObject(o, "status", a.status.c_str());
  cJSON_AddNullToObject(o, "started_at");
  cJSON_AddNullToObject(o, "completed_at");
  if (a.has_extra && !a.extra_data.empty()) {
    cJSON *extra = cJSON_ParseWithLength(a.extra_data.data(), a.extra_data.size());
    if (extra != nullptr) cJSON_AddItemToObject(o, "extra_data", extra);
    else cJSON_AddNullToObject(o, "extra_data");
  } else {
    cJSON_AddNullToObject(o, "extra_data");
  }
  nullable_add_str(o, "makerworld_url", !a.makerworld_url.empty(), a.makerworld_url);
  nullable_add_str(o, "designer", !a.designer.empty(), a.designer);
  nullable_add_str(o, "external_url", !a.external_url.empty(), a.external_url);
  cJSON_AddBoolToObject(o, "is_favorite", a.is_favorite);
  nullable_add_str(o, "tags", a.has_tags, a.tags);
  nullable_add_str(o, "notes", a.has_notes, a.notes);
  nullable_add_num(o, "cost", a.has_cost, a.cost);
  cJSON_AddNullToObject(o, "photos");
  nullable_add_str(o, "failure_reason", a.has_failure, a.failure_reason);
  cJSON_AddNumberToObject(o, "quantity", static_cast<double>(a.quantity));
  nullable_add_str(o, "user_verdict", a.has_verdict, a.user_verdict);
  nullable_add_str(o, "user_verdict_source", a.has_verdict_source, a.user_verdict_source);
  cJSON_AddNullToObject(o, "user_verdict_at");
  cJSON_AddBoolToObject(o, "confirm_requested", false);
  cJSON_AddBoolToObject(o, "clears_plate", false);
  cJSON_AddNullToObject(o, "run_id");
  cJSON_AddNullToObject(o, "latest_run_id");
  cJSON_AddNumberToObject(o, "timelapse_count", 0);
  cJSON_AddNullToObject(o, "energy_kwh");
  cJSON_AddNullToObject(o, "energy_cost");
  cJSON_AddNullToObject(o, "wear_cost");
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(a.created_at).c_str());
  if (a.has_creator) cJSON_AddNumberToObject(o, "created_by_id", static_cast<double>(a.created_by_id));
  else cJSON_AddNullToObject(o, "created_by_id");
  cJSON_AddNullToObject(o, "created_by_username");
  cJSON_AddNumberToObject(o, "run_count", 0);
  cJSON_AddNullToObject(o, "last_run_at");
  cJSON_AddNullToObject(o, "total_filament_actual_grams");
  cJSON_AddNumberToObject(o, "successful_run_count", 0);
  cJSON_AddNumberToObject(o, "failed_run_count", 0);
  cJSON_AddNullToObject(o, "total_cost");
  cJSON_AddNullToObject(o, "total_energy_kwh");
  cJSON_AddNullToObject(o, "total_energy_cost");
  cJSON_AddNullToObject(o, "total_wear_cost");
  return o;
}

bool load_archive_by_id_locked(int64_t id, ArchiveRow &out, bool include_deleted = false) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kArchiveCols + " FROM print_archives WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_archive_row(st, out);
    found = include_deleted || !out.has_deleted;
  }
  sqlite3_finalize(st);
  return found;
}

std::string full_path(const std::string &rel) {
  if (s_data_dir.empty()) return rel;
  return s_data_dir + "/" + rel;
}

bool write_file(const std::string &path, const uint8_t *data, size_t len) {
  FILE *f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return false;
  const bool ok = len == 0 || std::fwrite(data, 1, len, f) == len;
  std::fclose(f);
  return ok;
}

bool read_file(const std::string &path, std::string *out) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  out->clear();
  char buf[1024];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out->append(buf, n);
  std::fclose(f);
  return true;
}

std::string base_filename(const std::string &filename) {
  std::string base = filename;
  const size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  std::string out;
  for (unsigned char c : base) {
    if (c >= 0x20 && c != 0x7F) out += static_cast<char>(c);
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
  if (out.size() > 200) out.resize(200);
  if (out.empty()) out = "archive.3mf";
  return out;
}

std::string clean_name(const std::string &raw) {
  std::string out;
  for (unsigned char c : raw) {
    if (c >= 0x20 && c != 0x7F) out += static_cast<char>(c);
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) out.erase(out.begin());
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  if (out.size() > 255) out.resize(255);
  return out;
}

std::string stem_name(const std::string &filename) {
  std::string s = filename;
  if (s.size() > 4 && to_lower_ascii(s.substr(s.size() - 4)) == ".3mf") s.resize(s.size() - 4);
  return s;
}

cJSON *status_error(int code, const char *detail, int *status) { return error_body(code, detail, status, nullptr, false); }

// --- JSON field helpers for PATCH ---
const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }

bool read_opt_str(const cJSON *b, const char *k, std::string *out, bool *present, bool *is_null, size_t max_len) {
  const cJSON *it = field(b, k);
  if (it == nullptr) return true;
  *present = true;
  if (cJSON_IsNull(it)) {
    if (is_null != nullptr) *is_null = true;
    return true;
  }
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string v = it->valuestring;
  if (v.size() > max_len) return false;
  *out = v;
  return true;
}

bool read_opt_num(const cJSON *b, const char *k, double *out, bool *present, bool *is_null, double min_v, double max_v) {
  const cJSON *it = field(b, k);
  if (it == nullptr) return true;
  *present = true;
  if (cJSON_IsNull(it)) {
    if (is_null != nullptr) *is_null = true;
    return true;
  }
  if (!cJSON_IsNumber(it) || !std::isfinite(it->valuedouble)) return false;
  if (it->valuedouble < min_v || it->valuedouble > max_v) return false;
  *out = it->valuedouble;
  return true;
}

bool read_opt_int(const cJSON *b, const char *k, int64_t *out, bool *present, bool *is_null, int64_t min_v,
                  int64_t max_v) {
  const cJSON *it = field(b, k);
  if (it == nullptr) return true;
  *present = true;
  if (cJSON_IsNull(it)) {
    if (is_null != nullptr) *is_null = true;
    return true;
  }
  if (!cJSON_IsNumber(it) || !std::isfinite(it->valuedouble) || std::floor(it->valuedouble) != it->valuedouble ||
      it->valuedouble < static_cast<double>(min_v) || it->valuedouble > static_cast<double>(max_v)) {
    return false;
  }
  *out = static_cast<int64_t>(it->valuedouble);
  return true;
}

}  // namespace

extern "C" {

esp_err_t bam_archives_init(const char *data_dir) {
  if (bam_storage_db() == nullptr || data_dir == nullptr) return ESP_ERR_INVALID_STATE;
  s_data_dir = data_dir;
  const std::string archives_dir = full_path("archives");
  mkdir(archives_dir.c_str(), 0777);
  DbLock lock;
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS print_archives ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL, "
      "project_id INTEGER, library_file_id INTEGER, cost_center_id INTEGER, "
      "filename VARCHAR(255) NOT NULL, file_path VARCHAR(500) NOT NULL, file_size INTEGER NOT NULL DEFAULT 0, "
      "content_hash VARCHAR(64), thumbnail_path VARCHAR(500), source_3mf_path VARCHAR(500), f3d_path VARCHAR(500), "
      "print_name VARCHAR(255), print_time_seconds INTEGER, filament_used_grams REAL, filament_type VARCHAR(200), "
      "filament_color VARCHAR(200), layer_height REAL, total_layers INTEGER, nozzle_diameter REAL, "
      "bed_temperature INTEGER, bed_type VARCHAR(64), nozzle_temperature INTEGER, sliced_for_model VARCHAR(50), "
      "status VARCHAR(20) DEFAULT 'completed', started_at DATETIME, completed_at DATETIME, extra_data TEXT, "
      "makerworld_url VARCHAR(500), designer VARCHAR(255), external_url VARCHAR(500), is_favorite BOOLEAN DEFAULT 0, "
      "tags TEXT, notes TEXT, cost REAL, failure_reason VARCHAR(100), quantity INTEGER DEFAULT 1, "
      "user_verdict VARCHAR(10), user_verdict_source VARCHAR(16), created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, deleted_at DATETIME);",
      "CREATE INDEX IF NOT EXISTS ix_print_archives_printer_id ON print_archives (printer_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '10') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 10 THEN '10' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  return ESP_OK;
}

cJSON *bam_archives_list_json(bool has_printer_filter, int64_t printer_id, int64_t owner_user_id, int limit,
                              int offset, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 500 || offset < 0) return status_error(422, "Invalid request", status);
  const bool owner_filter = owner_user_id > 0;
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    std::string sql = std::string("SELECT ") + kArchiveCols + " FROM print_archives WHERE deleted_at IS NULL ";
    int idx = 1;
    const int printer_param = has_printer_filter ? idx++ : 0;
    if (has_printer_filter) sql += "AND printer_id = ?" + std::to_string(printer_param) + " ";
    const int owner_param = owner_filter ? idx++ : 0;
    if (owner_filter) sql += "AND created_by_id = ?" + std::to_string(owner_param) + " ";
    const int limit_param = idx++;
    const int offset_param = idx++;
    sql += "ORDER BY created_at DESC, id DESC LIMIT ?" + std::to_string(limit_param) + " OFFSET ?" +
           std::to_string(offset_param) + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      if (has_printer_filter) sqlite3_bind_int64(st, printer_param, printer_id);
      if (owner_filter) sqlite3_bind_int64(st, owner_param, owner_user_id);
      sqlite3_bind_int(st, limit_param, limit);
      sqlite3_bind_int(st, offset_param, offset);
      while (sqlite3_step(st) == SQLITE_ROW) {
        ArchiveRow a;
        load_archive_row(st, a);
        cJSON_AddItemToArray(arr, archive_to_json(a));
      }
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_archives_get_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  ArchiveRow a;
  {
    DbLock lock;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  }
  cJSON *o = archive_to_json(a);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename,
                                         bool has_printer_id, int64_t printer_id, bool prefer_filename_for_name,
                                         int64_t created_by_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string base = base_filename(filename);
  if (base.size() < 4 || to_lower_ascii(base.substr(base.size() - 4)) != ".3mf") {
    return status_error(400, "File must be a .3mf file", status);
  }
  if (data == nullptr || len == 0) return status_error(400, "Failed to archive file", status);
  bamthreemf::Metadata meta;
  if (!bamthreemf::parse(data, len, &meta)) return status_error(400, "Failed to archive file", status);
  std::string print_name;
  if (prefer_filename_for_name || meta.print_name.empty()) {
    print_name = clean_name(stem_name(base));
  } else {
    print_name = clean_name(meta.print_name);
  }
  if (print_name.empty()) print_name = "Untitled";
  unsigned char hash[32] = {};
  mbedtls_sha256(data, len, hash, 0);
  std::string hash_hex;
  append_hex(hash_hex, hash, sizeof(hash));
  const std::string suffix = random_hex(8);
  const std::string rel_file = "archives/archive_" + suffix + ".3mf";
  std::string rel_thumb;
  bool has_thumb = false;
  if (!meta.thumbnail_png.empty()) {
    rel_thumb = "archives/archive_" + suffix + ".png";
    if (write_file(full_path(rel_thumb), meta.thumbnail_png.data(), meta.thumbnail_png.size())) has_thumb = true;
  }
  if (!write_file(full_path(rel_file), data, len)) return status_error(500, "Failed to archive file", status);

  int64_t new_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (has_printer_id) {
      sqlite3_stmt *chk = nullptr;
      bool exists = false;
      if (sqlite3_prepare_v2(db, "SELECT 1 FROM printers WHERE id = ?1 LIMIT 1;", -1, &chk, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(chk, 1, printer_id);
        exists = sqlite3_step(chk) == SQLITE_ROW;
        sqlite3_finalize(chk);
      }
      if (!exists) return status_error(400, "Printer not found", status);
    }
    const char *sql =
        "INSERT INTO print_archives (printer_id, filename, file_path, file_size, content_hash, thumbnail_path, "
        "print_name, print_time_seconds, filament_used_grams, filament_type, filament_color, layer_height, "
        "nozzle_diameter, bed_type, sliced_for_model, status, is_favorite, quantity, created_by_id, created_at) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,'completed',0,1,?16,CURRENT_TIMESTAMP);";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to archive file", status);
    }
    if (has_printer_id) sqlite3_bind_int64(st, 1, printer_id); else sqlite3_bind_null(st, 1);
    sqlite3_bind_text(st, 2, base.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, rel_file.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, static_cast<int64_t>(len));
    sqlite3_bind_text(st, 5, hash_hex.c_str(), -1, SQLITE_TRANSIENT);
    if (has_thumb) sqlite3_bind_text(st, 6, rel_thumb.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
    sqlite3_bind_text(st, 7, print_name.c_str(), -1, SQLITE_TRANSIENT);
    if (meta.has_time) sqlite3_bind_int64(st, 8, meta.print_time_seconds); else sqlite3_bind_null(st, 8);
    if (meta.has_grams) sqlite3_bind_double(st, 9, meta.filament_used_grams); else sqlite3_bind_null(st, 9);
    if (!meta.filament_type.empty()) sqlite3_bind_text(st, 10, meta.filament_type.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 10);
    if (!meta.filament_color.empty()) sqlite3_bind_text(st, 11, meta.filament_color.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 11);
    if (meta.has_layer) sqlite3_bind_double(st, 12, meta.layer_height); else sqlite3_bind_null(st, 12);
    if (meta.has_nozzle) sqlite3_bind_double(st, 13, meta.nozzle_diameter); else sqlite3_bind_null(st, 13);
    if (!meta.bed_type.empty()) sqlite3_bind_text(st, 14, meta.bed_type.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 14);
    if (!meta.sliced_for_model.empty()) sqlite3_bind_text(st, 15, meta.sliced_for_model.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 15);
    if (created_by_id > 0) sqlite3_bind_int64(st, 16, created_by_id); else sqlite3_bind_null(st, 16);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to archive file", status);
    new_id = sqlite3_last_insert_rowid(db);
  }
  return bam_archives_get_json(new_id, status);
}

cJSON *bam_archives_update_json(int64_t archive_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  ArchiveRow a;
  {
    DbLock lock;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  }
  std::string print_name, tags, notes, failure_reason, external_url, status_s, verdict, verdict_source;
  bool pn_p = false, pn_null = false, tags_p = false, tags_null = false, notes_p = false, notes_null = false;
  bool fr_p = false, fr_null = false, ext_p = false, ext_null = false, status_p = false, status_null = false;
  bool v_p = false, v_null = false, vs_p = false, vs_null = false;
  double cost = 0.0, grams = 0.0;
  bool cost_p = false, cost_null = false, grams_p = false, grams_null = false;
  int64_t quantity = 1, printer_id = 0, project_id = 0;
  bool qty_p = false, qty_null = false, printer_p = false, printer_null = false, proj_p = false, proj_null = false;
  if (!read_opt_str(body, "print_name", &print_name, &pn_p, &pn_null, 4000) ||
      !read_opt_str(body, "tags", &tags, &tags_p, &tags_null, 100000) ||
      !read_opt_str(body, "notes", &notes, &notes_p, &notes_null, 100000) ||
      !read_opt_str(body, "failure_reason", &failure_reason, &fr_p, &fr_null, 100) ||
      !read_opt_str(body, "external_url", &external_url, &ext_p, &ext_null, 500) ||
      !read_opt_str(body, "status", &status_s, &status_p, &status_null, 20) ||
      !read_opt_str(body, "user_verdict", &verdict, &v_p, &v_null, 10) ||
      !read_opt_str(body, "user_verdict_source", &verdict_source, &vs_p, &vs_null, 16) ||
      !read_opt_num(body, "cost", &cost, &cost_p, &cost_null, 0.0, 1000000.0) ||
      !read_opt_num(body, "filament_used_grams", &grams, &grams_p, &grams_null, 0.0, 100000.0) ||
      !read_opt_int(body, "quantity", &quantity, &qty_p, &qty_null, 0, 10000) ||
      !read_opt_int(body, "printer_id", &printer_id, &printer_p, &printer_null, 1, INT32_MAX) ||
      !read_opt_int(body, "project_id", &project_id, &proj_p, &proj_null, 1, INT32_MAX)) {
    return status_error(422, "Invalid request", status);
  }
  const cJSON *fav = field(body, "is_favorite");
  if (fav != nullptr && !cJSON_IsNull(fav)) {
    if (!cJSON_IsBool(fav)) return status_error(422, "Invalid request", status);
    a.is_favorite = cJSON_IsTrue(fav);
  }
  if (status_p && !status_null) {
    if (status_s != "completed" && status_s != "failed" && status_s != "aborted" && status_s != "cancelled") {
      return status_error(422, "Invalid request", status);
    }
    a.status = status_s;
  }
  if (v_p && !v_null && verdict != "good" && verdict != "reject") return status_error(422, "Invalid request", status);
  if (vs_p && !vs_null && verdict_source != "dialog" && verdict_source != "printer_card" && verdict_source != "api") {
    return status_error(422, "Invalid request", status);
  }
  if (pn_p) {
    a.has_print_name = !pn_null;
    a.print_name = pn_null ? "" : clean_name(print_name);
    if (a.has_print_name && a.print_name.empty() && !pn_null) { /* cleaned to empty allowed */ }
  }
  if (tags_p) { a.has_tags = !tags_null; a.tags = tags_null ? "" : tags; }
  if (notes_p) { a.has_notes = !notes_null; a.notes = notes_null ? "" : notes; }
  if (fr_p) { a.has_failure = !fr_null; a.failure_reason = fr_null ? "" : failure_reason; }
  if (ext_p) { a.external_url = ext_null ? "" : external_url; }
  if (cost_p) { a.has_cost = !cost_null; a.cost = cost_null ? 0.0 : cost; }
  if (grams_p) { a.has_grams = !grams_null; a.filament_used_grams = grams_null ? 0.0 : grams; }
  if (qty_p && !qty_null) a.quantity = quantity;
  if (v_p) { a.has_verdict = !v_null; a.user_verdict = v_null ? "" : verdict; }
  if (vs_p) { a.has_verdict_source = !vs_null; a.user_verdict_source = vs_null ? "" : verdict_source; }
  if (printer_p) {
    if (printer_null) {
      a.has_printer = false;
      a.printer_id = 0;
    } else {
      a.has_printer = true;
      a.printer_id = printer_id;
    }
  }
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (a.has_printer && printer_p && !printer_null) {
      sqlite3_stmt *chk = nullptr;
      bool exists = false;
      if (sqlite3_prepare_v2(db, "SELECT 1 FROM printers WHERE id = ?1 LIMIT 1;", -1, &chk, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(chk, 1, a.printer_id);
        exists = sqlite3_step(chk) == SQLITE_ROW;
        sqlite3_finalize(chk);
      }
      if (!exists) return status_error(400, "Printer not found", status);
    }
    const char *sql =
        "UPDATE print_archives SET printer_id = ?1, print_name = ?2, is_favorite = ?3, tags = ?4, notes = ?5, "
        "cost = ?6, failure_reason = ?7, quantity = ?8, external_url = ?9, status = ?10, user_verdict = ?11, "
        "user_verdict_source = ?12, filament_used_grams = ?13 WHERE id = ?14;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to update archive", status);
    }
    if (a.has_printer) sqlite3_bind_int64(st, 1, a.printer_id); else sqlite3_bind_null(st, 1);
    if (a.has_print_name) sqlite3_bind_text(st, 2, a.print_name.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 2);
    sqlite3_bind_int(st, 3, a.is_favorite ? 1 : 0);
    if (a.has_tags) sqlite3_bind_text(st, 4, a.tags.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 4);
    if (a.has_notes) sqlite3_bind_text(st, 5, a.notes.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 5);
    if (a.has_cost) sqlite3_bind_double(st, 6, a.cost); else sqlite3_bind_null(st, 6);
    if (a.has_failure) sqlite3_bind_text(st, 7, a.failure_reason.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 7);
    sqlite3_bind_int64(st, 8, a.quantity);
    if (!a.external_url.empty()) sqlite3_bind_text(st, 9, a.external_url.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 9);
    sqlite3_bind_text(st, 10, a.status.c_str(), -1, SQLITE_TRANSIENT);
    if (a.has_verdict) sqlite3_bind_text(st, 11, a.user_verdict.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 11);
    if (a.has_verdict_source) sqlite3_bind_text(st, 12, a.user_verdict_source.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 12);
    if (a.has_grams) sqlite3_bind_double(st, 13, a.filament_used_grams); else sqlite3_bind_null(st, 13);
    sqlite3_bind_int64(st, 14, archive_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update archive", status);
  }
  return bam_archives_get_json(archive_id, status);
}

cJSON *bam_archives_favorite_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    if (!exec_sql_locked(("UPDATE print_archives SET is_favorite = " + std::string(a.is_favorite ? "0" : "1") +
                  " WHERE id = " + std::to_string(archive_id) + ";").c_str())) {
      return status_error(500, "Failed to update archive", status);
    }
  }
  return bam_archives_get_json(archive_id, status);
}

cJSON *bam_archives_delete_json(int64_t archive_id, bool purge_stats, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  ArchiveRow a;
  {
    DbLock lock;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (purge_stats) {
      if (sqlite3_prepare_v2(db, "DELETE FROM print_archives WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
        return status_error(500, "Failed to delete archive", status);
      }
    } else {
      if (sqlite3_prepare_v2(db, "UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?1;", -1, &st,
                             nullptr) != SQLITE_OK) {
        return status_error(500, "Failed to delete archive", status);
      }
    }
    sqlite3_bind_int64(st, 1, archive_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete archive", status);
  }
  if (!a.file_path.empty()) unlink(full_path(a.file_path).c_str());
  if (a.has_thumbnail && !a.thumbnail_path.empty()) unlink(full_path(a.thumbnail_path).c_str());
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "deleted");
    cJSON_AddBoolToObject(o, "purged_from_stats", purge_stats);
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

}  // extern "C"

bool bam_archives_read_file(int64_t archive_id, bool thumbnail, std::string *bytes, std::string *filename,
                            std::string *content_type, int64_t *mtime_out, int *status) {
  if (status != nullptr) *status = 404;
  if (mtime_out != nullptr) *mtime_out = 0;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  ArchiveRow a;
  {
    DbLock lock;
    if (!load_archive_by_id_locked(archive_id, a)) {
      if (status != nullptr) *status = 404;
      return false;
    }
  }
  const std::string path = thumbnail ? (a.has_thumbnail ? full_path(a.thumbnail_path) : std::string()) : full_path(a.file_path);
  if (path.empty() || !read_file(path, bytes)) {
    if (status != nullptr) *status = 404;
    return false;
  }
  struct stat sb = {};
  if (mtime_out != nullptr && stat(path.c_str(), &sb) == 0) *mtime_out = static_cast<int64_t>(sb.st_mtime);
  if (thumbnail) {
    if (content_type != nullptr) *content_type = "image/png";
    if (filename != nullptr) *filename = "thumbnail.png";
  } else {
    if (content_type != nullptr) *content_type = "application/vnd.ms-package.3dmanufacturing-3dmodel+xml";
    if (filename != nullptr) *filename = a.filename;
  }
  if (status != nullptr) *status = 200;
  return true;
}
