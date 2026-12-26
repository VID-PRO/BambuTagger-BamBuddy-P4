// Phase 2c library files core (schema v12, table library_files). Subset of
// upstream models/library.py + api/routes/library.py; see docs/LIBRARY.md.

#include "bam_library.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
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

std::string s_data_dir;

const char *kLibSelect =
    "SELECT f.id, f.folder_id, f.project_id, f.is_external, f.filename, f.file_path, f.file_type, f.file_size, "
    "f.file_hash, f.thumbnail_path, f.file_metadata, f.print_count, f.last_printed_at, f.notes, f.clears_plate, "
    "f.external_url, f.source_url, f.created_by_id, f.deleted_at, f.created_at, f.updated_at, u.username "
    "FROM library_files f LEFT JOIN users u ON u.id = f.created_by_id";

struct LibRow {
  int64_t id = 0, file_size = 0, print_count = 0, folder_id = 0, project_id = 0, created_by_id = 0;
  bool is_external = false, clears_plate = false;
  bool has_folder = false, has_project = false, has_hash = false, has_thumb = false, has_meta = false,
       has_last_printed = false, has_notes = false, has_external_url = false, has_creator = false, has_u_name = false;
  std::string filename, file_path, file_type, file_hash, thumbnail_path, metadata, last_printed_at, notes, external_url,
      created_at, updated_at, u_username;
};

std::string col_text(sqlite3_stmt *st, int i) {
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                      : std::string();
}
bool col_has(sqlite3_stmt *st, int i) { return sqlite3_column_type(st, i) != SQLITE_NULL; }
std::string col_opt(sqlite3_stmt *st, int i, bool *has) {
  *has = col_has(st, i);
  return *has ? col_text(st, i) : std::string();
}

void load_lib_row(sqlite3_stmt *st, LibRow &f) {
  f = LibRow{};
  f.id = sqlite3_column_int64(st, 0);
  f.has_folder = col_has(st, 1);
  f.folder_id = sqlite3_column_int64(st, 1);
  f.has_project = col_has(st, 2);
  f.project_id = sqlite3_column_int64(st, 2);
  f.is_external = sqlite3_column_int(st, 3) != 0;
  f.filename = col_text(st, 4);
  f.file_path = col_text(st, 5);
  f.file_type = col_text(st, 6);
  if (f.file_type.empty()) f.file_type = "3mf";
  f.file_size = sqlite3_column_int64(st, 7);
  f.file_hash = col_opt(st, 8, &f.has_hash);
  f.thumbnail_path = col_opt(st, 9, &f.has_thumb);
  f.metadata = col_opt(st, 10, &f.has_meta);
  f.print_count = sqlite3_column_int64(st, 11);
  f.last_printed_at = col_opt(st, 12, &f.has_last_printed);
  f.notes = col_opt(st, 13, &f.has_notes);
  f.clears_plate = sqlite3_column_int(st, 14) != 0;
  f.external_url = col_opt(st, 15, &f.has_external_url);
  f.created_by_id = col_has(st, 17) ? sqlite3_column_int64(st, 17) : 0;
  f.has_creator = col_has(st, 17);
  f.created_at = col_text(st, 19);
  f.updated_at = col_text(st, 20);
  f.u_username = col_opt(st, 21, &f.has_u_name);
}

cJSON *status_error(int code, const char *detail, int *status) {
  return error_body(code, detail, status, nullptr, false);
}

cJSON *parse_metadata(const LibRow &f) {
  if (!f.has_meta || f.metadata.empty()) return nullptr;
  cJSON *m = cJSON_ParseWithLength(f.metadata.data(), f.metadata.size());
  if (m == nullptr || !cJSON_IsObject(m)) {
    if (m != nullptr) cJSON_Delete(m);
    return nullptr;
  }
  return m;
}

void add_nullable_str(cJSON *o, const char *k, bool has, const std::string &v) {
  if (has) cJSON_AddStringToObject(o, k, v.c_str()); else cJSON_AddNullToObject(o, k);
}
void add_nullable_num(cJSON *o, const char *k, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, k, v); else cJSON_AddNullToObject(o, k);
}

void add_metadata_summary(cJSON *o, const cJSON *meta) {
  const cJSON *pn = meta != nullptr ? cJSON_GetObjectItemCaseSensitive(meta, "print_name") : nullptr;
  const cJSON *pt = meta != nullptr ? cJSON_GetObjectItemCaseSensitive(meta, "print_time_seconds") : nullptr;
  const cJSON *fg = meta != nullptr ? cJSON_GetObjectItemCaseSensitive(meta, "filament_used_grams") : nullptr;
  const cJSON *sm = meta != nullptr ? cJSON_GetObjectItemCaseSensitive(meta, "sliced_for_model") : nullptr;
  if (cJSON_IsString(pn) && pn->valuestring != nullptr) cJSON_AddStringToObject(o, "print_name", pn->valuestring);
  else cJSON_AddNullToObject(o, "print_name");
  if (cJSON_IsNumber(pt)) cJSON_AddNumberToObject(o, "print_time_seconds", pt->valuedouble);
  else cJSON_AddNullToObject(o, "print_time_seconds");
  if (cJSON_IsNumber(fg)) cJSON_AddNumberToObject(o, "filament_used_grams", fg->valuedouble);
  else cJSON_AddNullToObject(o, "filament_used_grams");
  if (cJSON_IsString(sm) && sm->valuestring != nullptr) cJSON_AddStringToObject(o, "sliced_for_model", sm->valuestring);
  else cJSON_AddNullToObject(o, "sliced_for_model");
}

int64_t duplicate_count_locked(sqlite3 *db, const LibRow &f) {
  if (!f.has_hash || f.file_hash.empty()) return 0;
  sqlite3_stmt *st = nullptr;
  int64_t count = 0;
  if (sqlite3_prepare_v2(db,
                         "SELECT COUNT(*) FROM library_files WHERE file_hash = ?1 AND id <> ?2 AND deleted_at IS NULL;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, f.file_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, f.id);
    if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
  }
  return count;
}

cJSON *lib_to_json_full_locked(sqlite3 *db, const LibRow &f) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(f.id));
  add_nullable_num(o, "folder_id", f.has_folder, static_cast<double>(f.folder_id));
  cJSON_AddNullToObject(o, "folder_name");
  add_nullable_num(o, "project_id", f.has_project, static_cast<double>(f.project_id));
  cJSON_AddNullToObject(o, "project_name");
  cJSON_AddBoolToObject(o, "is_external", f.is_external);
  cJSON_AddStringToObject(o, "filename", f.filename.c_str());
  cJSON_AddStringToObject(o, "file_path", f.file_path.c_str());
  cJSON_AddStringToObject(o, "file_type", f.file_type.c_str());
  cJSON_AddNumberToObject(o, "file_size", static_cast<double>(f.file_size));
  add_nullable_str(o, "file_hash", f.has_hash, f.file_hash);
  add_nullable_str(o, "thumbnail_path", f.has_thumb, f.thumbnail_path);
  cJSON *meta = parse_metadata(f);
  if (meta != nullptr) cJSON_AddItemToObject(o, "metadata", meta); else cJSON_AddNullToObject(o, "metadata");
  cJSON_AddNumberToObject(o, "print_count", static_cast<double>(f.print_count));
  if (f.has_last_printed) cJSON_AddStringToObject(o, "last_printed_at", to_iso_datetime(f.last_printed_at).c_str());
  else cJSON_AddNullToObject(o, "last_printed_at");
  add_nullable_str(o, "notes", f.has_notes, f.notes);
  add_nullable_str(o, "external_url", f.has_external_url, f.external_url);
  cJSON_AddBoolToObject(o, "clears_plate", f.clears_plate);
  cJSON_AddItemToObject(o, "photos", cJSON_CreateArray());
  cJSON_AddNullToObject(o, "source_url");
  // duplicates list + count among active rows sharing the hash
  cJSON *dups = nullptr;
  int64_t dup_count = 0;
  if (f.has_hash && !f.file_hash.empty()) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT id, filename, folder_id, created_at FROM library_files WHERE file_hash = ?1 "
                           "AND id <> ?2 AND deleted_at IS NULL ORDER BY id;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, f.file_hash.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 2, f.id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        if (dups == nullptr) dups = cJSON_CreateArray();
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "id", sqlite3_column_double(st, 0));
        const std::string fn = col_text(st, 1);
        cJSON_AddStringToObject(d, "filename", fn.c_str());
        if (col_has(st, 2)) cJSON_AddNumberToObject(d, "folder_id", sqlite3_column_double(st, 2));
        else cJSON_AddNullToObject(d, "folder_id");
        cJSON_AddNullToObject(d, "folder_name");
        cJSON_AddStringToObject(d, "created_at", to_iso_datetime(col_text(st, 3)).c_str());
        cJSON_AddItemToArray(dups, d);
        dup_count++;
      }
      sqlite3_finalize(st);
    }
  }
  if (dups != nullptr) cJSON_AddItemToObject(o, "duplicates", dups); else cJSON_AddNullToObject(o, "duplicates");
  cJSON_AddNumberToObject(o, "duplicate_count", static_cast<double>(dup_count));
  add_nullable_num(o, "created_by_id", f.has_creator, static_cast<double>(f.created_by_id));
  add_nullable_str(o, "created_by_username", f.has_u_name, f.u_username);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(f.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(f.updated_at).c_str());
  add_metadata_summary(o, meta);
  return o;
}

cJSON *lib_to_json_list_locked(sqlite3 *db, const LibRow &f) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(f.id));
  add_nullable_num(o, "folder_id", f.has_folder, static_cast<double>(f.folder_id));
  cJSON_AddBoolToObject(o, "is_external", f.is_external);
  cJSON_AddStringToObject(o, "filename", f.filename.c_str());
  cJSON_AddStringToObject(o, "file_type", f.file_type.c_str());
  cJSON_AddNumberToObject(o, "file_size", static_cast<double>(f.file_size));
  add_nullable_str(o, "thumbnail_path", f.has_thumb, f.thumbnail_path);
  cJSON_AddNumberToObject(o, "print_count", static_cast<double>(f.print_count));
  cJSON_AddNumberToObject(o, "duplicate_count", static_cast<double>(duplicate_count_locked(db, f)));
  add_nullable_num(o, "created_by_id", f.has_creator, static_cast<double>(f.created_by_id));
  add_nullable_str(o, "created_by_username", f.has_u_name, f.u_username);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(f.created_at).c_str());
  cJSON_AddNullToObject(o, "fs_modified_at");
  cJSON *meta = parse_metadata(f);
  add_metadata_summary(o, meta);
  if (meta != nullptr) cJSON_Delete(meta);
  cJSON_AddItemToObject(o, "tags", cJSON_CreateArray());
  cJSON_AddNullToObject(o, "variant_group_id");
  cJSON_AddNumberToObject(o, "variant_count", 0);
  cJSON_AddNullToObject(o, "variant_group_name");
  cJSON_AddNullToObject(o, "variant_position");
  cJSON_AddNullToObject(o, "variant_group_editable");
  cJSON_AddBoolToObject(o, "variant_elsewhere", false);
  cJSON_AddNullToObject(o, "folder_name");
  add_nullable_str(o, "external_url", f.has_external_url, f.external_url);
  cJSON_AddBoolToObject(o, "clears_plate", f.clears_plate);
  cJSON_AddBoolToObject(o, "has_notes", f.has_notes && !f.notes.empty());
  cJSON_AddNumberToObject(o, "photo_count", 0);
  return o;
}

cJSON *lib_to_json_upload_locked(const LibRow &f, int64_t duplicate_of) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(f.id));
  cJSON_AddStringToObject(o, "filename", f.filename.c_str());
  cJSON_AddStringToObject(o, "file_type", f.file_type.c_str());
  cJSON_AddNumberToObject(o, "file_size", static_cast<double>(f.file_size));
  add_nullable_str(o, "thumbnail_path", f.has_thumb, f.thumbnail_path);
  if (duplicate_of > 0) cJSON_AddNumberToObject(o, "duplicate_of", static_cast<double>(duplicate_of));
  else cJSON_AddNullToObject(o, "duplicate_of");
  cJSON *meta = parse_metadata(f);
  if (meta != nullptr) cJSON_AddItemToObject(o, "metadata", meta); else cJSON_AddNullToObject(o, "metadata");
  return o;
}

bool fetch_lib_locked(sqlite3 *db, int64_t id, LibRow *out) {
  const std::string sql = std::string(kLibSelect) + " WHERE f.id = ?1 AND f.deleted_at IS NULL LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_lib_row(st, *out);
    found = true;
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
  return base;
}

bool valid_print_filename(const std::string &name, std::string *reason) {
  *reason = "Filename contains characters not allowed on printer SD cards";
  if (name.empty() || name.size() > 255) {
    *reason = "Filename is required and must be at most 255 characters";
    return false;
  }
  if (name == "." || name == "..") return false;
  for (unsigned char c : name) {
    if (c < 0x20 || c == 0x7F) return false;
    switch (c) {
      case '<': case '>': case ':': case '"': case '/': case '\\': case '|': case '?': case '*':
        return false;
      default: break;
    }
  }
  if (name.back() == '.' || name.back() == ' ') return false;
  std::string stem = name;
  const size_t dot = stem.find('.');
  if (dot != std::string::npos) stem = stem.substr(0, dot);
  for (char &c : stem) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  static const char *const kReserved[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5",
                                          "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5",
                                          "LPT6", "LPT7", "LPT8", "LPT9"};
  for (const char *r : kReserved) {
    if (stem == r) return false;
  }
  return true;
}

bool ends_with_ci(const std::string &s, const char *suffix) {
  const size_t n = strlen(suffix);
  if (s.size() < n) return false;
  const std::string tail = to_lower_ascii(s.substr(s.size() - n));
  return tail == suffix;
}

constexpr const char *kInvalidZipDetail =
    "This .3mf file isn't a valid ZIP container. 3MF files are ZIP archives - either the file is corrupted or it's "
    "raw gcode renamed to .3mf. Re-export from your slicer using its 'Export Plate Sliced File' action.";

const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }

bool is_int_json(const cJSON *it) {
  return it != nullptr && cJSON_IsNumber(it) && std::isfinite(it->valuedouble) &&
         std::floor(it->valuedouble) == it->valuedouble && std::fabs(it->valuedouble) <= 9.0e15;
}

}  // namespace

extern "C" {

esp_err_t bam_library_init(const char *data_dir) {
  if (bam_storage_db() == nullptr || data_dir == nullptr) return ESP_ERR_INVALID_STATE;
  s_data_dir = data_dir;
  mkdir(full_path("library").c_str(), 0777);
  DbLock lock;
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS library_files ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, folder_id INTEGER, project_id INTEGER, "
      "is_external BOOLEAN NOT NULL DEFAULT 0, filename VARCHAR(255) NOT NULL, file_path VARCHAR(500) NOT NULL, "
      "file_type VARCHAR(10) NOT NULL DEFAULT '3mf', file_size INTEGER NOT NULL DEFAULT 0, file_hash VARCHAR(64), "
      "thumbnail_path VARCHAR(500), file_metadata TEXT, print_count INTEGER NOT NULL DEFAULT 0, "
      "last_printed_at DATETIME, notes TEXT, clears_plate BOOLEAN NOT NULL DEFAULT 0, external_url VARCHAR(500), "
      "photos TEXT, source_type VARCHAR(32), source_url VARCHAR(512), variant_group_id INTEGER, "
      "variant_position INTEGER NOT NULL DEFAULT 0, variant_target_model VARCHAR(50), "
      "created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, deleted_at DATETIME, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_library_files_deleted_at ON library_files (deleted_at);",
      "CREATE INDEX IF NOT EXISTS ix_library_files_file_hash ON library_files (file_hash);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '12') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 12 THEN '12' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  return ESP_OK;
}

cJSON *bam_library_files_list_json(bool has_folder_filter, int64_t folder_id, bool include_root,
                                   bool internal_only, bool external_only, int64_t owner_user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (internal_only && external_only) {
    return status_error(400, "internal_only and external_only are mutually exclusive", status);
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    cJSON_Delete(arr);
    return status_error(503, kStorageNotReadyDetail, status);
  }
  std::string sql = std::string(kLibSelect) + " WHERE f.deleted_at IS NULL";
  if (has_folder_filter) {
    sql += " AND f.folder_id = " + std::to_string(folder_id);
  } else if (include_root) {
    sql += " AND f.folder_id IS NULL";
  }
  if (internal_only) sql += " AND f.is_external = 0";
  if (external_only) sql += " AND 1 = 0";
  if (owner_user_id > 0) sql += " AND f.created_by_id = " + std::to_string(owner_user_id);
  sql += " ORDER BY f.created_at DESC, f.id DESC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      LibRow f;
      load_lib_row(st, f);
      cJSON_AddItemToArray(arr, lib_to_json_list_locked(db, f));
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_library_file_get_json(int64_t file_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  cJSON *o = lib_to_json_full_locked(db, f);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_file_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename, bool clears_plate,
                                             bool auth_enabled, bool can_clear_plate, int64_t created_by_id,
                                             int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::string reason;
  const std::string name = filename != nullptr ? base_filename(filename) : std::string();
  if (!valid_print_filename(name, &reason)) return status_error(400, reason.c_str(), status);
  if (!ends_with_ci(name, ".3mf")) return status_error(400, "Only .3mf files are supported yet", status);
  if (data == nullptr || len < 4 || data[0] != 'P' || data[1] != 'K' || data[2] != 3 || data[3] != 4) {
    return status_error(400, kInvalidZipDetail, status);
  }
  bamthreemf::Metadata meta;
  if (!bamthreemf::parse(data, len, &meta)) return status_error(400, kInvalidZipDetail, status);
  if (clears_plate && auth_enabled && !can_clear_plate) {
    return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
  }

  // Metadata JSON (print_name intentionally stripped, like upstream import).
  cJSON *meta_obj = cJSON_CreateObject();
  if (meta.has_time) cJSON_AddNumberToObject(meta_obj, "print_time_seconds", static_cast<double>(meta.print_time_seconds));
  if (meta.has_grams) cJSON_AddNumberToObject(meta_obj, "filament_used_grams", meta.filament_used_grams);
  if (!meta.filament_type.empty()) cJSON_AddStringToObject(meta_obj, "filament_type", meta.filament_type.c_str());
  if (!meta.filament_color.empty()) cJSON_AddStringToObject(meta_obj, "filament_color", meta.filament_color.c_str());
  if (meta.has_layer) cJSON_AddNumberToObject(meta_obj, "layer_height", meta.layer_height);
  if (meta.has_nozzle) cJSON_AddNumberToObject(meta_obj, "nozzle_diameter", meta.nozzle_diameter);
  if (!meta.bed_type.empty()) cJSON_AddStringToObject(meta_obj, "bed_type", meta.bed_type.c_str());
  if (!meta.sliced_for_model.empty()) cJSON_AddStringToObject(meta_obj, "sliced_for_model", meta.sliced_for_model.c_str());
  std::string meta_text;
  if (cJSON_GetArraySize(meta_obj) > 0) {
    char *printed = cJSON_PrintUnformatted(meta_obj);
    if (printed != nullptr) {
      meta_text = printed;
      cJSON_free(printed);
    }
  }
  cJSON_Delete(meta_obj);

  unsigned char hash[32] = {};
  mbedtls_sha256(data, len, hash, 0);
  std::string hash_hex;
  append_hex(hash_hex, hash, sizeof(hash));
  const std::string suffix = random_hex(8);
  const std::string rel_file = "library/library_" + suffix + ".3mf";
  std::string rel_thumb;
  if (!meta.thumbnail_png.empty()) {
    rel_thumb = "library/library_" + suffix + ".png";
    if (!write_file(full_path(rel_thumb), meta.thumbnail_png.data(), meta.thumbnail_png.size())) rel_thumb.clear();
  }
  if (!write_file(full_path(rel_file), data, len)) return status_error(500, "Upload failed", status);

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  int64_t duplicate_of = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT id FROM library_files WHERE file_hash = ?1 AND deleted_at IS NULL "
                           "ORDER BY id LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, hash_hex.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) duplicate_of = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  const char *sql =
      "INSERT INTO library_files (filename, file_path, file_type, file_size, file_hash, thumbnail_path, "
      "file_metadata, print_count, notes, clears_plate, created_by_id) "
      "VALUES (?1, ?2, '3mf', ?3, ?4, ?5, ?6, 0, NULL, ?7, ?8);";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Upload failed", status);
  }
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, rel_file.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 3, static_cast<int64_t>(len));
  sqlite3_bind_text(st, 4, hash_hex.c_str(), -1, SQLITE_TRANSIENT);
  if (!rel_thumb.empty()) sqlite3_bind_text(st, 5, rel_thumb.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 5);
  if (!meta_text.empty()) sqlite3_bind_text(st, 6, meta_text.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 6);
  sqlite3_bind_int(st, 7, clears_plate ? 1 : 0);
  if (created_by_id > 0) sqlite3_bind_int64(st, 8, created_by_id); else sqlite3_bind_null(st, 8);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Upload failed", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  LibRow row;
  if (!fetch_lib_locked(db, new_id, &row)) return status_error(500, "Upload failed", status);
  cJSON *o = lib_to_json_upload_locked(row, duplicate_of);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_file_update_json(int64_t file_id, const cJSON *body, int64_t owner_user_id, bool can_modify_all,
                                    bool auth_enabled, bool can_clear_plate, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  if (!can_modify_all && !(owner_user_id > 0 && f.has_creator && f.created_by_id == owner_user_id)) {
    return status_error(403, "You can only update your own files", status);
  }
  std::string filename = f.filename, notes = f.notes, external_url = f.external_url;
  bool clears_plate = f.clears_plate;
  std::string reason;
  {
    const cJSON *it = field(body, "filename");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string v(it->valuestring);
      if (v.empty() || v.size() > 255) return status_error(422, "Invalid request", status);
      if (!valid_print_filename(v, &reason)) return status_error(400, reason.c_str(), status);
      filename = v;
    }
  }
  {
    const cJSON *it = field(body, "folder_id");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!is_int_json(it)) return status_error(422, "Invalid request", status);
      if (static_cast<int64_t>(it->valuedouble) != 0) return status_error(404, "Folder not found", status);
    }
  }
  {
    const cJSON *it = field(body, "project_id");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!is_int_json(it)) return status_error(422, "Invalid request", status);
      if (static_cast<int64_t>(it->valuedouble) != 0) return status_error(404, "Project not found", status);
    }
  }
  {
    const cJSON *it = field(body, "notes");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string v(it->valuestring);
      if (v.size() > 100000) return status_error(422, "Invalid request", status);
      notes = v;
    }
  }
  {
    const cJSON *it = field(body, "external_url");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string raw(it->valuestring);
      if (raw.size() > 500) return status_error(422, "Invalid request", status);
      const std::string v = trim_copy(raw);
      if (!v.empty()) {
        const std::string low = to_lower_ascii(v);
        if (low.rfind("http://", 0) != 0 && low.rfind("https://", 0) != 0) {
          return status_error(422, "Invalid request", status);
        }
      }
      external_url = v;
    }
  }
  {
    const cJSON *it = field(body, "clears_plate");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
      const bool v = cJSON_IsTrue(it);
      if (v && !f.clears_plate && auth_enabled && !can_clear_plate) {
        return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
      }
      clears_plate = v;
    }
  }
  const char *sql =
      "UPDATE library_files SET filename = ?1, notes = ?2, external_url = ?3, clears_plate = ?4, "
      "updated_at = CURRENT_TIMESTAMP WHERE id = ?5;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update file", status);
  }
  sqlite3_bind_text(st, 1, filename.c_str(), -1, SQLITE_TRANSIENT);
  if (!notes.empty()) sqlite3_bind_text(st, 2, notes.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 2);
  if (!external_url.empty()) sqlite3_bind_text(st, 3, external_url.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 3);
  sqlite3_bind_int(st, 4, clears_plate ? 1 : 0);
  sqlite3_bind_int64(st, 5, file_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to update file", status);
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  cJSON *o = lib_to_json_full_locked(db, f);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_file_delete_json(int64_t file_id, int64_t owner_user_id, bool can_modify_all, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    LibRow f;
    if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
    if (!can_modify_all && !(owner_user_id > 0 && f.has_creator && f.created_by_id == owner_user_id)) {
      return status_error(403, "You can only delete your own files", status);
    }
    const std::string sql = "UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP "
                            "WHERE id = ?1;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete file", status);
    }
    sqlite3_bind_int64(st, 1, file_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete file", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "success");
    cJSON_AddStringToObject(o, "message", "File moved to trash");
    cJSON_AddBoolToObject(o, "trashed", true);
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

bool bam_library_file_read(int64_t file_id, bool thumbnail, std::string *bytes, std::string *filename,
                           std::string *content_type, int *status) {
  if (status != nullptr) *status = 404;
  if (!s_initialized) {
    if (status != nullptr) *status = 503;
    return false;
  }
  LibRow f;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      if (status != nullptr) *status = 503;
      return false;
    }
    if (!fetch_lib_locked(db, file_id, &f)) {
      if (status != nullptr) *status = 404;
      return false;
    }
  }
  if (thumbnail) {
    if (!f.has_thumb || f.thumbnail_path.empty() || !read_file(full_path(f.thumbnail_path), bytes)) {
      if (status != nullptr) *status = 404;
      return false;
    }
    if (content_type != nullptr) *content_type = "image/png";
    if (filename != nullptr) *filename = "thumbnail.png";
  } else {
    if (!read_file(full_path(f.file_path), bytes)) {
      if (status != nullptr) *status = 404;
      return false;
    }
    if (content_type != nullptr) *content_type = "application/octet-stream";
    if (filename != nullptr) *filename = f.filename;
  }
  if (status != nullptr) *status = 200;
  return true;
}

}  // extern "C"
