// Phase 2c print archives core (schema v10). Subset of upstream
// models/archive.py + api/routes/archives.py; see docs/ARCHIVES.md.

#include "bam_archives.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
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
    "quantity, user_verdict, user_verdict_source, created_by_id, created_at, deleted_at, photos, timelapse_path, "
    "user_verdict_at, confirm_requested, confirm_token, confirm_token_used_at";

struct ArchiveRow {
  int64_t id = 0;
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string filename, file_path, thumbnail_path, print_name, filament_type, filament_color, bed_type,
      sliced_for_model, status = "completed", extra_data, makerworld_url, designer, external_url, tags, notes,
      failure_reason, user_verdict, user_verdict_source, created_at, deleted_at, photos, timelapse_path,
      user_verdict_at, confirm_token, confirm_token_used_at;
  bool has_thumbnail = false, has_print_name = false, has_time = false, has_grams = false, has_layer = false,
       has_nozzle = false, has_bed_type = false, has_model = false, has_extra = false, has_tags = false,
       has_notes = false, has_cost = false, has_failure = false, has_creator = false, has_deleted = false,
       is_favorite = false, has_verdict = false, has_verdict_source = false, has_photos = false,
       has_verdict_at = false, has_confirm_requested = false, has_confirm_token = false,
       has_confirm_token_used = false, confirm_requested = false;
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
  a.has_photos = col_has(st, 32);
  a.photos = col_str(st, 32);
  a.timelapse_path = col_str(st, 33);
  a.has_verdict_at = col_has(st, 34);
  a.user_verdict_at = col_str(st, 34);
  a.has_confirm_requested = col_has(st, 35);
  a.confirm_requested = sqlite3_column_int(st, 35) != 0;
  a.has_confirm_token = col_has(st, 36);
  a.confirm_token = col_str(st, 36);
  a.has_confirm_token_used = col_has(st, 37);
  a.confirm_token_used_at = col_str(st, 37);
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
  nullable_add_str(o, "timelapse_path", !a.timelapse_path.empty(), a.timelapse_path);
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
  if (a.has_photos && !a.photos.empty()) {
    cJSON *photos = cJSON_ParseWithLength(a.photos.data(), a.photos.size());
    if (photos != nullptr && cJSON_IsArray(photos)) cJSON_AddItemToObject(o, "photos", photos);
    else {
      if (photos != nullptr) cJSON_Delete(photos);
      cJSON_AddNullToObject(o, "photos");
    }
  } else {
    cJSON_AddNullToObject(o, "photos");
  }
  nullable_add_str(o, "failure_reason", a.has_failure, a.failure_reason);
  cJSON_AddNumberToObject(o, "quantity", static_cast<double>(a.quantity));
  nullable_add_str(o, "user_verdict", a.has_verdict, a.user_verdict);
  nullable_add_str(o, "user_verdict_source", a.has_verdict_source, a.user_verdict_source);
  if (a.has_verdict_at && !a.user_verdict_at.empty()) {
    cJSON_AddStringToObject(o, "user_verdict_at", to_iso_datetime(a.user_verdict_at).c_str());
  } else {
    cJSON_AddNullToObject(o, "user_verdict_at");
  }
  cJSON_AddBoolToObject(o, "confirm_requested", a.confirm_requested);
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


std::string col_text(sqlite3_stmt *st, int i) {
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                      : std::string();
}

std::string col_opt_text(sqlite3_stmt *st, int i, bool *has) {
  *has = sqlite3_column_type(st, i) != SQLITE_NULL;
  return *has ? col_text(st, i) : std::string();
}

// Splits the CSV `print_archives.tags` column into trimmed non-empty tokens.
std::vector<std::string> split_archive_tags(const std::string &raw) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= raw.size()) {
    const size_t comma = raw.find(',', pos);
    std::string part = raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    part = trim_copy(part);
    if (!part.empty()) out.push_back(part);
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return out;
}

bool is_int_json(const cJSON *it) {
  return it != nullptr && cJSON_IsNumber(it) && std::isfinite(it->valuedouble) &&
         std::floor(it->valuedouble) == it->valuedouble && std::fabs(it->valuedouble) <= 9.0e15;
}

int archive_int_setting(const char *key, int fallback, int min_v, int max_v) {
  std::string raw;
  if (!setting_get_locked(key, raw) || raw.empty()) return fallback;
  char *end = nullptr;
  const long v = strtol(raw.c_str(), &end, 10);
  if (end == raw.c_str()) return fallback;
  if (v < min_v) return min_v;
  if (v > max_v) return max_v;
  return static_cast<int>(v);
}

bool archive_bool_setting(const char *key, bool fallback) {
  std::string raw;
  if (!setting_get_locked(key, raw) || raw.empty()) return fallback;
  return to_lower_ascii(raw) == "true";
}

// Printer scope (#1727) resolved while the storage lock is held.
struct PrinterScopeFilter {
  bool unrestricted = false;
  std::vector<int64_t> ids;  // sorted when restricted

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

  // NULL printer ids are no one's: callers choose strict/non-strict per route.
  bool allows_nullable(bool has_printer, int64_t printer_id) const {
    if (unrestricted || !has_printer) return true;
    return std::binary_search(ids.begin(), ids.end(), printer_id);
  }
  bool allows_id(int64_t printer_id) const {
    return unrestricted || std::binary_search(ids.begin(), ids.end(), printer_id);
  }

  std::string in_list() const {
    std::string in = "(";
    for (size_t i = 0; i < ids.size(); i++) {
      if (i > 0) in += ",";
      in += std::to_string(ids[i]);
    }
    in += ")";
    return in;
  }

  std::string where_clause(const std::string &column, bool strict = false) const {
    if (unrestricted) return "";
    if (ids.empty()) return strict ? "1 = 0" : (column + " IS NULL");
    const std::string in = column + " IN " + in_list();
    if (strict) return in;
    return "(" + column + " IS NULL OR " + in + ")";
  }

  // WHERE predicate for archive scope. by_runs includes archives with an
  // in-scope print log run; table is a table prefix like "a.".
  std::string archive_where_clause(const std::string &table, bool by_runs) const {
    if (!by_runs) return where_clause(table + "printer_id", false);
    if (unrestricted) return "";
    if (ids.empty()) return "(" + table + "printer_id IS NULL)";
    const std::string in = in_list();
    const std::string archive_id = table.empty() ? "print_archives.id" : table + "id";
    return "(" + table + "printer_id IS NULL OR " + table + "printer_id IN " + in +
           " OR EXISTS (SELECT 1 FROM print_log_entries pl WHERE pl.archive_id = " + archive_id +
           " AND pl.printer_id IS NOT NULL AND pl.printer_id IN " + in + "))";
  }

  // WHERE predicate for archives every print of which is in scope.
  std::string archive_whole_where_clause(const std::string &table) const {
    if (unrestricted) return "";
    const std::string allowed = where_clause(table + "printer_id", false);
    const std::string archive_id = table.empty() ? "print_archives.id" : table + "id";
    std::string forbidden = "SELECT 1 FROM print_log_entries pl WHERE pl.archive_id = " + archive_id +
                            " AND pl.printer_id IS NOT NULL";
    if (!ids.empty()) forbidden += " AND pl.printer_id NOT IN " + in_list();
    return "(" + allowed + " AND NOT EXISTS (" + forbidden + "))";
  }

  // Printed_in_scope: archive printer NULL/own, or any run on an in-scope printer.
  bool archive_allows_locked(sqlite3 *db, int64_t archive_id, bool has_printer, int64_t printer_id) const {
    if (unrestricted) return true;
    if (!has_printer) return true;
    if (std::binary_search(ids.begin(), ids.end(), printer_id)) return true;
    if (ids.empty() || db == nullptr) return false;
    sqlite3_stmt *st = nullptr;
    const std::string sql = "SELECT 1 FROM print_log_entries WHERE archive_id = ?1 AND printer_id IS NOT NULL "
                            "AND printer_id IN " + in_list() + " LIMIT 1;";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, archive_id);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
  }

  // Whole archive: archive printer allowed (NULL allowed) and every run's
  // printer allowed (NULL allowed).
  bool whole_in_scope_locked(sqlite3 *db, int64_t archive_id, bool has_printer, int64_t printer_id) const {
    if (unrestricted) return true;
    if (!allows_nullable(has_printer, printer_id)) return false;
    if (db == nullptr) return false;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT printer_id FROM print_log_entries WHERE archive_id = ?1;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return false;
    }
    sqlite3_bind_int64(st, 1, archive_id);
    bool ok = true;
    while (sqlite3_step(st) == SQLITE_ROW) {
      const bool r_has = sqlite3_column_type(st, 0) != SQLITE_NULL;
      const int64_t r_pid = sqlite3_column_int64(st, 0);
      if (!allows_nullable(r_has, r_pid)) {
        ok = false;
        break;
      }
    }
    sqlite3_finalize(st);
    return ok;
  }
};

// ---- scoped archive views (#1727) ------------------------------------------

struct ScopedRun {
  int64_t id = 0;
  bool has_printer = false;
  int64_t printer_id = 0;
  bool has_status = false;
  std::string status;
  bool has_started_at = false;
  std::string started_at;
  bool has_completed_at = false;
  std::string completed_at;
  bool has_created_at = false;
  std::string created_at;
  bool has_plate_id = false;
  int64_t plate_id = 0;
  bool has_failure_reason = false;
  std::string failure_reason;
  bool has_user_verdict = false;
  std::string user_verdict;
  bool has_user_verdict_source = false;
  std::string user_verdict_source;
  bool has_user_verdict_at = false;
  std::string user_verdict_at;
  bool has_confirm_requested = false;
  bool confirm_requested = false;
  bool has_photos = false;
  std::string photos_raw;
  bool has_timelapse_path = false;
  std::string timelapse_path;
  bool has_timelapse_baseline = false;
  std::string timelapse_baseline;
  bool has_energy_kwh = false;
  double energy_kwh = 0.0;
  bool has_energy_cost = false;
  double energy_cost = 0.0;
  bool has_wear_cost = false;
  double wear_cost = 0.0;
};

std::string scoped_photo_str(const cJSON *it) {
  if (it == nullptr || cJSON_IsNull(it)) return "None";
  if (cJSON_IsString(it)) return it->valuestring != nullptr ? std::string(it->valuestring) : std::string();
  if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? "True" : "False";
  if (cJSON_IsNumber(it)) {
    char buf[64];
    const double d = it->valuedouble;
    if (std::isfinite(d) && std::floor(d) == d && std::fabs(d) < 1e15) {
      std::snprintf(buf, sizeof(buf), "%.0f", d);
    } else {
      std::snprintf(buf, sizeof(buf), "%.15g", d);
    }
    return std::string(buf);
  }
  char *printed = cJSON_PrintUnformatted(it);
  if (printed == nullptr) return std::string();
  std::string out(printed);
  cJSON_free(printed);
  return out;
}

bool scoped_photos_from_text(const std::string &raw, std::vector<std::string> *out) {
  out->clear();
  cJSON *arr = cJSON_ParseWithLength(raw.data(), static_cast<int>(raw.size()));
  if (arr == nullptr) return false;
  if (!cJSON_IsArray(arr)) {
    cJSON_Delete(arr);
    return false;
  }
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, arr) out->push_back(scoped_photo_str(it));
  cJSON_Delete(arr);
  return true;
}

void load_scoped_runs_locked(sqlite3 *db, const std::vector<int64_t> &ids,
                             std::map<int64_t, std::vector<ScopedRun>> *out) {
  out->clear();
  if (ids.empty() || db == nullptr) return;
  std::string sql =
      "SELECT id, archive_id, printer_id, status, started_at, completed_at, created_at, plate_id, failure_reason, "
      "user_verdict, user_verdict_source, user_verdict_at, confirm_requested, photos, timelapse_path, "
      "timelapse_baseline, energy_kwh, energy_cost, wear_cost FROM print_log_entries WHERE archive_id IN (";
  for (size_t i = 0; i < ids.size(); i++) sql += i == 0 ? "?" : ",?";
  sql += ") ORDER BY id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
  int idx = 1;
  for (const int64_t id : ids) sqlite3_bind_int64(st, idx++, id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    ScopedRun r;
    r.id = sqlite3_column_int64(st, 0);
    const int64_t archive_id = sqlite3_column_int64(st, 1);
    r.has_printer = col_has(st, 2);
    r.printer_id = sqlite3_column_int64(st, 2);
    r.has_status = col_has(st, 3);
    r.status = col_text(st, 3);
    r.has_started_at = col_has(st, 4);
    r.started_at = col_text(st, 4);
    r.has_completed_at = col_has(st, 5);
    r.completed_at = col_text(st, 5);
    r.has_created_at = col_has(st, 6);
    r.created_at = col_text(st, 6);
    r.has_plate_id = col_has(st, 7);
    r.plate_id = sqlite3_column_int64(st, 7);
    r.has_failure_reason = col_has(st, 8);
    r.failure_reason = col_text(st, 8);
    r.has_user_verdict = col_has(st, 9);
    r.user_verdict = col_text(st, 9);
    r.has_user_verdict_source = col_has(st, 10);
    r.user_verdict_source = col_text(st, 10);
    r.has_user_verdict_at = col_has(st, 11);
    r.user_verdict_at = col_text(st, 11);
    r.has_confirm_requested = col_has(st, 12);
    r.confirm_requested = sqlite3_column_int(st, 12) != 0;
    r.has_photos = col_has(st, 13);
    r.photos_raw = col_text(st, 13);
    r.has_timelapse_path = col_has(st, 14);
    r.timelapse_path = col_text(st, 14);
    r.has_timelapse_baseline = col_has(st, 15);
    r.timelapse_baseline = col_text(st, 15);
    r.has_energy_kwh = col_has(st, 16);
    r.energy_kwh = sqlite3_column_double(st, 16);
    r.has_energy_cost = col_has(st, 17);
    r.energy_cost = sqlite3_column_double(st, 17);
    r.has_wear_cost = col_has(st, 18);
    r.wear_cost = sqlite3_column_double(st, 18);
    (*out)[archive_id].push_back(std::move(r));
  }
  sqlite3_finalize(st);
}

bool scoped_run_is_newer(const ScopedRun &a, const ScopedRun &b) {
  if (a.has_started_at != b.has_started_at) return a.has_started_at;
  const std::string a_when =
      !a.started_at.empty() ? a.started_at : (!a.created_at.empty() ? a.created_at : std::string());
  const std::string b_when =
      !b.started_at.empty() ? b.started_at : (!b.created_at.empty() ? b.created_at : std::string());
  if (a_when != b_when) return a_when > b_when;
  return a.id > b.id;
}

struct ScopedArchiveView {
  const ScopedRun *run = nullptr;
  const ScopedRun *shown = nullptr;
  std::set<std::string> hidden_photos;
  bool has_hidden_timelapse = false;
  std::string hidden_timelapse;
};

bool compute_scoped_archive_view(const cJSON *data, const std::vector<ScopedRun> &runs,
                                 const PrinterScopeFilter &scope, ScopedArchiveView *view) {
  *view = ScopedArchiveView{};
  bool archive_has_printer = false;
  int64_t archive_printer = 0;
  const cJSON *pj = cJSON_GetObjectItemCaseSensitive(data, "printer_id");
  if (pj != nullptr && cJSON_IsNumber(pj)) {
    archive_has_printer = true;
    archive_printer = static_cast<int64_t>(pj->valuedouble);
  }
  const bool archive_inside = scope.allows_nullable(archive_has_printer, archive_printer);
  std::vector<const ScopedRun *> inside, outside;
  for (const auto &r : runs) {
    if (scope.allows_nullable(r.has_printer, r.printer_id)) inside.push_back(&r);
    else outside.push_back(&r);
  }
  if (archive_inside && outside.empty()) return false;

  std::set<std::string> shown_photos;
  for (const ScopedRun *r : inside) {
    if (!r->has_photos) continue;
    std::vector<std::string> list;
    if (!scoped_photos_from_text(r->photos_raw, &list)) continue;
    for (const auto &p : list) shown_photos.insert(p);
  }
  for (const ScopedRun *r : outside) {
    if (!r->has_photos) continue;
    std::vector<std::string> list;
    if (!scoped_photos_from_text(r->photos_raw, &list)) continue;
    for (const auto &p : list) {
      if (shown_photos.count(p) == 0) view->hidden_photos.insert(p);
    }
  }
  if (!archive_inside) {
    std::set<std::string> on_runs;
    for (const auto &r : runs) {
      if (!r.has_photos) continue;
      std::vector<std::string> list;
      if (!scoped_photos_from_text(r.photos_raw, &list)) continue;
      for (const auto &p : list) on_runs.insert(p);
    }
    std::vector<std::string> archive_photos;
    const cJSON *photos_j = cJSON_GetObjectItemCaseSensitive(data, "photos");
    if (photos_j != nullptr && cJSON_IsArray(photos_j)) {
      const cJSON *it = nullptr;
      cJSON_ArrayForEach(it, photos_j) archive_photos.push_back(scoped_photo_str(it));
    }
    for (const auto &p : archive_photos) {
      if (on_runs.count(p) == 0 && p.rfind("finish_", 0) == 0) view->hidden_photos.insert(p);
    }
  }

  const cJSON *tj = cJSON_GetObjectItemCaseSensitive(data, "timelapse_path");
  const bool has_archive_timelapse =
      tj != nullptr && cJSON_IsString(tj) && tj->valuestring != nullptr && tj->valuestring[0] != '\0';
  if (has_archive_timelapse) {
    const std::string archive_timelapse = tj->valuestring;
    bool any_holder = false, any_holder_allowed = false;
    for (const auto &r : runs) {
      if (r.has_timelapse_path && r.timelapse_path == archive_timelapse) {
        any_holder = true;
        if (scope.allows_nullable(r.has_printer, r.printer_id)) any_holder_allowed = true;
      }
    }
    if (any_holder) {
      if (!any_holder_allowed) {
        view->has_hidden_timelapse = true;
        view->hidden_timelapse = archive_timelapse;
      }
    } else if (!archive_inside) {
      view->has_hidden_timelapse = true;
      view->hidden_timelapse = archive_timelapse;
    }
  }

  std::vector<const ScopedRun *> all;
  all.reserve(runs.size());
  for (const auto &r : runs) all.push_back(&r);
  auto latest = [](const std::vector<const ScopedRun *> &of) -> const ScopedRun * {
    const ScopedRun *best = nullptr;
    for (const ScopedRun *r : of) {
      if (best == nullptr || scoped_run_is_newer(*r, *best)) best = r;
    }
    return best;
  };
  const ScopedRun *newest = all.empty() ? nullptr : latest(all);
  const ScopedRun *run = nullptr;
  const ScopedRun *shown = nullptr;
  const bool newest_allowed =
      newest == nullptr || scope.allows_nullable(newest->has_printer, newest->printer_id);
  if (!archive_inside || (newest != nullptr && !newest_allowed)) {
    std::vector<const ScopedRun *> theirs;
    for (const auto &r : runs) {
      if (r.has_printer && scope.allows_id(r.printer_id)) theirs.push_back(&r);
    }
    if (!theirs.empty()) {
      run = latest(theirs);
      shown = run;
    }
  } else if (newest != nullptr) {
    shown = newest;
  }
  view->run = run;
  view->shown = shown;
  return true;
}

void archive_json_replace(cJSON *o, const char *key, cJSON *item) {
  cJSON_DeleteItemFromObjectCaseSensitive(o, key);
  if (item != nullptr) cJSON_AddItemToObject(o, key, item);
  else cJSON_AddNullToObject(o, key);
}
void archive_json_set_null(cJSON *o, const char *key) { archive_json_replace(o, key, nullptr); }
void archive_json_set_number(cJSON *o, const char *key, double v) {
  archive_json_replace(o, key, cJSON_CreateNumber(v));
}
void archive_json_set_bool(cJSON *o, const char *key, bool v) {
  archive_json_replace(o, key, cJSON_CreateBool(v ? 1 : 0));
}
void archive_json_set_string(cJSON *o, const char *key, const std::string &v) {
  archive_json_replace(o, key, cJSON_CreateString(v.c_str()));
}
void archive_json_set_string_array(cJSON *o, const char *key, const std::vector<std::string> &values) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) {
    archive_json_set_null(o, key);
    return;
  }
  for (const auto &v : values) {
    cJSON *it = cJSON_CreateString(v.c_str());
    if (it != nullptr) cJSON_AddItemToArray(arr, it);
  }
  archive_json_replace(o, key, arr);
}

void apply_scoped_archive_view(cJSON *data, const ScopedArchiveView &view) {
  if (view.run != nullptr) {
    const ScopedRun &r = *view.run;
    archive_json_set_number(data, "run_id", static_cast<double>(r.id));
    if (r.has_printer) archive_json_set_number(data, "printer_id", static_cast<double>(r.printer_id));
    if (r.has_status) archive_json_set_string(data, "status", r.status); else archive_json_set_null(data, "status");
    if (r.has_started_at) archive_json_set_string(data, "started_at", to_iso_datetime(r.started_at));
    else archive_json_set_null(data, "started_at");
    if (r.has_completed_at) archive_json_set_string(data, "completed_at", to_iso_datetime(r.completed_at));
    else archive_json_set_null(data, "completed_at");
    if (r.has_plate_id) archive_json_set_number(data, "plate_id", static_cast<double>(r.plate_id));
    if (r.has_failure_reason) archive_json_set_string(data, "failure_reason", r.failure_reason);
    else archive_json_set_null(data, "failure_reason");
    if (r.has_user_verdict) archive_json_set_string(data, "user_verdict", r.user_verdict);
    else archive_json_set_null(data, "user_verdict");
    if (r.has_user_verdict_source) archive_json_set_string(data, "user_verdict_source", r.user_verdict_source);
    else archive_json_set_null(data, "user_verdict_source");
    if (r.has_user_verdict_at) archive_json_set_string(data, "user_verdict_at", to_iso_datetime(r.user_verdict_at));
    else archive_json_set_null(data, "user_verdict_at");
    if (r.has_confirm_requested) archive_json_set_bool(data, "confirm_requested", r.confirm_requested);
    const bool owns_media = r.has_photos || r.has_timelapse_path || r.has_timelapse_baseline;
    if (owns_media) {
      if (r.has_timelapse_path) archive_json_set_string(data, "timelapse_path", r.timelapse_path);
      else archive_json_set_null(data, "timelapse_path");
    }
    if (r.has_photos) {
      std::vector<std::string> photos;
      const bool valid = scoped_photos_from_text(r.photos_raw, &photos);
      if (valid && !photos.empty()) archive_json_set_string_array(data, "photos", photos);
      else archive_json_set_null(data, "photos");
    }
  }
  archive_json_set_null(data, "actual_time_seconds");
  archive_json_set_null(data, "time_estimate_seconds");
  archive_json_set_null(data, "time_accuracy");
  if (view.shown != nullptr && view.shown->has_energy_kwh) {
    archive_json_set_number(data, "energy_kwh", view.shown->energy_kwh);
  } else {
    archive_json_set_null(data, "energy_kwh");
  }
  if (view.shown != nullptr && view.shown->has_energy_cost) {
    archive_json_set_number(data, "energy_cost", view.shown->energy_cost);
  } else {
    archive_json_set_null(data, "energy_cost");
  }
  if (view.shown != nullptr && view.shown->has_wear_cost) {
    archive_json_set_number(data, "wear_cost", view.shown->wear_cost);
  } else {
    archive_json_set_null(data, "wear_cost");
  }
  if (view.has_hidden_timelapse) {
    const cJSON *tj = cJSON_GetObjectItemCaseSensitive(data, "timelapse_path");
    if (tj != nullptr && cJSON_IsString(tj) && tj->valuestring != nullptr &&
        view.hidden_timelapse == tj->valuestring) {
      archive_json_set_null(data, "timelapse_path");
    }
    int timelapse_count = 0;
    const cJSON *tc = cJSON_GetObjectItemCaseSensitive(data, "timelapse_count");
    if (tc != nullptr && cJSON_IsNumber(tc)) timelapse_count = static_cast<int>(tc->valuedouble);
    archive_json_set_number(data, "timelapse_count", static_cast<double>(timelapse_count > 0 ? timelapse_count - 1 : 0));
  }
  const cJSON *photos = cJSON_GetObjectItemCaseSensitive(data, "photos");
  if (photos != nullptr && cJSON_IsArray(photos) && cJSON_GetArraySize(photos) > 0) {
    std::vector<std::string> kept;
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, photos) {
      const std::string p = scoped_photo_str(it);
      if (view.hidden_photos.count(p) == 0) kept.push_back(p);
    }
    if (!kept.empty()) archive_json_set_string_array(data, "photos", kept);
    else archive_json_set_null(data, "photos");
  }
}

cJSON *archive_json_with_runs_locked(const ArchiveRow &a, const std::vector<ScopedRun> &runs,
                                     const PrinterScopeFilter &scope) {
  cJSON *o = archive_to_json(a);
  if (o == nullptr) return nullptr;
  if (scope.unrestricted) return o;
  ScopedArchiveView view;
  if (compute_scoped_archive_view(o, runs, scope, &view)) apply_scoped_archive_view(o, view);
  return o;
}

cJSON *scoped_archive_json_locked(sqlite3 *db, const ArchiveRow &a, const PrinterScopeFilter &scope) {
  if (scope.unrestricted) return archive_to_json(a);
  std::map<int64_t, std::vector<ScopedRun>> runs_map;
  load_scoped_runs_locked(db, {a.id}, &runs_map);
  static const std::vector<ScopedRun> kEmptyRuns;
  const auto it = runs_map.find(a.id);
  const std::vector<ScopedRun> &runs = it != runs_map.end() ? it->second : kEmptyRuns;
  return archive_json_with_runs_locked(a, runs, scope);
}

cJSON *scoped_archive_rows_json_locked(sqlite3 *db, const std::vector<ArchiveRow> &rows,
                                       const PrinterScopeFilter &scope) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  if (scope.unrestricted) {
    for (const auto &a : rows) {
      cJSON *o = archive_to_json(a);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
    return arr;
  }
  std::vector<int64_t> ids;
  ids.reserve(rows.size());
  for (const auto &a : rows) ids.push_back(a.id);
  std::map<int64_t, std::vector<ScopedRun>> runs_map;
  load_scoped_runs_locked(db, ids, &runs_map);
  static const std::vector<ScopedRun> kEmptyRuns;
  for (const auto &a : rows) {
    const auto it = runs_map.find(a.id);
    const std::vector<ScopedRun> &runs = it != runs_map.end() ? it->second : kEmptyRuns;
    cJSON *o = archive_json_with_runs_locked(a, runs, scope);
    if (o != nullptr) cJSON_AddItemToArray(arr, o);
  }
  return arr;
}

struct ScopedMediaInfo {
  std::set<std::string> hidden_photos;
  bool has_hidden_timelapse = false;
  std::string hidden_timelapse;
};

// Whether the archive's video (or photo) belongs to an out-of-scope print.
bool archive_media_info_locked(sqlite3 *db, const ArchiveRow &a, const PrinterScopeFilter &scope,
                               ScopedMediaInfo *info) {
  *info = ScopedMediaInfo{};
  if (scope.unrestricted) return false;
  cJSON *data = archive_to_json(a);
  if (data == nullptr) return false;
  std::map<int64_t, std::vector<ScopedRun>> runs_map;
  load_scoped_runs_locked(db, {a.id}, &runs_map);
  bool has = false;
  ScopedArchiveView view;
  {
    static const std::vector<ScopedRun> kEmptyRuns;
    const auto it = runs_map.find(a.id);
    const std::vector<ScopedRun> &runs = it != runs_map.end() ? it->second : kEmptyRuns;
    has = compute_scoped_archive_view(data, runs, scope, &view);
    if (has) {
      info->hidden_photos = view.hidden_photos;
      info->has_hidden_timelapse = view.has_hidden_timelapse;
      info->hidden_timelapse = view.hidden_timelapse;
    }
  }
  cJSON_Delete(data);
  return has;
}

bool archive_photo_hidden_locked(sqlite3 *db, const ArchiveRow &a, const PrinterScopeFilter &scope,
                                 const std::string &photo) {
  ScopedMediaInfo info;
  if (!archive_media_info_locked(db, a, scope, &info)) return false;
  return info.hidden_photos.count(photo) != 0;
}

bool archive_timelapse_hidden_locked(sqlite3 *db, const ArchiveRow &a, const PrinterScopeFilter &scope) {
  ScopedMediaInfo info;
  if (!archive_media_info_locked(db, a, scope, &info)) return false;
  return info.has_hidden_timelapse && !a.timelapse_path.empty() && info.hidden_timelapse == a.timelapse_path;
}

std::vector<std::string> archive_visible_photos_locked(sqlite3 *db, const ArchiveRow &a,
                                                       const PrinterScopeFilter &scope) {
  std::vector<std::string> photos;
  scoped_photos_from_text(a.photos, &photos);
  if (scope.unrestricted || photos.empty()) return photos;
  ScopedMediaInfo info;
  if (!archive_media_info_locked(db, a, scope, &info)) return photos;
  std::vector<std::string> out;
  for (const auto &p : photos) {
    if (info.hidden_photos.count(p) == 0) out.push_back(p);
  }
  return out;
}

cJSON *archive_return_scoped_json_locked(sqlite3 *db, int64_t archive_id, const PrinterScopeFilter &scope,
                                         int *status) {
  ArchiveRow a;
  if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  if (!scope.archive_allows_locked(db, archive_id, a.has_printer, a.printer_id)) {
    return status_error(404, "Archive not found", status);
  }
  cJSON *o = scoped_archive_json_locked(db, a, scope);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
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
      "user_verdict VARCHAR(10), user_verdict_source VARCHAR(16), user_verdict_at DATETIME, "
      "confirm_requested BOOLEAN DEFAULT 0, confirm_token VARCHAR(64), confirm_token_used_at DATETIME, "
      "created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, deleted_at DATETIME, photos TEXT, "
      "timelapse_path VARCHAR(500));",
      "CREATE INDEX IF NOT EXISTS ix_print_archives_printer_id ON print_archives (printer_id);",
      "CREATE TABLE IF NOT EXISTS print_log_entries ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL, "
      "queue_item_id INTEGER, print_name VARCHAR(255), plate_id INTEGER, printer_name VARCHAR(255), "
      "printer_id INTEGER, status VARCHAR(20) NOT NULL, started_at DATETIME, completed_at DATETIME, "
      "duration_seconds INTEGER, filament_type VARCHAR(50), filament_color VARCHAR(200), "
      "filament_used_grams REAL, cost REAL, energy_kwh REAL, energy_cost REAL, wear_cost REAL, "
      "duration_unmeasured BOOLEAN, failure_reason VARCHAR(100), user_verdict VARCHAR(10), "
      "thumbnail_path VARCHAR(500), created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "created_by_username VARCHAR(100), created_at DATETIME DEFAULT CURRENT_TIMESTAMP, subtask_id VARCHAR(64), "
      "billing_run_id VARCHAR(36), cost_center_id INTEGER, wallet_charge_skipped BOOLEAN, "
      "energy_start_kwh REAL, energy_start_at DATETIME, energy_start_plug_id INTEGER, energy_start_price REAL, "
      "user_verdict_source VARCHAR(16), user_verdict_at DATETIME, confirm_requested BOOLEAN, "
      "confirm_token VARCHAR(64), confirm_token_used_at DATETIME, photos TEXT, timelapse_path VARCHAR(500), "
      "timelapse_baseline TEXT, timelapse_baseline_unread BOOLEAN, timelapse_baseline_sizes TEXT, "
      "bambuddy_forced_timelapse BOOLEAN, notes TEXT, quantity INTEGER, ended_offline BOOLEAN, "
      "planned_cost REAL, planned_grams REAL, pending_charge TEXT);",
      "CREATE INDEX IF NOT EXISTS ix_print_log_entries_archive_id ON print_log_entries (archive_id);",
      "CREATE INDEX IF NOT EXISTS ix_print_log_entries_queue_item_id ON print_log_entries (queue_item_id);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_print_log_entries_confirm_token ON print_log_entries (confirm_token) "
      "WHERE confirm_token IS NOT NULL;",
      "CREATE TABLE IF NOT EXISTS archive_aliases ("
      "merged_archive_id INTEGER PRIMARY KEY, "
      "archive_id INTEGER NOT NULL REFERENCES print_archives (id) ON DELETE CASCADE, "
      "merged_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_archive_aliases_archive_id ON archive_aliases (archive_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '20') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 20 THEN '20' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  // v16: print_archives.photos; v17: print_archives.timelapse_path. Older
  // databases get the columns via ALTER; already-present column errors are ignored.
  exec_sql_locked("ALTER TABLE print_archives ADD COLUMN photos TEXT;");
  exec_sql_locked("ALTER TABLE print_archives ADD COLUMN timelapse_path VARCHAR(500);");
  exec_sql_locked("ALTER TABLE print_archives ADD COLUMN user_verdict_at DATETIME;");
  exec_sql_locked("ALTER TABLE print_archives ADD COLUMN confirm_requested BOOLEAN DEFAULT 0;");
  exec_sql_locked("ALTER TABLE print_archives ADD COLUMN confirm_token VARCHAR(64);");
  exec_sql_locked("ALTER TABLE print_archives ADD COLUMN confirm_token_used_at DATETIME;");
  exec_sql_locked("CREATE UNIQUE INDEX IF NOT EXISTS ix_print_archives_confirm_token "
                  "ON print_archives (confirm_token) WHERE confirm_token IS NOT NULL;");
  return ESP_OK;
}

cJSON *bam_archives_list_json(bool has_printer_filter, int64_t printer_id, int64_t owner_user_id, int limit,
                              int offset, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 10000 || offset < 0) return status_error(422, "Invalid request", status);
  const bool owner_filter = owner_user_id > 0;
  cJSON *arr = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    std::string sql = std::string("SELECT ") + kArchiveCols + " FROM print_archives WHERE deleted_at IS NULL ";
    int idx = 1;
    const int printer_param = has_printer_filter ? idx++ : 0;
    if (has_printer_filter) sql += "AND printer_id = ?" + std::to_string(printer_param) + " ";
    const int owner_param = owner_filter ? idx++ : 0;
    if (owner_filter) sql += "AND created_by_id = ?" + std::to_string(owner_param) + " ";
    const std::string scope_clause = scope.archive_where_clause("", true);
    if (!scope_clause.empty()) sql += "AND " + scope_clause + " ";
    const int limit_param = idx++;
    const int offset_param = idx++;
    sql += "ORDER BY created_at DESC, id DESC LIMIT ?" + std::to_string(limit_param) + " OFFSET ?" +
           std::to_string(offset_param) + ";";
    sqlite3_stmt *st = nullptr;
    std::vector<ArchiveRow> rows;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      if (has_printer_filter) sqlite3_bind_int64(st, printer_param, printer_id);
      if (owner_filter) sqlite3_bind_int64(st, owner_param, owner_user_id);
      sqlite3_bind_int(st, limit_param, limit);
      sqlite3_bind_int(st, offset_param, offset);
      while (sqlite3_step(st) == SQLITE_ROW) {
        ArchiveRow a;
        load_archive_row(st, a);
        rows.push_back(std::move(a));
      }
      sqlite3_finalize(st);
    }
    arr = scoped_archive_rows_json_locked(db, rows, scope);
  }
  if (arr == nullptr) return nullptr;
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

cJSON *bam_archives_get_scoped_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  return archive_return_scoped_json_locked(db, archive_id, scope, status);
}

cJSON *bam_archives_get_with_alias_scoped_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  ArchiveRow a;
  if (load_archive_by_id_locked(archive_id, a)) {
    if (!scope.archive_allows_locked(db, archive_id, a.has_printer, a.printer_id)) {
      return status_error(404, "Archive not found", status);
    }
    cJSON *o = scoped_archive_json_locked(db, a, scope);
    if (o != nullptr && status != nullptr) *status = 200;
    return o;
  }
  bool active = false;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM print_archives WHERE id = ?1 AND deleted_at IS NULL LIMIT 1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, archive_id);
      active = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
  }
  if (active) return status_error(404, "Archive not found", status);
  int64_t target = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT archive_id FROM archive_aliases WHERE merged_archive_id = ?1 LIMIT 1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, archive_id);
      if (sqlite3_step(st) == SQLITE_ROW) target = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  if (target <= 0) return status_error(404, "Archive not found", status);
  return archive_return_scoped_json_locked(db, target, scope, status);
}

bool bam_archives_whole_scope_allows(int64_t archive_id, const bam_auth_caller_t *caller) {
  if (!s_initialized) return false;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  if (scope.unrestricted) return true;
  ArchiveRow a;
  if (!load_archive_by_id_locked(archive_id, a)) return false;
  return scope.whole_in_scope_locked(db, archive_id, a.has_printer, a.printer_id);
}

bool bam_archives_caller_printer_allowed(const bam_auth_caller_t *caller, bool has_printer, int64_t printer_id) {
  if (!s_initialized) return true;
  bam_auth_caller_t empty = {};
  const bam_auth_caller_t *effective = caller != nullptr ? caller : &empty;
  if (!effective->auth_enabled) return true;
  DbLock lock;
  if (bam_storage_db() == nullptr) return true;
  PrinterScopeFilter scope;
  scope.load_locked(effective);
  if (scope.unrestricted) return true;
  if (!has_printer) return true;
  return scope.allows_id(printer_id);
}

cJSON *bam_archives_search_json(const char *q, bool has_printer_filter, int64_t printer_id, bool has_project_filter,
                                int64_t project_id, const char *status_filter, int64_t owner_user_id, int limit,
                                int offset, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const bool owner_filter = owner_user_id != 0;
  const std::string pattern = std::string("%") + (q != nullptr ? q : "") + "%";
  cJSON *arr = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    if (has_printer_filter && !scope.allows_id(printer_id)) {
      arr = cJSON_CreateArray();
      if (arr != nullptr && status != nullptr) *status = 200;
      return arr;
    }
    std::string sql = std::string("SELECT ") + kArchiveCols + " FROM print_archives WHERE deleted_at IS NULL AND ("
                      "LOWER(COALESCE(print_name, '')) LIKE LOWER(?1) OR "
                      "LOWER(COALESCE(filename, '')) LIKE LOWER(?1) OR "
                      "LOWER(COALESCE(tags, '')) LIKE LOWER(?1) OR "
                      "LOWER(COALESCE(notes, '')) LIKE LOWER(?1) OR "
                      "LOWER(COALESCE(designer, '')) LIKE LOWER(?1) OR "
                      "LOWER(COALESCE(filament_type, '')) LIKE LOWER(?1)) ";
    int idx = 1;
    const int printer_param = has_printer_filter ? ++idx : 0;
    if (has_printer_filter) sql += "AND printer_id = ?" + std::to_string(printer_param) + " ";
    const int project_param = has_project_filter ? ++idx : 0;
    if (has_project_filter) sql += "AND project_id = ?" + std::to_string(project_param) + " ";
    const int status_param = (status_filter != nullptr) ? ++idx : 0;
    if (status_filter != nullptr) sql += "AND status = ?" + std::to_string(status_param) + " ";
    const int owner_param = owner_filter ? ++idx : 0;
    if (owner_filter) sql += "AND created_by_id = ?" + std::to_string(owner_param) + " ";
    const std::string scope_clause = scope.archive_where_clause("", true);
    if (!scope_clause.empty()) sql += "AND " + scope_clause + " ";
    const int limit_param = ++idx;
    const int offset_param = ++idx;
    sql += "ORDER BY created_at DESC, id DESC LIMIT ?" + std::to_string(limit_param) + " OFFSET ?" +
           std::to_string(offset_param) + ";";
    sqlite3_stmt *st = nullptr;
    std::vector<ArchiveRow> rows;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, pattern.c_str(), static_cast<int>(pattern.size()), SQLITE_TRANSIENT);
      if (has_printer_filter) sqlite3_bind_int64(st, printer_param, printer_id);
      if (has_project_filter) sqlite3_bind_int64(st, project_param, project_id);
      if (status_filter != nullptr) sqlite3_bind_text(st, status_param, status_filter, -1, SQLITE_TRANSIENT);
      if (owner_filter) sqlite3_bind_int64(st, owner_param, owner_user_id);
      sqlite3_bind_int(st, limit_param, limit);
      sqlite3_bind_int(st, offset_param, offset);
      while (sqlite3_step(st) == SQLITE_ROW) {
        ArchiveRow a;
        load_archive_row(st, a);
        rows.push_back(std::move(a));
      }
      sqlite3_finalize(st);
    }
    arr = scoped_archive_rows_json_locked(db, rows, scope);
  }
  if (arr == nullptr) return nullptr;
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_archives_rebuild_search_index_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  int64_t count = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM print_archives;", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to rebuild index", status);
    }
    if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  const std::string msg = "Search index rebuilt with " + std::to_string(count) + " entries";
  cJSON_AddStringToObject(o, "message", msg.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_backfill_hashes_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *errors = cJSON_CreateArray();
  if (errors == nullptr) return nullptr;
  int updated = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(errors);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    std::string where = "content_hash IS NULL";
    const std::string scope_clause = scope.archive_where_clause("", true);
    if (!scope_clause.empty()) where += " AND " + scope_clause;
    const std::string sql = "SELECT id, file_path FROM print_archives WHERE " + where + " ORDER BY id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(errors);
      return status_error(500, "Failed to backfill content hashes", status);
    }
    struct Row {
      int64_t id;
      std::string file_path;
    };
    std::vector<Row> rows;
    while (sqlite3_step(st) == SQLITE_ROW) {
      Row r;
      r.id = sqlite3_column_int64(st, 0);
      const unsigned char *fp = sqlite3_column_text(st, 1);
      r.file_path = fp != nullptr
                        ? std::string(reinterpret_cast<const char *>(fp), static_cast<size_t>(sqlite3_column_bytes(st, 1)))
                        : std::string();
      rows.push_back(std::move(r));
    }
    sqlite3_finalize(st);
    sqlite3_stmt *upd = nullptr;
    const bool upd_ok = sqlite3_prepare_v2(db, "UPDATE print_archives SET content_hash = ?1 WHERE id = ?2;", -1, &upd,
                                           nullptr) == SQLITE_OK;
    for (const auto &r : rows) {
      cJSON *err_obj = cJSON_CreateObject();
      auto add_error = [&](const char *detail) {
        if (err_obj == nullptr) err_obj = cJSON_CreateObject();
        if (err_obj == nullptr) return;
        cJSON_AddNumberToObject(err_obj, "id", static_cast<double>(r.id));
        cJSON_AddStringToObject(err_obj, "error", detail);
        cJSON_AddItemToArray(errors, err_obj);
        err_obj = nullptr;
      };
      std::string raw;
      if (r.file_path.empty() || !read_file(full_path(r.file_path), &raw)) {
        add_error("File not found");
        if (err_obj != nullptr) cJSON_Delete(err_obj);
        continue;
      }
      if (!upd_ok) {
        add_error("Failed to compute hash");
        if (err_obj != nullptr) cJSON_Delete(err_obj);
        continue;
      }
      unsigned char hash[32] = {};
      mbedtls_sha256(reinterpret_cast<const unsigned char *>(raw.data()), raw.size(), hash, 0);
      std::string hex;
      append_hex(hex, hash, sizeof(hash));
      sqlite3_reset(upd);
      sqlite3_clear_bindings(upd);
      sqlite3_bind_text(upd, 1, hex.c_str(), static_cast<int>(hex.size()), SQLITE_TRANSIENT);
      sqlite3_bind_int64(upd, 2, r.id);
      if (sqlite3_step(upd) != SQLITE_DONE) {
        add_error("Failed to compute hash");
        if (err_obj != nullptr) cJSON_Delete(err_obj);
        continue;
      }
      updated++;
      if (err_obj != nullptr) cJSON_Delete(err_obj);
    }
    if (upd != nullptr) sqlite3_finalize(upd);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    cJSON_Delete(errors);
    return nullptr;
  }
  cJSON_AddNumberToObject(o, "updated", updated);
  cJSON_AddItemToObject(o, "errors", errors);
  if (status != nullptr) *status = 200;
  return o;
}

namespace {

int64_t export_days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool export_parse_digits(const std::string &s, size_t pos, size_t count, int *out) {
  if (pos + count > s.size()) return false;
  int v = 0;
  for (size_t i = 0; i < count; i++) {
    const char c = s[pos + i];
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  *out = v;
  return true;
}

// Parses `YYYY-MM-DD[ T]HH:MM[:SS[.frac]][Z|±HH:MM]` (or a bare date) into
// naive-UTC epoch seconds; fractional seconds are ignored.
bool export_parse_datetime(const std::string &raw, bool *has_time, int64_t *out) {
  const std::string s = trim_copy(raw);
  if (s.size() < 10) return false;
  if (s[4] != '-' || s[7] != '-') return false;
  int y = 0, mo = 0, d = 0;
  if (!export_parse_digits(s, 0, 4, &y) || !export_parse_digits(s, 5, 2, &mo) || !export_parse_digits(s, 8, 2, &d)) {
    return false;
  }
  if (mo < 1 || mo > 12 || d < 1 || d > 31) return false;
  int64_t sec = export_days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400;
  *has_time = false;
  if (s.size() == 10) {
    *out = sec;
    return true;
  }
  if (s[10] != 'T' && s[10] != 't' && s[10] != ' ') return false;
  if (s.size() < 16 || s[13] != ':') return false;
  int hh = 0, mm = 0, ss = 0;
  if (!export_parse_digits(s, 11, 2, &hh) || !export_parse_digits(s, 14, 2, &mm)) return false;
  if (hh > 23 || mm > 59) return false;
  size_t pos = 16;
  if (pos < s.size() && s[pos] == ':') {
    if (!export_parse_digits(s, pos + 1, 2, &ss)) return false;
    pos += 3;
    if (ss > 59) return false;
  }
  if (pos < s.size() && s[pos] == '.') {
    pos++;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') pos++;
  }
  int offset = 0;
  if (pos < s.size()) {
    if ((s[pos] == 'Z' || s[pos] == 'z') && pos + 1 == s.size()) {
      pos++;
    } else if ((s[pos] == '+' || s[pos] == '-') && pos + 6 == s.size() && s[pos + 3] == ':') {
      int oh = 0, om = 0;
      if (!export_parse_digits(s, pos + 1, 2, &oh) || !export_parse_digits(s, pos + 4, 2, &om) || oh > 23 ||
          om > 59) {
        return false;
      }
      offset = (oh * 3600 + om * 60) * (s[pos] == '+' ? 1 : -1);
      pos += 6;
    } else {
      return false;
    }
  }
  if (pos != s.size()) return false;
  *has_time = true;
  *out = sec + hh * 3600 + mm * 60 + ss - offset;
  return true;
}

std::string export_timestamp_utc() {
  const time_t now = time(nullptr);
  struct tm tmv = {};
  gmtime_r(&now, &tmv);
  char buf[24];
  strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmv);
  return buf;
}

std::string export_num_real(double v) {
  if (!std::isfinite(v)) return "";
  char buf[64];
  snprintf(buf, sizeof(buf), "%.15g", v);
  std::string s = buf;
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
    s += ".0";
  }
  return s;
}

bool export_starts_utf8(const std::string &s, size_t pos, const char *bytes, size_t n) {
  return pos + n <= s.size() && s.compare(pos, n, bytes, n) == 0;
}

std::string export_spreadsheet_text(const std::string &value) {
  if (value.empty()) return value;
  if (value[0] == '\t' || value[0] == '\r' || value[0] == '\n') return "'" + value;
  size_t p = 0;
  while (p < value.size() && (value[p] == ' ' || value[p] == '\t' || value[p] == '\r' || value[p] == '\n' ||
                              value[p] == '\v' || value[p] == '\f')) {
    p++;
  }
  bool formula = false;
  if (p < value.size()) {
    const char c = value[p];
    if (c == '=' || c == '+' || c == '-' || c == '@') formula = true;
    else if (export_starts_utf8(value, p, "\xEF\xBC\x9D", 3)) formula = true;
    else if (export_starts_utf8(value, p, "\xEF\xBC\x8B", 3)) formula = true;
    else if (export_starts_utf8(value, p, "\xEF\xBC\x8D", 3)) formula = true;
    else if (export_starts_utf8(value, p, "\xEF\xBC\xA0", 3)) formula = true;
  }
  return formula ? "'" + value : value;
}

std::string export_csv_cell(const std::string &value) {
  bool quote = false;
  for (char c : value) {
    if (c == ',' || c == '"' || c == '\r' || c == '\n') {
      quote = true;
      break;
    }
  }
  if (!quote) return value;
  std::string out = "\"";
  for (char c : value) {
    if (c == '"') out += '"';
    out += c;
  }
  out += '"';
  return out;
}

std::string export_iso_text(const std::string &raw) {
  std::string s = raw;
  const size_t sp = s.find(' ');
  if (sp != std::string::npos) s[sp] = 'T';
  return s;
}

struct ExportFieldDef {
  const char *name;
  const char *label;
};

const ExportFieldDef kExportFields[] = {
    {"id", "ID"},
    {"run_id", "Print ID"},
    {"print_name", "Print Name"},
    {"filename", "Filename"},
    {"status", "Status"},
    {"quantity", "Items Printed"},
    {"printer_id", "Printer ID"},
    {"printer_name", "Printer"},
    {"plate_id", "Plate"},
    {"project_name", "Project"},
    {"filament_type", "Filament Type"},
    {"filament_color", "Filament Colour"},
    {"filament_used_grams", "Filament (g)"},
    {"print_time_seconds", "Print Time (s)"},
    {"layer_height", "Layer Height (mm)"},
    {"nozzle_diameter", "Nozzle (mm)"},
    {"bed_temperature", "Bed Temp (\xC2\xB0" "C)"},
    {"nozzle_temperature", "Nozzle Temp (\xC2\xB0" "C)"},
    {"total_layers", "Total Layers"},
    {"cost", "Cost"},
    {"energy_kwh", "Energy (kWh)"},
    {"energy_cost", "Energy Cost"},
    {"wear_cost", "Wear Cost"},
    {"designer", "Designer"},
    {"tags", "Tags"},
    {"notes", "Notes"},
    {"failure_reason", "Failure Reason"},
    {"user_verdict", "Outcome"},
    {"duration_seconds", "Duration (s)"},
    {"started_at", "Started At"},
    {"completed_at", "Completed At"},
    {"created_at", "Created At"},
    {"created_by_username", "Started By"},
    {"queue_item_id", "Queue Item ID"},
};

const ExportFieldDef kExportDefaultFields[] = {
    {"id", ""}, {"run_id", ""}, {"print_name", ""}, {"filename", ""}, {"status", ""}, {"quantity", ""},
    {"printer_id", ""}, {"printer_name", ""}, {"plate_id", ""}, {"project_name", ""}, {"filament_type", ""},
    {"filament_color", ""}, {"filament_used_grams", ""}, {"print_time_seconds", ""}, {"layer_height", ""},
    {"nozzle_diameter", ""}, {"bed_temperature", ""}, {"nozzle_temperature", ""}, {"total_layers", ""},
    {"cost", ""}, {"designer", ""}, {"tags", ""}, {"notes", ""}, {"failure_reason", ""}, {"user_verdict", ""},
    {"duration_seconds", ""}, {"started_at", ""}, {"completed_at", ""}, {"created_at", ""},
    {"created_by_username", ""}, {"queue_item_id", ""},
};

const ExportFieldDef *export_find_field(const std::string &name) {
  for (const auto &f : kExportFields) {
    if (name == f.name) return &f;
  }
  return nullptr;
}

}  // namespace

cJSON *bam_archives_export_csv_json(const char *format, const char *fields_csv, bool has_printer, int64_t printer_id,
                                    bool has_project, int64_t project_id, const char *status_filter,
                                    const char *date_from, const char *date_to, const char *search,
                                    int64_t owner_user_id, const bam_auth_caller_t *caller, std::string *csv_out,
                                    std::string *filename_out, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string fmt = format != nullptr ? format : "csv";
  if (fmt != "csv" && fmt != "xlsx") return status_error(400, "Format must be 'csv' or 'xlsx'", status);
  std::vector<const ExportFieldDef *> fields;
  if (fields_csv != nullptr && fields_csv[0] != '\0') {
    size_t pos = 0;
    const std::string raw(fields_csv);
    std::vector<std::string> unknown;
    while (pos <= raw.size()) {
      const size_t comma = raw.find(',', pos);
      const std::string part = trim_copy(raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
      if (!part.empty()) {
        const ExportFieldDef *def = export_find_field(part);
        if (def == nullptr) unknown.push_back(part);
        else fields.push_back(def);
      }
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
    if (!unknown.empty()) {
      std::string detail = "Unknown export fields: ";
      for (size_t i = 0; i < unknown.size(); i++) {
        if (i > 0) detail += ", ";
        detail += unknown[i];
      }
      return status_error(400, detail.c_str(), status);
    }
  }
  if (fields.empty()) {
    for (const auto &f : kExportDefaultFields) {
      const ExportFieldDef *def = export_find_field(f.name);
      if (def != nullptr) fields.push_back(def);
    }
  }
  bool has_from = false, has_to = false;
  int64_t from_sec = 0, to_sec = 0;
  const std::string df = date_from != nullptr ? date_from : "";
  const std::string dt = date_to != nullptr ? date_to : "";
  if (!df.empty()) {
    bool has_time = false;
    if (!export_parse_datetime(df, &has_time, &from_sec)) {
      return status_error(400, "Invalid date_from format", status);
    }
    has_from = true;
  }
  if (!dt.empty()) {
    bool has_time = false;
    if (!export_parse_datetime(dt, &has_time, &to_sec)) {
      return status_error(400, "Invalid date_to format", status);
    }
    if (!has_time) to_sec += 86399;
    has_to = true;
  }
  if (fmt == "xlsx") {
    return status_error(500, "openpyxl is required for Excel export. Install with: pip install openpyxl", status);
  }
  struct Bind {
    bool is_int;
    int64_t i;
    std::string s;
  };
  std::vector<Bind> binds;
  std::string sql =
      "SELECT a.id, a.print_name, a.filename, a.status, a.quantity, a.printer_id, p.name, "
      "a.filament_type, a.filament_color, a.filament_used_grams, a.print_time_seconds, a.layer_height, "
      "a.nozzle_diameter, a.bed_temperature, a.nozzle_temperature, a.total_layers, a.cost, a.designer, "
      "a.tags, a.notes, a.failure_reason, a.user_verdict, a.started_at, a.completed_at, a.created_at, "
      "u.username FROM print_archives a LEFT JOIN printers p ON p.id = a.printer_id "
      "LEFT JOIN users u ON u.id = a.created_by_id WHERE a.deleted_at IS NULL";
  if (owner_user_id != 0) {
    sql += " AND a.created_by_id = ?";
    binds.push_back({true, owner_user_id, ""});
  }
  if (has_project && project_id != 0) {
    sql += " AND a.project_id = ?";
    binds.push_back({true, project_id, ""});
  }
  if (has_printer && printer_id != 0) {
    sql += " AND a.printer_id = ?";
    binds.push_back({true, printer_id, ""});
  }
  if (search != nullptr && search[0] != '\0') {
    sql += " AND (LOWER(COALESCE(a.print_name, '')) LIKE LOWER(?) OR LOWER(COALESCE(a.filename, '')) LIKE LOWER(?) "
           "OR LOWER(COALESCE(a.tags, '')) LIKE LOWER(?) OR LOWER(COALESCE(a.notes, '')) LIKE LOWER(?) "
           "OR LOWER(COALESCE(a.designer, '')) LIKE LOWER(?))";
    const std::string pattern = "%" + std::string(search) + "%";
    for (int i = 0; i < 5; i++) binds.push_back({false, 0, pattern});
  }
  if (status_filter != nullptr && status_filter[0] != '\0') {
    std::vector<std::string> tokens;
    const std::string raw(status_filter);
    size_t pos = 0;
    while (pos <= raw.size()) {
      const size_t comma = raw.find(',', pos);
      const std::string part = trim_copy(raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
      if (!part.empty() && std::find(tokens.begin(), tokens.end(), part) == tokens.end()) tokens.push_back(part);
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
    if (!tokens.empty()) {
      sql += " AND a.status IN (";
      for (size_t i = 0; i < tokens.size(); i++) {
        if (i > 0) sql += ",";
        sql += "?";
        binds.push_back({false, 0, tokens[i]});
      }
      sql += ")";
    }
  }
  sql += " ORDER BY a.created_at DESC;";
  std::string out;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    const std::string scope_clause = scope.archive_where_clause("a.", true);
    if (!scope_clause.empty()) sql += " AND " + scope_clause;
    for (const auto &f : fields) {
      if (!out.empty()) out += ",";
      out += export_csv_cell(f->label);
    }
    out += "\r\n";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to export archives", status);
    }
    for (size_t i = 0; i < binds.size(); i++) {
      const int idx = static_cast<int>(i) + 1;
      if (binds[i].is_int) sqlite3_bind_int64(st, idx, binds[i].i);
      else sqlite3_bind_text(st, idx, binds[i].s.c_str(), static_cast<int>(binds[i].s.size()), SQLITE_TRANSIENT);
    }
    auto col_text = [st](int i, bool *present) -> std::string {
      if (sqlite3_column_type(st, i) == SQLITE_NULL) {
        *present = false;
        return "";
      }
      *present = true;
      const unsigned char *t = sqlite3_column_text(st, i);
      return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                          : std::string();
    };
    auto col_int = [st](int i, bool *present) -> int64_t {
      if (sqlite3_column_type(st, i) == SQLITE_NULL) {
        *present = false;
        return 0;
      }
      *present = true;
      return sqlite3_column_int64(st, i);
    };
    auto col_real = [st](int i, bool *present) -> double {
      if (sqlite3_column_type(st, i) == SQLITE_NULL) {
        *present = false;
        return 0.0;
      }
      *present = true;
      return sqlite3_column_double(st, i);
    };
    while (sqlite3_step(st) == SQLITE_ROW) {
      bool present = false;
      const std::string created_raw = col_text(24, &present);
      if (has_from || has_to) {
        int64_t when = 0;
        bool has_time = false;
        if (!present || !export_parse_datetime(created_raw, &has_time, &when)) continue;
        if (has_from && when < from_sec) continue;
        if (has_to && when > to_sec) continue;
      }
      std::string line;
      for (size_t fi = 0; fi < fields.size(); fi++) {
        if (fi > 0) line += ",";
        const std::string fname = fields[fi]->name;
        bool is_string = true;
        std::string value;
        auto assign_text = [&](int i) {
          bool p = false;
          value = col_text(i, &p);
          if (!p) value.clear();
        };
        auto assign_int = [&](int i) {
          bool p = false;
          const int64_t v = col_int(i, &p);
          value = p ? std::to_string(v) : "";
          is_string = false;
        };
        auto assign_real = [&](int i) {
          bool p = false;
          const double v = col_real(i, &p);
          value = p ? export_num_real(v) : "";
          is_string = false;
        };
        auto assign_ts = [&](int i) {
          bool p = false;
          const std::string raw = col_text(i, &p);
          value = p ? export_iso_text(raw) : "";
        };
        if (fname == "id") assign_int(0);
        else if (fname == "print_name") assign_text(1);
        else if (fname == "filename") assign_text(2);
        else if (fname == "status") assign_text(3);
        else if (fname == "quantity") assign_int(4);
        else if (fname == "printer_id") assign_int(5);
        else if (fname == "printer_name") assign_text(6);
        else if (fname == "filament_type") assign_text(7);
        else if (fname == "filament_color") assign_text(8);
        else if (fname == "filament_used_grams") assign_real(9);
        else if (fname == "print_time_seconds") assign_int(10);
        else if (fname == "layer_height") assign_real(11);
        else if (fname == "nozzle_diameter") assign_real(12);
        else if (fname == "bed_temperature") assign_int(13);
        else if (fname == "nozzle_temperature") assign_int(14);
        else if (fname == "total_layers") assign_int(15);
        else if (fname == "cost") assign_real(16);
        else if (fname == "designer") assign_text(17);
        else if (fname == "tags") assign_text(18);
        else if (fname == "notes") assign_text(19);
        else if (fname == "failure_reason") assign_text(20);
        else if (fname == "user_verdict") assign_text(21);
        else if (fname == "started_at") assign_ts(22);
        else if (fname == "completed_at") assign_ts(23);
        else if (fname == "created_at") assign_ts(24);
        else if (fname == "created_by_username") assign_text(25);
        else if (fname == "duration_seconds") {
          bool ps = false, pc = false;
          const std::string s_raw = col_text(22, &ps);
          const std::string c_raw = col_text(23, &pc);
          int64_t s_sec = 0, c_sec = 0;
          bool st = false, ct = false;
          if (ps && pc && export_parse_datetime(s_raw, &st, &s_sec) && export_parse_datetime(c_raw, &ct, &c_sec) &&
              c_sec > s_sec) {
            value = std::to_string(c_sec - s_sec);
          } else {
            value.clear();
          }
          is_string = false;
        } else {
          value.clear();  // run_id, plate_id, project_name, energy_*, queue_item_id
          is_string = fname == "project_name";
        }
        if (is_string) value = export_spreadsheet_text(value);
        line += export_csv_cell(value);
      }
      out += line;
      out += "\r\n";
    }
    sqlite3_finalize(st);
  }
  if (csv_out != nullptr) *csv_out = out;
  if (filename_out != nullptr) *filename_out = "archives_export_" + export_timestamp_utc() + ".csv";
  if (status != nullptr) *status = 200;
  return nullptr;
}

namespace {

struct CompareArchive {
  int64_t id = 0;
  std::string print_name, filename, status, filament_type, created_at;
  bool has_printer = false;
  int64_t printer_id = 0;
  bool has_created_by = false;
  int64_t created_by_id = 0;
  bool deleted = false;
  bool has_layer = false, has_nozzle = false, has_bed = false, has_nozzle_t = false, has_grams = false,
       has_time = false, has_layers = false;
  double layer_height = 0.0, nozzle_diameter = 0.0, filament_used_grams = 0.0;
  int64_t bed_temperature = 0, nozzle_temperature = 0, print_time_seconds = 0, total_layers = 0;
};

std::string compare_py_number(double v) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%.15g", v);
  std::string s = buf;
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
    s += ".0";
  }
  return s;
}

double compare_py_round2(double v) { return std::nearbyint(v * 100.0) / 100.0; }

cJSON *compare_field_json(const char *field, const char *label, const char *unit,
                          const std::vector<CompareArchive> &archives, bool *has_diff_out) {
  const bool is_time = std::strcmp(field, "print_time_seconds") == 0;
  const bool is_status = std::strcmp(field, "status") == 0;
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "field", field);
  cJSON_AddStringToObject(obj, "label", label);
  if (unit != nullptr) cJSON_AddStringToObject(obj, "unit", unit);
  else cJSON_AddNullToObject(obj, "unit");
  cJSON *values = cJSON_CreateArray();
  cJSON *raw_values = cJSON_CreateArray();
  std::vector<std::string> distinct;
  for (const auto &a : archives) {
    bool present = false;
    double num = 0.0;
    bool is_int = false;
    int64_t ival = 0;
    std::string text;
    if (is_status) {
      present = true;
      text = a.status;
    } else if (std::strcmp(field, "layer_height") == 0) {
      present = a.has_layer;
      num = a.layer_height;
      is_int = false;
    } else if (std::strcmp(field, "nozzle_diameter") == 0) {
      present = a.has_nozzle;
      num = a.nozzle_diameter;
      is_int = false;
    } else if (std::strcmp(field, "bed_temperature") == 0) {
      present = a.has_bed;
      ival = a.bed_temperature;
      is_int = true;
    } else if (std::strcmp(field, "nozzle_temperature") == 0) {
      present = a.has_nozzle_t;
      ival = a.nozzle_temperature;
      is_int = true;
    } else if (std::strcmp(field, "filament_type") == 0) {
      present = true;
      text = a.filament_type;
    } else if (std::strcmp(field, "filament_used_grams") == 0) {
      present = a.has_grams;
      num = a.filament_used_grams;
      is_int = false;
    } else if (is_time) {
      present = a.has_time;
      ival = a.print_time_seconds;
      is_int = true;
    } else if (std::strcmp(field, "total_layers") == 0) {
      present = a.has_layers;
      ival = a.total_layers;
      is_int = true;
    }
    if (!present) {
      cJSON_AddItemToArray(values, cJSON_CreateNull());
      cJSON_AddItemToArray(raw_values, cJSON_CreateNull());
      continue;
    }
    std::string raw;
    if (is_status || std::strcmp(field, "filament_type") == 0) {
      raw = text;
      cJSON_AddItemToArray(raw_values, cJSON_CreateString(text.c_str()));
      if (!text.empty()) distinct.push_back(text);
    } else if (is_int) {
      raw = std::to_string(ival);
      cJSON_AddItemToArray(raw_values, cJSON_CreateNumber(static_cast<double>(ival)));
      distinct.push_back(raw);
    } else {
      raw = compare_py_number(num);
      cJSON_AddItemToArray(raw_values, cJSON_CreateNumber(num));
      distinct.push_back(raw);
    }
    if (is_time) {
      const int64_t hours = ival / 3600;
      const int64_t minutes = (ival % 3600) / 60;
      std::string formatted = std::to_string(hours) + "h " + std::to_string(minutes) + "m";
      if (hours == 0) formatted = std::to_string(minutes) + "m";
      cJSON_AddItemToArray(values, cJSON_CreateString(formatted.c_str()));
    } else if (is_int) {
      cJSON_AddItemToArray(values, cJSON_CreateNumber(static_cast<double>(ival)));
    } else if (!is_status && std::strcmp(field, "filament_type") != 0) {
      cJSON_AddItemToArray(values, cJSON_CreateNumber(compare_py_round2(num)));
    } else {
      cJSON_AddItemToArray(values, cJSON_CreateString(text.c_str()));
    }
  }
  bool has_diff = false;
  for (size_t i = 0; i < distinct.size() && !has_diff; i++) {
    for (size_t j = i + 1; j < distinct.size(); j++) {
      if (distinct[i] != distinct[j]) {
        has_diff = true;
        break;
      }
    }
  }
  if (has_diff_out != nullptr) *has_diff_out = has_diff;
  cJSON_AddItemToObject(obj, "values", values);
  cJSON_AddItemToObject(obj, "raw_values", raw_values);
  cJSON_AddBoolToObject(obj, "has_difference", has_diff);
  return obj;
}

bool compare_is_numeric_field(const std::string &f) {
  return f == "layer_height" || f == "nozzle_diameter" || f == "bed_temperature" || f == "nozzle_temperature" ||
         f == "filament_used_grams" || f == "print_time_seconds" || f == "total_layers";
}

}  // namespace

cJSON *bam_archives_compare_json(const int64_t *ids, size_t count, int64_t owner_user_id,
                                 const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (ids == nullptr || count == 0) return status_error(400, "At least 2 archives required for comparison", status);
  std::vector<CompareArchive> rows;
  PrinterScopeFilter scope;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    scope.load_locked(caller);
    std::string sql =
        "SELECT id, print_name, filename, status, printer_id, filament_type, created_by_id, deleted_at, "
        "layer_height, nozzle_diameter, bed_temperature, nozzle_temperature, filament_used_grams, "
        "print_time_seconds, total_layers, created_at FROM print_archives WHERE id IN (";
    for (size_t i = 0; i < count; i++) {
      if (i > 0) sql += ",";
      sql += "?";
    }
    sql += ");";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to compare archives", status);
    }
    for (size_t i = 0; i < count; i++) sqlite3_bind_int64(st, static_cast<int>(i) + 1, ids[i]);
    while (sqlite3_step(st) == SQLITE_ROW) {
      CompareArchive a;
      a.id = sqlite3_column_int64(st, 0);
      auto txt = [st](int col) -> std::string {
        const unsigned char *t = sqlite3_column_text(st, col);
        return t != nullptr ? std::string(reinterpret_cast<const char *>(t),
                                          static_cast<size_t>(sqlite3_column_bytes(st, col)))
                            : std::string();
      };
      a.print_name = txt(1);
      a.filename = txt(2);
      a.status = txt(3);
      if (sqlite3_column_type(st, 4) != SQLITE_NULL) {
        a.has_printer = true;
        a.printer_id = sqlite3_column_int64(st, 4);
      }
      a.filament_type = txt(5);
      if (sqlite3_column_type(st, 6) != SQLITE_NULL) {
        a.has_created_by = true;
        a.created_by_id = sqlite3_column_int64(st, 6);
      }
      a.deleted = sqlite3_column_type(st, 7) != SQLITE_NULL;
      if (sqlite3_column_type(st, 8) != SQLITE_NULL) {
        a.has_layer = true;
        a.layer_height = sqlite3_column_double(st, 8);
      }
      if (sqlite3_column_type(st, 9) != SQLITE_NULL) {
        a.has_nozzle = true;
        a.nozzle_diameter = sqlite3_column_double(st, 9);
      }
      if (sqlite3_column_type(st, 10) != SQLITE_NULL) {
        a.has_bed = true;
        a.bed_temperature = sqlite3_column_int64(st, 10);
      }
      if (sqlite3_column_type(st, 11) != SQLITE_NULL) {
        a.has_nozzle_t = true;
        a.nozzle_temperature = sqlite3_column_int64(st, 11);
      }
      if (sqlite3_column_type(st, 12) != SQLITE_NULL) {
        a.has_grams = true;
        a.filament_used_grams = sqlite3_column_double(st, 12);
      }
      if (sqlite3_column_type(st, 13) != SQLITE_NULL) {
        a.has_time = true;
        a.print_time_seconds = sqlite3_column_int64(st, 13);
      }
      if (sqlite3_column_type(st, 14) != SQLITE_NULL) {
        a.has_layers = true;
        a.total_layers = sqlite3_column_int64(st, 14);
      }
      a.created_at = txt(15);
      rows.push_back(std::move(a));
    }
    sqlite3_finalize(st);
  }
  if (owner_user_id != 0) {
    for (const auto &a : rows) {
      if (a.deleted || !a.has_created_by || a.created_by_id != owner_user_id) {
        return status_error(404, "Archive not found", status);
      }
    }
    for (size_t i = 0; i < count; i++) {
      bool found = false;
      for (const auto &a : rows) {
        if (a.id == ids[i]) found = true;
      }
      if (!found) return status_error(404, "Archive not found", status);
    }
  }
  if (!scope.unrestricted) {
    for (size_t i = 0; i < count; i++) {
      const CompareArchive *found = nullptr;
      for (const auto &a : rows) {
        if (a.id == ids[i]) {
          found = &a;
          break;
        }
      }
      if (found == nullptr || !scope.allows_nullable(found->has_printer, found->printer_id)) {
        return status_error(404, "Archive not found", status);
      }
    }
  }
  // Match Python len(archives) != len(archive_ids) (duplicates count).
  bool missing_some = rows.size() != count;
  std::vector<int64_t> missing;
  for (size_t i = 0; i < count; i++) {
    bool found = false;
    for (const auto &a : rows) {
      if (a.id == ids[i]) found = true;
    }
    if (!found && std::find(missing.begin(), missing.end(), ids[i]) == missing.end()) missing.push_back(ids[i]);
  }
  if (missing_some) {
    std::string detail = "Archives not found: ";
    if (missing.empty()) {
      detail += "set()";
    } else {
      std::sort(missing.begin(), missing.end());
      detail += "{";
      for (size_t i = 0; i < missing.size(); i++) {
        if (i > 0) detail += ", ";
        detail += std::to_string(missing[i]);
      }
      detail += "}";
    }
    return status_error(400, detail.c_str(), status);
  }
  std::vector<CompareArchive> ordered;
  for (size_t i = 0; i < count; i++) {
    for (const auto &a : rows) {
      if (a.id == ids[i]) {
        ordered.push_back(a);
        break;
      }
    }
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  cJSON *archives = cJSON_CreateArray();
  for (const auto &a : ordered) {
    cJSON *ai = cJSON_CreateObject();
    cJSON_AddNumberToObject(ai, "id", static_cast<double>(a.id));
    const std::string name = !a.print_name.empty() ? a.print_name : a.filename;
    cJSON_AddStringToObject(ai, "print_name", name.c_str());
    cJSON_AddStringToObject(ai, "status", a.status.c_str());
    std::string created = a.created_at;
    const size_t sp = created.find(' ');
    if (sp != std::string::npos) created[sp] = 'T';
    if (a.created_at.empty()) cJSON_AddNullToObject(ai, "created_at");
    else cJSON_AddStringToObject(ai, "created_at", created.c_str());
    if (a.has_printer) cJSON_AddNumberToObject(ai, "printer_id", static_cast<double>(a.printer_id));
    else cJSON_AddNullToObject(ai, "printer_id");
    cJSON_AddNullToObject(ai, "project_name");
    cJSON_AddItemToArray(archives, ai);
  }
  cJSON_AddItemToObject(root, "archives", archives);
  struct FieldDef {
    const char *name;
    const char *label;
    const char *unit;
  };
  static const FieldDef kFields[] = {
      {"layer_height", "Layer Height", "mm"},
      {"nozzle_diameter", "Nozzle Diameter", "mm"},
      {"bed_temperature", "Bed Temperature", "\xC2\xB0" "C"},
      {"nozzle_temperature", "Nozzle Temperature", "\xC2\xB0" "C"},
      {"filament_type", "Filament Type", nullptr},
      {"filament_used_grams", "Filament Used", "g"},
      {"print_time_seconds", "Print Time", "s"},
      {"total_layers", "Total Layers", nullptr},
      {"status", "Status", nullptr},
  };
  cJSON *comparison = cJSON_CreateArray();
  cJSON *differences = cJSON_CreateArray();
  for (const auto &f : kFields) {
    bool has_diff = false;
    cJSON *fo = compare_field_json(f.name, f.label, f.unit, ordered, &has_diff);
    cJSON_AddItemToArray(comparison, fo);
    if (has_diff) {
      cJSON *copy = cJSON_Duplicate(fo, 1);
      if (copy != nullptr) cJSON_AddItemToArray(differences, copy);
    }
  }
  cJSON_AddItemToObject(root, "comparison", comparison);
  cJSON_AddItemToObject(root, "differences", differences);
  // Success/failure correlation.
  std::vector<const CompareArchive *> successful, failed;
  for (const auto &a : ordered) {
    if (a.status == "completed") successful.push_back(&a);
    else if (a.status == "failed") failed.push_back(&a);
  }
  cJSON *corr = cJSON_CreateObject();
  if (successful.empty() || failed.empty()) {
    cJSON_AddBoolToObject(corr, "has_both_outcomes", false);
    cJSON_AddStringToObject(corr, "message", "Need both successful and failed prints to analyze correlation");
  } else {
    cJSON_AddBoolToObject(corr, "has_both_outcomes", true);
    cJSON_AddNumberToObject(corr, "successful_count", static_cast<double>(successful.size()));
    cJSON_AddNumberToObject(corr, "failed_count", static_cast<double>(failed.size()));
    cJSON *insights = cJSON_CreateArray();
    for (const auto &f : kFields) {
      const std::string field = f.name;
      if (field == "status") continue;
      if (compare_is_numeric_field(field)) {
        std::vector<double> sv, fv;
        for (const auto *a : successful) {
          if (field == "layer_height" && a->has_layer) sv.push_back(a->layer_height);
          else if (field == "nozzle_diameter" && a->has_nozzle) sv.push_back(a->nozzle_diameter);
          else if (field == "bed_temperature" && a->has_bed) sv.push_back(static_cast<double>(a->bed_temperature));
          else if (field == "nozzle_temperature" && a->has_nozzle_t) sv.push_back(static_cast<double>(a->nozzle_temperature));
          else if (field == "filament_used_grams" && a->has_grams) sv.push_back(a->filament_used_grams);
          else if (field == "print_time_seconds" && a->has_time) sv.push_back(static_cast<double>(a->print_time_seconds));
          else if (field == "total_layers" && a->has_layers) sv.push_back(static_cast<double>(a->total_layers));
        }
        for (const auto *a : failed) {
          if (field == "layer_height" && a->has_layer) fv.push_back(a->layer_height);
          else if (field == "nozzle_diameter" && a->has_nozzle) fv.push_back(a->nozzle_diameter);
          else if (field == "bed_temperature" && a->has_bed) fv.push_back(static_cast<double>(a->bed_temperature));
          else if (field == "nozzle_temperature" && a->has_nozzle_t) fv.push_back(static_cast<double>(a->nozzle_temperature));
          else if (field == "filament_used_grams" && a->has_grams) fv.push_back(a->filament_used_grams);
          else if (field == "print_time_seconds" && a->has_time) fv.push_back(static_cast<double>(a->print_time_seconds));
          else if (field == "total_layers" && a->has_layers) fv.push_back(static_cast<double>(a->total_layers));
        }
        if (sv.empty() || fv.empty()) continue;
        double sa = 0.0, fa = 0.0;
        for (double v : sv) sa += v;
        for (double v : fv) fa += v;
        sa /= static_cast<double>(sv.size());
        fa /= static_cast<double>(fv.size());
        const double threshold = 0.1 * std::max({std::fabs(sa), std::fabs(fa), 0.01});
        if (std::fabs(sa - fa) > threshold) {
          cJSON *ins = cJSON_CreateObject();
          cJSON_AddStringToObject(ins, "field", f.name);
          cJSON_AddStringToObject(ins, "label", f.label);
          cJSON_AddNumberToObject(ins, "success_avg", compare_py_round2(sa));
          cJSON_AddNumberToObject(ins, "failed_avg", compare_py_round2(fa));
          const std::string direction = sa > fa ? "higher" : "lower";
          const std::string text = "Successful prints had " + direction + " " + f.label;
          cJSON_AddStringToObject(ins, "insight", text.c_str());
          cJSON_AddItemToArray(insights, ins);
        }
      } else {
        std::vector<std::string> sv, fv;
        for (const auto *a : successful) {
          if (field == "filament_type") sv.push_back(a->filament_type);
        }
        for (const auto *a : failed) {
          if (field == "filament_type") fv.push_back(a->filament_type);
        }
        if (sv.empty() || fv.empty()) continue;
        std::vector<std::string> su(sv), fu(fv);
        std::sort(su.begin(), su.end());
        su.erase(std::unique(su.begin(), su.end()), su.end());
        std::sort(fu.begin(), fu.end());
        fu.erase(std::unique(fu.begin(), fu.end()), fu.end());
        if (su != fu) {
          cJSON *ins = cJSON_CreateObject();
          cJSON_AddStringToObject(ins, "field", f.name);
          cJSON_AddStringToObject(ins, "label", f.label);
          cJSON *sarr = cJSON_CreateArray();
          cJSON *farr = cJSON_CreateArray();
          for (const auto &v : su) cJSON_AddItemToArray(sarr, cJSON_CreateString(v.c_str()));
          for (const auto &v : fu) cJSON_AddItemToArray(farr, cJSON_CreateString(v.c_str()));
          cJSON_AddItemToObject(ins, "success_values", sarr);
          cJSON_AddItemToObject(ins, "failed_values", farr);
          const std::string text = "Different " + std::string(f.label) + " used in successful vs failed prints";
          cJSON_AddStringToObject(ins, "insight", text.c_str());
          cJSON_AddItemToArray(insights, ins);
        }
      }
    }
    cJSON_AddItemToObject(corr, "insights", insights);
  }
  cJSON_AddItemToObject(root, "success_correlation", corr);
  if (status != nullptr) *status = 200;
  return root;
}

namespace {

std::string run_iso_text(const std::string &raw) {
  std::string s = raw;
  const size_t sp = s.find(' ');
  if (sp != std::string::npos) s[sp] = 'T';
  return s;
}

cJSON *runs_json_from_rows(int64_t archive_id, sqlite3 *db, const ArchiveRow &archive,
                           const PrinterScopeFilter &scope, int *status) {
  std::set<std::string> archive_photos;
  {
    cJSON *arr = archive.has_photos && !archive.photos.empty()
                     ? cJSON_ParseWithLength(archive.photos.data(), archive.photos.size())
                     : nullptr;
    if (arr != nullptr && cJSON_IsArray(arr)) {
      const cJSON *it = nullptr;
      cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring != nullptr) archive_photos.insert(it->valuestring);
      }
    }
    if (arr != nullptr) cJSON_Delete(arr);
  }
  std::string sql =
      "SELECT id, archive_id, queue_item_id, print_name, plate_id, printer_name, printer_id, status, started_at, "
      "completed_at, duration_seconds, filament_type, filament_color, filament_used_grams, cost, energy_kwh, "
      "energy_cost, wear_cost, failure_reason, user_verdict, user_verdict_source, confirm_requested, "
      "duration_unmeasured, quantity, notes, photos, timelapse_path, thumbnail_path, created_by_id, "
      "created_by_username, created_at FROM print_log_entries WHERE archive_id = ?1 AND status != 'running'";
  const std::string run_scope = scope.where_clause("printer_id", false);
  if (!run_scope.empty()) sql += " AND " + run_scope;
  sql += " ORDER BY started_at DESC, id DESC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to load archive runs", status);
  }
  sqlite3_bind_int64(st, 1, archive_id);
  cJSON *items = cJSON_CreateArray();
  auto col_text = [st](int i, bool *present) -> std::string {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) {
      *present = false;
      return "";
    }
    *present = true;
    const unsigned char *t = sqlite3_column_text(st, i);
    return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                        : std::string();
  };
  auto add_nullable_text = [&col_text](cJSON *o, const char *key, int i) {
    bool p = false;
    const std::string v = col_text(i, &p);
    if (p) cJSON_AddStringToObject(o, key, v.c_str());
    else cJSON_AddNullToObject(o, key);
  };
  auto add_nullable_iso = [&col_text](cJSON *o, const char *key, int i) {
    bool p = false;
    const std::string v = col_text(i, &p);
    if (p) cJSON_AddStringToObject(o, key, run_iso_text(v).c_str());
    else cJSON_AddNullToObject(o, key);
  };
  auto add_nullable_int = [st](cJSON *o, const char *key, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) cJSON_AddNullToObject(o, key);
    else cJSON_AddNumberToObject(o, key, static_cast<double>(sqlite3_column_int64(st, i)));
  };
  auto add_nullable_num = [st](cJSON *o, const char *key, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) cJSON_AddNullToObject(o, key);
    else cJSON_AddNumberToObject(o, key, sqlite3_column_double(st, i));
  };
  auto add_nullable_bool = [st](cJSON *o, const char *key, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) cJSON_AddNullToObject(o, key);
    else cJSON_AddBoolToObject(o, key, sqlite3_column_int64(st, i) != 0);
  };
  int count = 0;
  while (sqlite3_step(st) == SQLITE_ROW) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
    add_nullable_int(o, "archive_id", 1);
    add_nullable_int(o, "queue_item_id", 2);
    add_nullable_text(o, "print_name", 3);
    add_nullable_int(o, "plate_id", 4);
    add_nullable_text(o, "printer_name", 5);
    add_nullable_int(o, "printer_id", 6);
    add_nullable_text(o, "status", 7);
    add_nullable_iso(o, "started_at", 8);
    add_nullable_iso(o, "completed_at", 9);
    add_nullable_int(o, "duration_seconds", 10);
    add_nullable_text(o, "filament_type", 11);
    add_nullable_text(o, "filament_color", 12);
    add_nullable_num(o, "filament_used_grams", 13);
    add_nullable_num(o, "cost", 14);
    add_nullable_num(o, "energy_kwh", 15);
    add_nullable_num(o, "energy_cost", 16);
    add_nullable_num(o, "wear_cost", 17);
    add_nullable_text(o, "failure_reason", 18);
    add_nullable_text(o, "user_verdict", 19);
    add_nullable_text(o, "user_verdict_source", 20);
    add_nullable_bool(o, "confirm_requested", 21);
    add_nullable_bool(o, "duration_unmeasured", 22);
    add_nullable_int(o, "quantity", 23);
    add_nullable_text(o, "notes", 24);
    {
      bool p = false;
      const std::string raw = col_text(26 - 1, &p);
      if (!p) {
        cJSON_AddNullToObject(o, "photos");
      } else {
        cJSON *arr = cJSON_ParseWithLength(raw.data(), raw.size());
        if (arr != nullptr && cJSON_IsArray(arr)) {
          cJSON *filtered = cJSON_CreateArray();
          const cJSON *it = nullptr;
          cJSON_ArrayForEach(it, arr) {
            if (cJSON_IsString(it) && it->valuestring != nullptr &&
                archive_photos.count(it->valuestring) != 0) {
              cJSON_AddItemToArray(filtered, cJSON_CreateString(it->valuestring));
            }
          }
          cJSON_AddItemToObject(o, "photos", filtered);
        } else {
          cJSON_AddNullToObject(o, "photos");
        }
        if (arr != nullptr) cJSON_Delete(arr);
      }
    }
    add_nullable_text(o, "timelapse_path", 26);
    cJSON_AddNullToObject(o, "estimate_seconds");
    cJSON_AddNullToObject(o, "estimate_grams");
    add_nullable_text(o, "thumbnail_path", 27);
    add_nullable_int(o, "created_by_id", 28);
    add_nullable_text(o, "created_by_username", 29);
    add_nullable_iso(o, "created_at", 30);
    cJSON_AddItemToArray(items, o);
    count++;
  }
  sqlite3_finalize(st);
  if (count == 1) {
    cJSON *only = cJSON_GetArrayItem(items, 0);
    if (only != nullptr) {
      cJSON_DeleteItemFromObject(only, "estimate_seconds");
      cJSON_DeleteItemFromObject(only, "estimate_grams");
      if (archive.has_time) cJSON_AddNumberToObject(only, "estimate_seconds", static_cast<double>(archive.print_time_seconds));
      else cJSON_AddNullToObject(only, "estimate_seconds");
      if (archive.has_grams) cJSON_AddNumberToObject(only, "estimate_grams", archive.filament_used_grams);
      else cJSON_AddNullToObject(only, "estimate_grams");
    }
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    cJSON_Delete(items);
    return nullptr;
  }
  cJSON_AddItemToObject(root, "items", items);
  cJSON_AddNumberToObject(root, "total", count);
  cJSON_AddItemToObject(root, "deleted_archive_ids", cJSON_CreateArray());
  if (status != nullptr) *status = 200;
  return root;
}

}  // namespace

cJSON *bam_archives_runs_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  ArchiveRow archive;
  if (!load_archive_by_id_locked(archive_id, archive)) return status_error(404, "Archive not found", status);
  return runs_json_from_rows(archive_id, db, archive, scope, status);
}

namespace {

const char *kPrintLogCols =
    "id, archive_id, queue_item_id, print_name, plate_id, printer_name, printer_id, status, started_at, "
    "completed_at, duration_seconds, filament_type, filament_color, filament_used_grams, cost, energy_kwh, "
    "energy_cost, wear_cost, failure_reason, user_verdict, user_verdict_source, confirm_requested, "
    "duration_unmeasured, quantity, notes, photos, timelapse_path, thumbnail_path, created_by_id, "
    "created_by_username, created_at";

std::string py_repr_str(const std::string &s) {
  bool has_single = s.find('\'') != std::string::npos;
  bool has_double = s.find('"') != std::string::npos;
  const char quote = (has_single && !has_double) ? '"' : '\'';
  std::string out(1, quote);
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == quote) {
      out += '\\';
      out += c;
    } else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out += c;
  }
  out += quote;
  return out;
}

bool print_log_is_failure_reason(const std::string &v) {
  static const char *const kReasons[] = {
      "", "adhesionFailure", "spaghettiDetached", "layerShift", "cloggedNozzle", "filamentRunout",
      "warping", "stringing", "underExtrusion", "powerFailure", "userCancelled", "noStatusUpdate",
      "killSwitch", "other"};
  for (const char *r : kReasons) {
    if (v == r) return true;
  }
  return false;
}

bool print_log_is_status(const std::string &v) {
  return v == "completed" || v == "failed" || v == "stopped" || v == "cancelled" || v == "skipped";
}

bool print_log_iso_to_sql_dt(const std::string &raw, std::string *out) {
  int64_t sec = 0;
  bool has_time = false;
  if (!export_parse_datetime(raw, &has_time, &sec)) return false;
  time_t t = static_cast<time_t>(sec);
  struct tm tmv = {};
  gmtime_r(&t, &tmv);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  *out = buf;
  return true;
}

cJSON *print_log_entry_json_from_stmt(sqlite3_stmt *st) {
  cJSON *o = cJSON_CreateObject();
  auto txt = [st](int i, bool *p) -> std::string {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) {
      *p = false;
      return "";
    }
    *p = true;
    const unsigned char *t = sqlite3_column_text(st, i);
    return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                        : std::string();
  };
  auto add_text = [&txt](cJSON *obj, const char *key, int i) {
    bool p = false;
    const std::string v = txt(i, &p);
    if (p) cJSON_AddStringToObject(obj, key, v.c_str());
    else cJSON_AddNullToObject(obj, key);
  };
  auto add_iso = [&txt](cJSON *obj, const char *key, int i) {
    bool p = false;
    const std::string v = txt(i, &p);
    if (p) cJSON_AddStringToObject(obj, key, run_iso_text(v).c_str());
    else cJSON_AddNullToObject(obj, key);
  };
  auto add_int = [st](cJSON *obj, const char *key, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) cJSON_AddNullToObject(obj, key);
    else cJSON_AddNumberToObject(obj, key, static_cast<double>(sqlite3_column_int64(st, i)));
  };
  auto add_num = [st](cJSON *obj, const char *key, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) cJSON_AddNullToObject(obj, key);
    else cJSON_AddNumberToObject(obj, key, sqlite3_column_double(st, i));
  };
  auto add_bool = [st](cJSON *obj, const char *key, int i) {
    if (sqlite3_column_type(st, i) == SQLITE_NULL) cJSON_AddNullToObject(obj, key);
    else cJSON_AddBoolToObject(obj, key, sqlite3_column_int64(st, i) != 0);
  };
  cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
  add_int(o, "archive_id", 1);
  add_int(o, "queue_item_id", 2);
  add_text(o, "print_name", 3);
  add_int(o, "plate_id", 4);
  add_text(o, "printer_name", 5);
  add_int(o, "printer_id", 6);
  add_text(o, "status", 7);
  add_iso(o, "started_at", 8);
  add_iso(o, "completed_at", 9);
  add_int(o, "duration_seconds", 10);
  add_text(o, "filament_type", 11);
  add_text(o, "filament_color", 12);
  add_num(o, "filament_used_grams", 13);
  add_num(o, "cost", 14);
  add_num(o, "energy_kwh", 15);
  add_num(o, "energy_cost", 16);
  add_num(o, "wear_cost", 17);
  add_text(o, "failure_reason", 18);
  add_text(o, "user_verdict", 19);
  add_text(o, "user_verdict_source", 20);
  add_bool(o, "confirm_requested", 21);
  add_bool(o, "duration_unmeasured", 22);
  add_int(o, "quantity", 23);
  add_text(o, "notes", 24);
  {
    bool p = false;
    const std::string raw = txt(25, &p);
    cJSON *arr = p ? cJSON_ParseWithLength(raw.data(), raw.size()) : nullptr;
    if (arr != nullptr && cJSON_IsArray(arr)) {
      cJSON *out = cJSON_CreateArray();
      const cJSON *it = nullptr;
      cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring != nullptr) {
          cJSON_AddItemToArray(out, cJSON_CreateString(it->valuestring));
        }
      }
      cJSON_AddItemToObject(o, "photos", out);
    } else {
      cJSON_AddNullToObject(o, "photos");
    }
    if (arr != nullptr) cJSON_Delete(arr);
  }
  add_text(o, "timelapse_path", 26);
  add_text(o, "thumbnail_path", 27);
  add_int(o, "created_by_id", 28);
  add_text(o, "created_by_username", 29);
  add_iso(o, "created_at", 30);
  return o;
}

void print_log_mirror_latest(sqlite3 *db, int64_t archive_id) {
  bool has_verdict = false, has_source = false;
  int64_t archive_printer = 0;
  std::string archive_verdict, archive_source;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT printer_id, user_verdict, user_verdict_source FROM print_archives WHERE id = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, archive_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return;
    }
    archive_printer = sqlite3_column_int64(st, 0);
    has_verdict = sqlite3_column_type(st, 1) != SQLITE_NULL;
    if (has_verdict) {
      const unsigned char *t = sqlite3_column_text(st, 1);
      archive_verdict.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
    }
    has_source = sqlite3_column_type(st, 2) != SQLITE_NULL;
    if (has_source) {
      const unsigned char *t = sqlite3_column_text(st, 2);
      archive_source.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 2)));
    }
    sqlite3_finalize(st);
  }
  bool running = false;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM print_log_entries WHERE archive_id = ?1 AND status = 'running' LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, archive_id);
      running = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
  }
  if (running) return;
  std::string status, started, completed, failure, verdict, source;
  bool has_started = false, has_completed = false, has_failure = false, has_latest_printer = false;
  bool has_latest_verdict = false, has_latest_source = false, has_confirm = false;
  int64_t latest_printer = 0;
  {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT status, started_at, completed_at, failure_reason, printer_id, user_verdict, "
        "user_verdict_source, confirm_requested FROM print_log_entries WHERE archive_id = ?1 "
        "AND status != 'running' ORDER BY started_at DESC, id DESC LIMIT 1;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(st, 1, archive_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return;
    }
    auto text = [st](int i, bool *p) -> std::string {
      if (sqlite3_column_type(st, i) == SQLITE_NULL) {
        *p = false;
        return "";
      }
      *p = true;
      const unsigned char *t = sqlite3_column_text(st, i);
      return std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)));
    };
    status = text(0, &running);
    started = text(1, &has_started);
    completed = text(2, &has_completed);
    failure = text(3, &has_failure);
    has_latest_printer = sqlite3_column_type(st, 4) != SQLITE_NULL;
    latest_printer = sqlite3_column_int64(st, 4);
    verdict = text(5, &has_latest_verdict);
    source = text(6, &has_latest_source);
    has_confirm = sqlite3_column_type(st, 7) != SQLITE_NULL;
    sqlite3_finalize(st);
  }
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_archives SET status = ?1, started_at = ?2, completed_at = ?3, "
                               "failure_reason = ?4 WHERE id = ?5;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, status.c_str(), -1, SQLITE_TRANSIENT);
      if (has_started) sqlite3_bind_text(st, 2, started.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 2);
      if (has_completed) sqlite3_bind_text(st, 3, completed.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 3);
      if (has_failure) sqlite3_bind_text(st, 4, failure.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 4);
      sqlite3_bind_int64(st, 5, archive_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  if (has_latest_printer && latest_printer != archive_printer) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM printers WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, latest_printer);
      if (sqlite3_step(st) == SQLITE_ROW) {
        sqlite3_stmt *up = nullptr;
        if (sqlite3_prepare_v2(db, "UPDATE print_archives SET printer_id = ?1 WHERE id = ?2;", -1, &up, nullptr) ==
            SQLITE_OK) {
          sqlite3_bind_int64(up, 1, latest_printer);
          sqlite3_bind_int64(up, 2, archive_id);
          sqlite3_step(up);
          sqlite3_finalize(up);
        }
      }
      sqlite3_finalize(st);
    }
  }
  const bool owns_verdict = has_latest_verdict || has_confirm;
  const bool verdict_differs = has_latest_verdict ? (!has_verdict || archive_verdict != verdict) : has_verdict;
  if (owns_verdict && (verdict_differs || has_latest_source)) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_archives SET user_verdict = ?1, user_verdict_source = ?2 WHERE id = ?3;",
                           -1, &st, nullptr) == SQLITE_OK) {
      if (has_latest_verdict) sqlite3_bind_text(st, 1, verdict.c_str(), -1, SQLITE_TRANSIENT);
      else sqlite3_bind_null(st, 1);
      if (has_latest_source) sqlite3_bind_text(st, 2, source.c_str(), -1, SQLITE_TRANSIENT);
      else sqlite3_bind_null(st, 2);
      sqlite3_bind_int64(st, 3, archive_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
}

}  // namespace

namespace {

std::string timelapse_ext_lower(const std::string &filename);
std::string timelapse_content_type(const std::string &stored_path);

const char *kPrintLogColsE =
    "e.id, e.archive_id, e.queue_item_id, e.print_name, e.plate_id, e.printer_name, e.printer_id, e.status, "
    "e.started_at, e.completed_at, e.duration_seconds, e.filament_type, e.filament_color, e.filament_used_grams, "
    "e.cost, e.energy_kwh, e.energy_cost, e.wear_cost, e.failure_reason, e.user_verdict, e.user_verdict_source, "
    "e.confirm_requested, e.duration_unmeasured, e.quantity, e.notes, e.photos, e.timelapse_path, "
    "e.thumbnail_path, e.created_by_id, e.created_by_username, e.created_at";

bool timelapse_rel_safe(const std::string &rel) {
  if (rel.empty() || rel[0] == '/' || rel.find('\\') != std::string::npos) return false;
  size_t pos = 0;
  while (pos <= rel.size()) {
    const size_t slash = rel.find('/', pos);
    const std::string part = rel.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
    if (part == "..") return false;
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return true;
}

bool prints_day_bounds(const char *date_raw, bool is_end, std::string *out) {
  if (date_raw == nullptr || date_raw[0] == '\0') return false;
  const std::string raw = date_raw;
  if (raw.size() != 10) return false;
  int64_t sec = 0;
  bool has_time = false;
  if (!export_parse_datetime(raw, &has_time, &sec) || has_time) return false;
  if (is_end) sec += 86399;
  time_t t = static_cast<time_t>(sec);
  struct tm tmv = {};
  gmtime_r(&t, &tmv);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  *out = buf;
  return true;
}

}  // namespace

bool bam_archives_run_timelapse(int64_t archive_id, int64_t run_id, std::string *bytes, std::string *content_type,
                                std::string *download_filename, int64_t *mtime_out, const bam_auth_caller_t *caller,
                                int *status) {
  if (status != nullptr) *status = 404;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  std::string archive_name;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) {
      if (status != nullptr) *status = 404;
      return false;
    }
    archive_name = a.print_name;
  }
  std::string rel;
  bool found_run = false;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT archive_id, timelapse_path, printer_id FROM print_log_entries WHERE id = ?1 "
                               "AND status != 'running';", -1, &st, nullptr) != SQLITE_OK) {
      return false;
    }
    sqlite3_bind_int64(st, 1, run_id);
    if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL &&
        sqlite3_column_int64(st, 0) == archive_id) {
      const bool run_has_printer = sqlite3_column_type(st, 2) != SQLITE_NULL;
      const int64_t run_printer = sqlite3_column_int64(st, 2);
      if (scope.allows_nullable(run_has_printer, run_printer)) {
        found_run = true;
        if (sqlite3_column_type(st, 1) != SQLITE_NULL) {
          const unsigned char *t = sqlite3_column_text(st, 1);
          rel.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
        }
      }
    }
    sqlite3_finalize(st);
  }
  if (!found_run) {
    if (status != nullptr) *status = 404;  // Run not found
    return false;
  }
  if (rel.empty()) {
    if (status != nullptr) *status = 411;  // Timelapse not found
    return false;
  }
  if (!timelapse_rel_safe(rel)) {
    if (status != nullptr) *status = 410;
    return false;
  }
  const std::string full = full_path(rel);
  struct stat st = {};
  if (stat(full.c_str(), &st) != 0 || !read_file(full, bytes)) {
    if (status != nullptr) *status = 410;
    return false;
  }
  const std::string ext_raw = timelapse_ext_lower(rel);
  if (content_type != nullptr) *content_type = timelapse_content_type(rel);
  const std::string ext = (ext_raw == ".mp4" || ext_raw == ".avi" || ext_raw == ".mkv") ? ext_raw : ".mp4";
  if (download_filename != nullptr) {
    *download_filename = (archive_name.empty() ? std::string("timelapse") : archive_name) + ext;
  }
  if (mtime_out != nullptr) *mtime_out = static_cast<int64_t>(st.st_mtime);
  if (status != nullptr) *status = 200;
  return true;
}

cJSON *bam_archives_prints_json(const char *date_from, const char *date_to, bool has_printer, int64_t printer_id,
                                int limit, int offset, int64_t owner_user_id, const bam_auth_caller_t *caller,
                                int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 1000 || offset < 0) return status_error(422, "Invalid request", status);
  PrinterScopeFilter scope;
  {
    DbLock lock;
    if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    scope.load_locked(caller);
  }
  if (has_printer && !scope.allows_id(printer_id)) {
    cJSON *empty = cJSON_CreateObject();
    if (empty == nullptr) return nullptr;
    cJSON_AddItemToObject(empty, "items", cJSON_CreateArray());
    cJSON_AddNumberToObject(empty, "total", 0);
    cJSON_AddItemToObject(empty, "deleted_archive_ids", cJSON_CreateArray());
    if (status != nullptr) *status = 200;
    return empty;
  }
  std::string from_sql, to_sql;
  if (!prints_day_bounds(date_from, false, &from_sql) || !prints_day_bounds(date_to, true, &to_sql)) {
    return status_error(422, "Invalid request", status);
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(root);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    std::string where =
        "e.status != 'running' AND a.deleted_at IS NULL AND "
        "COALESCE(e.completed_at, e.created_at) >= ? AND COALESCE(e.completed_at, e.created_at) <= ?";
    struct Bind {
      bool is_int;
      int64_t i;
      std::string s;
    };
    std::vector<Bind> binds = {{false, 0, from_sql}, {false, 0, to_sql}};
    if (owner_user_id != 0) {
      where += " AND a.created_by_id = ?";
      binds.push_back({true, owner_user_id, ""});
    }
    const std::string archive_clause = scope.archive_where_clause("a.", true);
    if (!archive_clause.empty()) where += " AND " + archive_clause;
    const std::string run_clause = scope.where_clause("e.printer_id", false);
    if (!run_clause.empty()) where += " AND " + run_clause;
    if (has_printer) {
      where += " AND e.printer_id = ?";
      binds.push_back({true, printer_id, ""});
    }
    auto bind_all = [&binds](sqlite3_stmt *st) {
      for (size_t i = 0; i < binds.size(); i++) {
        const int idx = static_cast<int>(i) + 1;
        if (binds[i].is_int) sqlite3_bind_int64(st, idx, binds[i].i);
        else sqlite3_bind_text(st, idx, binds[i].s.c_str(), static_cast<int>(binds[i].s.size()), SQLITE_TRANSIENT);
      }
    };
    int total = 0;
    {
      const std::string csql = "SELECT COUNT(*) FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
                               "WHERE " + where + ";";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, csql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st);
        if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
      }
    }
    cJSON *items = cJSON_CreateArray();
    const std::string sql = std::string("SELECT ") + kPrintLogColsE +
                            " FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id WHERE " + where +
                            " ORDER BY e.id ASC LIMIT ? OFFSET ?;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      bind_all(st);
      const int lip = static_cast<int>(binds.size()) + 1;
      sqlite3_bind_int(st, lip, limit);
      sqlite3_bind_int(st, lip + 1, offset);
      while (sqlite3_step(st) == SQLITE_ROW) {
        cJSON *item = print_log_entry_json_from_stmt(st);
        if (item != nullptr) cJSON_AddItemToArray(items, item);
      }
      sqlite3_finalize(st);
    }
    cJSON_AddItemToObject(root, "items", items);
    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddItemToObject(root, "deleted_archive_ids", cJSON_CreateArray());
  }
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_archives_slim_json(const char *date_from, const char *date_to, bool has_created_by,
                              int64_t created_by_id, int limit, int offset, const bam_auth_caller_t *caller,
                              int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit > 50000) return status_error(422, "Invalid request", status);
  std::string from_sql, to_sql;
  const bool has_from = date_from != nullptr && date_from[0] != '\0';
  const bool has_to = date_to != nullptr && date_to[0] != '\0';
  if (has_from) {
    if (std::string(date_from).size() != 10 || !prints_day_bounds(date_from, false, &from_sql)) {
      return status_error(422, "Invalid request", status);
    }
  }
  if (has_to) {
    if (std::string(date_to).size() != 10 || !prints_day_bounds(date_to, true, &to_sql)) {
      return status_error(422, "Invalid request", status);
    }
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    std::string where = "e.status != 'running'";
    struct Bind {
      bool is_int;
      int64_t i;
      std::string s;
    };
    std::vector<Bind> binds;
    if (has_from) {
      where += " AND e.created_at >= ?";
      binds.push_back({false, 0, from_sql});
    }
    if (has_to) {
      where += " AND e.created_at <= ?";
      binds.push_back({false, 0, to_sql});
    }
    if (has_created_by) {
      where += " AND e.created_by_id = ?";
      binds.push_back({true, created_by_id, ""});
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    const std::string run_scope = scope.where_clause("e.printer_id", false);
    if (!run_scope.empty()) where += " AND " + run_scope;
    const std::string sql =
        "SELECT e.printer_id, e.print_name, a.print_time_seconds, e.started_at, e.completed_at, "
        "e.duration_seconds, e.filament_used_grams, e.filament_type, e.filament_color, e.status, e.cost, "
        "e.energy_kwh, e.energy_cost, e.wear_cost, e.created_at FROM print_log_entries e "
        "LEFT JOIN print_archives a ON a.id = e.archive_id WHERE " + where +
        " ORDER BY e.created_at DESC LIMIT ? OFFSET ?;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      for (size_t i = 0; i < binds.size(); i++) {
        const int idx = static_cast<int>(i) + 1;
        if (binds[i].is_int) sqlite3_bind_int64(st, idx, binds[i].i);
        else sqlite3_bind_text(st, idx, binds[i].s.c_str(), static_cast<int>(binds[i].s.size()), SQLITE_TRANSIENT);
      }
      const int lip = static_cast<int>(binds.size()) + 1;
      sqlite3_bind_int(st, lip, limit < 0 ? -1 : limit);
      sqlite3_bind_int(st, lip + 1, offset < 0 ? 0 : offset);
      auto text = [st](int i, bool *p) -> std::string {
        if (sqlite3_column_type(st, i) == SQLITE_NULL) {
          *p = false;
          return "";
        }
        *p = true;
        const unsigned char *t = sqlite3_column_text(st, i);
        return std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)));
      };
      while (sqlite3_step(st) == SQLITE_ROW) {
        cJSON *o = cJSON_CreateObject();
        bool p = false;
        if (sqlite3_column_type(st, 0) == SQLITE_NULL) cJSON_AddNullToObject(o, "printer_id");
        else cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(sqlite3_column_int64(st, 0)));
        std::string s = text(1, &p);
        if (p) cJSON_AddStringToObject(o, "print_name", s.c_str()); else cJSON_AddNullToObject(o, "print_name");
        if (sqlite3_column_type(st, 2) == SQLITE_NULL) cJSON_AddNullToObject(o, "print_time_seconds");
        else cJSON_AddNumberToObject(o, "print_time_seconds", static_cast<double>(sqlite3_column_int64(st, 2)));
        int64_t actual = 0;
        bool has_actual = false;
        if (sqlite3_column_type(st, 5) != SQLITE_NULL) {
          actual = sqlite3_column_int64(st, 5);
          has_actual = true;
        } else {
          std::string st_raw = text(3, &p);
          bool has_st = p;
          std::string co_raw = text(4, &p);
          bool has_co = p;
          int64_t s_sec = 0, c_sec = 0;
          bool ht = false;
          if (has_st && has_co && export_parse_datetime(st_raw, &ht, &s_sec) &&
              export_parse_datetime(co_raw, &ht, &c_sec) && c_sec > s_sec) {
            actual = c_sec - s_sec;
            has_actual = true;
          }
        }
        if (has_actual) cJSON_AddNumberToObject(o, "actual_time_seconds", static_cast<double>(actual));
        else cJSON_AddNullToObject(o, "actual_time_seconds");
        if (sqlite3_column_type(st, 6) == SQLITE_NULL) cJSON_AddNullToObject(o, "filament_used_grams");
        else cJSON_AddNumberToObject(o, "filament_used_grams", sqlite3_column_double(st, 6));
        auto add_str = [&](const char *key, int col) {
          bool pr = false;
          std::string v = text(col, &pr);
          if (pr) cJSON_AddStringToObject(o, key, v.c_str()); else cJSON_AddNullToObject(o, key);
        };
        add_str("filament_type", 7);
        add_str("filament_color", 8);
        add_str("status", 9);
        auto add_iso = [&](const char *key, int col) {
          bool pr = false;
          std::string v = text(col, &pr);
          if (pr) cJSON_AddStringToObject(o, key, run_iso_text(v).c_str()); else cJSON_AddNullToObject(o, key);
        };
        add_iso("started_at", 3);
        add_iso("completed_at", 4);
        auto add_num = [&](const char *key, int col) {
          if (sqlite3_column_type(st, col) == SQLITE_NULL) cJSON_AddNullToObject(o, key);
          else cJSON_AddNumberToObject(o, key, sqlite3_column_double(st, col));
        };
        add_num("cost", 10);
        add_num("energy_kwh", 11);
        add_num("energy_cost", 12);
        add_num("wear_cost", 13);
        cJSON_AddNumberToObject(o, "quantity", 1);
        add_iso("created_at", 14);
        cJSON_AddItemToArray(arr, o);
      }
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_archives_failure_analysis_json(bool has_days, int64_t days, const char *date_from, const char *date_to,
                                          bool has_printer, int64_t printer_id, bool has_project,
                                          int64_t project_id, bool has_created_by, int64_t created_by_id,
                                          const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  {
    DbLock lock;
    if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    scope.load_locked(caller);
  }
  struct Bind {
    bool is_int;
    int64_t i;
    std::string s;
  };
  auto sql_dt = [](int64_t sec) -> std::string {
    time_t t = static_cast<time_t>(sec);
    struct tm tmv = {};
    gmtime_r(&t, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
  };
  auto sql_date = [](int64_t sec) -> std::string {
    time_t t = static_cast<time_t>(sec);
    struct tm tmv = {};
    gmtime_r(&t, &tmv);
    char buf[16];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tmv);
    return buf;
  };
  const int64_t now = static_cast<int64_t>(time(nullptr));
  std::vector<Bind> non_binds;
  std::string non_where = "status != 'running'";
  if (has_printer && printer_id != 0) {
    non_where += " AND printer_id = ?";
    non_binds.push_back({true, printer_id, ""});
  }
  if (has_project && project_id != 0) {
    std::vector<int64_t> aids;
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT id FROM print_archives WHERE project_id = ?1 AND deleted_at IS NULL;", -1,
                             &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, project_id);
        while (sqlite3_step(st) == SQLITE_ROW) aids.push_back(sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
      }
    }
    if (aids.empty()) {
      non_where += " AND 1 = 0";
    } else {
      non_where += " AND archive_id IN (";
      for (size_t i = 0; i < aids.size(); i++) {
        if (i > 0) non_where += ",";
        non_where += "?";
        non_binds.push_back({true, aids[i], ""});
      }
      non_where += ")";
    }
  }
  if (has_created_by) {
    if (created_by_id == -1) {
      non_where += " AND created_by_id IS NULL";
    } else {
      non_where += " AND created_by_id = ?";
      non_binds.push_back({true, created_by_id, ""});
    }
  }
  const std::string scope_clause = scope.where_clause("printer_id", false);
  if (!scope_clause.empty()) non_where += " AND " + scope_clause;
  std::string base_where = non_where;
  std::vector<Bind> base_binds = non_binds;
  int64_t effective_days = 30;
  const bool date_from_ok = date_from != nullptr && date_from[0] != '\0';
  const bool date_to_ok = date_to != nullptr && date_to[0] != '\0';
  if (date_from_ok || date_to_ok) {
    int64_t from_sec = 0, to_sec = 0;
    if (date_from_ok) {
      bool ht = false;
      if (std::string(date_from).size() != 10 || !export_parse_datetime(date_from, &ht, &from_sec) || ht) {
        return status_error(422, "Invalid request", status);
      }
      base_where += " AND created_at >= ?";
      base_binds.push_back({false, 0, sql_dt(from_sec)});
    }
    if (date_to_ok) {
      bool ht = false;
      if (std::string(date_to).size() != 10 || !export_parse_datetime(date_to, &ht, &to_sec) || ht) {
        return status_error(422, "Invalid request", status);
      }
      to_sec += 86399;
      base_where += " AND created_at <= ?";
      base_binds.push_back({false, 0, sql_dt(to_sec)});
    }
    const int64_t range_start = date_from_ok ? from_sec : now - 365 * 86400;
    const int64_t range_end = date_to_ok ? to_sec : now;
    const int64_t diff_days = (range_end - range_start) / 86400;
    effective_days = diff_days > 1 ? diff_days : 1;
  } else {
    effective_days = has_days ? days : 30;
    const int64_t cutoff = now - effective_days * 86400;
    base_where += " AND created_at >= ?";
    base_binds.push_back({false, 0, sql_dt(cutoff)});
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(root);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    auto bind_vec = [](sqlite3_stmt *st, const std::vector<Bind> &b, int start_idx) {
      for (size_t i = 0; i < b.size(); i++) {
        const int idx = static_cast<int>(i) + start_idx;
        if (b[i].is_int) sqlite3_bind_int64(st, idx, b[i].i);
        else sqlite3_bind_text(st, idx, b[i].s.c_str(), static_cast<int>(b[i].s.size()), SQLITE_TRANSIENT);
      }
    };
    auto count_query = [&](const std::string &where, const std::vector<Bind> &binds) -> int64_t {
      const std::string sql = "SELECT COUNT(*) FROM print_log_entries WHERE " + where + ";";
      sqlite3_stmt *st = nullptr;
      int64_t n = 0;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_vec(st, binds, 1);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
      }
      return n;
    };
    auto count_extra = [&](const char *extra) -> int64_t {
      return count_query(base_where + " AND " + extra, base_binds);
    };
    const int64_t total_prints = count_query(base_where, base_binds);
    const int64_t successful = count_extra("status = 'completed'");
    const int64_t failed = count_extra("status IN ('failed', 'aborted')");
    const int64_t rejected = count_extra("status = 'completed' AND user_verdict = 'reject'");
    const int64_t outcome = successful + failed;
    const double failure_rate = outcome > 0 ? static_cast<double>(failed) / static_cast<double>(outcome) * 100.0 : 0.0;
    const double yield_rate =
        outcome > 0 ? static_cast<double>(successful - rejected) / static_cast<double>(outcome) * 100.0 : 0.0;
    auto grouped_text = [&](const char *expr, const char *extra, const char *unknown_label) -> cJSON * {
      cJSON *obj = cJSON_CreateObject();
      const std::string sql = std::string("SELECT ") + expr + ", COUNT(*) AS c FROM print_log_entries WHERE " +
                              base_where + " AND " + extra + " GROUP BY " + expr + " ORDER BY c DESC;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_vec(st, base_binds, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          std::string key;
          if (sqlite3_column_type(st, 0) != SQLITE_NULL) {
            const unsigned char *t = sqlite3_column_text(st, 0);
            key.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
          }
          if (key.empty()) key = unknown_label;
          cJSON_DeleteItemFromObjectCaseSensitive(obj, key.c_str());
          cJSON_AddNumberToObject(obj, key.c_str(), static_cast<double>(sqlite3_column_int64(st, 1)));
        }
        sqlite3_finalize(st);
      }
      return obj;
    };
    cJSON_AddItemToObject(root, "rejects_by_reason",
                          grouped_text("failure_reason", "status = 'completed' AND user_verdict = 'reject'", "Unknown"));
    cJSON_AddItemToObject(root, "failures_by_reason",
                          grouped_text("failure_reason", "status IN ('failed', 'aborted')", "Unknown"));
    cJSON_AddItemToObject(root, "failures_by_filament",
                          grouped_text("filament_type", "status IN ('failed', 'aborted')", "Unknown"));
    // Failures by printer (id -> resolved name).
    cJSON *by_printer = cJSON_CreateObject();
    {
      const std::string sql = "SELECT printer_id, COUNT(*) AS c FROM print_log_entries WHERE " + base_where +
                              " AND status IN ('failed', 'aborted') AND printer_id IS NOT NULL "
                              "GROUP BY printer_id ORDER BY c DESC;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_vec(st, base_binds, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          const int64_t pid = sqlite3_column_int64(st, 0);
          const int64_t cnt = sqlite3_column_int64(st, 1);
          std::string name;
          sqlite3_stmt *ps = nullptr;
          if (sqlite3_prepare_v2(db, "SELECT name FROM printers WHERE id = ?1;", -1, &ps, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(ps, 1, pid);
            if (sqlite3_step(ps) == SQLITE_ROW && sqlite3_column_type(ps, 0) != SQLITE_NULL) {
              const unsigned char *t = sqlite3_column_text(ps, 0);
              name.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(ps, 0)));
            }
            sqlite3_finalize(ps);
          }
          if (name.empty()) {
            sqlite3_stmt *ls = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT printer_name FROM print_log_entries WHERE printer_id = ?1 "
                                       "AND printer_name IS NOT NULL ORDER BY id DESC LIMIT 1;", -1, &ls,
                                   nullptr) == SQLITE_OK) {
              sqlite3_bind_int64(ls, 1, pid);
              if (sqlite3_step(ls) == SQLITE_ROW) {
                const unsigned char *t = sqlite3_column_text(ls, 0);
                if (t != nullptr) name.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(ls, 0)));
              }
              sqlite3_finalize(ls);
            }
          }
          if (name.empty()) name = "Printer " + std::to_string(pid);
          cJSON_DeleteItemFromObjectCaseSensitive(by_printer, name.c_str());
          cJSON_AddNumberToObject(by_printer, name.c_str(), static_cast<double>(cnt));
        }
        sqlite3_finalize(st);
      }
    }
    cJSON_AddItemToObject(root, "failures_by_printer", by_printer);
    // Failures by hour of day (24 keys).
    int hour_counts[24] = {0};
    {
      const std::string sql = "SELECT started_at FROM print_log_entries WHERE " + base_where +
                              " AND status IN ('failed', 'aborted') AND started_at IS NOT NULL;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_vec(st, base_binds, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          const unsigned char *t = sqlite3_column_text(st, 0);
          if (t == nullptr) continue;
          const std::string ts(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
          if (ts.size() >= 13 && ts[11] >= '0' && ts[11] <= '9' && ts[12] >= '0' && ts[12] <= '9') {
            const int h = (ts[11] - '0') * 10 + (ts[12] - '0');
            if (h >= 0 && h < 24) hour_counts[h]++;
          }
        }
        sqlite3_finalize(st);
      }
    }
    cJSON *by_hour = cJSON_CreateObject();
    for (int h = 0; h < 24; h++) cJSON_AddNumberToObject(by_hour, std::to_string(h).c_str(), hour_counts[h]);
    cJSON_AddItemToObject(root, "failures_by_hour", by_hour);
    // Recent failures (latest 10).
    cJSON *recent = cJSON_CreateArray();
    {
      const std::string sql = "SELECT archive_id, print_name, failure_reason, filament_type, printer_id, created_at "
                              "FROM print_log_entries WHERE " + base_where +
                              " AND status IN ('failed', 'aborted') ORDER BY created_at DESC LIMIT 10;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_vec(st, base_binds, 1);
        auto txt_col = [st](int i) -> std::pair<bool, std::string> {
          if (sqlite3_column_type(st, i) == SQLITE_NULL) return {false, ""};
          const unsigned char *t = sqlite3_column_text(st, i);
          return {true, t != nullptr ? std::string(reinterpret_cast<const char *>(t),
                                                   static_cast<size_t>(sqlite3_column_bytes(st, i)))
                                     : std::string()};
        };
        while (sqlite3_step(st) == SQLITE_ROW) {
          cJSON *o = cJSON_CreateObject();
          if (sqlite3_column_type(st, 0) == SQLITE_NULL) cJSON_AddNullToObject(o, "id");
          else cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
          auto add_text = [&](const char *key, int col) {
            auto v = txt_col(col);
            if (v.first) cJSON_AddStringToObject(o, key, v.second.c_str());
            else cJSON_AddNullToObject(o, key);
          };
          add_text("print_name", 1);
          add_text("failure_reason", 2);
          add_text("filament_type", 3);
          if (sqlite3_column_type(st, 4) == SQLITE_NULL) cJSON_AddNullToObject(o, "printer_id");
          else cJSON_AddNumberToObject(o, "printer_id", static_cast<double>(sqlite3_column_int64(st, 4)));
          auto created = txt_col(5);
          if (created.first) cJSON_AddStringToObject(o, "created_at", run_iso_text(created.second).c_str());
          else cJSON_AddNullToObject(o, "created_at");
          cJSON_AddItemToArray(recent, o);
        }
        sqlite3_finalize(st);
      }
    }
    cJSON_AddItemToObject(root, "recent_failures", recent);
    // Weekly trend (anchored at now, oldest first).
    const int64_t num_weeks = effective_days < 0 ? 1 : std::max<int64_t>(effective_days / 7, 1);
    std::vector<cJSON *> trend_items;
    for (int64_t i = 0; i < num_weeks; i++) {
      const int64_t week_end = now - i * 7 * 86400;
      const int64_t week_start = week_end - 7 * 86400;
      std::vector<Bind> wb = non_binds;
      std::string wwhere = "(" + non_where + ") AND created_at >= ? AND created_at < ?";
      wb.push_back({false, 0, sql_dt(week_start)});
      wb.push_back({false, 0, sql_dt(week_end)});
      const int64_t wtotal = count_query(wwhere, wb);
      const int64_t wsucc = count_query(wwhere + " AND status = 'completed'", wb);
      const int64_t wfail = count_query(wwhere + " AND status IN ('failed', 'aborted')", wb);
      const int64_t woutcome = wsucc + wfail;
      const double wrate = woutcome > 0 ? static_cast<double>(wfail) / static_cast<double>(woutcome) * 100.0 : 0.0;
      cJSON *w = cJSON_CreateObject();
      cJSON_AddStringToObject(w, "week_start", sql_date(week_start).c_str());
      cJSON_AddNumberToObject(w, "total_prints", static_cast<double>(wtotal));
      cJSON_AddNumberToObject(w, "failed_prints", static_cast<double>(wfail));
      cJSON_AddNumberToObject(w, "failure_rate", std::nearbyint(wrate * 10.0) / 10.0);
      trend_items.push_back(w);
    }
    cJSON *trend = cJSON_CreateArray();
    for (auto it = trend_items.rbegin(); it != trend_items.rend(); ++it) cJSON_AddItemToArray(trend, *it);
    cJSON_AddItemToObject(root, "trend", trend);
    cJSON_AddNumberToObject(root, "period_days", static_cast<double>(effective_days));
    cJSON_AddNumberToObject(root, "total_prints", static_cast<double>(total_prints));
    cJSON_AddNumberToObject(root, "failed_prints", static_cast<double>(failed));
    cJSON_AddNumberToObject(root, "failure_rate", std::nearbyint(failure_rate * 10.0) / 10.0);
    cJSON_AddNumberToObject(root, "rejected_prints", static_cast<double>(rejected));
    cJSON_AddNumberToObject(root, "yield_rate", std::nearbyint(yield_rate * 10.0) / 10.0);
  }
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_archives_stats_export_csv_json(const char *format, int64_t days, bool has_printer, int64_t printer_id,
                                          bool has_project, int64_t project_id, bool has_created_by,
                                          int64_t created_by_id, const bam_auth_caller_t *caller,
                                          std::string *csv_out, std::string *filename_out, int *status) {
  if (status != nullptr) *status = 500;
  const std::string fmt = format != nullptr ? format : "csv";
  if (fmt != "csv" && fmt != "xlsx") return status_error(400, "Format must be 'csv' or 'xlsx'", status);
  int analysis_status = 500;
  cJSON *analysis = bam_archives_failure_analysis_json(true, days, nullptr, nullptr, has_printer, printer_id,
                                                       has_project, project_id, has_created_by, created_by_id, caller,
                                                       &analysis_status);
  if (analysis_status != 200) {
    if (status != nullptr) *status = analysis_status;
    return analysis;
  }
  if (fmt == "xlsx") {
    cJSON_Delete(analysis);
    return status_error(500, "openpyxl is required for Excel export. Install with: pip install openpyxl", status);
  }
  auto num_val = [](const cJSON *it) -> double { return cJSON_IsNumber(it) ? it->valuedouble : 0.0; };
  auto get = [analysis](const char *k) { return cJSON_GetObjectItemCaseSensitive(analysis, k); };
  auto add_row = [](std::string &csv, const std::vector<std::string> &cells) {
    for (size_t i = 0; i < cells.size(); i++) {
      if (i > 0) csv += ",";
      csv += export_csv_cell(export_spreadsheet_text(cells[i]));
    }
    csv += "\r\n";
  };
  auto int_str = [](double v) { return std::to_string(static_cast<long long>(v)); };
  std::string csv;
  const cJSON *period = get("period_days");
  add_row(csv, {"Metric", "Value"});
  add_row(csv, {"Period (days)", int_str(num_val(period))});
  add_row(csv, {"Total Prints", int_str(num_val(get("total_prints")))});
  add_row(csv, {"Failed Prints", int_str(num_val(get("failed_prints")))});
  add_row(csv, {"Failure Rate (%)", export_num_real(num_val(get("failure_rate")))});
  add_row(csv, {""});
  add_row(csv, {"Failures by Reason", ""});
  const cJSON *by_reason = get("failures_by_reason");
  if (cJSON_IsObject(by_reason)) {
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, by_reason) {
      add_row(csv, {it->string != nullptr ? it->string : "", int_str(num_val(it))});
    }
  }
  add_row(csv, {""});
  add_row(csv, {"Failures by Filament", ""});
  const cJSON *by_fil = get("failures_by_filament");
  if (cJSON_IsObject(by_fil)) {
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, by_fil) {
      add_row(csv, {it->string != nullptr ? it->string : "", int_str(num_val(it))});
    }
  }
  add_row(csv, {""});
  add_row(csv, {"Failures by Printer", ""});
  const cJSON *by_pr = get("failures_by_printer");
  if (cJSON_IsObject(by_pr)) {
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, by_pr) {
      add_row(csv, {it->string != nullptr ? it->string : "", int_str(num_val(it))});
    }
  }
  add_row(csv, {""});
  add_row(csv, {"Weekly Trend", ""});
  add_row(csv, {"Week", "Total", "Failed", "Rate (%)"});
  const cJSON *trend = get("trend");
  if (cJSON_IsArray(trend)) {
    const cJSON *wk = nullptr;
    cJSON_ArrayForEach(wk, trend) {
      const cJSON *ws = cJSON_GetObjectItemCaseSensitive(wk, "week_start");
      add_row(csv, {cJSON_IsString(ws) && ws->valuestring ? ws->valuestring : "",
                    int_str(num_val(cJSON_GetObjectItemCaseSensitive(wk, "total_prints"))),
                    int_str(num_val(cJSON_GetObjectItemCaseSensitive(wk, "failed_prints"))),
                    export_num_real(num_val(cJSON_GetObjectItemCaseSensitive(wk, "failure_rate")))});
    }
  }
  cJSON_Delete(analysis);
  if (csv_out != nullptr) *csv_out = csv;
  if (filename_out != nullptr) *filename_out = "stats_export_" + export_timestamp_utc() + ".csv";
  if (status != nullptr) *status = 200;
  return nullptr;
}

cJSON *bam_archives_stats_json(bool has_from, const char *date_from, bool has_to, const char *date_to,
                               bool has_created_by, int64_t created_by_id, const bam_auth_caller_t *caller,
                               int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  struct Bind {
    bool is_int;
    int64_t i;
    std::string s;
  };
  std::string where = "status != 'running'";
  std::vector<Bind> binds;
  if (has_from && date_from != nullptr && date_from[0] != '\0') {
    std::string from_sql;
    if (std::string(date_from).size() != 10 || !prints_day_bounds(date_from, false, &from_sql)) {
      return status_error(422, "Invalid request", status);
    }
    where += " AND created_at >= ?";
    binds.push_back({false, 0, from_sql});
  }
  if (has_to && date_to != nullptr && date_to[0] != '\0') {
    std::string to_sql;
    if (std::string(date_to).size() != 10 || !prints_day_bounds(date_to, true, &to_sql)) {
      return status_error(422, "Invalid request", status);
    }
    where += " AND created_at <= ?";
    binds.push_back({false, 0, to_sql});
  }
  if (has_created_by) {
    if (created_by_id == -1) where += " AND created_by_id IS NULL";
    else {
      where += " AND created_by_id = ?";
      binds.push_back({true, created_by_id, ""});
    }
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(root);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    const std::string scope_clause = scope.where_clause("printer_id", false);
    if (!scope_clause.empty()) where += " AND " + scope_clause;
    auto bind_all = [&binds](sqlite3_stmt *st, int start) {
      for (size_t i = 0; i < binds.size(); i++) {
        const int idx = static_cast<int>(i) + start;
        if (binds[i].is_int) sqlite3_bind_int64(st, idx, binds[i].i);
        else sqlite3_bind_text(st, idx, binds[i].s.c_str(), static_cast<int>(binds[i].s.size()), SQLITE_TRANSIENT);
      }
    };
    auto count = [&](const char *extra) -> int64_t {
      const std::string sql = "SELECT COUNT(*) FROM print_log_entries WHERE " + where +
                              (extra[0] != '\0' ? std::string(" AND ") + extra : std::string()) + ";";
      sqlite3_stmt *st = nullptr;
      int64_t n = 0;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
      }
      return n;
    };
    const int64_t total_prints = count("");
    const int64_t successful = count("status = 'completed'");
    const int64_t failed = count("status IN ('failed', 'aborted')");
    const int64_t cancelled = count("status IN ('stopped', 'cancelled', 'skipped')");
    int64_t total_seconds = 0;
    {
      const std::string sql = "SELECT duration_seconds, started_at, completed_at FROM print_log_entries WHERE " + where + ";";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          if (sqlite3_column_type(st, 0) != SQLITE_NULL) {
            total_seconds += sqlite3_column_int64(st, 0);
          } else if (sqlite3_column_type(st, 1) != SQLITE_NULL && sqlite3_column_type(st, 2) != SQLITE_NULL) {
            auto get_text = [st](int i) {
              const unsigned char *t = sqlite3_column_text(st, i);
              return std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)));
            };
            int64_t s_sec = 0, c_sec = 0;
            bool ht = false;
            if (export_parse_datetime(get_text(1), &ht, &s_sec) && export_parse_datetime(get_text(2), &ht, &c_sec) &&
                c_sec > s_sec) {
              total_seconds += c_sec - s_sec;
            }
          }
        }
        sqlite3_finalize(st);
      }
    }
    auto sum_col = [&](const char *col) -> double {
      const std::string sql = std::string("SELECT COALESCE(SUM(") + col + "), 0) FROM print_log_entries WHERE " + where + ";";
      sqlite3_stmt *st = nullptr;
      double v = 0.0;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_double(st, 0);
        sqlite3_finalize(st);
      }
      return v;
    };
    const double total_filament = sum_col("filament_used_grams");
    const double total_cost = sum_col("cost");
    const double total_wear = sum_col("wear_cost");
    cJSON *by_fil = cJSON_CreateObject();
    std::vector<std::pair<std::string, int>> fil_counts;
    {
      const std::string sql = "SELECT filament_type FROM print_log_entries WHERE " + where +
                              " AND filament_type IS NOT NULL;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          const unsigned char *t = sqlite3_column_text(st, 0);
          const std::string raw(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
          size_t pos = 0;
          while (pos <= raw.size()) {
            const size_t comma = raw.find(',', pos);
            std::string tok = trim_copy(raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
            if (!tok.empty()) {
              bool found = false;
              for (auto &kv : fil_counts) {
                if (kv.first == tok) {
                  kv.second++;
                  found = true;
                  break;
                }
              }
              if (!found) fil_counts.push_back({tok, 1});
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
          }
        }
        sqlite3_finalize(st);
      }
    }
    for (const auto &kv : fil_counts) cJSON_AddNumberToObject(by_fil, kv.first.c_str(), kv.second);
    cJSON_AddItemToObject(root, "prints_by_filament_type", by_fil);
    cJSON *by_printer = cJSON_CreateObject();
    {
      const std::string sql = "SELECT printer_id, COUNT(*) FROM print_log_entries WHERE " + where +
                              " GROUP BY printer_id;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          std::string key = "None";
          if (sqlite3_column_type(st, 0) != SQLITE_NULL) key = std::to_string(sqlite3_column_int64(st, 0));
          cJSON_AddNumberToObject(by_printer, key.c_str(), static_cast<double>(sqlite3_column_int64(st, 1)));
        }
        sqlite3_finalize(st);
      }
    }
    cJSON_AddItemToObject(root, "prints_by_printer", by_printer);
    cJSON *printer_names = cJSON_CreateObject();
    {
      const std::string sql = "SELECT printer_id, printer_name FROM print_log_entries WHERE " + where +
                              " AND printer_id IS NOT NULL AND printer_name IS NOT NULL AND id IN ("
                              "SELECT MAX(id) FROM print_log_entries WHERE " + where +
                              " AND printer_id IS NOT NULL AND printer_name IS NOT NULL GROUP BY printer_id);";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        bind_all(st, static_cast<int>(binds.size()) + 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          const std::string pid = std::to_string(sqlite3_column_int64(st, 0));
          const unsigned char *t = sqlite3_column_text(st, 1);
          const std::string nm(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
          cJSON_AddStringToObject(printer_names, pid.c_str(), nm.c_str());
        }
        sqlite3_finalize(st);
      }
    }
    cJSON_AddItemToObject(root, "printer_names", printer_names);
    // Accuracy over completed, not-unmeasured runs with archive print_time_seconds (no plate estimates on P4).
    std::vector<double> accs;
    std::vector<std::pair<std::string, std::vector<double>>> per_printer_acc;
    {
      std::string ewhere = where;
      for (const char *tok : {"created_at", "created_by_id", "printer_id"}) {
        size_t p = 0;
        const std::string from = tok;
        const std::string to = std::string("e.") + tok;
        while ((p = ewhere.find(from, p)) != std::string::npos) {
          ewhere.replace(p, from.size(), to);
          p += to.size();
        }
      }
      size_t p = 0;
      while ((p = ewhere.find("status != 'running'", p)) != std::string::npos) {
        ewhere.replace(p, 19, "e.status != 'running'");
        p += 21;
      }
      const std::string sql =
          "SELECT e.duration_seconds, e.started_at, e.completed_at, e.printer_id, a.print_time_seconds "
          "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
          "WHERE e.status = 'completed' AND (e.duration_unmeasured IS NULL OR e.duration_unmeasured != 1) AND " +
          ewhere + ";";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st, 1);
        while (sqlite3_step(st) == SQLITE_ROW) {
          bool has_est = sqlite3_column_type(st, 4) != SQLITE_NULL;
          const double est = sqlite3_column_double(st, 4);
          double actual = 0.0;
          bool has_actual = false;
          if (sqlite3_column_type(st, 0) != SQLITE_NULL && sqlite3_column_double(st, 0) != 0.0) {
            actual = sqlite3_column_double(st, 0);
            has_actual = true;
          } else if (sqlite3_column_type(st, 1) != SQLITE_NULL && sqlite3_column_type(st, 2) != SQLITE_NULL) {
            auto gt = [st](int i) {
              const unsigned char *t = sqlite3_column_text(st, i);
              return std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)));
            };
            int64_t s_sec = 0, c_sec = 0;
            bool ht = false;
            if (export_parse_datetime(gt(1), &ht, &s_sec) && export_parse_datetime(gt(2), &ht, &c_sec) &&
                c_sec > s_sec) {
              actual = static_cast<double>(c_sec - s_sec);
              has_actual = true;
            }
          }
          if (!has_actual || actual <= 0 || !has_est || est <= 0) continue;
          const double accuracy = est / actual * 100.0;
          if (accuracy < 50.0 || accuracy > 200.0) continue;
          accs.push_back(accuracy);
          const std::string key =
              sqlite3_column_type(st, 3) != SQLITE_NULL && sqlite3_column_int64(st, 3) != 0
                  ? std::to_string(sqlite3_column_int64(st, 3))
                  : "unknown";
          bool found = false;
          for (auto &kv : per_printer_acc) {
            if (kv.first == key) {
              kv.second.push_back(accuracy);
              found = true;
              break;
            }
          }
          if (!found) per_printer_acc.push_back({key, {accuracy}});
        }
        sqlite3_finalize(st);
      }
    }
    if (!accs.empty()) {
      double sum = 0.0;
      for (double v : accs) sum += v;
      cJSON_AddNumberToObject(root, "average_time_accuracy",
                              std::nearbyint((sum / static_cast<double>(accs.size())) * 10.0) / 10.0);
    } else {
      cJSON_AddNullToObject(root, "average_time_accuracy");
    }
    if (per_printer_acc.empty()) {
      cJSON_AddNullToObject(root, "time_accuracy_by_printer");
    } else {
      cJSON *acc_obj = cJSON_CreateObject();
      for (const auto &kv : per_printer_acc) {
        double sum = 0.0;
        for (double v : kv.second) sum += v;
        cJSON_AddNumberToObject(acc_obj, kv.first.c_str(),
                                std::nearbyint((sum / static_cast<double>(kv.second.size())) * 10.0) / 10.0);
      }
      cJSON_AddItemToObject(root, "time_accuracy_by_printer", acc_obj);
    }
    std::string mode;
    if (!setting_get_locked("energy_tracking_mode", mode) || mode.empty()) mode = "total";
    double energy_kwh = 0.0, energy_cost = 0.0;
    if (mode != "total") {
      energy_kwh = sum_col("energy_kwh");
      energy_cost = sum_col("energy_cost");
    }
    cJSON_AddNumberToObject(root, "total_prints", static_cast<double>(total_prints));
    cJSON_AddNumberToObject(root, "successful_prints", static_cast<double>(successful));
    cJSON_AddNumberToObject(root, "failed_prints", static_cast<double>(failed));
    cJSON_AddNumberToObject(root, "cancelled_prints", static_cast<double>(cancelled));
    cJSON_AddNumberToObject(root, "total_print_time_hours",
                            std::nearbyint((static_cast<double>(total_seconds) / 3600.0) * 10.0) / 10.0);
    cJSON_AddNumberToObject(root, "total_filament_grams",
                            std::nearbyint(total_filament * 10.0) / 10.0);
    cJSON_AddNumberToObject(root, "total_cost", std::nearbyint(total_cost * 100.0) / 100.0);
    cJSON_AddNumberToObject(root, "total_energy_kwh", std::nearbyint(energy_kwh * 1000.0) / 1000.0);
    cJSON_AddNumberToObject(root, "total_energy_cost", std::nearbyint(energy_cost * 1000.0) / 1000.0);
    cJSON_AddNumberToObject(root, "total_wear_cost", std::nearbyint(total_wear * 100.0) / 100.0);
    cJSON_AddBoolToObject(root, "energy_data_warming_up", false);
  }
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_archives_recalculate_costs_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  double default_rate = 25.0;
  {
    std::string raw;
    if (setting_get_locked("default_filament_cost", raw) && !raw.empty()) {
      char *end = nullptr;
      const double v = strtod(raw.c_str(), &end);
      if (end != raw.c_str() && *end == '\0' && std::isfinite(v)) default_rate = v;
    }
  }
  std::string spoolman_raw;
  bool spoolman_owns = false;
  if (setting_get_locked("spoolman_enabled", spoolman_raw)) {
    spoolman_owns = to_lower_ascii(trim_copy(spoolman_raw)) == "true";
  }
  std::map<std::string, double> rates;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT type, cost_per_kg FROM filaments ORDER BY rowid;", -1, &st, nullptr) ==
        SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        if (t == nullptr) continue;
        const std::string type(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
        const double rate = sqlite3_column_type(st, 1) == SQLITE_NULL ? 25.0 : sqlite3_column_double(st, 1);
        rates[type] = rate;
      }
      sqlite3_finalize(st);
    }
  }
  struct ArchiveCostRow {
    int64_t id;
    bool has_printer;
    int64_t printer_id;
    bool has_grams;
    double grams;
    bool has_type;
    std::string type;
    bool has_cost;
    double cost;
  };
  std::vector<ArchiveCostRow> rows;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, printer_id, filament_used_grams, filament_type, cost FROM print_archives;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to recalculate costs", status);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      ArchiveCostRow r;
      r.id = sqlite3_column_int64(st, 0);
      r.has_printer = sqlite3_column_type(st, 1) != SQLITE_NULL;
      r.printer_id = sqlite3_column_int64(st, 1);
      r.has_grams = sqlite3_column_type(st, 2) != SQLITE_NULL;
      r.grams = sqlite3_column_double(st, 2);
      r.has_type = sqlite3_column_type(st, 3) != SQLITE_NULL;
      if (r.has_type) {
        const unsigned char *t = sqlite3_column_text(st, 3);
        r.type.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 3)));
      }
      r.has_cost = sqlite3_column_type(st, 4) != SQLITE_NULL;
      r.cost = sqlite3_column_double(st, 4);
      rows.push_back(std::move(r));
    }
    sqlite3_finalize(st);
  }
  int updated = 0;
  int preserved = 0;
  for (const auto &a : rows) {
    if (!scope.whole_in_scope_locked(db, a.id, a.has_printer, a.printer_id)) continue;
    if (spoolman_owns && a.has_cost) {
      preserved++;
      continue;
    }
    bool has_new = false;
    double new_cost = 0.0;
    if (a.has_grams && a.grams != 0.0 && a.has_type && !a.type.empty()) {
      const size_t comma = a.type.find(',');
      const std::string primary = trim_copy(a.type.substr(0, comma == std::string::npos ? std::string::npos : comma));
      double rate = default_rate;
      const auto it = rates.find(primary);
      if (it != rates.end()) rate = it->second;
      const double raw_cost = a.grams / 1000.0 * rate;
      new_cost = std::floor(raw_cost * 100.0 + 0.5) / 100.0;
      has_new = true;
    }
    if (has_new && (!a.has_cost || std::fabs(a.cost - new_cost) > 1e-9)) {
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE print_archives SET cost = ?1 WHERE id = ?2;", -1, &up, nullptr) != SQLITE_OK) {
        return status_error(500, "Failed to recalculate costs", status);
      }
      sqlite3_bind_double(up, 1, new_cost);
      sqlite3_bind_int64(up, 2, a.id);
      const bool ok = sqlite3_step(up) == SQLITE_DONE;
      sqlite3_finalize(up);
      if (!ok) return status_error(500, "Failed to recalculate costs", status);
      sqlite3_stmt *rs = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT id, status, cost FROM print_log_entries WHERE archive_id = ?1 AND "
                                 "status != 'running' ORDER BY id DESC LIMIT 1;", -1, &rs, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(rs, 1, a.id);
        if (sqlite3_step(rs) == SQLITE_ROW) {
          const int64_t run_id = sqlite3_column_int64(rs, 0);
          const unsigned char *stt = sqlite3_column_text(rs, 1);
          const std::string st_status = stt != nullptr ? std::string(reinterpret_cast<const char *>(stt),
                                                                     static_cast<size_t>(sqlite3_column_bytes(rs, 1)))
                                                       : std::string();
          const bool run_has_cost = sqlite3_column_type(rs, 2) != SQLITE_NULL;
          const double run_cost = sqlite3_column_double(rs, 2);
          if (st_status == "completed" &&
              (!run_has_cost || (a.has_cost && std::fabs(run_cost - a.cost) <= 1e-9))) {
            sqlite3_stmt *ru = nullptr;
            if (sqlite3_prepare_v2(db, "UPDATE print_log_entries SET cost = ?1 WHERE id = ?2;", -1, &ru, nullptr) ==
                SQLITE_OK) {
              sqlite3_bind_double(ru, 1, new_cost);
              sqlite3_bind_int64(ru, 2, run_id);
              sqlite3_step(ru);
              sqlite3_finalize(ru);
            }
          }
        }
        sqlite3_finalize(rs);
      }
      updated++;
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  std::string message = "Recalculated costs for " + std::to_string(updated) + " archives";
  if (preserved > 0) message += "; kept " + std::to_string(preserved) + " priced from Spoolman";
  cJSON_AddStringToObject(o, "message", message.c_str());
  cJSON_AddNumberToObject(o, "updated", updated);
  cJSON_AddNumberToObject(o, "preserved", preserved);
  cJSON_AddNumberToObject(o, "usage_repriced", 0);
  cJSON_AddNumberToObject(o, "spoolman_unreachable", 0);
  if (status != nullptr) *status = 200;
  return o;
}

namespace {

struct MergeMember {
  int64_t id = 0;
  bool has_print_name = false;
  std::string print_name, filename, created_at;
  std::string source_path, f3d_path, status, completed_at, photos, timelapse_path;
  bool has_created_by = false, has_project = false, has_printer = false;
  int64_t created_by_id = 0, project_id = 0, printer_id = 0;
  std::string hash;
};

struct MergeGroup {
  std::vector<MergeMember> members;
  std::string skipped;
  std::vector<int64_t> run_counts;
};

std::string merge_file_digest(const std::string &rel) {
  if (rel.empty()) return "";
  std::string data;
  if (!read_file(full_path(rel), &data)) return "";
  unsigned char hash[32] = {};
  mbedtls_sha256(reinterpret_cast<const unsigned char *>(data.data()), data.size(), hash, 0);
  std::string hex;
  append_hex(hex, hash, sizeof(hash));
  return hex;
}

bool merge_archive_busy(sqlite3 *db, const MergeMember &m) {
  if (m.status == "printing") return true;
  if (!m.completed_at.empty()) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT ?1 >= datetime('now', '-30 minutes');", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, m.completed_at.c_str(), -1, SQLITE_TRANSIENT);
      const bool recent = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) != 0;
      sqlite3_finalize(st);
      if (recent) return true;
    }
  }
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM print_log_entries WHERE archive_id = ?1 AND (status = 'running' OR "
                               "(completed_at IS NOT NULL AND completed_at >= datetime('now', '-30 minutes'))) "
                               "LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, m.id);
      const bool busy = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
      if (busy) return true;
    }
  }
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM print_queue WHERE archive_id = ?1 AND status IN ('pending', 'printing') "
                               "LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, m.id);
      const bool busy = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
      if (busy) return true;
    }
  }
  return false;
}

std::vector<MergeGroup> merge_load_groups_locked(sqlite3 *db, const bam_auth_caller_t *caller) {
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::vector<MergeMember> rows;
  {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT id, print_name, filename, created_at, content_hash, created_by_id, project_id, source_3mf_path, "
        "f3d_path, status, completed_at, photos, timelapse_path, printer_id FROM print_archives "
        "WHERE deleted_at IS NULL AND content_hash IS NOT NULL ORDER BY id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      auto text = [st](int i, bool *p) -> std::string {
        if (sqlite3_column_type(st, i) == SQLITE_NULL) {
          *p = false;
          return "";
        }
        *p = true;
        const unsigned char *t = sqlite3_column_text(st, i);
        return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                            : std::string();
      };
      while (sqlite3_step(st) == SQLITE_ROW) {
        MergeMember m;
        m.id = sqlite3_column_int64(st, 0);
        m.print_name = text(1, &m.has_print_name);
        bool p = false;
        m.filename = text(2, &p);
        m.created_at = text(3, &p);
        m.hash = text(4, &p);
        m.has_created_by = sqlite3_column_type(st, 5) != SQLITE_NULL;
        m.created_by_id = sqlite3_column_int64(st, 5);
        m.has_project = sqlite3_column_type(st, 6) != SQLITE_NULL;
        m.project_id = sqlite3_column_int64(st, 6);
        m.source_path = text(7, &p);
        m.f3d_path = text(8, &p);
        m.status = text(9, &p);
        m.completed_at = text(10, &p);
        m.photos = text(11, &p);
        m.timelapse_path = text(12, &p);
        m.has_printer = sqlite3_column_type(st, 13) != SQLITE_NULL;
        m.printer_id = sqlite3_column_int64(st, 13);
        rows.push_back(std::move(m));
      }
      sqlite3_finalize(st);
    }
  }
  std::map<std::string, std::vector<MergeMember>> by_key;
  std::vector<std::string> key_order;
  for (const auto &m : rows) {
    if (!scope.whole_in_scope_locked(db, m.id, m.has_printer, m.printer_id)) continue;
    const std::string key = m.hash + "|" + (m.has_created_by ? std::to_string(m.created_by_id) : "N") + "|" +
                            (m.has_project ? std::to_string(m.project_id) : "N");
    if (by_key.find(key) == by_key.end()) key_order.push_back(key);
    by_key[key].push_back(m);
  }
  std::vector<MergeGroup> groups;
  for (const auto &key : key_order) {
    auto &members = by_key[key];
    if (members.size() < 2) continue;
    MergeGroup g;
    g.members = members;
    for (const auto &m : g.members) {
      if (merge_archive_busy(db, m)) {
        g.skipped = "busy";
        break;
      }
    }
    if (g.skipped.empty()) {
      for (int which = 0; which < 2 && g.skipped.empty(); which++) {
        std::set<std::string> digests;
        for (const auto &m : g.members) {
          const std::string &rel = which == 0 ? m.source_path : m.f3d_path;
          if (rel.empty()) continue;
          const std::string d = merge_file_digest(rel);
          if (!d.empty()) digests.insert(d);
        }
        if (digests.size() > 1) g.skipped = "conflicting_files";
      }
    }
    for (const auto &m : g.members) {
      int64_t cnt = 0;
      sqlite3_stmt *cs = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM print_log_entries WHERE archive_id = ?1 AND status != 'running';",
                             -1, &cs, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(cs, 1, m.id);
        if (sqlite3_step(cs) == SQLITE_ROW) cnt = sqlite3_column_int64(cs, 0);
        sqlite3_finalize(cs);
      }
      g.run_counts.push_back(cnt);
    }
    groups.push_back(std::move(g));
  }
  std::sort(groups.begin(), groups.end(), [](const MergeGroup &a, const MergeGroup &b) {
    return a.members[0].id < b.members[0].id;
  });
  return groups;
}

cJSON *merge_brief_json(const MergeMember &m, int64_t run_count) {
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "id", static_cast<double>(m.id));
  if (m.has_print_name) cJSON_AddStringToObject(o, "print_name", m.print_name.c_str());
  else cJSON_AddNullToObject(o, "print_name");
  cJSON_AddStringToObject(o, "filename", m.filename.c_str());
  cJSON_AddStringToObject(o, "created_at", run_iso_text(m.created_at).c_str());
  cJSON_AddNumberToObject(o, "run_count", static_cast<double>(run_count));
  return o;
}

}  // namespace

cJSON *bam_archives_merge_count_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  int groups = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    groups = static_cast<int>(merge_load_groups_locked(db, caller).size());
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "groups", groups);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_merge_preview_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<MergeGroup> groups;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    groups = merge_load_groups_locked(db, caller);
  }
  cJSON *root = cJSON_CreateObject();
  cJSON *arr = cJSON_CreateArray();
  for (const auto &g : groups) {
    cJSON *go = cJSON_CreateObject();
    cJSON_AddItemToObject(go, "survivor", merge_brief_json(g.members[0], g.run_counts[0]));
    cJSON *merged = cJSON_CreateArray();
    for (size_t i = 1; i < g.members.size(); i++) {
      cJSON_AddItemToArray(merged, merge_brief_json(g.members[i], g.run_counts[i]));
    }
    cJSON_AddItemToObject(go, "merged", merged);
    if (g.skipped.empty()) cJSON_AddNullToObject(go, "skipped");
    else cJSON_AddStringToObject(go, "skipped", g.skipped.c_str());
    cJSON_AddItemToArray(arr, go);
  }
  cJSON_AddItemToObject(root, "groups", arr);
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_archives_merge_json(const cJSON *body, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *ids = cJSON_GetObjectItemCaseSensitive(body, "survivor_ids");
  if (!cJSON_IsArray(ids)) return status_error(422, "Invalid request", status);
  std::vector<int64_t> survivor_ids;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, ids) {
    if (!cJSON_IsNumber(it) || std::floor(it->valuedouble) != it->valuedouble ||
        std::fabs(it->valuedouble) > 9.0e15) {
      return status_error(422, "Invalid request", status);
    }
    survivor_ids.push_back(static_cast<int64_t>(it->valuedouble));
  }
  if (survivor_ids.empty() || survivor_ids.size() > 500) return status_error(422, "Invalid request", status);
  cJSON *root = cJSON_CreateObject();
  cJSON *merged_out = cJSON_CreateArray();
  cJSON *skipped_out = cJSON_CreateArray();
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(root);
      cJSON_Delete(merged_out);
      cJSON_Delete(skipped_out);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    std::vector<MergeGroup> groups = merge_load_groups_locked(db, caller);
    std::set<int64_t> seen;
    for (int64_t sid : survivor_ids) {
      if (!seen.insert(sid).second) continue;
      const MergeGroup *group = nullptr;
      for (const auto &g : groups) {
        if (g.members[0].id == sid) {
          group = &g;
          break;
        }
      }
      if (group == nullptr) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "survivor_id", static_cast<double>(sid));
        cJSON_AddStringToObject(s, "reason", "not_a_group");
        cJSON_AddItemToArray(skipped_out, s);
        continue;
      }
      if (!group->skipped.empty()) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "survivor_id", static_cast<double>(sid));
        cJSON_AddStringToObject(s, "reason", group->skipped.c_str());
        cJSON_AddItemToArray(skipped_out, s);
        continue;
      }
      // Perform merge: move references/photos/extras, soft delete, aliases.
      bool ok = true;
      std::vector<int64_t> mids;
      for (size_t i = 1; i < group->members.size(); i++) mids.push_back(group->members[i].id);
      const MergeMember &surv = group->members[0];
      std::string photos_raw = surv.photos, timelapse = surv.timelapse_path, source = surv.source_path,
                  f3d = surv.f3d_path;
      std::vector<std::string> photos;
      {
        cJSON *arr = photos_raw.empty() ? nullptr : cJSON_ParseWithLength(photos_raw.data(), photos_raw.size());
        if (arr != nullptr && cJSON_IsArray(arr)) {
          const cJSON *p = nullptr;
          cJSON_ArrayForEach(p, arr) if (cJSON_IsString(p) && p->valuestring) photos.push_back(p->valuestring);
        }
        if (arr != nullptr) cJSON_Delete(arr);
      }
      for (size_t i = 1; i < group->members.size(); i++) {
        const MergeMember &m = group->members[i];
        std::vector<std::string> mphotos;
        cJSON *arr = m.photos.empty() ? nullptr : cJSON_ParseWithLength(m.photos.data(), m.photos.size());
        if (arr != nullptr && cJSON_IsArray(arr)) {
          const cJSON *p = nullptr;
          cJSON_ArrayForEach(p, arr) if (cJSON_IsString(p) && p->valuestring) mphotos.push_back(p->valuestring);
        }
        if (arr != nullptr) cJSON_Delete(arr);
        const std::string sdir = full_path("archives/" + std::to_string(sid) + "/photos");
        const std::string mdir = full_path("archives/" + std::to_string(m.id) + "/photos");
        if (!mphotos.empty()) mkdir(sdir.c_str(), 0777);
        for (const auto &name : mphotos) {
          const std::string src_f = mdir + "/" + name;
          const std::string dst_f = sdir + "/" + name;
          if (rename(src_f.c_str(), dst_f.c_str()) != 0) {
            std::string data;
            if (read_file(src_f, &data)) {
              write_file(dst_f, reinterpret_cast<const uint8_t *>(data.data()), data.size());
              unlink(src_f.c_str());
            }
          }
          if (std::find(photos.begin(), photos.end(), name) == photos.end()) photos.push_back(name);
        }
        if (timelapse.empty()) timelapse = m.timelapse_path;
        if (source.empty()) source = m.source_path;
        if (f3d.empty()) f3d = m.f3d_path;
        std::string marks;
        for (size_t k = 0; k < 1; k++) marks += "?";
        (void)marks;
      }
      // Update references for all merged ids using inline number lists.
      std::string in_list;
      for (size_t i = 0; i < mids.size(); i++) {
        if (i > 0) in_list += ",";
        in_list += std::to_string(mids[i]);
      }
      const std::string sid_s = std::to_string(sid);
      const char *updates[] = {
          "UPDATE print_log_entries SET archive_id = ",
          "UPDATE print_queue SET archive_id = ",
          "UPDATE library_folders SET archive_id = ",
      };
      for (const char *prefix : updates) {
        std::string sql = std::string(prefix) + sid_s + " WHERE archive_id IN (" + in_list + ");";
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) ok = false;
      }
      sqlite3_stmt *us = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE print_archives SET photos = ?1, timelapse_path = ?2, source_3mf_path = ?3, "
                                 "f3d_path = ?4 WHERE id = ?5;", -1, &us, nullptr) == SQLITE_OK) {
        std::string pjson;
        if (!photos.empty()) {
          cJSON *pa = cJSON_CreateArray();
          for (const auto &n : photos) cJSON_AddItemToArray(pa, cJSON_CreateString(n.c_str()));
          char *pr = cJSON_PrintUnformatted(pa);
          cJSON_Delete(pa);
          if (pr != nullptr) {
            pjson = pr;
            cJSON_free(pr);
          }
        }
        if (pjson.empty()) sqlite3_bind_null(us, 1);
        else sqlite3_bind_text(us, 1, pjson.c_str(), static_cast<int>(pjson.size()), SQLITE_TRANSIENT);
        if (timelapse.empty()) sqlite3_bind_null(us, 2);
        else sqlite3_bind_text(us, 2, timelapse.c_str(), -1, SQLITE_TRANSIENT);
        if (source.empty()) sqlite3_bind_null(us, 3);
        else sqlite3_bind_text(us, 3, source.c_str(), -1, SQLITE_TRANSIENT);
        if (f3d.empty()) sqlite3_bind_null(us, 4);
        else sqlite3_bind_text(us, 4, f3d.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(us, 5, sid);
        if (sqlite3_step(us) != SQLITE_DONE) ok = false;
        sqlite3_finalize(us);
      }
      std::string alias_update = "UPDATE archive_aliases SET archive_id = " + sid_s + " WHERE archive_id IN (" +
                                 in_list + ");";
      if (sqlite3_exec(db, alias_update.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) ok = false;
      for (int64_t mid : mids) {
        sqlite3_stmt *ia = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO archive_aliases (merged_archive_id, archive_id) "
                                   "VALUES (?1, ?2);", -1, &ia, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(ia, 1, mid);
          sqlite3_bind_int64(ia, 2, sid);
          if (sqlite3_step(ia) != SQLITE_DONE) ok = false;
          sqlite3_finalize(ia);
        }
      }
      std::string del_sql = "UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP, photos = NULL, "
                            "timelapse_path = NULL WHERE id IN (" + in_list + ");";
      if (sqlite3_exec(db, del_sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) ok = false;
      if (ok) {
        cJSON *mo = cJSON_CreateObject();
        cJSON_AddNumberToObject(mo, "survivor_id", static_cast<double>(sid));
        cJSON *marr = cJSON_CreateArray();
        for (int64_t mid : mids) cJSON_AddItemToArray(marr, cJSON_CreateNumber(static_cast<double>(mid)));
        cJSON_AddItemToObject(mo, "merged_ids", marr);
        cJSON_AddItemToArray(merged_out, mo);
      } else {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddNumberToObject(s, "survivor_id", static_cast<double>(sid));
        cJSON_AddStringToObject(s, "reason", "failed");
        cJSON_AddItemToArray(skipped_out, s);
      }
    }
  }
  cJSON_AddItemToObject(root, "merged", merged_out);
  cJSON_AddItemToObject(root, "skipped", skipped_out);
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_print_log_list_json(const char *search, bool has_printer, int64_t printer_id,
                               const char *created_by_username, const char *status_filter, const char *date_from,
                               const char *date_to, int limit, int offset, const char *sort_by,
                               const char *sort_dir, int64_t owner_user_id, const bam_auth_caller_t *caller,
                               int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 500 || offset < 0) return status_error(422, "Invalid request", status);
  const std::string sb = sort_by != nullptr ? sort_by : "date";
  const std::string sd = sort_dir != nullptr ? sort_dir : "desc";
  static const std::pair<const char *, const char *> kSortCols[] = {
      {"date", "COALESCE(started_at, created_at)"}, {"print_name", "print_name"}, {"printer", "printer_name"},
      {"user", "created_by_username"}, {"status", "status"}, {"duration", "duration_seconds"},
      {"completed_at", "completed_at"}, {"filament", "filament_type"}, {"filament_used", "filament_used_grams"},
      {"cost", "cost"}, {"energy", "energy_kwh"}, {"energy_cost", "energy_cost"}, {"wear_cost", "wear_cost"}};
  const char *sort_expr = nullptr;
  for (const auto &kv : kSortCols) {
    if (sb == kv.first) sort_expr = kv.second;
  }
  if (sort_expr == nullptr) {
    const std::string detail = "Cannot sort by " + py_repr_str(sb);
    return status_error(400, detail.c_str(), status);
  }
  std::string from_sql, to_sql;
  const bool has_from = date_from != nullptr && date_from[0] != '\0';
  const bool has_to = date_to != nullptr && date_to[0] != '\0';
  if (has_from && !print_log_iso_to_sql_dt(date_from, &from_sql)) return status_error(422, "Invalid request", status);
  if (has_to && !print_log_iso_to_sql_dt(date_to, &to_sql)) return status_error(422, "Invalid request", status);
  struct Bind {
    bool is_int;
    int64_t i;
    std::string s;
  };
  std::vector<Bind> binds;
  std::string where = "status != 'running'";
  if (owner_user_id != 0) {
    where += " AND created_by_id = ?";
    binds.push_back({true, owner_user_id, ""});
  }
  if (has_printer) {
    where += " AND printer_id = ?";
    binds.push_back({true, printer_id, ""});
  }
  if (created_by_username != nullptr && created_by_username[0] != '\0') {
    where += " AND created_by_username = ?";
    binds.push_back({false, 0, created_by_username});
  }
  if (status_filter != nullptr && status_filter[0] != '\0') {
    where += " AND status = ?";
    binds.push_back({false, 0, status_filter});
  }
  if (search != nullptr && search[0] != '\0') {
    where += " AND (LOWER(COALESCE(print_name, '')) LIKE LOWER(?) OR LOWER(COALESCE(notes, '')) LIKE LOWER(?))";
    const std::string pattern = "%" + std::string(search) + "%";
    binds.push_back({false, 0, pattern});
    binds.push_back({false, 0, pattern});
  }
  if (has_from) {
    where += " AND created_at >= ?";
    binds.push_back({false, 0, from_sql});
  }
  if (has_to) {
    where += " AND created_at <= ?";
    binds.push_back({false, 0, to_sql});
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(root);
      return status_error(503, kStorageNotReadyDetail, status);
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    if (!scope.unrestricted) {
      if (scope.ids.empty()) {
        where += " AND printer_id IS NULL";
      } else {
        where += " AND (printer_id IS NULL OR printer_id IN (";
        for (size_t i = 0; i < scope.ids.size(); i++) {
          if (i != 0) where += ",";
          where += "?";
          binds.push_back({true, scope.ids[i], ""});
        }
        where += "))";
      }
    }
    auto bind_all = [&binds](sqlite3_stmt *st) {
      for (size_t i = 0; i < binds.size(); i++) {
        const int idx = static_cast<int>(i) + 1;
        if (binds[i].is_int) sqlite3_bind_int64(st, idx, binds[i].i);
        else sqlite3_bind_text(st, idx, binds[i].s.c_str(), static_cast<int>(binds[i].s.size()), SQLITE_TRANSIENT);
      }
    };
    int total = 0;
    {
      const std::string csql = "SELECT COUNT(*) FROM print_log_entries WHERE " + where + ";";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, csql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        bind_all(st);
        if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
      }
    }
    cJSON *items = cJSON_CreateArray();
    std::vector<int64_t> archive_ids;
    const std::string order = "(" + std::string(sort_expr) + " IS NULL) ASC, " + sort_expr + " " +
                              (sd == "asc" ? "ASC" : "DESC") + ", id DESC";
    const std::string sql = std::string("SELECT ") + kPrintLogCols + " FROM print_log_entries WHERE " + where +
                            " ORDER BY " + order + " LIMIT ? OFFSET ?;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      bind_all(st);
      const int lip = static_cast<int>(binds.size()) + 1;
      sqlite3_bind_int(st, lip, limit);
      sqlite3_bind_int(st, lip + 1, offset);
      while (sqlite3_step(st) == SQLITE_ROW) {
        cJSON *item = print_log_entry_json_from_stmt(st);
        if (sqlite3_column_type(st, 1) != SQLITE_NULL) {
          const int64_t aid = sqlite3_column_int64(st, 1);
          if (std::find(archive_ids.begin(), archive_ids.end(), aid) == archive_ids.end()) archive_ids.push_back(aid);
        }
        if (item != nullptr) cJSON_AddItemToArray(items, item);
      }
      sqlite3_finalize(st);
    }
    cJSON *deleted = cJSON_CreateArray();
    std::vector<int64_t> deleted_ids;
    for (int64_t aid : archive_ids) {
      sqlite3_stmt *ds = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT deleted_at FROM print_archives WHERE id = ?1;", -1, &ds, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(ds, 1, aid);
        if (sqlite3_step(ds) == SQLITE_ROW && sqlite3_column_type(ds, 0) != SQLITE_NULL) deleted_ids.push_back(aid);
        sqlite3_finalize(ds);
      }
    }
    std::sort(deleted_ids.begin(), deleted_ids.end());
    for (int64_t aid : deleted_ids) cJSON_AddItemToArray(deleted, cJSON_CreateNumber(static_cast<double>(aid)));
    cJSON_AddItemToObject(root, "items", items);
    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddItemToObject(root, "deleted_archive_ids", deleted);
  }
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_print_log_patch_json(int64_t entry_id, const cJSON *body, bool can_modify_all, int64_t user_id,
                                const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  bool has_archive = false;
  int64_t archive_id = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT archive_id, created_by_id, printer_id FROM print_log_entries WHERE id = ?1 "
                               "AND status != 'running';", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to load print log entry", status);
    }
    sqlite3_bind_int64(st, 1, entry_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return status_error(404, "Print log entry not found", status);
    }
    has_archive = sqlite3_column_type(st, 0) != SQLITE_NULL;
    archive_id = sqlite3_column_int64(st, 0);
    const bool has_owner = sqlite3_column_type(st, 1) != SQLITE_NULL;
    const int64_t owner = sqlite3_column_int64(st, 1);
    const bool has_printer = sqlite3_column_type(st, 2) != SQLITE_NULL;
    const int64_t printer = sqlite3_column_int64(st, 2);
    sqlite3_finalize(st);
    if (!scope.allows_nullable(has_printer, printer)) {
      return status_error(404, "Print log entry not found", status);
    }
    if (!can_modify_all && (!has_owner || owner != user_id)) {
      return status_error(403, "You can only update your own print log entries", status);
    }
  }
  struct SetVal {
    const char *col;
    bool is_null;
    std::string text;
  };
  std::vector<SetVal> sets;
  if (const cJSON *it = cJSON_GetObjectItemCaseSensitive(body, "failure_reason")) {
    if (cJSON_IsNull(it)) {
      sets.push_back({"failure_reason", true, ""});
    } else if (!cJSON_IsString(it) || it->valuestring == nullptr) {
      return status_error(422, "Invalid request", status);
    } else {
      const std::string reason = it->valuestring;
      if (!print_log_is_failure_reason(reason)) {
        const std::string detail = "Unknown failure_reason: " + py_repr_str(reason);
        return status_error(400, detail.c_str(), status);
      }
      if (reason.empty()) sets.push_back({"failure_reason", true, ""});
      else sets.push_back({"failure_reason", false, reason});
    }
  }
  if (const cJSON *it = cJSON_GetObjectItemCaseSensitive(body, "status")) {
    if (!cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string st_value = it->valuestring;
      if (!print_log_is_status(st_value)) {
        const std::string detail = "Unknown status: " + py_repr_str(st_value);
        return status_error(400, detail.c_str(), status);
      }
      sets.push_back({"status", false, st_value});
    }
  }
  if (const cJSON *it = cJSON_GetObjectItemCaseSensitive(body, "notes")) {
    if (cJSON_IsNull(it)) {
      sets.push_back({"notes", true, ""});
    } else if (!cJSON_IsString(it) || it->valuestring == nullptr) {
      return status_error(422, "Invalid request", status);
    } else {
      const std::string trimmed = trim_copy(it->valuestring);
      if (trimmed.empty()) sets.push_back({"notes", true, ""});
      else sets.push_back({"notes", false, trimmed});
    }
  }
  if (!sets.empty()) {
    std::string sql = "UPDATE print_log_entries SET ";
    for (size_t i = 0; i < sets.size(); i++) {
      if (i > 0) sql += ", ";
      sql += std::string(sets[i].col) + " = ?" + std::to_string(i + 1);
    }
    sql += " WHERE id = ?" + std::to_string(sets.size() + 1) + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to update print log entry", status);
    }
    for (size_t i = 0; i < sets.size(); i++) {
      if (sets[i].is_null) sqlite3_bind_null(st, static_cast<int>(i) + 1);
      else sqlite3_bind_text(st, static_cast<int>(i) + 1, sets[i].text.c_str(), static_cast<int>(sets[i].text.size()),
                             SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(st, static_cast<int>(sets.size()) + 1, entry_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to update print log entry", status);
  }
  if (has_archive) print_log_mirror_latest(db, archive_id);
  sqlite3_stmt *st = nullptr;
  const std::string sql = std::string("SELECT ") + kPrintLogCols + " FROM print_log_entries WHERE id = ?1;";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update print log entry", status);
  }
  sqlite3_bind_int64(st, 1, entry_id);
  cJSON *out = nullptr;
  if (sqlite3_step(st) == SQLITE_ROW) out = print_log_entry_json_from_stmt(st);
  sqlite3_finalize(st);
  if (out == nullptr) return status_error(500, "Failed to update print log entry", status);
  if (status != nullptr) *status = 200;
  return out;
}

cJSON *bam_print_log_delete_json(int64_t entry_id, bool can_modify_all, int64_t user_id,
                                 const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT created_by_id, printer_id FROM print_log_entries WHERE id = ?1 AND "
                               "status != 'running';", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete print log entry", status);
    }
    sqlite3_bind_int64(st, 1, entry_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return status_error(404, "Print log entry not found", status);
    }
    const bool has_owner = sqlite3_column_type(st, 0) != SQLITE_NULL;
    const int64_t owner = sqlite3_column_int64(st, 0);
    const bool has_printer = sqlite3_column_type(st, 1) != SQLITE_NULL;
    const int64_t printer = sqlite3_column_int64(st, 1);
    sqlite3_finalize(st);
    if (!scope.allows_nullable(has_printer, printer)) {
      return status_error(404, "Print log entry not found", status);
    }
    if (!can_modify_all && (!has_owner || owner != user_id)) {
      return status_error(403, "You can only delete your own print log entries", status);
    }
  }
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM print_log_entries WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to delete print log entry", status);
  }
  sqlite3_bind_int64(st, 1, entry_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to delete print log entry", status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "deleted");
  cJSON_AddNumberToObject(o, "id", static_cast<double>(entry_id));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_print_log_clear_json(const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::string sql = "DELETE FROM print_log_entries WHERE status != 'running'";
  if (!scope.unrestricted) {
    if (scope.ids.empty()) {
      sql += " AND printer_id IS NULL";
    } else {
      sql += " AND (printer_id IS NULL OR printer_id IN (";
      for (size_t i = 0; i < scope.ids.size(); i++) {
        if (i != 0) sql += ",";
        sql += "?";
      }
      sql += "))";
    }
  }
  sql += ";";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to clear print log", status);
  }
  for (size_t i = 0; i < scope.ids.size() && !scope.unrestricted; i++) {
    sqlite3_bind_int64(st, static_cast<int>(i) + 1, scope.ids[i]);
  }
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  const int deleted = ok ? sqlite3_changes(db) : 0;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to clear print log", status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "deleted", deleted);
  if (status != nullptr) *status = 200;
  return o;
}

bool bam_print_log_thumbnail(int64_t entry_id, bool read_all, int64_t user_id, const bam_auth_caller_t *caller,
                             std::string *bytes, int *status) {
  if (status != nullptr) *status = 404;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    if (status != nullptr) *status = 503;
    return false;
  }
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  bool has_path = false, has_owner = false, has_printer = false;
  std::string thumb_path;
  int64_t owner = 0, printer = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT thumbnail_path, created_by_id, printer_id FROM print_log_entries WHERE id = ?1 "
                               "AND status != 'running';", -1, &st, nullptr) != SQLITE_OK) {
      return false;
    }
    sqlite3_bind_int64(st, 1, entry_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return false;
    }
    has_path = sqlite3_column_type(st, 0) != SQLITE_NULL;
    if (has_path) {
      const unsigned char *t = sqlite3_column_text(st, 0);
      thumb_path.assign(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
    }
    has_owner = sqlite3_column_type(st, 1) != SQLITE_NULL;
    owner = sqlite3_column_int64(st, 1);
    has_printer = sqlite3_column_type(st, 2) != SQLITE_NULL;
    printer = sqlite3_column_int64(st, 2);
    sqlite3_finalize(st);
  }
  if (!scope.allows_nullable(has_printer, printer)) return false;
  if (!has_path || thumb_path.empty()) return false;
  if (!read_all && (!has_owner || owner != user_id)) return false;
  struct stat sb = {};
  if (stat(full_path(thumb_path).c_str(), &sb) != 0 || !read_file(full_path(thumb_path), bytes)) {
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_log_entries SET thumbnail_path = NULL WHERE id = ?1;", -1, &up,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(up, 1, entry_id);
      sqlite3_step(up);
      sqlite3_finalize(up);
    }
    if (status != nullptr) *status = 410;
    return false;
  }
  if (status != nullptr) *status = 200;
  return true;
}

namespace {

std::string url_quote_all(const std::string &s) {
  static const char *hex = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
        c == '_' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0x0F];
    }
  }
  return out;
}

void add_project_images(cJSON *arr, const std::vector<std::string> &paths, int64_t archive_id) {
  for (const auto &path : paths) {
    const size_t slash = path.find_last_of('/');
    const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (name.empty()) continue;
    cJSON *obj = cJSON_CreateObject();
    if (obj == nullptr) continue;
    cJSON_AddStringToObject(obj, "name", name.c_str());
    cJSON_AddStringToObject(obj, "path", path.c_str());
    const std::string url =
        "/api/v1/archives/" + std::to_string(archive_id) + "/project-image/" + url_quote_all(path);
    cJSON_AddStringToObject(obj, "url", url.c_str());
    cJSON_AddItemToArray(arr, obj);
  }
}

cJSON *project_page_to_json(const bamthreemf::ProjectPage &page, int64_t archive_id) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  static const char *const kKeys[] = {
      "title",         "description",      "designer",       "designer_user_id", "license",
      "copyright",     "creation_date",    "modification_date", "origin",        "profile_title",
      "profile_description", "profile_cover", "profile_user_id", "profile_user_name",
      "design_model_id", "design_profile_id", "design_region"};
  for (const char *key : kKeys) {
    const auto it = page.fields.find(key);
    if (it != page.fields.end()) cJSON_AddStringToObject(o, key, it->second.c_str());
    else cJSON_AddNullToObject(o, key);
  }
  cJSON *model_pics = cJSON_CreateArray();
  cJSON *profile_pics = cJSON_CreateArray();
  cJSON *thumbs = cJSON_CreateArray();
  add_project_images(model_pics, page.model_pictures, archive_id);
  add_project_images(profile_pics, page.profile_pictures, archive_id);
  add_project_images(thumbs, page.thumbnails, archive_id);
  cJSON_AddItemToObject(o, "model_pictures", model_pics);
  cJSON_AddItemToObject(o, "profile_pictures", profile_pics);
  cJSON_AddItemToObject(o, "thumbnails", thumbs);
  return o;
}

bool load_archive_file_bytes_locked(int64_t archive_id, std::string *rel_path, std::vector<uint8_t> *bytes) {
  ArchiveRow a;
  {
    DbLock lock;
    if (bam_storage_db() == nullptr) return false;
    if (!load_archive_by_id_locked(archive_id, a)) return false;
  }
  if (a.file_path.empty()) return false;
  std::string raw;
  if (!read_file(full_path(a.file_path), &raw)) return false;
  if (rel_path != nullptr) *rel_path = a.file_path;
  bytes->assign(raw.begin(), raw.end());
  return true;
}

}  // namespace

cJSON *bam_archives_last_per_printer_json(int64_t owner_user_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const bool owner_filter = owner_user_id != 0;
  cJSON *arr = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    if (!scope.unrestricted && scope.ids.empty()) {
      arr = cJSON_CreateArray();
      if (arr != nullptr && status != nullptr) *status = 200;
      return arr;
    }
    std::string sql = std::string("SELECT ") + kArchiveCols +
                      " FROM print_archives a WHERE a.deleted_at IS NULL AND a.printer_id IS NOT NULL ";
    if (owner_filter) sql += "AND a.created_by_id = ?1 ";
    const std::string a_scope = scope.where_clause("a.printer_id", true);
    if (!a_scope.empty()) sql += "AND " + a_scope + " ";
    sql += "AND a.id = (SELECT b.id FROM print_archives b WHERE b.deleted_at IS NULL "
           "AND b.printer_id = a.printer_id ";
    if (owner_filter) sql += "AND b.created_by_id = ?1 ";
    const std::string b_scope = scope.where_clause("b.printer_id", true);
    if (!b_scope.empty()) sql += "AND " + b_scope + " ";
    sql += "ORDER BY COALESCE(b.started_at, b.created_at) DESC, b.id DESC LIMIT 1) ORDER BY a.printer_id ASC;";
    sqlite3_stmt *st = nullptr;
    std::vector<ArchiveRow> rows;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      if (owner_filter) sqlite3_bind_int64(st, 1, owner_user_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        ArchiveRow a;
        load_archive_row(st, a);
        rows.push_back(std::move(a));
      }
      sqlite3_finalize(st);
    }
    arr = scoped_archive_rows_json_locked(db, rows, scope);
  }
  if (arr == nullptr) return nullptr;
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_archives_project_page_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    ArchiveRow a;
    if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  }
  std::vector<uint8_t> bytes;
  if (!load_archive_file_bytes_locked(archive_id, nullptr, &bytes)) {
    return status_error(404, "Archive file not found", status);
  }
  const bamthreemf::ProjectPage page = bamthreemf::extract_project_page(bytes.data(), bytes.size());
  cJSON *o = project_page_to_json(page, archive_id);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_update_project_page_json(int64_t archive_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  {
    DbLock lock;
    ArchiveRow a;
    if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  }
  std::string rel_path;
  std::vector<uint8_t> bytes;
  if (!load_archive_file_bytes_locked(archive_id, &rel_path, &bytes)) {
    return status_error(404, "Archive file not found", status);
  }
  std::vector<uint8_t> model;
  if (!bamthreemf::extract_zip_entry_bytes(bytes.data(), bytes.size(), "3D/3dmodel.model",
                                           32 * 1024 * 1024, &model)) {
    return status_error(500, "Failed to update project page", status);
  }
  const std::string xml(reinterpret_cast<const char *>(model.data()), model.size());
  std::string updated;
  if (!bamthreemf::update_project_page_xml(xml, body, &updated)) {
    return status_error(500, "Failed to update project page", status);
  }
  std::vector<uint8_t> out_bytes;
  if (!bamthreemf::rewrite_zip_replace_entry(bytes.data(), bytes.size(), "3D/3dmodel.model",
                                             reinterpret_cast<const uint8_t *>(updated.data()), updated.size(),
                                             &out_bytes)) {
    return status_error(500, "Failed to update project page", status);
  }
  const std::string path = full_path(rel_path);
  const std::string tmp_path = path + ".tmp";
  bool written = false;
  {
    FILE *f = std::fopen(tmp_path.c_str(), "wb");
    if (f != nullptr) {
      written = out_bytes.empty() || std::fwrite(out_bytes.data(), 1, out_bytes.size(), f) == out_bytes.size();
      std::fclose(f);
    }
  }
  if (!written) {
    std::remove(tmp_path.c_str());
    return status_error(500, "Failed to update project page", status);
  }
  std::remove(path.c_str());
  if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
    std::remove(tmp_path.c_str());
    return status_error(500, "Failed to update project page", status);
  }
  const bamthreemf::ProjectPage page = bamthreemf::extract_project_page(out_bytes.data(), out_bytes.size());
  cJSON *o = project_page_to_json(page, archive_id);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

bool bam_archives_project_image(int64_t archive_id, const std::string &image_path, std::string *bytes,
                                std::string *content_type, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  {
    DbLock lock;
    ArchiveRow a;
    if (bam_storage_db() == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    if (!load_archive_by_id_locked(archive_id, a)) {
      if (status != nullptr) *status = 404;
      return false;
    }
  }
  std::vector<uint8_t> file_bytes;
  if (!load_archive_file_bytes_locked(archive_id, nullptr, &file_bytes)) {
    if (status != nullptr) *status = 410;
    return false;
  }
  std::vector<uint8_t> img;
  if (!bamthreemf::extract_zip_entry_bytes(file_bytes.data(), file_bytes.size(), image_path,
                                           16 * 1024 * 1024, &img)) {
    if (status != nullptr) *status = 404;
    return false;
  }
  bytes->assign(reinterpret_cast<const char *>(img.data()), img.size());
  std::string ext = image_path;
  const size_t dot = ext.rfind('.');
  ext = dot == std::string::npos ? "" : to_lower_ascii(ext.substr(dot + 1));
  if (ext == "png") *content_type = "image/png";
  else if (ext == "jpg" || ext == "jpeg") *content_type = "image/jpeg";
  else if (ext == "webp") *content_type = "image/webp";
  else if (ext == "gif") *content_type = "image/gif";
  else *content_type = "application/octet-stream";
  if (status != nullptr) *status = 200;
  return true;
}

namespace {

std::vector<std::string> photo_list_from_json(const std::string &raw) {
  std::vector<std::string> out;
  if (raw.empty()) return out;
  cJSON *arr = cJSON_ParseWithLength(raw.data(), raw.size());
  if (arr == nullptr) return out;
  if (cJSON_IsArray(arr)) {
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, arr) {
      if (cJSON_IsString(it) && it->valuestring != nullptr) out.push_back(it->valuestring);
    }
  }
  cJSON_Delete(arr);
  return out;
}

std::string photo_list_to_json(const std::vector<std::string> &list) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return "";
  for (const auto &name : list) cJSON_AddItemToArray(arr, cJSON_CreateString(name.c_str()));
  char *printed = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  if (printed == nullptr) return "";
  std::string out = printed;
  cJSON_free(printed);
  return out;
}

cJSON *photo_list_json_or_null(const std::vector<std::string> &list) {
  if (list.empty()) return cJSON_CreateNull();
  cJSON *arr = cJSON_CreateArray();
  for (const auto &name : list) {
    if (arr != nullptr) cJSON_AddItemToArray(arr, cJSON_CreateString(name.c_str()));
  }
  return arr;
}

bool photo_update_list_locked(sqlite3 *db, int64_t archive_id, const std::vector<std::string> &list) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE print_archives SET photos = ?1 WHERE id = ?2;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  if (list.empty()) {
    sqlite3_bind_null(st, 1);
  } else {
    const std::string text = photo_list_to_json(list);
    sqlite3_bind_text(st, 1, text.c_str(), static_cast<int>(text.size()), SQLITE_TRANSIENT);
  }
  sqlite3_bind_int64(st, 2, archive_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

std::string photo_dir_for(int64_t archive_id) {
  return "archives/" + std::to_string(archive_id) + "/photos";
}

std::string photo_extension_lower(const std::string &filename) {
  std::string base = filename;
  const size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  const size_t dot = base.rfind('.');
  if (dot == std::string::npos) return "";
  return to_lower_ascii(base.substr(dot));
}

}  // namespace

namespace {

std::string timelapse_dir_for(int64_t archive_id) {
  return "archives/" + std::to_string(archive_id) + "/timelapse";
}

std::string timelapse_safe_name(const std::string &raw) {
  std::string base = raw;
  const size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  std::string out;
  for (unsigned char c : base) {
    if (c >= 0x20 && c != 0x7F) out += static_cast<char>(c);
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
  if (out.size() > 200) out.resize(200);
  if (out.empty()) out = "timelapse.mp4";
  return out;
}

std::string timelapse_ext_lower(const std::string &filename) {
  const size_t dot = filename.rfind('.');
  return dot == std::string::npos ? "" : to_lower_ascii(filename.substr(dot));
}

std::string timelapse_content_type(const std::string &stored_path) {
  const std::string ext = timelapse_ext_lower(stored_path);
  if (ext == ".avi") return "video/x-msvideo";
  if (ext == ".mkv") return "video/x-matroska";
  return "video/mp4";
}

}  // namespace

cJSON *bam_archives_upload_timelapse_json(int64_t archive_id, const uint8_t *data, size_t len,
                                          const char *filename, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string raw_name = filename != nullptr ? filename : "";
  if (!(raw_name.size() >= 4 && raw_name.compare(raw_name.size() - 4, 4, ".mp4") == 0) &&
      !(raw_name.size() >= 4 && raw_name.compare(raw_name.size() - 4, 4, ".avi") == 0) &&
      !(raw_name.size() >= 4 && raw_name.compare(raw_name.size() - 4, 4, ".mkv") == 0)) {
    return status_error(400, "File must be a video file (.mp4, .avi, .mkv)", status);
  }
  if (data == nullptr && len > 0) return status_error(400, "Invalid request body", status);
  const std::string safe = timelapse_safe_name(raw_name);
  const std::string dir = timelapse_dir_for(archive_id);
  const std::string parent = full_path("archives/" + std::to_string(archive_id));
  mkdir(parent.c_str(), 0777);
  mkdir(full_path(dir).c_str(), 0777);
  const std::string rel = dir + "/" + safe;
  if (!write_file(full_path(rel), data, len)) return status_error(500, "Failed to attach timelapse", status);
  std::string old_path;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    old_path = a.timelapse_path;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_archives SET timelapse_path = ?1 WHERE id = ?2;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return status_error(500, "Failed to attach timelapse", status);
    }
    sqlite3_bind_text(st, 1, rel.c_str(), static_cast<int>(rel.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, archive_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to attach timelapse", status);
  }
  if (!old_path.empty() && old_path != rel) unlink(full_path(old_path).c_str());
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "attached");
  cJSON_AddStringToObject(o, "filename", safe.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

bool bam_archives_timelapse_available(int64_t archive_id, std::string *stored_filename, int64_t *mtime_out,
                                      const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 404;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  std::string rel;
  bool hidden = false;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return false;
    rel = a.timelapse_path;
    if (!rel.empty() && archive_timelapse_hidden_locked(db, a, scope)) hidden = true;
  }
  if (hidden || rel.empty()) return false;
  struct stat st = {};
  if (stat(full_path(rel).c_str(), &st) != 0) {
    if (status != nullptr) *status = 410;
    return false;
  }
  if (stored_filename != nullptr) {
    const size_t slash = rel.find_last_of('/');
    *stored_filename = slash == std::string::npos ? rel : rel.substr(slash + 1);
  }
  if (mtime_out != nullptr) *mtime_out = static_cast<int64_t>(st.st_mtime);
  if (status != nullptr) *status = 200;
  return true;
}

bool bam_archives_get_timelapse(int64_t archive_id, std::string *bytes, std::string *content_type,
                                std::string *download_filename, int64_t *mtime_out,
                                const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 404;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  std::string rel, print_name;
  bool hidden = false;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return false;
    rel = a.timelapse_path;
    print_name = a.print_name;
    if (!rel.empty() && archive_timelapse_hidden_locked(db, a, scope)) hidden = true;
  }
  if (hidden || rel.empty()) return false;
  const std::string full = full_path(rel);
  struct stat st = {};
  if (stat(full.c_str(), &st) != 0) {
    if (status != nullptr) *status = 410;
    return false;
  }
  if (!read_file(full, bytes)) {
    if (status != nullptr) *status = 410;
    return false;
  }
  if (content_type != nullptr) *content_type = timelapse_content_type(rel);
  const std::string ext_raw = timelapse_ext_lower(rel);
  const std::string ext = (ext_raw == ".mp4" || ext_raw == ".avi" || ext_raw == ".mkv") ? ext_raw : ".mp4";
  if (download_filename != nullptr) {
    *download_filename = (print_name.empty() ? std::string("timelapse") : print_name) + ext;
  }
  if (mtime_out != nullptr) *mtime_out = static_cast<int64_t>(st.st_mtime);
  if (status != nullptr) *status = 200;
  return true;
}

cJSON *bam_archives_delete_timelapse_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    if (a.timelapse_path.empty()) return status_error(404, "No timelapse attached to this archive", status);
    if (!a.timelapse_path.empty()) unlink(full_path(a.timelapse_path).c_str());
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_archives SET timelapse_path = NULL WHERE id = ?1;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return status_error(500, "Failed to delete timelapse", status);
    }
    sqlite3_bind_int64(st, 1, archive_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete timelapse", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "deleted");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_upload_photo_json(int64_t archive_id, const uint8_t *data, size_t len, const char *filename,
                                      const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string ext = photo_extension_lower(filename != nullptr ? filename : "");
  if (ext != ".jpg" && ext != ".jpeg" && ext != ".png" && ext != ".webp") {
    return status_error(400, "File must be an image (.jpg, .jpeg, .png, .webp)", status);
  }
  if (data == nullptr && len > 0) return status_error(400, "Invalid request body", status);
  const std::string dir = photo_dir_for(archive_id);
  const std::string full_dir = full_path(dir);
  const std::string parent = full_path("archives/" + std::to_string(archive_id));
  mkdir(parent.c_str(), 0777);
  mkdir(full_dir.c_str(), 0777);
  std::string stored_name = random_hex(4) + ext;
  for (int attempt = 0; attempt < 5; attempt++) {
    struct stat st = {};
    if (stat(full_path(dir + "/" + stored_name).c_str(), &st) != 0) break;
    stored_name = random_hex(4) + ext;
  }
  if (!write_file(full_path(dir + "/" + stored_name), data, len)) {
    return status_error(500, "Failed to save photo", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  bool row_found = false;
  std::vector<std::string> visible;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    row_found = true;
    std::vector<std::string> list = photo_list_from_json(a.photos);
    list.push_back(stored_name);
    if (!photo_update_list_locked(db, archive_id, list)) {
      cJSON_Delete(o);
      return status_error(500, "Failed to save photo", status);
    }
    ArchiveRow updated;
    if (load_archive_by_id_locked(archive_id, updated)) {
      visible = archive_visible_photos_locked(db, updated, scope);
    } else {
      visible = list;
    }
    cJSON_AddStringToObject(o, "status", "uploaded");
    cJSON_AddStringToObject(o, "filename", stored_name.c_str());
    cJSON_AddItemToObject(o, "photos", photo_list_json_or_null(visible));
  }
  if (!row_found) {
    cJSON_Delete(o);
    return status_error(404, "Archive not found", status);
  }
  if (status != nullptr) *status = 200;
  return o;
}

bool bam_archives_get_photo(int64_t archive_id, const std::string &filename, const bam_auth_caller_t *caller,
                            std::string *bytes, std::string *content_type, int *status) {
  if (status != nullptr) *status = 404;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  std::vector<std::string> list;
  bool hidden = false;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) {
      if (status != nullptr) *status = 503;
      return false;
    }
    list = photo_list_from_json(a.photos);
    if (std::find(list.begin(), list.end(), filename) != list.end() &&
        archive_photo_hidden_locked(db, a, scope, filename)) {
      hidden = true;
    }
  }
  if (hidden || std::find(list.begin(), list.end(), filename) == list.end()) return false;
  std::string raw;
  if (!read_file(full_path(photo_dir_for(archive_id) + "/" + filename), &raw)) return false;
  *bytes = std::move(raw);
  const std::string ext = photo_extension_lower(filename);
  if (ext == ".png") *content_type = "image/png";
  else if (ext == ".webp") *content_type = "image/webp";
  else *content_type = "image/jpeg";
  if (status != nullptr) *status = 200;
  return true;
}

cJSON *bam_archives_delete_photo_json(int64_t archive_id, const std::string &filename,
                                      const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<std::string> list;
  std::vector<std::string> visible;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    ArchiveRow a;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    list = photo_list_from_json(a.photos);
    const auto it = std::find(list.begin(), list.end(), filename);
    if (it == list.end() || archive_photo_hidden_locked(db, a, scope, filename)) {
      return status_error(404, "Photo not found", status);
    }
    list.erase(it);
    unlink(full_path(photo_dir_for(archive_id) + "/" + filename).c_str());
    if (!photo_update_list_locked(db, archive_id, list)) {
      return status_error(500, "Failed to delete photo", status);
    }
    ArchiveRow updated;
    if (load_archive_by_id_locked(archive_id, updated)) {
      visible = archive_visible_photos_locked(db, updated, scope);
    } else {
      visible = list;
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "deleted");
  cJSON_AddItemToObject(o, "photos", photo_list_json_or_null(visible));
  if (status != nullptr) *status = 200;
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

cJSON *bam_archives_update_json(int64_t archive_id, const cJSON *body, const bam_auth_caller_t *caller,
                                int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  ArchiveRow a;
  ArchiveRow orig;
  PrinterScopeFilter scope;
  {
    DbLock lock;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    orig = a;
    scope.load_locked(caller);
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
      if ((!orig.has_printer || a.printer_id != orig.printer_id) && !scope.allows_id(a.printer_id)) {
        return status_error(404, "Printer not found", status);
      }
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
  return bam_archives_get_scoped_json(archive_id, caller, status);
}

cJSON *bam_archives_favorite_json(int64_t archive_id, const bam_auth_caller_t *caller, int *status) {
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
  return bam_archives_get_scoped_json(archive_id, caller, status);
}

cJSON *bam_archives_delete_json(int64_t archive_id, bool purge_stats, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  ArchiveRow a;
  {
    DbLock lock;
    if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
    sqlite3 *db = bam_storage_db();
    // #1734: an in-flight print needs its backing archive to stay around.
    int64_t printing = 0;
    {
      sqlite3_stmt *q = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM print_queue WHERE archive_id = ?1 AND status = 'printing';", -1,
                             &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, archive_id);
        if (sqlite3_step(q) == SQLITE_ROW) printing = sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
      }
    }
    if (printing > 0) {
      char msg[192];
      snprintf(msg, sizeof(msg),
               "Cannot delete archive - %lld related queue item(s) are currently printing. Stop the print first, "
               "then retry.",
               static_cast<long long>(printing));
      return status_error(409, msg, status);
    }
    // Both delete paths cascade to related print_queue rows (#1734): hard
    // delete via FK ON DELETE CASCADE upstream / explicit delete here because
    // SQLite FKs are off; soft delete via _delete_related_queue_items.
    {
      sqlite3_stmt *dq = nullptr;
      if (sqlite3_prepare_v2(db, "DELETE FROM print_queue WHERE archive_id = ?1;", -1, &dq, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(dq, 1, archive_id);
        sqlite3_step(dq);
        sqlite3_finalize(dq);
      }
    }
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


// ---- tags + archive purge ---------------------------------------------------

cJSON *bam_archives_tags_list_json(int64_t owner_filter, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (owner_filter < 0) {
    if (status != nullptr) *status = 200;
    cJSON *empty = cJSON_CreateArray();
    return empty;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::string sql = "SELECT tags FROM print_archives WHERE tags IS NOT NULL AND deleted_at IS NULL";
  if (owner_filter > 0) sql += " AND created_by_id = " + std::to_string(owner_filter);
  const std::string scope_clause = scope.archive_where_clause("", true);
  if (!scope_clause.empty()) sql += " AND " + scope_clause;
  sql += " ORDER BY id;";
  std::vector<std::string> names;
  std::vector<int64_t> counts;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      const std::string raw = col_text(st, 0);
      for (const auto &tag : split_archive_tags(raw)) {
        size_t i = 0;
        for (; i < names.size(); i++) {
          if (names[i] == tag) break;
        }
        if (i == names.size()) {
          names.push_back(tag);
          counts.push_back(0);
        }
        counts[i]++;
      }
    }
    sqlite3_finalize(st);
  }
  std::vector<size_t> order(names.size());
  for (size_t i = 0; i < order.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    if (counts[a] != counts[b]) return counts[a] > counts[b];
    return to_lower_ascii(names[a]) < to_lower_ascii(names[b]);
  });
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (size_t idx : order) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) continue;
    cJSON_AddStringToObject(o, "name", names[idx].c_str());
    cJSON_AddNumberToObject(o, "count", static_cast<double>(counts[idx]));
    cJSON_AddItemToArray(arr, o);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_archives_tags_rename_json(const char *old_tag, const char *new_name, const bam_auth_caller_t *caller,
                                     int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string old_s = old_tag != nullptr ? old_tag : "";
  const std::string new_s = new_name != nullptr ? new_name : "";
  if (new_s.empty()) return status_error(400, "new_name is required", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  int64_t affected = 0;
  if (old_s != new_s) {
    std::vector<std::pair<int64_t, std::string>> updates;
    std::string sel_sql =
        "SELECT id, tags FROM print_archives WHERE tags IS NOT NULL AND deleted_at IS NULL";
    const std::string scope_clause = scope.archive_where_clause("", true);
    if (!scope_clause.empty()) sel_sql += " AND " + scope_clause;
    sel_sql += " ORDER BY id;";
    sqlite3_stmt *sel = nullptr;
    if (sqlite3_prepare_v2(db, sel_sql.c_str(), -1, &sel, nullptr) == SQLITE_OK) {
      while (sqlite3_step(sel) == SQLITE_ROW) {
        const int64_t id = sqlite3_column_int64(sel, 0);
        const std::vector<std::string> tokens = split_archive_tags(col_text(sel, 1));
        bool has = false;
        for (const auto &tk : tokens) {
          if (tk == old_s) {
            has = true;
            break;
          }
        }
        if (!has) continue;
        std::vector<std::string> out;
        for (const auto &tk : tokens) {
          const std::string replaced = tk == old_s ? new_s : tk;
          bool dup = false;
          for (const auto &seen : out) {
            if (seen == replaced) {
              dup = true;
              break;
            }
          }
          if (!dup) out.push_back(replaced);
        }
        std::string joined;
        for (const auto &tk : out) {
          if (!joined.empty()) joined += ", ";
          joined += tk;
        }
        updates.emplace_back(id, joined);
      }
      sqlite3_finalize(sel);
    }
    if (!updates.empty()) {
      if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to rename tag", status);
      bool failed = false;
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE print_archives SET tags = ?1 WHERE id = ?2;", -1, &up, nullptr) != SQLITE_OK) {
        failed = true;
      } else {
        for (const auto &u : updates) {
          sqlite3_reset(up);
          sqlite3_clear_bindings(up);
          sqlite3_bind_text(up, 1, u.second.c_str(), -1, SQLITE_TRANSIENT);
          sqlite3_bind_int64(up, 2, u.first);
          if (sqlite3_step(up) != SQLITE_DONE) {
            failed = true;
            break;
          }
        }
        sqlite3_finalize(up);
      }
      if (failed || !exec_sql_locked("COMMIT;")) {
        exec_sql_locked("ROLLBACK;");
        return status_error(500, "Failed to rename tag", status);
      }
      affected = static_cast<int64_t>(updates.size());
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddNumberToObject(o, "affected", static_cast<double>(affected));
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_tags_delete_json(const char *tag_name, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string tag_s = tag_name != nullptr ? tag_name : "";
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::vector<std::pair<int64_t, std::string>> updates;
  std::vector<int64_t> cleared;
  std::string sel_sql = "SELECT id, tags FROM print_archives WHERE tags IS NOT NULL AND deleted_at IS NULL";
  const std::string scope_clause = scope.archive_where_clause("", true);
  if (!scope_clause.empty()) sel_sql += " AND " + scope_clause;
  sel_sql += " ORDER BY id;";
  sqlite3_stmt *sel = nullptr;
  if (sqlite3_prepare_v2(db, sel_sql.c_str(), -1, &sel, nullptr) == SQLITE_OK) {
    while (sqlite3_step(sel) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(sel, 0);
      const std::vector<std::string> tokens = split_archive_tags(col_text(sel, 1));
      bool has = false;
      for (const auto &tk : tokens) {
        if (tk == tag_s && !tag_s.empty()) {
          has = true;
          break;
        }
      }
      if (!has) continue;
      std::string joined;
      for (const auto &tk : tokens) {
        if (tk == tag_s) continue;
        if (!joined.empty()) joined += ", ";
        joined += tk;
      }
      if (joined.empty()) cleared.push_back(id);
      else updates.emplace_back(id, joined);
    }
    sqlite3_finalize(sel);
  }
  const int64_t affected = static_cast<int64_t>(updates.size() + cleared.size());
  if (affected > 0) {
    if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to delete tag", status);
    bool failed = false;
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_archives SET tags = ?1 WHERE id = ?2;", -1, &up, nullptr) != SQLITE_OK) {
      failed = true;
    } else {
      for (const auto &u : updates) {
        sqlite3_reset(up);
        sqlite3_clear_bindings(up);
        sqlite3_bind_text(up, 1, u.second.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(up, 2, u.first);
        if (sqlite3_step(up) != SQLITE_DONE) {
          failed = true;
          break;
        }
      }
      if (!failed) {
        for (int64_t id : cleared) {
          sqlite3_reset(up);
          sqlite3_clear_bindings(up);
          sqlite3_bind_null(up, 1);
          sqlite3_bind_int64(up, 2, id);
          if (sqlite3_step(up) != SQLITE_DONE) {
            failed = true;
            break;
          }
        }
      }
      sqlite3_finalize(up);
    }
    if (failed || !exec_sql_locked("COMMIT;")) {
      exec_sql_locked("ROLLBACK;");
      return status_error(500, "Failed to delete tag", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddNumberToObject(o, "affected", static_cast<double>(affected));
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_purge_preview_json(int older_than_days, bool purge_stats, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (older_than_days < 1 || older_than_days > 3650) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const std::string modifier = "-" + std::to_string(older_than_days) + " days";
  const std::string last = "COALESCE(completed_at, started_at, created_at)";
  const std::string clause = last + " < datetime('now', ?1) AND COALESCE(is_favorite, 0) = 0" +
                             (purge_stats ? "" : " AND deleted_at IS NULL");
  int64_t count = 0, total_bytes = 0;
  {
    const std::string sql =
        "SELECT COUNT(*), COALESCE(SUM(file_size), 0) FROM print_archives WHERE " + clause + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, modifier.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) {
        count = sqlite3_column_int64(st, 0);
        total_bytes = sqlite3_column_int64(st, 1);
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *samples = cJSON_CreateArray();
  {
    const std::string sql = "SELECT filename FROM print_archives WHERE " + clause + " ORDER BY " + last +
                            ", id LIMIT 5;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, modifier.c_str(), -1, SQLITE_TRANSIENT);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::string fn = col_text(st, 0);
        cJSON_AddItemToArray(samples, cJSON_CreateString(fn.c_str()));
      }
      sqlite3_finalize(st);
    }
  }
  int64_t favorites_kept = 0;
  {
    const std::string kept_clause = last + " < datetime('now', ?1) AND COALESCE(is_favorite, 0) <> 0" +
                                    (purge_stats ? "" : " AND deleted_at IS NULL");
    const std::string sql = "SELECT COUNT(*) FROM print_archives WHERE " + kept_clause + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, modifier.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) favorites_kept = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    if (samples != nullptr) cJSON_Delete(samples);
    return nullptr;
  }
  cJSON_AddNumberToObject(o, "count", static_cast<double>(count));
  cJSON_AddNumberToObject(o, "total_bytes", static_cast<double>(total_bytes));
  cJSON_AddItemToObject(o, "sample_filenames", samples);
  cJSON_AddNumberToObject(o, "older_than_days", older_than_days);
  cJSON_AddNumberToObject(o, "favorites_kept", static_cast<double>(favorites_kept));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_purge_execute_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *days_j = field(body, "older_than_days");
  if (!is_int_json(days_j)) return status_error(422, "Invalid request", status);
  const int64_t days = static_cast<int64_t>(days_j->valuedouble);
  if (days < 1 || days > 3650) return status_error(422, "Invalid request", status);
  bool purge_stats = false;
  if (const cJSON *ps = field(body, "purge_stats")) {
    if (!cJSON_IsBool(ps)) return status_error(422, "Invalid request", status);
    purge_stats = cJSON_IsTrue(ps);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const std::string modifier = "-" + std::to_string(days) + " days";
  const std::string last = "COALESCE(completed_at, started_at, created_at)";
  const std::string clause = last + " < datetime('now', ?1) AND COALESCE(is_favorite, 0) = 0" +
                             (purge_stats ? "" : " AND deleted_at IS NULL");
  std::vector<int64_t> ids;
  {
    const std::string sql = "SELECT id FROM print_archives WHERE " + clause + " ORDER BY id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, modifier.c_str(), -1, SQLITE_TRANSIENT);
      while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
  }
  int64_t deleted = 0;
  std::vector<std::pair<std::string, std::string>> unlink_paths;
  if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to purge archives", status);
  bool failed = false;
  for (int64_t aid : ids) {
    // Skip archives with a print currently running on a related queue item.
    int64_t printing = 0;
    {
      sqlite3_stmt *q = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM print_queue WHERE archive_id = ?1 AND status = 'printing';",
                             -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(q, 1, aid);
        if (sqlite3_step(q) == SQLITE_ROW) printing = sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
      }
    }
    if (printing > 0) continue;
    std::string fp, tp;
    {
      sqlite3_stmt *r = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT file_path, thumbnail_path FROM print_archives WHERE id = ?1;", -1, &r,
                             nullptr) != SQLITE_OK) {
        failed = true;
        break;
      }
      sqlite3_bind_int64(r, 1, aid);
      if (sqlite3_step(r) != SQLITE_ROW) {
        sqlite3_finalize(r);
        continue;
      }
      bool hfp = false, htp = false;
      fp = col_opt_text(r, 0, &hfp);
      tp = col_opt_text(r, 1, &htp);
      sqlite3_finalize(r);
    }
    const std::string queue_sql = "DELETE FROM print_queue WHERE archive_id = " + std::to_string(aid) + ";";
    const std::string archive_sql =
        purge_stats ? "DELETE FROM print_archives WHERE id = " + std::to_string(aid) + ";"
                    : "UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = " + std::to_string(aid) + ";";
    if (!exec_sql_locked(queue_sql.c_str()) || !exec_sql_locked(archive_sql.c_str())) {
      failed = true;
      break;
    }
    deleted++;
    if (!fp.empty() || !tp.empty()) unlink_paths.emplace_back(fp, tp);
  }
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    return status_error(500, "Failed to purge archives", status);
  }
  for (const auto &u : unlink_paths) {
    if (!u.first.empty()) unlink(full_path(u.first).c_str());
    if (!u.second.empty()) unlink(full_path(u.second).c_str());
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddNumberToObject(o, "deleted", static_cast<double>(deleted));
    cJSON_AddBoolToObject(o, "purge_stats", purge_stats);
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_purge_settings_get_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddBoolToObject(o, "enabled", archive_bool_setting("archive_auto_purge_enabled", false));
  cJSON_AddNumberToObject(o, "days", archive_int_setting("archive_auto_purge_days", 365, 7, 3650));
  cJSON_AddBoolToObject(o, "purge_stats", archive_bool_setting("archive_auto_purge_stats", false));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_purge_settings_put_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  bool enabled = false;
  if (const cJSON *it = field(body, "enabled")) {
    if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
    enabled = cJSON_IsTrue(it);
  }
  int64_t days = 365;
  if (const cJSON *it = field(body, "days")) {
    if (!is_int_json(it)) return status_error(422, "Invalid request", status);
    days = static_cast<int64_t>(it->valuedouble);
    if (days < 7 || days > 3650) return status_error(422, "Invalid request", status);
  }
  bool purge_stats = false;
  if (const cJSON *it = field(body, "purge_stats")) {
    if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
    purge_stats = cJSON_IsTrue(it);
  }
  {
    DbLock lock;
    if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (!setting_set_locked("archive_auto_purge_enabled", enabled ? "true" : "false") ||
        !setting_set_locked("archive_auto_purge_days", std::to_string(days)) ||
        !setting_set_locked("archive_auto_purge_stats", purge_stats ? "true" : "false")) {
      return status_error(500, "Failed to save purge settings", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddBoolToObject(o, "enabled", enabled);
    cJSON_AddNumberToObject(o, "days", static_cast<double>(days));
    cJSON_AddBoolToObject(o, "purge_stats", purge_stats);
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}


}  // extern "C"

namespace {

struct ConfirmArchive {
  int64_t id = 0;
  std::string print_name, filename, user_verdict, user_verdict_source, user_verdict_at,
      confirm_token, confirm_token_used_at;
};

struct ConfirmRun {
  int64_t id = 0, archive_id = 0;
  std::string user_verdict, user_verdict_source, user_verdict_at, confirm_token, confirm_token_used_at;
};

bool confirm_load_archive(sqlite3 *db, int64_t id, ConfirmArchive *out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT id, print_name, filename, user_verdict, user_verdict_source, user_verdict_at, "
                         "confirm_token, confirm_token_used_at FROM print_archives WHERE id = ?1 LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    ConfirmArchive a;
    a.id = sqlite3_column_int64(st, 0);
    a.print_name = col_str(st, 1);
    a.filename = col_str(st, 2);
    a.user_verdict = col_str(st, 3);
    a.user_verdict_source = col_str(st, 4);
    a.user_verdict_at = col_str(st, 5);
    a.confirm_token = col_str(st, 6);
    a.confirm_token_used_at = col_str(st, 7);
    *out = std::move(a);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool confirm_load_run(sqlite3 *db, int64_t id, ConfirmRun *out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT id, archive_id, user_verdict, user_verdict_source, user_verdict_at, "
                         "confirm_token, confirm_token_used_at FROM print_log_entries WHERE id = ?1 LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    ConfirmRun r;
    r.id = sqlite3_column_int64(st, 0);
    r.archive_id = sqlite3_column_type(st, 1) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 1);
    r.user_verdict = col_str(st, 2);
    r.user_verdict_source = col_str(st, 3);
    r.user_verdict_at = col_str(st, 4);
    r.confirm_token = col_str(st, 5);
    r.confirm_token_used_at = col_str(st, 6);
    *out = std::move(r);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool confirm_latest_run(sqlite3 *db, int64_t archive_id, ConfirmRun *out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT id FROM print_log_entries WHERE archive_id = ?1 AND status != 'running' "
                         "ORDER BY started_at DESC, id DESC LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, archive_id);
  bool found = false;
  int64_t run_id = 0;
  if (sqlite3_step(st) == SQLITE_ROW) {
    run_id = sqlite3_column_int64(st, 0);
    found = true;
  }
  sqlite3_finalize(st);
  return found && confirm_load_run(db, run_id, out);
}

bool confirm_find_holder(sqlite3 *db, const std::string &token, ConfirmArchive *archive, ConfirmRun *run,
                         bool *has_run) {
  *has_run = false;
  if (token.empty()) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT id FROM print_log_entries WHERE confirm_token = ?1 AND status != 'running' "
                         "LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
  bool run_found = sqlite3_step(st) == SQLITE_ROW;
  const int64_t run_id = run_found ? sqlite3_column_int64(st, 0) : 0;
  sqlite3_finalize(st);
  if (run_found) {
    ConfirmRun r;
    if (!confirm_load_run(db, run_id, &r) || r.archive_id <= 0) return false;
    if (!confirm_load_archive(db, r.archive_id, archive)) return false;
    *run = std::move(r);
    *has_run = true;
    return true;
  }
  if (sqlite3_prepare_v2(db, "SELECT id FROM print_archives WHERE confirm_token = ?1 LIMIT 1;", -1, &st,
                         nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
  const bool archive_found = sqlite3_step(st) == SQLITE_ROW;
  const int64_t archive_id = archive_found ? sqlite3_column_int64(st, 0) : 0;
  sqlite3_finalize(st);
  return archive_found && confirm_load_archive(db, archive_id, archive);
}

std::string confirm_now_sql() {
  time_t now = time(nullptr);
  struct tm tmv = {};
  gmtime_r(&now, &tmv);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  return buf;
}

bool confirm_format_when(const std::string &raw, std::string *out) {
  if (raw.size() < 16) return false;
  std::string s = raw.substr(0, 16);
  if (s[10] == 'T') s[10] = ' ';
  const int digit_pos[] = {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15};
  for (int i : digit_pos) {
    if (s[static_cast<size_t>(i)] < '0' || s[static_cast<size_t>(i)] > '9') return false;
  }
  if (s[4] != '-' || s[7] != '-' || s[10] != ' ' || s[13] != ':') return false;
  *out = s + " UTC";
  return true;
}

std::string confirm_html_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#x27;"; break;
      default: out += c; break;
    }
  }
  return out;
}

std::string confirm_page(const std::string &glyph, const std::string &heading, const std::string &body) {
  return "<!doctype html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>"
         "<title>Bambuddy</title></head>"
         "<body style='font-family: system-ui, sans-serif; background:#1a1d21; color:#fff; display:flex;"
         " align-items:center; justify-content:center; min-height:90vh; margin:0'>"
         "<div style='text-align:center; padding:0 1.5rem; max-width:32rem'>"
         "<div style='font-size:3rem'>" +
         glyph + "</div><h2>" + heading + "</h2>" + body + "</div></body></html>";
}

std::string confirm_display_name(const ConfirmArchive &archive) {
  return !archive.print_name.empty() ? archive.print_name : archive.filename;
}

std::string confirm_already_answered_html(sqlite3 *db, const ConfirmArchive &archive, const ConfirmRun *run) {
  const std::string name = confirm_html_escape(confirm_display_name(archive));
  const std::string &verdict = run != nullptr ? run->user_verdict : archive.user_verdict;
  const std::string &source = run != nullptr ? run->user_verdict_source : archive.user_verdict_source;
  std::string used_at = run != nullptr ? run->user_verdict_at : archive.user_verdict_at;
  if (used_at.empty()) used_at = run != nullptr ? run->confirm_token_used_at : archive.confirm_token_used_at;
  std::string when;
  const bool has_when = confirm_format_when(used_at, &when);
  std::string how;
  if (source == "dialog") how = "in the app";
  else if (source == "link") how = "with a one-tap link";
  else if (source == "plate_clear") how = "automatically when the print plate was cleared";
  else if (source == "printer_card") how = "from the printer card";
  else if (source == "api") how = "through the API";
  else if (source == "reaction") how = "with a reaction in chat";
  std::string label;
  if (verdict == "good") label = "Good part";
  else if (verdict == "reject") label = "Rejected";
  std::string recorded;
  if (!label.empty()) {
    recorded = "Recorded as <strong>" + label + "</strong>";
    if (!how.empty()) recorded += " " + how;
    if (has_when) recorded += " on " + when;
    recorded += ".";
  } else {
    recorded = "This prompt was already answered and the verdict has since been cleared.";
  }
  std::string raw;
  std::string base;
  if (setting_get_locked("external_url", raw) && !raw.empty()) {
    base = raw;
  } else {
    const char *env = getenv("APP_URL");
    base = (env != nullptr && *env != '\0') ? env : "http://localhost:5173";
  }
  while (!base.empty() && base.back() == '/') base.pop_back();
  std::string link = base + "/archives?confirm=" + std::to_string(archive.id);
  if (run != nullptr) link += "&run=" + std::to_string(run->id);
  const std::string glyph = verdict == "good" ? "&#10003;" : (verdict == "reject" ? "&#10007;" : "&#8505;");
  const std::string body = "<p style='color:#9ca3af'>" + name + "</p>" +
                           "<p style='color:#9ca3af'>" + recorded + "</p>" +
                           "<p><a style='color:#00ae42' href='" + confirm_html_escape(link) +
                           "'>Open this print in Bambuddy</a> to change it.</p>";
  return confirm_page(glyph, "Already answered", body);
}

std::string confirm_prompt_html(const ConfirmArchive &archive, const std::string &verdict, bool tap,
                                bool unattended) {
  const std::string name = confirm_html_escape(confirm_display_name(archive));
  const std::string raw_label = verdict == "good" ? "Good part" : "Rejected";
  const std::string label = confirm_html_escape(raw_label);
  const std::string form =
      "<form method='post' id='confirm-form'>"
      "<button type='submit' style='font: inherit; font-size:1.1rem; padding:0.9rem 2rem;"
      " border:0; border-radius:0.5rem; background:#00ae42; color:#fff'>Yes, record it</button></form>";
  const std::string script =
      tap && !unattended ? "<script>document.getElementById('confirm-form').submit();</script>" : "";
  const std::string body = "<p style='color:#9ca3af'>" + name + "</p>" +
                           "<p style='color:#9ca3af'>Record this print as <strong>" + label +
                           "</strong>?</p>" + form + script;
  return confirm_page("&#63;", "Confirm this outcome", body);
}

bool confirm_record_verdict(sqlite3 *db, const ConfirmArchive &archive, const ConfirmRun *target,
                            const ConfirmRun *latest, bool has_latest, const std::string &verdict) {
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
  const std::string now = confirm_now_sql();
  bool ok = true;
  if (target != nullptr) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE print_log_entries SET user_verdict = ?1, user_verdict_source = 'link', "
                           "user_verdict_at = ?2, confirm_token_used_at = CASE WHEN confirm_token IS NOT NULL AND "
                           "confirm_token != '' AND confirm_token_used_at IS NULL THEN ?2 ELSE confirm_token_used_at "
                           "END WHERE id = ?3;",
                           -1, &st, nullptr) != SQLITE_OK) {
      ok = false;
    } else {
      sqlite3_bind_text(st, 1, verdict.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, now.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 3, target->id);
      if (sqlite3_step(st) != SQLITE_DONE) ok = false;
      sqlite3_finalize(st);
    }
  }
  const bool touch_archive = target == nullptr || !has_latest || latest->id == target->id;
  if (ok && touch_archive) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE print_archives SET user_verdict = ?1, user_verdict_source = 'link', "
                           "user_verdict_at = ?2, confirm_token_used_at = CASE WHEN confirm_token IS NOT NULL AND "
                           "confirm_token != '' AND confirm_token_used_at IS NULL THEN ?2 ELSE confirm_token_used_at "
                           "END WHERE id = ?3;",
                           -1, &st, nullptr) != SQLITE_OK) {
      ok = false;
    } else {
      sqlite3_bind_text(st, 1, verdict.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, now.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 3, archive.id);
      if (sqlite3_step(st) != SQLITE_DONE) ok = false;
      sqlite3_finalize(st);
    }
  }
  if (!ok) {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    return false;
  }
  if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    return false;
  }
  return true;
}

}  // namespace

BamConfirmResponse bam_archives_confirm_handle(const std::string &token, const std::string &verdict, bool is_post,
                                               bool tap, bool unattended) {
  BamConfirmResponse res;
  if (!s_initialized) {
    res.status = 503;
    res.body = kStorageNotReadyDetail;
    return res;
  }
  if (verdict != "good" && verdict != "reject") {
    res.status = 400;
    res.body = "Verdict must be 'good' or 'reject'";
    return res;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    res.status = 503;
    res.body = kStorageNotReadyDetail;
    return res;
  }
  ConfirmArchive archive;
  ConfirmRun holder_run;
  bool has_run = false;
  if (!confirm_find_holder(db, token, &archive, &holder_run, &has_run)) {
    res.status = 404;
    res.body = "Confirmation link is invalid or was already used";
    return res;
  }
  const std::string &used_at = has_run ? holder_run.confirm_token_used_at : archive.confirm_token_used_at;
  if (!used_at.empty()) {
    res.status = 200;
    res.html = true;
    res.body = confirm_already_answered_html(db, archive, has_run ? &holder_run : nullptr);
    return res;
  }
  if (!is_post) {
    res.status = 200;
    res.html = true;
    res.body = confirm_prompt_html(archive, verdict, tap, unattended);
    return res;
  }
  ConfirmRun latest;
  const bool has_latest = confirm_latest_run(db, archive.id, &latest);
  const ConfirmRun *target = has_run ? &holder_run : (has_latest ? &latest : nullptr);
  if (!confirm_record_verdict(db, archive, target, has_latest ? &latest : nullptr, has_latest, verdict)) {
    res.status = 500;
    res.body = "Failed to record verdict";
    return res;
  }
  const std::string label = verdict == "good" ? "Good part" : "Rejected";
  const std::string glyph = verdict == "good" ? "&#10003;" : "&#10007;";
  const std::string name = confirm_html_escape(confirm_display_name(archive));
  res.status = 200;
  res.html = true;
  res.body = confirm_page(glyph, label,
                          "<p style='color:#9ca3af'>" + name + "</p>"
                          "<p style='color:#9ca3af'>Saved &mdash; you can close this page.</p>");
  return res;
}

int64_t bam_archives_alias_target(int64_t merged_archive_id) {
  if (!s_initialized) return 0;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return 0;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT archive_id FROM archive_aliases WHERE merged_archive_id = ?1 LIMIT 1;", -1, &st,
                         nullptr) != SQLITE_OK) {
    return 0;
  }
  sqlite3_bind_int64(st, 1, merged_archive_id);
  int64_t target = 0;
  if (sqlite3_step(st) == SQLITE_ROW) target = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return target;
}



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

cJSON *bam_archives_delete_impact_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT COUNT(*), COALESCE(SUM(CASE WHEN status = 'printing' THEN 1 ELSE 0 END), 0) "
                         "FROM print_queue WHERE archive_id = ?1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to read delete impact", status);
  }
  sqlite3_bind_int64(st, 1, archive_id);
  int64_t total = 0, printing = 0;
  if (sqlite3_step(st) == SQLITE_ROW) {
    total = sqlite3_column_int64(st, 0);
    printing = sqlite3_column_int64(st, 1);
  }
  sqlite3_finalize(st);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "related_queue_items", static_cast<double>(total));
  cJSON_AddNumberToObject(o, "currently_printing", static_cast<double>(printing));
  if (status != nullptr) *status = 200;
  return o;
}

namespace {
std::string dup_iso(const std::string &s) {
  std::string out = s;
  const size_t sp = out.find(' ');
  if (sp != std::string::npos) out[sp] = 'T';
  return out;
}
std::string dup_col(sqlite3_stmt *st, int i, bool *has = nullptr) {
  const bool present = sqlite3_column_type(st, i) != SQLITE_NULL;
  if (has != nullptr) *has = present;
  if (!present) return "";
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? reinterpret_cast<const char *>(t) : "";
}
void dup_add_id(cJSON *arr, int64_t id, const std::string &print_name, bool has_name, const std::string &filename,
                const std::string &created_at, const char *match_type) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(id));
  if (has_name) cJSON_AddStringToObject(o, "print_name", print_name.c_str());
  else cJSON_AddNullToObject(o, "print_name");
  cJSON_AddStringToObject(o, "created_at", dup_iso(created_at).c_str());
  cJSON_AddStringToObject(o, "match_type", match_type);
  (void)filename;
  cJSON_AddItemToArray(arr, o);
}
}  // namespace

cJSON *bam_archives_duplicates_json(int64_t archive_id, int64_t owner_user_id, const bam_auth_caller_t *caller,
                                    int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::string ref_hash, ref_name;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT content_hash, print_name FROM print_archives WHERE id = ?1;", -1, &st,
                           nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to read archive", status);
    }
    sqlite3_bind_int64(st, 1, archive_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return status_error(404, "Archive not found", status);
    }
    ref_hash = dup_col(st, 0);
    ref_name = dup_col(st, 1);
    sqlite3_finalize(st);
  }
  cJSON *arr = cJSON_CreateArray();
  std::set<int64_t> seen;
  const std::string owner_sql = owner_user_id > 0 ? " AND created_by_id = ?" : "";
  const std::string scope_sql = scope.where_clause("printer_id", false);
  const std::string scope_and = scope_sql.empty() ? "" : " AND " + scope_sql;
  auto run_group = [&](const std::string &where, const std::vector<std::pair<int, std::string>> &binds,
                       const char *match_type) {
    const std::string sql = "SELECT id, print_name, created_at FROM print_archives WHERE " + where +
                            " AND id != ? AND deleted_at IS NULL" + owner_sql + scope_and +
                            " ORDER BY created_at DESC LIMIT 10;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
    int idx = 1;
    for (const auto &b : binds) {
      if (b.first == 0) sqlite3_bind_text(st, idx, b.second.c_str(), -1, SQLITE_TRANSIENT);
      else sqlite3_bind_int64(st, idx, std::stoll(b.second));
      idx++;
    }
    sqlite3_bind_int64(st, idx++, archive_id);
    if (owner_user_id > 0) sqlite3_bind_int64(st, idx, owner_user_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st, 0);
      if (!seen.insert(id).second) continue;
      bool has_name = false;
      const std::string nm = dup_col(st, 1, &has_name);
      dup_add_id(arr, id, nm, has_name, "", dup_col(st, 2), match_type);
    }
    sqlite3_finalize(st);
  };
  if (!ref_hash.empty()) run_group("content_hash = ?", {{0, ref_hash}}, "exact");
  if (!ref_name.empty()) {
    if (!ref_hash.empty()) run_group("print_name LIKE ? AND content_hash = ?", {{0, ref_name}, {0, ref_hash}}, "similar");
    else run_group("print_name LIKE ?", {{0, ref_name}}, "similar");
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) { cJSON_Delete(arr); return nullptr; }
  cJSON_AddItemToObject(o, "duplicates", arr);
  cJSON_AddNumberToObject(o, "count", static_cast<double>(cJSON_GetArraySize(arr)));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_similar_json(int64_t archive_id, int64_t owner_user_id, int64_t limit,
                                 const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::string ref_hash, ref_name, ref_filament;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT content_hash, print_name, filament_type FROM print_archives WHERE id = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to read archive", status);
    }
    sqlite3_bind_int64(st, 1, archive_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
      sqlite3_finalize(st);
      return status_error(404, "Archive not found", status);
    }
    ref_hash = dup_col(st, 0);
    ref_name = dup_col(st, 1);
    ref_filament = dup_col(st, 2);
    sqlite3_finalize(st);
  }
  cJSON *arr = cJSON_CreateArray();
  std::set<int64_t> seen;
  const std::string owner_sql = owner_user_id > 0 ? " AND created_by_id = ?" : "";
  const std::string scope_sql = scope.where_clause("printer_id", false);
  const std::string scope_and = scope_sql.empty() ? "" : " AND " + scope_sql;
  auto run_group = [&](const std::string &col, const std::string &val, const std::string &op, int score,
                       const std::string &reason) {
    const int64_t remaining = limit >= 0 ? limit - cJSON_GetArraySize(arr) : -1;
    if (limit >= 0 && remaining <= 0) return;
    const std::string sql = "SELECT id, print_name, filename, status, created_at FROM print_archives WHERE " + col +
                            op + "? AND id != ? AND deleted_at IS NULL" + owner_sql + scope_and +
                            " ORDER BY created_at DESC LIMIT ?;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return;
    int idx = 1;
    sqlite3_bind_text(st, idx++, val.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, idx++, archive_id);
    if (owner_user_id > 0) sqlite3_bind_int64(st, idx++, owner_user_id);
    sqlite3_bind_int64(st, idx, remaining >= 0 ? remaining : -1);
    while (sqlite3_step(st) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st, 0);
      if (!seen.insert(id).second) continue;
      bool has_name = false;
      const std::string nm = dup_col(st, 1, &has_name);
      const std::string fn = dup_col(st, 2);
      const std::string stt = dup_col(st, 3);
      const std::string created = dup_col(st, 4);
      cJSON *entry = cJSON_CreateObject();
      cJSON *a = cJSON_CreateObject();
      cJSON_AddNumberToObject(a, "id", static_cast<double>(id));
      cJSON_AddStringToObject(a, "print_name", (has_name && !nm.empty() ? nm : fn).c_str());
      cJSON_AddStringToObject(a, "status", stt.c_str());
      cJSON_AddStringToObject(a, "created_at", dup_iso(created).c_str());
      cJSON_AddItemToObject(entry, "archive", a);
      cJSON_AddStringToObject(entry, "match_reason", reason.c_str());
      cJSON_AddNumberToObject(entry, "match_score", score);
      cJSON_AddItemToArray(arr, entry);
    }
    sqlite3_finalize(st);
  };
  if (!ref_name.empty()) run_group("print_name", ref_name, " = ", 100, "Same print name");
  if (!ref_hash.empty()) run_group("content_hash", ref_hash, " = ", 95, "Same file content");
  if (!ref_filament.empty()) {
    run_group("filament_type", ref_filament, " = ", 50, "Same filament type (" + ref_filament + ")");
  }
  if (limit < 0) {
    const int n = cJSON_GetArraySize(arr);
    const int64_t drop = -limit;
    for (int i = 0; i < drop && i < n; i++) {
      cJSON_DeleteItemFromArray(arr, cJSON_GetArraySize(arr) - 1);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_archives_no_3mf_warning_json(int64_t owner_user_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  PrinterScopeFilter scope;
  scope.load_locked(caller);
  std::string sql =
      "SELECT extra_data FROM print_archives WHERE created_at >= datetime('now', '-30 days') "
      "AND deleted_at IS NULL AND extra_data IS NOT NULL";
  if (owner_user_id > 0) sql += " AND created_by_id = ?1";
  const std::string scope_clause = scope.archive_where_clause("", true);
  if (!scope_clause.empty()) sql += " AND " + scope_clause;
  sql += ";";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to read archive warnings", status);
  }
  if (owner_user_id > 0) sqlite3_bind_int64(st, 1, owner_user_id);
  bool has_fallback = false;
  std::set<std::string> reasons;
  while (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *raw = sqlite3_column_text(st, 0);
    if (raw == nullptr) continue;
    cJSON *doc = cJSON_Parse(reinterpret_cast<const char *>(raw));
    if (doc == nullptr) continue;
    if (cJSON_IsObject(doc)) {
      const cJSON *avail = cJSON_GetObjectItemCaseSensitive(doc, "no_3mf_available");
      const bool truthy = avail != nullptr && !cJSON_IsNull(avail) && !cJSON_IsFalse(avail) &&
                          !(cJSON_IsNumber(avail) && avail->valuedouble == 0) &&
                          !(cJSON_IsString(avail) && (avail->valuestring == nullptr || avail->valuestring[0] == '\0')) &&
                          !(cJSON_IsObject(avail) && cJSON_GetArraySize(avail) == 0) &&
                          !(cJSON_IsArray(avail) && cJSON_GetArraySize(avail) == 0);
      if (truthy) {
        has_fallback = true;
        const cJSON *r = cJSON_GetObjectItemCaseSensitive(doc, "no_3mf_reason");
        if (cJSON_IsString(r) && r->valuestring != nullptr && r->valuestring[0] != '\0') reasons.insert(r->valuestring);
      }
    }
    cJSON_Delete(doc);
  }
  sqlite3_finalize(st);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddBoolToObject(o, "has_fallback", has_fallback);
  const char *chosen = nullptr;
  if (has_fallback) {
    for (const char *candidate : {"ftps_cooloff", "ftp_transfer_failed", "internal_storage", "no_external_storage",
                                  "internal_history"}) {
      if (reasons.count(candidate) != 0) {
        chosen = candidate;
        break;
      }
    }
  }
  if (chosen != nullptr) cJSON_AddStringToObject(o, "reason", chosen);
  else cJSON_AddNullToObject(o, "reason");
  if (status != nullptr) *status = 200;
  return o;
}

namespace {
const char *const kInvalid3mfZipDetail =
    "This .3mf file isn't a valid ZIP container. 3MF files are ZIP archives - either the file is corrupted or "
    "it's raw gcode renamed to .3mf. Re-export from your slicer using its 'Export Plate Sliced File' action.";
std::string source_basename(const std::string &raw) {
  std::string s = raw;
  for (auto &c : s) if (c == '\\') c = '/';
  const size_t p = s.rfind('/');
  return p == std::string::npos ? s : s.substr(p + 1);
}
std::string dirname_of(const std::string &rel) {
  const size_t p = rel.rfind('/');
  return p == std::string::npos ? std::string("archives") : rel.substr(0, p);
}
std::string join_rel(const std::string &a, const std::string &b) { return a.empty() ? b : a + "/" + b; }
bool sql_source_path(sqlite3 *db, int64_t archive_id, bool *found, std::string *out) {
  *found = false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT source_3mf_path FROM print_archives WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_int64(st, 1, archive_id);
  if (sqlite3_step(st) == SQLITE_ROW) {
    *found = true;
    if (out != nullptr) {
      const unsigned char *t = sqlite3_column_text(st, 0);
      *out = t != nullptr ? reinterpret_cast<const char *>(t) : "";
    }
  }
  sqlite3_finalize(st);
  return true;
}
void mkdir_p_full(const std::string &rel_dir) {
  std::string cur;
  size_t start = 0;
  while (start <= rel_dir.size()) {
    const size_t slash = rel_dir.find('/', start);
    const std::string part = slash == std::string::npos ? rel_dir.substr(start) : rel_dir.substr(start, slash - start);
    if (!part.empty()) {
      cur = cur.empty() ? part : cur + "/" + part;
      mkdir(full_path(cur).c_str(), 0777);
    }
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
}
}  // namespace

bool bam_archives_read_source_file(int64_t archive_id, std::string *bytes, std::string *filename, int *status) {
  if (status != nullptr) *status = 503;
  if (!s_initialized) return false;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  bool found = false;
  std::string rel;
  if (!sql_source_path(db, archive_id, &found, &rel)) return false;
  if (!found) {
    if (status != nullptr) *status = 404;
    return false;
  }
  if (rel.empty()) {
    if (status != nullptr) *status = 404;
    return false;
  }
  const std::string path = full_path(rel);
  std::string data;
  if (!read_file(path, &data)) {
    if (status != nullptr) *status = 410;
    return false;
  }
  if (bytes != nullptr) *bytes = data;
  if (filename != nullptr) *filename = source_basename(rel);
  if (status != nullptr) *status = 200;
  return true;
}

cJSON *bam_archives_upload_source_json(int64_t archive_id, const uint8_t *data, size_t len, const char *filename,
                                       int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  const std::string safe = source_basename(filename != nullptr ? filename : "");
  if (safe.empty() || safe.size() < 4 || safe.compare(safe.size() - 4, 4, ".3mf") != 0) {
    return status_error(400, "File must be a .3mf file", status);
  }
  if (data == nullptr || len < 4 || memcmp(data, "PK\x03\x04", 4) != 0) {
    return status_error(400, kInvalid3mfZipDetail, status);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  ArchiveRow a;
  if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  const std::string source_dir = join_rel(dirname_of(a.file_path), "source");
  mkdir_p_full(source_dir);
  const std::string rel = join_rel(source_dir, safe);
  bool found = false;
  std::string old_rel;
  sql_source_path(db, archive_id, &found, &old_rel);
  if (!old_rel.empty()) unlink(full_path(old_rel).c_str());
  if (!write_file(full_path(rel), data, len)) return status_error(500, "Failed to save source file", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE print_archives SET source_3mf_path = ?1 WHERE id = ?2;", -1, &st, nullptr) !=
      SQLITE_OK) {
    return status_error(500, "Failed to save source file", status);
  }
  sqlite3_bind_text(st, 1, rel.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, archive_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to save source file", status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "uploaded");
  cJSON_AddStringToObject(o, "source_3mf_path", rel.c_str());
  cJSON_AddStringToObject(o, "filename", safe.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_delete_source_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  bool found = false;
  std::string rel;
  if (!sql_source_path(db, archive_id, &found, &rel)) return status_error(500, "Failed to delete source file", status);
  if (!found) return status_error(404, "Archive not found", status);
  if (rel.empty()) return status_error(404, "No source 3MF attached to this archive", status);
  unlink(full_path(rel).c_str());
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE print_archives SET source_3mf_path = NULL WHERE id = ?1;", -1, &st, nullptr) !=
      SQLITE_OK) {
    return status_error(500, "Failed to delete source file", status);
  }
  sqlite3_bind_int64(st, 1, archive_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to delete source file", status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "deleted");
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_upload_source_by_name_json(const uint8_t *data, size_t len, const char *filename,
                                               const char *print_name, const bam_auth_caller_t *caller,
                                               int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  const std::string safe = source_basename(filename != nullptr ? filename : "");
  if (safe.empty() || safe.size() < 4 || safe.compare(safe.size() - 4, 4, ".3mf") != 0) {
    return status_error(400, "File must be a .3mf file", status);
  }
  std::string want = print_name != nullptr ? std::string(print_name) : std::string();
  if (want.empty()) {
    const size_t p = safe.rfind(".3mf");
    want = p == std::string::npos ? safe : safe.substr(0, p);
    if (want.size() >= 7 && want.compare(want.size() - 7, 7, "_source") == 0) want.resize(want.size() - 7);
  }
  int64_t found_id = 0;
  std::string archive_name;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, "Archive storage not ready", status);
    PrinterScopeFilter scope;
    scope.load_locked(caller);
    auto try_match = [&](const char *sql) {
      if (found_id != 0) return;
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
      sqlite3_bind_text(st, 1, want.c_str(), -1, SQLITE_TRANSIENT);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const int64_t cand_id = sqlite3_column_int64(st, 0);
        const unsigned char *pn = sqlite3_column_text(st, 1);
        const unsigned char *fn = sqlite3_column_text(st, 2);
        const bool has_printer = sqlite3_column_type(st, 3) != SQLITE_NULL;
        const int64_t printer_id = sqlite3_column_int64(st, 3);
        if (!scope.whole_in_scope_locked(db, cand_id, has_printer, printer_id)) continue;
        found_id = cand_id;
        const std::string pns = pn != nullptr ? reinterpret_cast<const char *>(pn) : "";
        const std::string fns = fn != nullptr ? reinterpret_cast<const char *>(fn) : "";
        archive_name = !pns.empty() ? pns : fns;
        break;
      }
      sqlite3_finalize(st);
    };
    try_match("SELECT id, print_name, filename, printer_id FROM print_archives WHERE deleted_at IS NULL AND "
              "print_name = ?1 ORDER BY created_at DESC;");
    try_match("SELECT id, print_name, filename, printer_id FROM print_archives WHERE deleted_at IS NULL AND "
              "filename LIKE ?1 || '%' ORDER BY created_at DESC;");
    try_match("SELECT id, print_name, filename, printer_id FROM print_archives WHERE deleted_at IS NULL AND "
              "print_name LIKE '%' || ?1 || '%' ORDER BY created_at DESC;");
  }
  if (found_id == 0) {
    const std::string detail = "No archive found matching '" + want + "'";
    return status_error(404, detail.c_str(), status);
  }
  cJSON *resp = bam_archives_upload_source_json(found_id, data, len, filename, status);
  if (resp == nullptr || status == nullptr || *status != 200) return resp;
  cJSON_AddNumberToObject(resp, "archive_id", static_cast<double>(found_id));
  cJSON_AddStringToObject(resp, "archive_name", archive_name.c_str());
  return resp;
}

namespace {
bool sql_f3d_path(sqlite3 *db, int64_t archive_id, bool *found, std::string *out) {
  *found = false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT f3d_path FROM print_archives WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_int64(st, 1, archive_id);
  if (sqlite3_step(st) == SQLITE_ROW) {
    *found = true;
    if (out != nullptr) {
      const unsigned char *t = sqlite3_column_text(st, 0);
      *out = t != nullptr ? reinterpret_cast<const char *>(t) : "";
    }
  }
  sqlite3_finalize(st);
  return true;
}
}  // namespace

bool bam_archives_read_f3d_file(int64_t archive_id, std::string *bytes, std::string *filename, int *status) {
  if (status != nullptr) *status = 503;
  if (!s_initialized) return false;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  bool found = false;
  std::string rel;
  if (!sql_f3d_path(db, archive_id, &found, &rel)) return false;
  if (!found) return false;
  if (rel.empty()) {
    if (status != nullptr) *status = 404;
    return false;
  }
  std::string data;
  if (!read_file(full_path(rel), &data)) {
    if (status != nullptr) *status = 410;
    return false;
  }
  if (bytes != nullptr) *bytes = data;
  if (filename != nullptr) *filename = source_basename(rel);
  if (status != nullptr) *status = 200;
  return true;
}

cJSON *bam_archives_upload_f3d_json(int64_t archive_id, const uint8_t *data, size_t len, const char *filename,
                                    int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  std::string safe = source_basename(filename != nullptr ? filename : "");
  if (safe.size() < 4 || safe.compare(safe.size() - 4, 4, ".f3d") != 0) {
    return status_error(400, "File must be a .f3d file", status);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  ArchiveRow a;
  if (!load_archive_by_id_locked(archive_id, a)) return status_error(404, "Archive not found", status);
  const std::string f3d_dir = join_rel(dirname_of(a.file_path), "f3d");
  mkdir_p_full(f3d_dir);
  const std::string rel = join_rel(f3d_dir, safe);
  bool found = false;
  std::string old_rel;
  sql_f3d_path(db, archive_id, &found, &old_rel);
  if (!old_rel.empty()) unlink(full_path(old_rel).c_str());
  if (!write_file(full_path(rel), data != nullptr ? data : reinterpret_cast<const uint8_t *>(""), len)) {
    return status_error(500, "Failed to save F3D file", status);
  }
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE print_archives SET f3d_path = ?1 WHERE id = ?2;", -1, &st, nullptr) != SQLITE_OK)
    return status_error(500, "Failed to save F3D file", status);
  sqlite3_bind_text(st, 1, rel.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, archive_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to save F3D file", status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "uploaded");
  cJSON_AddStringToObject(o, "f3d_path", rel.c_str());
  cJSON_AddStringToObject(o, "filename", safe.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_archives_delete_f3d_json(int64_t archive_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, "Archive storage not ready", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Archive storage not ready", status);
  bool found = false;
  std::string rel;
  if (!sql_f3d_path(db, archive_id, &found, &rel)) return status_error(500, "Failed to delete F3D file", status);
  if (!found) return status_error(404, "Archive not found", status);
  if (rel.empty()) return status_error(404, "No F3D file attached to this archive", status);
  unlink(full_path(rel).c_str());
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE print_archives SET f3d_path = NULL WHERE id = ?1;", -1, &st, nullptr) !=
      SQLITE_OK) {
    return status_error(500, "Failed to delete F3D file", status);
  }
  sqlite3_bind_int64(st, 1, archive_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to delete F3D file", status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "deleted");
  if (status != nullptr) *status = 200;
  return o;
}
