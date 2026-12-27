// Phase 2c library core (schema v13: library_files + library_folders). Subset
// of upstream models/library.py + api/routes/library.py; see docs/LIBRARY.md.

#include "bam_library.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ctime>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "bam_threemf.h"
#include "esp_vfs_fat.h"
#include "mbedtls/sha256.h"

using namespace bamauth;

namespace {

std::string s_data_dir;

// ---- actor helpers ---------------------------------------------------------

int64_t actor_uid(const bam_library_actor_t *a) {
  if (a == nullptr || !a->auth_enabled || !a->has_user || a->user_id <= 0) return 0;
  return a->user_id;
}
bool sees_all(const bam_library_actor_t *a) { return a == nullptr || !a->auth_enabled || a->read_all; }
bool actor_is_owner(const bam_library_actor_t *a, bool has_creator, int64_t creator_id) {
  const int64_t uid = actor_uid(a);
  return uid > 0 && has_creator && creator_id == uid;
}

// ---- rows ------------------------------------------------------------------

struct LibRow {
  int64_t id = 0, file_size = 0, print_count = 0, folder_id = 0, project_id = 0, created_by_id = 0;
  bool is_external = false, clears_plate = false;
  bool has_folder = false, has_project = false, has_hash = false, has_thumb = false, has_meta = false,
       has_last_printed = false, has_notes = false, has_external_url = false, has_creator = false, has_u_name = false,
       has_folder_name = false, has_variant_group = false, has_variant_target = false, has_photos = false;
  int64_t variant_group_id = 0, variant_position = 0;
  bool has_fs_modified = false;
  std::string filename, file_path, file_type, file_hash, thumbnail_path, metadata, last_printed_at, notes, external_url,
      created_at, updated_at, u_username, folder_name, variant_target_model, photos, fs_modified_at;
};

const char *kLibSelect =
    "SELECT f.id, f.folder_id, f.project_id, f.is_external, f.filename, f.file_path, f.file_type, f.file_size, "
    "f.file_hash, f.thumbnail_path, f.file_metadata, f.print_count, f.last_printed_at, f.notes, f.clears_plate, "
    "f.external_url, f.source_url, f.created_by_id, f.deleted_at, f.created_at, f.updated_at, u.username, fo.name, "
    "f.variant_group_id, f.variant_position, f.variant_target_model, f.photos, f.fs_modified_at "
    "FROM library_files f LEFT JOIN users u ON u.id = f.created_by_id "
    "LEFT JOIN library_folders fo ON fo.id = f.folder_id";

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
  f.has_creator = col_has(st, 17);
  f.created_by_id = f.has_creator ? sqlite3_column_int64(st, 17) : 0;
  f.created_at = col_text(st, 19);
  f.updated_at = col_text(st, 20);
  f.u_username = col_opt(st, 21, &f.has_u_name);
  f.folder_name = col_opt(st, 22, &f.has_folder_name);
  f.has_variant_group = col_has(st, 23);
  f.variant_group_id = f.has_variant_group ? sqlite3_column_int64(st, 23) : 0;
  f.variant_position = col_has(st, 24) ? sqlite3_column_int64(st, 24) : 0;
  f.variant_target_model = col_opt(st, 25, &f.has_variant_target);
  f.photos = col_opt(st, 26, &f.has_photos);
  f.fs_modified_at = col_opt(st, 27, &f.has_fs_modified);
}

std::vector<std::string> lib_photo_list(const LibRow &f) {
  std::vector<std::string> out;
  if (!f.has_photos || f.photos.empty()) return out;
  cJSON *arr = cJSON_ParseWithLength(f.photos.data(), f.photos.size());
  if (arr == nullptr) return out;
  if (cJSON_IsArray(arr)) {
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, arr) {
      if (cJSON_IsString(it) && it->valuestring != nullptr) out.emplace_back(it->valuestring);
    }
  }
  cJSON_Delete(arr);
  return out;
}

cJSON *lib_photos_json(const std::vector<std::string> &photos) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  for (const auto &p : photos) cJSON_AddItemToArray(arr, cJSON_CreateString(p.c_str()));
  return arr;
}

struct FolderRow {
  int64_t id = 0, parent_id = 0, project_id = 0, archive_id = 0, created_by_id = 0;
  bool has_parent = false, has_project = false, has_archive = false, has_creator = false;
  bool is_external = false, shared = false;
  bool external_readonly = false, external_show_hidden = false;
  bool has_external_path = false, has_fs_modified = false;
  std::string name, created_at, updated_at, external_path, fs_modified_at;
};

const char *kFolderSelect =
    "SELECT id, name, parent_id, project_id, archive_id, is_external, shared, created_by_id, created_at, updated_at, "
    "external_readonly, external_show_hidden, external_path, fs_modified_at FROM library_folders";

void load_folder_row(sqlite3_stmt *st, FolderRow &f) {
  f = FolderRow{};
  f.id = sqlite3_column_int64(st, 0);
  f.name = col_text(st, 1);
  f.has_parent = col_has(st, 2);
  f.parent_id = sqlite3_column_int64(st, 2);
  f.has_project = col_has(st, 3);
  f.project_id = sqlite3_column_int64(st, 3);
  f.has_archive = col_has(st, 4);
  f.archive_id = sqlite3_column_int64(st, 4);
  f.is_external = sqlite3_column_int(st, 5) != 0;
  f.shared = sqlite3_column_int(st, 6) != 0;
  f.has_creator = col_has(st, 7);
  f.created_by_id = f.has_creator ? sqlite3_column_int64(st, 7) : 0;
  f.created_at = col_text(st, 8);
  f.updated_at = col_text(st, 9);
  f.external_readonly = sqlite3_column_int(st, 10) != 0;
  f.external_show_hidden = sqlite3_column_int(st, 11) != 0;
  f.has_external_path = col_has(st, 12);
  f.external_path = col_text(st, 12);
  f.has_fs_modified = col_has(st, 13);
  f.fs_modified_at = col_text(st, 13);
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
  add_nullable_str(o, "folder_name", f.has_folder && f.has_folder_name, f.folder_name);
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
  cJSON_AddItemToObject(o, "photos", lib_photos_json(lib_photo_list(f)));
  cJSON_AddNullToObject(o, "source_url");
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

struct ListVariantInfo {
  bool with_members = false;
  int64_t count = 0;
  bool has_name = false;
  std::string name;
  bool editable = false;
  bool elsewhere = false;
};

cJSON *lib_to_json_list_locked(sqlite3 *db, const LibRow &f, const ListVariantInfo &vi) {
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
  if (f.has_fs_modified && !f.fs_modified_at.empty()) cJSON_AddStringToObject(o, "fs_modified_at", to_iso_datetime(f.fs_modified_at).c_str());
  else cJSON_AddNullToObject(o, "fs_modified_at");
  cJSON *meta = parse_metadata(f);
  add_metadata_summary(o, meta);
  if (meta != nullptr) cJSON_Delete(meta);
  cJSON *tags = cJSON_CreateArray();
  {
    sqlite3_stmt *tst = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT t.id, t.name FROM library_file_tags ft JOIN library_tags t ON t.id = ft.tag_id "
                           "WHERE ft.file_id = ?1 ORDER BY t.id;",
                           -1, &tst, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(tst, 1, f.id);
      while (sqlite3_step(tst) == SQLITE_ROW) {
        cJSON *tag = cJSON_CreateObject();
        cJSON_AddNumberToObject(tag, "id", sqlite3_column_double(tst, 0));
        const std::string tn = col_text(tst, 1);
        cJSON_AddStringToObject(tag, "name", tn.c_str());
        cJSON_AddItemToArray(tags, tag);
      }
      sqlite3_finalize(tst);
    }
  }
  cJSON_AddItemToObject(o, "tags", tags);
  if (f.has_variant_group) {
    cJSON_AddNumberToObject(o, "variant_group_id", static_cast<double>(f.variant_group_id));
    cJSON_AddNumberToObject(o, "variant_count", static_cast<double>(vi.count));
    if (vi.with_members) {
      if (vi.has_name) cJSON_AddStringToObject(o, "variant_group_name", vi.name.c_str());
      else cJSON_AddNullToObject(o, "variant_group_name");
      cJSON_AddNumberToObject(o, "variant_position", static_cast<double>(f.variant_position));
      cJSON_AddBoolToObject(o, "variant_group_editable", vi.editable);
    } else {
      cJSON_AddNullToObject(o, "variant_group_name");
      cJSON_AddNullToObject(o, "variant_position");
      cJSON_AddNullToObject(o, "variant_group_editable");
    }
  } else {
    cJSON_AddNullToObject(o, "variant_group_id");
    cJSON_AddNumberToObject(o, "variant_count", 0);
    cJSON_AddNullToObject(o, "variant_group_name");
    cJSON_AddNullToObject(o, "variant_position");
    cJSON_AddNullToObject(o, "variant_group_editable");
  }
  cJSON_AddBoolToObject(o, "variant_elsewhere", vi.elsewhere);
  add_nullable_str(o, "folder_name", f.has_folder && f.has_folder_name, f.folder_name);
  add_nullable_str(o, "external_url", f.has_external_url, f.external_url);
  cJSON_AddBoolToObject(o, "clears_plate", f.clears_plate);
  cJSON_AddBoolToObject(o, "has_notes", f.has_notes && !f.notes.empty());
  cJSON_AddNumberToObject(o, "photo_count", static_cast<double>(lib_photo_list(f).size()));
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

bool fetch_folder_locked(sqlite3 *db, int64_t id, FolderRow *out) {
  const std::string sql = std::string(kFolderSelect) + " WHERE id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_folder_row(st, *out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

void load_all_folders_locked(sqlite3 *db, std::vector<FolderRow> *out) {
  out->clear();
  const std::string sql = std::string(kFolderSelect) + " ORDER BY name, id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      FolderRow f;
      load_folder_row(st, f);
      out->push_back(f);
    }
    sqlite3_finalize(st);
  }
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

constexpr const char *kInvalidZipDetail =
    "This .3mf file isn't a valid ZIP container. 3MF files are ZIP archives - either the file is corrupted or it's "
    "raw gcode renamed to .3mf. Re-export from your slicer using its 'Export Plate Sliced File' action.";

const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }

bool is_int_json(const cJSON *it) {
  return it != nullptr && cJSON_IsNumber(it) && std::isfinite(it->valuedouble) &&
         std::floor(it->valuedouble) == it->valuedouble && std::fabs(it->valuedouble) <= 9.0e15;
}

// ---- folder access helpers (caller holds DbLock) ---------------------------

bool folder_owned_by(const FolderRow &f, const bam_library_actor_t *actor) {
  return actor_is_owner(actor, f.has_creator, f.created_by_id);
}

bool folder_can_write(const FolderRow &f, const bam_library_actor_t *actor) {
  return sees_all(actor) || folder_owned_by(f, actor) || f.shared;
}

bool folder_can_rename(const FolderRow &f, const bam_library_actor_t *actor) {
  if (actor == nullptr || !actor->auth_enabled || actor->update_all) return true;
  return actor->update_own && folder_owned_by(f, actor);
}

// Folder ids a caller may see. Returns true when every folder is visible
// (auth off / library:read_all), false when `visible` holds the read_own set:
// own folders, shared folders, folders holding a live own file, and ancestors.
bool folder_visibility_locked(sqlite3 *db, const bam_library_actor_t *actor, std::set<int64_t> *visible) {
  visible->clear();
  if (sees_all(actor)) return true;
  const int64_t uid = actor_uid(actor);
  if (uid <= 0) return false;
  std::vector<FolderRow> all;
  load_all_folders_locked(db, &all);
  std::map<int64_t, const FolderRow *> by_id;
  for (const auto &f : all) by_id[f.id] = &f;
  std::set<int64_t> reachable;
  for (const auto &f : all) {
    if ((f.has_creator && f.created_by_id == uid) || f.shared) {
      reachable.insert(f.id);
      continue;
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT 1 FROM library_files WHERE folder_id = ?1 AND deleted_at IS NULL "
                           "AND created_by_id = ?2 LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, f.id);
      sqlite3_bind_int64(st, 2, uid);
      if (sqlite3_step(st) == SQLITE_ROW) reachable.insert(f.id);
      sqlite3_finalize(st);
    }
  }
  *visible = reachable;
  for (int64_t fid : reachable) {
    auto it = by_id.find(fid);
    int64_t parent = (it != by_id.end() && it->second->has_parent) ? it->second->parent_id : 0;
    int guard = 0;
    while (parent != 0 && visible->insert(parent).second && guard++ < 1000) {
      auto pit = by_id.find(parent);
      if (pit == by_id.end()) break;
      parent = pit->second->has_parent ? pit->second->parent_id : 0;
    }
  }
  return false;
}

bool folder_is_visible(sqlite3 *db, int64_t folder_id, const bam_library_actor_t *actor) {
  std::set<int64_t> visible;
  if (folder_visibility_locked(db, actor, &visible)) return true;
  return visible.count(folder_id) != 0;
}

void folder_file_stats_locked(sqlite3 *db, int64_t folder_id, int64_t owner_filter, int64_t *count,
                              std::string *latest_updated) {
  *count = 0;
  latest_updated->clear();
  const std::string sql =
      "SELECT COUNT(*), MAX(COALESCE(fs_modified_at, updated_at)) FROM library_files WHERE folder_id = ?1 "
      "AND deleted_at IS NULL" + std::string(owner_filter > 0 ? " AND created_by_id = ?2" : "") + ";";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, folder_id);
    if (owner_filter > 0) sqlite3_bind_int64(st, 2, owner_filter);
    if (sqlite3_step(st) == SQLITE_ROW) {
      *count = sqlite3_column_int64(st, 0);
      if (col_has(st, 1)) *latest_updated = col_text(st, 1);
    }
    sqlite3_finalize(st);
  }
}

// Non-empty string reason when `actor` may not delete `f` with its own
// delete permission (upstream folder_delete_blocker); "" when allowed.
std::string folder_delete_blocker_locked(sqlite3 *db, const FolderRow &f, const bam_library_actor_t *actor) {
  if (actor == nullptr || !actor->auth_enabled || actor->delete_all) return "";
  if (!actor->delete_own) return "Deleting folders requires library:delete_own or library:delete_all";
  if (f.is_external) return "External folders can only be deleted by users with library:delete_all";
  if (f.has_project || f.has_archive) {
    return "Folders linked to a project or archive can only be deleted by users with library:delete_all";
  }
  std::vector<FolderRow> all;
  load_all_folders_locked(db, &all);
  std::map<int64_t, std::vector<int64_t>> children;
  std::map<int64_t, const FolderRow *> by_id;
  for (const auto &x : all) {
    by_id[x.id] = &x;
    if (x.has_parent) children[x.parent_id].push_back(x.id);
  }
  auto has_files = [&](int64_t fid) {
    sqlite3_stmt *st = nullptr;
    bool any = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM library_files WHERE folder_id = ?1 LIMIT 1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, fid);
      any = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
    return any;
  };
  if (!f.has_creator) {
    if (!children[f.id].empty()) return "Only empty folders can be deleted without library:delete_all";
    if (has_files(f.id)) {
      return "Only empty folders can be deleted without library:delete_all (the folder may contain trashed files)";
    }
    return "";
  }
  if (!folder_owned_by(f, actor)) return "Only the folder's owner can delete it without library:delete_all";
  const int64_t uid = actor_uid(actor);
  std::vector<int64_t> stack{f.id};
  std::set<int64_t> seen;
  while (!stack.empty()) {
    const int64_t fid = stack.back();
    stack.pop_back();
    if (!seen.insert(fid).second) continue;
    if (fid != f.id) {
      auto it = by_id.find(fid);
      if (it == by_id.end()) continue;
      const FolderRow &sub = *it->second;
      if (!folder_owned_by(sub, actor)) {
        return "The folder contains folders of other users; deleting it requires library:delete_all";
      }
      if (sub.is_external || sub.has_project || sub.has_archive) {
        return "The folder contains external or linked folders; deleting it requires library:delete_all";
      }
    }
    {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db,
                             "SELECT 1 FROM library_files WHERE folder_id = ?1 AND "
                             "(created_by_id IS NULL OR created_by_id <> ?2) LIMIT 1;",
                             -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, fid);
        sqlite3_bind_int64(st, 2, uid);
        const bool foreign = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        if (foreign) {
          return "The folder contains files of other users (the folder may contain trashed files); deleting it "
                 "requires library:delete_all";
        }
      }
    }
    for (int64_t child : children[fid]) stack.push_back(child);
  }
  return "";
}

// Printer scope (#1727) for library callers, resolved while DbLock is held.
struct LibraryPrinterScope {
  bool unrestricted = true;
  std::vector<int64_t> ids;  // sorted allowed printer ids when restricted
};

LibraryPrinterScope library_printer_scope_locked(const bam_library_actor_t *actor) {
  LibraryPrinterScope scope;
  if (actor == nullptr) return scope;
  bam_auth_caller_t caller = {};
  caller.auth_enabled = actor->auth_enabled;
  caller.via_api_key = actor->via_api_key;
  caller.via_jwt = actor->via_jwt;
  caller.has_user = actor->has_user;
  caller.user_id = actor->user_id;
  std::snprintf(caller.username, sizeof(caller.username), "%.99s", actor->username);
  caller.is_admin = actor->is_admin;
  caller.has_api_key = actor->has_api_key;
  caller.api_key_id = actor->api_key_id;
  bool unrestricted = false;
  std::vector<int64_t> ids;
  bam_auth_printer_scope_ids_locked(&caller, &unrestricted, &ids);
  scope.unrestricted = unrestricted;
  if (!unrestricted) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    scope.ids = std::move(ids);
  }
  return scope;
}

// Printed_in_scope (#1727): archive printer NULL/in-scope, or any printer-log
// run of the archive on an in-scope printer.
bool archive_allows_scope_locked(sqlite3 *db, int64_t archive_id, bool has_printer, int64_t printer_id,
                                 const LibraryPrinterScope &scope) {
  if (scope.unrestricted) return true;
  if (!has_printer) return true;
  if (std::binary_search(scope.ids.begin(), scope.ids.end(), printer_id)) return true;
  if (scope.ids.empty()) return false;
  std::string in = "(";
  for (size_t i = 0; i < scope.ids.size(); i++) {
    if (i > 0) in += ",";
    in += std::to_string(scope.ids[i]);
  }
  in += ")";
  const std::string sql =
      "SELECT 1 FROM print_log_entries WHERE archive_id = ?1 AND printer_id IS NOT NULL "
      "AND printer_id IN " + in + " LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, archive_id);
  const bool found = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return found;
}

bool archive_link_locked(sqlite3 *db, int64_t archive_id, const bam_library_actor_t *actor, int64_t *out_id,
                         std::string *out_name) {
  *out_id = 0;
  out_name->clear();
  if (archive_id <= 0) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT print_name, filename, created_by_id, deleted_at, printer_id FROM print_archives "
                         "WHERE id = ?1 LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, archive_id);
  bool linkable = false;
  if (sqlite3_step(st) == SQLITE_ROW && !col_has(st, 3)) {
    const std::string pn = col_text(st, 0);
    const std::string fn = col_text(st, 1);
    const bool has_creator = col_has(st, 2);
    const int64_t creator = has_creator ? sqlite3_column_int64(st, 2) : 0;
    if (sees_all(actor) || actor_is_owner(actor, has_creator, creator)) {
      const bool has_printer = col_has(st, 4);
      const int64_t printer_id = has_printer ? sqlite3_column_int64(st, 4) : 0;
      const LibraryPrinterScope scope = library_printer_scope_locked(actor);
      if (archive_allows_scope_locked(db, archive_id, has_printer, printer_id, scope)) {
        *out_name = !pn.empty() ? pn : fn;
        *out_id = archive_id;
        linkable = true;
      }
    }
  }
  sqlite3_finalize(st);
  return linkable;
}

// Common FolderResponse fields (everything except created_at/updated_at and
// tree `children`). `latest_override` replaces the computed leaf activity when
// non-null (tree bubbling).
cJSON *folder_common_json_locked(sqlite3 *db, const FolderRow &f, const bam_library_actor_t *actor,
                                 const std::string *latest_override) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  const int64_t owner_filter = sees_all(actor) ? 0 : actor_uid(actor);
  int64_t file_count = 0;
  std::string latest_file;
  folder_file_stats_locked(db, f.id, owner_filter, &file_count, &latest_file);
  std::string latest = (f.has_fs_modified && !f.fs_modified_at.empty()) ? f.fs_modified_at : f.updated_at;
  if (!latest_file.empty() && latest_file > latest) latest = latest_file;
  if (latest_override != nullptr) latest = *latest_override;
  int64_t link_id = 0;
  std::string link_name;
  if (f.has_archive) archive_link_locked(db, f.archive_id, actor, &link_id, &link_name);
  cJSON_AddNumberToObject(o, "id", static_cast<double>(f.id));
  cJSON_AddStringToObject(o, "name", f.name.c_str());
  add_nullable_num(o, "parent_id", f.has_parent, static_cast<double>(f.parent_id));
  add_nullable_num(o, "project_id", f.has_project, static_cast<double>(f.project_id));
  add_nullable_num(o, "archive_id", link_id > 0, static_cast<double>(link_id));
  cJSON_AddNullToObject(o, "project_name");
  add_nullable_str(o, "archive_name", link_id > 0, link_name);
  cJSON_AddBoolToObject(o, "is_external", f.is_external);
  add_nullable_str(o, "external_path", f.has_external_path, f.external_path);
  cJSON_AddBoolToObject(o, "external_readonly", f.external_readonly);
  cJSON_AddNumberToObject(o, "file_count", static_cast<double>(file_count));
  if (!latest.empty()) cJSON_AddStringToObject(o, "latest_activity_at", to_iso_datetime(latest).c_str());
  else cJSON_AddNullToObject(o, "latest_activity_at");
  add_nullable_num(o, "created_by_id", f.has_creator, static_cast<double>(f.created_by_id));
  cJSON_AddBoolToObject(o, "shared", f.shared);
  cJSON_AddBoolToObject(o, "can_write", folder_can_write(f, actor));
  cJSON_AddBoolToObject(o, "can_rename", folder_can_rename(f, actor));
  cJSON_AddBoolToObject(o, "can_delete", folder_delete_blocker_locked(db, f, actor).empty());
  return o;
}

cJSON *folder_response_locked(sqlite3 *db, const FolderRow &f, const bam_library_actor_t *actor) {
  cJSON *o = folder_common_json_locked(db, f, actor, nullptr);
  if (o == nullptr) return nullptr;
  cJSON_AddBoolToObject(o, "external_show_hidden", f.external_show_hidden);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(f.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(f.updated_at).c_str());
  return o;
}

cJSON *folder_get_locked(sqlite3 *db, int64_t folder_id, const bam_library_actor_t *actor, int *status) {
  FolderRow f;
  if (!fetch_folder_locked(db, folder_id, &f)) return status_error(404, "Folder not found", status);
  if (!sees_all(actor) && !folder_is_visible(db, folder_id, actor)) {
    return status_error(404, "Folder not found", status);
  }
  cJSON *o = folder_response_locked(db, f, actor);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

// Returns "" when the folder exists and is visible, "404" when missing or
// unseen, "403" when visible but not writable by `actor`.
const char *folder_writable_check_locked(sqlite3 *db, int64_t folder_id, const bam_library_actor_t *actor) {
  if (!sees_all(actor) && !folder_is_visible(db, folder_id, actor)) return "404";
  FolderRow f;
  if (!fetch_folder_locked(db, folder_id, &f)) return "404";
  if (!folder_can_write(f, actor)) return "403";
  return "";
}

// release_queue_references (upstream services/library_trash.py): queue rows
// still waiting on a file that is being hard-deleted are cancelled with the
// file name in error_message; every remaining row loses the library link.
void release_file_queue_refs_locked(sqlite3 *db, int64_t file_id, const std::string &filename) {
  const std::string msg = "'" + filename + "' was deleted from the library";
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP, error_message = ?1 "
      "WHERE library_file_id = ?2 AND archive_id IS NULL AND status IN ('pending', 'skipped');";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, msg.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, file_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  exec_sql_locked(("UPDATE print_queue SET library_file_id = NULL WHERE library_file_id = " +
                   std::to_string(file_id) + ";")
                      .c_str());
  // delete_dependent_variants: FK cascades are not enforced on SQLite.
  exec_sql_locked(("DELETE FROM print_queue_variants WHERE library_file_id = " + std::to_string(file_id) + ";")
                      .c_str());
}

// Deletes a folder subtree (folders, files on disk + rows, queue references).
bool delete_folder_tree_locked(sqlite3 *db, int64_t folder_id, int *status) {
  std::vector<FolderRow> all;
  load_all_folders_locked(db, &all);
  std::map<int64_t, std::vector<int64_t>> children;
  for (const auto &x : all) {
    if (x.has_parent) children[x.parent_id].push_back(x.id);
  }
  std::vector<int64_t> folder_ids;
  std::vector<int64_t> stack{folder_id};
  while (!stack.empty()) {
    const int64_t fid = stack.back();
    stack.pop_back();
    if (std::find(folder_ids.begin(), folder_ids.end(), fid) != folder_ids.end()) continue;
    folder_ids.push_back(fid);
    for (int64_t c : children[fid]) stack.push_back(c);
  }
  struct Doomed {
    int64_t id = 0;
    std::string filename, file_path, thumb_path;
  };
  std::vector<Doomed> doomed;
  for (int64_t fid : folder_ids) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, filename, file_path, thumbnail_path FROM library_files WHERE folder_id = ?1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, fid);
      while (sqlite3_step(st) == SQLITE_ROW) {
        Doomed d;
        d.id = sqlite3_column_int64(st, 0);
        d.filename = col_text(st, 1);
        bool hp = false;
        d.file_path = col_opt(st, 2, &hp);
        bool ht = false;
        d.thumb_path = col_opt(st, 3, &ht);
        doomed.push_back(d);
      }
      sqlite3_finalize(st);
    }
  }
  for (const auto &d : doomed) {
    if (!d.file_path.empty()) unlink(full_path(d.file_path).c_str());
    if (!d.thumb_path.empty()) unlink(full_path(d.thumb_path).c_str());
    release_file_queue_refs_locked(db, d.id, d.filename);
    exec_sql_locked(("DELETE FROM library_file_tags WHERE file_id = " + std::to_string(d.id) + ";").c_str());
  }
  for (int64_t fid : folder_ids) {
    if (!exec_sql_locked(("DELETE FROM library_files WHERE folder_id = " + std::to_string(fid) + ";").c_str())) {
      if (status != nullptr) *status = 500;
      return false;
    }
  }
  for (int64_t fid : folder_ids) {
    if (!exec_sql_locked(("DELETE FROM library_folders WHERE id = " + std::to_string(fid) + ";").c_str())) {
      if (status != nullptr) *status = 500;
      return false;
    }
  }
  return true;
}


// ---- variant group helpers (caller holds DbLock) ---------------------------

struct VariantGroupRow {
  int64_t id = 0, created_by_id = 0;
  bool has_creator = false;
  std::string name;
};

struct VariantMemberInput {
  int64_t file_id = 0;
  bool has_target = false;
  std::string target_model;
};

bool variant_is_sliced_type(const LibRow &f) { return f.file_type == "gcode.3mf" || f.file_type == "gcode"; }

// Mirrors the queue's normalize_model_name: internal codes / "Bambu Lab ..."
// names resolve to short names, the "Bambu Lab " prefix is stripped otherwise.
std::string variant_normalize_model(const std::string &raw) {
  std::string s = trim_copy(raw);
  if (s.empty()) return "";
  static const struct {
    const char *from;
    const char *to;
  } kMap[] = {
      {"BL-P001", "X1C"}, {"BL-P002", "X1"},  {"C13", "X1E"},     {"C11", "P1P"},   {"C12", "P1S"},
      {"P1P", "P1P"},     {"P1S", "P1S"},     {"N7", "P2S"},      {"P2S", "P2S"},   {"N6", "X2D"},
      {"N9", "A2L"},      {"A11", "A1"},      {"A12", "A1 Mini"}, {"N1", "A1 Mini"}, {"N2S", "A1"},
      {"A04", "A1 Mini"}, {"O1D", "H2D"},     {"O1E", "H2D Pro"}, {"O2D", "H2D Pro"}, {"O1C", "H2C"},
      {"O1C2", "H2C"},    {"O1S", "H2S"},     {"N10", "H3C"},     {"Bambu Lab X1 Carbon", "X1C"},
      {"Bambu Lab X1", "X1"}, {"Bambu Lab X1E", "X1E"}, {"Bambu Lab P1S", "P1S"}, {"Bambu Lab P1P", "P1P"},
      {"Bambu Lab P2S", "P2S"}, {"Bambu Lab A1", "A1"}, {"Bambu Lab A1 Mini", "A1 Mini"},
      {"Bambu Lab A1 mini", "A1 Mini"}, {"Bambu Lab A1M", "A1 Mini"}, {"Bambu Lab H2D", "H2D"},
      {"Bambu Lab H2D Pro", "H2D Pro"}, {"Bambu Lab H2C", "H2C"}, {"Bambu Lab H2S", "H2S"},
      {"Bambu Lab X2D", "X2D"}, {"Bambu Lab A2L", "A2L"}, {"Bambu Lab H3C", "H3C"}, {"Bambu Lab P3C", "P3C"},
  };
  for (const auto &e : kMap) {
    if (s == e.from) return e.to;
  }
  const std::string low = to_lower_ascii(s);
  if (low.rfind("bambu lab ", 0) == 0) s = trim_copy(s.substr(10));
  return s;
}

std::string variant_metadata_model(const LibRow &f) {
  if (!f.has_meta || f.metadata.empty()) return "";
  cJSON *m = cJSON_ParseWithLength(f.metadata.data(), f.metadata.size());
  if (m == nullptr) return "";
  std::string raw;
  if (cJSON_IsObject(m)) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, "sliced_for_model");
    if (cJSON_IsString(it) && it->valuestring != nullptr) raw = it->valuestring;
  }
  cJSON_Delete(m);
  return raw;
}

// Precedence: explicit request choice, durable override on the file, metadata.
std::string variant_resolve_model(const LibRow &f, const std::string *explicit_model = nullptr) {
  std::string raw;
  if (explicit_model != nullptr && !explicit_model->empty()) raw = *explicit_model;
  else if (f.has_variant_target) raw = f.variant_target_model;
  else raw = variant_metadata_model(f);
  return variant_normalize_model(raw);
}

std::string variant_shown_filename(const LibRow &f, const bam_library_actor_t *actor, bool can_see_all) {
  if (can_see_all || actor == nullptr || !actor->auth_enabled) return f.filename;
  const int64_t uid = actor_uid(actor);
  if (uid > 0 && f.has_creator && f.created_by_id == uid) return f.filename;
  return "another file";
}

bool variant_load_file_locked(sqlite3 *db, int64_t file_id, const bam_library_actor_t *actor, bool can_access_all,
                              LibRow *out) {
  if (!fetch_lib_locked(db, file_id, out)) return false;
  if (actor != nullptr && actor->auth_enabled && !can_access_all) {
    const int64_t uid = actor_uid(actor);
    if (uid <= 0 || !out->has_creator || out->created_by_id != uid) return false;
  }
  return true;
}

bool variant_fetch_group_locked(sqlite3 *db, int64_t group_id, VariantGroupRow *out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id, name, created_by_id FROM file_variant_groups WHERE id = ?1 LIMIT 1;", -1, &st,
                         nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, group_id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    out->id = sqlite3_column_int64(st, 0);
    out->name = col_text(st, 1);
    out->has_creator = col_has(st, 2);
    out->created_by_id = out->has_creator ? sqlite3_column_int64(st, 2) : 0;
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

std::vector<LibRow> variant_load_members_locked(sqlite3 *db, int64_t group_id, const bam_library_actor_t *actor,
                                                bool can_see_all) {
  std::vector<LibRow> out;
  const bool own_only = actor != nullptr && actor->auth_enabled && !can_see_all;
  const int64_t uid = actor_uid(actor);
  if (own_only && uid <= 0) return out;
  std::string sql =
      std::string(kLibSelect) + " WHERE f.deleted_at IS NULL AND f.variant_group_id = " + std::to_string(group_id);
  if (own_only) sql += " AND f.created_by_id = " + std::to_string(uid);
  sql += " ORDER BY f.variant_position, f.id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      LibRow f;
      load_lib_row(st, f);
      out.push_back(f);
    }
    sqlite3_finalize(st);
  }
  return out;
}

// A stored group name is hidden from callers who cannot read every member
// unless they created the group or it matches one of their visible members.
bool variant_group_name_visible_locked(sqlite3 *db, const VariantGroupRow &g, const bam_library_actor_t *actor,
                                       bool can_see_all, std::string *out) {
  if (can_see_all || actor == nullptr || !actor->auth_enabled) {
    *out = g.name;
    return true;
  }
  const int64_t uid = actor_uid(actor);
  if (uid <= 0) return false;
  if (g.has_creator && g.created_by_id == uid) {
    *out = g.name;
    return true;
  }
  bool hit = false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT 1 FROM library_files WHERE variant_group_id = ?1 AND deleted_at IS NULL AND "
                         "created_by_id = ?2 AND filename = ?3 LIMIT 1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, g.id);
    sqlite3_bind_int64(st, 2, uid);
    sqlite3_bind_text(st, 3, g.name.c_str(), -1, SQLITE_TRANSIENT);
    hit = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
  }
  if (hit) *out = g.name;
  return hit;
}

cJSON *variant_group_response_locked(sqlite3 *db, int64_t group_id, const bam_library_actor_t *actor,
                                     bool require_members, int *status) {
  VariantGroupRow g;
  if (!variant_fetch_group_locked(db, group_id, &g)) return status_error(404, "Variant group not found", status);
  const bool see_all = sees_all(actor);
  const std::vector<LibRow> members = variant_load_members_locked(db, group_id, actor, see_all);
  if (require_members && members.empty()) return status_error(404, "Variant group not found", status);
  std::string name;
  if (!variant_group_name_visible_locked(db, g, actor, see_all, &name)) {
    name = members.empty() ? "" : members[0].filename;
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(g.id));
  cJSON_AddStringToObject(o, "name", name.c_str());
  cJSON *arr = cJSON_CreateArray();
  for (const auto &f : members) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "library_file_id", static_cast<double>(f.id));
    cJSON_AddStringToObject(m, "filename", f.filename.c_str());
    const std::string target = variant_resolve_model(f, nullptr);
    cJSON_AddStringToObject(m, "target_model", target.c_str());
    cJSON_AddNumberToObject(m, "position", static_cast<double>(f.variant_position));
    cJSON_AddBoolToObject(m, "clears_plate", f.clears_plate);
    cJSON_AddItemToArray(arr, m);
  }
  cJSON_AddItemToObject(o, "members", arr);
  if (status != nullptr) *status = 200;
  return o;
}

// nullptr when the group may be changed; otherwise an error object with
// *status set (404 for missing/invisible, 403 when a live member is foreign).
cJSON *variant_authorize_group_change_locked(sqlite3 *db, int64_t group_id, const bam_library_actor_t *actor,
                                             int *status) {
  VariantGroupRow g;
  if (!variant_fetch_group_locked(db, group_id, &g)) return status_error(404, "Variant group not found", status);
  const bool can_update_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  if (can_update_all) return nullptr;
  const bool see_all = actor->read_all;
  const std::vector<LibRow> visible = variant_load_members_locked(db, group_id, actor, see_all);
  if (visible.empty()) return status_error(404, "Variant group not found", status);
  const int64_t uid = actor_uid(actor);
  bool foreign = false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT 1 FROM library_files WHERE variant_group_id = ?1 AND deleted_at IS NULL AND "
                         "(created_by_id IS NULL OR created_by_id <> ?2) LIMIT 1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, group_id);
    sqlite3_bind_int64(st, 2, uid);
    foreign = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
  }
  if (foreign) return status_error(403, "You may not change this variant group", status);
  return nullptr;
}

bool variant_parse_member_spec(const cJSON *it, VariantMemberInput *out) {
  if (it == nullptr || !cJSON_IsObject(it)) return false;
  const cJSON *fid = cJSON_GetObjectItemCaseSensitive(it, "library_file_id");
  if (!is_int_json(fid)) return false;
  out->file_id = static_cast<int64_t>(fid->valuedouble);
  const cJSON *tm = cJSON_GetObjectItemCaseSensitive(it, "target_model");
  if (tm != nullptr && !cJSON_IsNull(tm)) {
    if (!cJSON_IsString(tm) || tm->valuestring == nullptr) return false;
    const std::string s(tm->valuestring);
    if (s.size() > 50) return false;
    out->has_target = true;
    out->target_model = s;
  }
  return true;
}

// Optional positive-int field: absent/null -> *present=false; invalid -> false.
bool read_opt_int_field(const cJSON *b, const char *k, int64_t *out, bool *present) {
  const cJSON *it = field(b, k);
  *present = it != nullptr && !cJSON_IsNull(it);
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!is_int_json(it)) return false;
  *out = static_cast<int64_t>(it->valuedouble);
  return true;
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
      // Phase 2c: external file mtime (schema v25).
      "ALTER TABLE library_files ADD COLUMN fs_modified_at DATETIME;",
      "CREATE INDEX IF NOT EXISTS ix_library_files_deleted_at ON library_files (deleted_at);",
      "CREATE INDEX IF NOT EXISTS ix_library_files_file_hash ON library_files (file_hash);",
      // Phase 2c: library folders (schema v13)
      "CREATE TABLE IF NOT EXISTS library_folders ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL, "
      "parent_id INTEGER REFERENCES library_folders (id) ON DELETE CASCADE, "
      "project_id INTEGER, archive_id INTEGER, is_external BOOLEAN NOT NULL DEFAULT 0, "
      "external_readonly BOOLEAN NOT NULL DEFAULT 0, external_show_hidden BOOLEAN NOT NULL DEFAULT 0, "
      "external_path VARCHAR(500), created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "shared BOOLEAN NOT NULL DEFAULT 0, fs_modified_at DATETIME, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_library_folders_parent_id ON library_folders (parent_id);",
      // Phase 2c: library tags + file associations (schema v14)
      "CREATE TABLE IF NOT EXISTS library_tags ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(64) NOT NULL, "
      "name_key VARCHAR(64) NOT NULL UNIQUE, created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_library_tags_name_key ON library_tags (name_key);",
      "CREATE TABLE IF NOT EXISTS library_file_tags ("
      "file_id INTEGER NOT NULL REFERENCES library_files (id) ON DELETE CASCADE, "
      "tag_id INTEGER NOT NULL REFERENCES library_tags (id) ON DELETE CASCADE, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, PRIMARY KEY (file_id, tag_id));",
      "CREATE INDEX IF NOT EXISTS ix_library_file_tags_tag_id ON library_file_tags (tag_id);",
      // Phase 2c: library variant groups (#671 / #2570), schema v15
      "CREATE TABLE IF NOT EXISTS file_variant_groups ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL, "
      "created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_library_files_variant_group_id ON library_files (variant_group_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '25') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 25 THEN '25' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  return ESP_OK;
}

// ---- files -----------------------------------------------------------------

cJSON *bam_library_files_list_json(bool has_folder_filter, int64_t folder_id, bool include_root,
                                   bool internal_only, bool external_only, const int64_t *tag_ids,
                                   size_t tag_ids_count, bool with_variant_members,
                                   const bam_library_actor_t *actor, int *status) {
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
  const bool see_all = sees_all(actor);
  const int64_t owner_filter = see_all ? 0 : actor_uid(actor);
  std::string sql = std::string(kLibSelect) + " WHERE f.deleted_at IS NULL";
  if (tag_ids != nullptr && tag_ids_count > 0) {
    // Tag filter is cross-cutting: it bypasses folder/root/internal/external
    // scoping and requires ALL listed tags (AND semantics).
    for (size_t i = 0; i < tag_ids_count; i++) {
      sql += " AND EXISTS (SELECT 1 FROM library_file_tags ft" + std::to_string(i) + " WHERE ft" +
             std::to_string(i) + ".file_id = f.id AND ft" + std::to_string(i) + ".tag_id = " +
             std::to_string(tag_ids[i]) + ")";
    }
  } else {
    if (has_folder_filter) {
      sql += " AND f.folder_id = " + std::to_string(folder_id);
    } else if (include_root) {
      sql += " AND f.folder_id IS NULL";
    }
    if (internal_only) sql += " AND f.is_external = 0";
    if (external_only) sql += " AND f.is_external = 1";
  }
  if (owner_filter > 0) sql += " AND f.created_by_id = " + std::to_string(owner_filter);
  sql += " ORDER BY f.created_at DESC, f.id DESC;";
  std::vector<LibRow> rows;
  std::set<int64_t> elsewhere_ids;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      LibRow f;
      load_lib_row(st, f);
      rows.push_back(f);
    }
    sqlite3_finalize(st);
  }
  std::set<int64_t> group_ids;
  for (const auto &f : rows) {
    if (f.has_variant_group) group_ids.insert(f.variant_group_id);
  }
  // Variant members the filters left out (#3628): appended after the listing
  // in group/position order and flagged variant_elsewhere.
  if (with_variant_members && !group_ids.empty()) {
    std::string gsql = std::string(kLibSelect) + " WHERE f.deleted_at IS NULL AND f.variant_group_id IN (";
    bool first = true;
    for (int64_t gid : group_ids) {
      if (!first) gsql += ",";
      gsql += std::to_string(gid);
      first = false;
    }
    gsql += ")";
    if (owner_filter > 0) gsql += " AND f.created_by_id = " + std::to_string(owner_filter);
    if (internal_only) gsql += " AND f.is_external = 0";
    if (external_only) gsql += " AND f.is_external = 1";
    gsql += " ORDER BY f.variant_group_id, f.variant_position, f.id;";
    std::set<int64_t> shown_ids;
    for (const auto &f : rows) shown_ids.insert(f.id);
    sqlite3_stmt *gst = nullptr;
    if (sqlite3_prepare_v2(db, gsql.c_str(), -1, &gst, nullptr) == SQLITE_OK) {
      while (sqlite3_step(gst) == SQLITE_ROW) {
        LibRow f;
        load_lib_row(gst, f);
        if (shown_ids.count(f.id) != 0) continue;
        rows.push_back(f);
        elsewhere_ids.insert(f.id);
      }
      sqlite3_finalize(gst);
    }
  }
  for (const auto &f : rows) {
    if (f.has_variant_group) group_ids.insert(f.variant_group_id);
  }
  std::map<int64_t, int64_t> variant_counts;
  std::set<int64_t> editable_groups;
  std::map<int64_t, std::string> masked_names;
  if (!group_ids.empty()) {
    std::string in_list;
    for (int64_t gid : group_ids) {
      if (!in_list.empty()) in_list += ",";
      in_list += std::to_string(gid);
    }
    // Counts across the whole group, restricted to members the caller may see.
    const std::string csql =
        "SELECT variant_group_id, COUNT(*) FROM library_files WHERE deleted_at IS NULL AND variant_group_id IN (" +
        in_list + ")" + (owner_filter > 0 ? " AND created_by_id = " + std::to_string(owner_filter) : "") +
        " GROUP BY variant_group_id;";
    sqlite3_stmt *cst = nullptr;
    if (sqlite3_prepare_v2(db, csql.c_str(), -1, &cst, nullptr) == SQLITE_OK) {
      while (sqlite3_step(cst) == SQLITE_ROW) {
        variant_counts[sqlite3_column_int64(cst, 0)] = sqlite3_column_int64(cst, 1);
      }
      sqlite3_finalize(cst);
    }
    if (with_variant_members) {
      std::map<int64_t, VariantGroupRow> groups;
      const std::string gnames =
          "SELECT id, name, created_by_id FROM file_variant_groups WHERE id IN (" + in_list + ") ORDER BY id;";
      sqlite3_stmt *rst = nullptr;
      if (sqlite3_prepare_v2(db, gnames.c_str(), -1, &rst, nullptr) == SQLITE_OK) {
        while (sqlite3_step(rst) == SQLITE_ROW) {
          VariantGroupRow g;
          g.id = sqlite3_column_int64(rst, 0);
          g.name = col_text(rst, 1);
          g.has_creator = col_has(rst, 2);
          g.created_by_id = g.has_creator ? sqlite3_column_int64(rst, 2) : 0;
          groups[g.id] = g;
        }
        sqlite3_finalize(rst);
      }
      for (const auto &kv : groups) {
        std::string visible_name;
        if (variant_group_name_visible_locked(db, kv.second, actor, see_all, &visible_name)) {
          masked_names[kv.first] = visible_name;
        }
      }
      // Whether the caller may change each group: update_all, or update_own
      // and every live member is theirs.
      const bool auth_on = actor != nullptr && actor->auth_enabled;
      const bool update_all = !auth_on || actor->update_all;
      const int64_t uid = actor_uid(actor);
      if (update_all) {
        editable_groups = group_ids;
      } else if (uid > 0 && actor->update_own) {
        const std::string esql =
            "SELECT variant_group_id, COUNT(*), SUM(CASE WHEN created_by_id = " + std::to_string(uid) +
            " THEN 1 ELSE 0 END) FROM library_files WHERE deleted_at IS NULL AND variant_group_id IN (" + in_list +
            ") GROUP BY variant_group_id;";
        sqlite3_stmt *est = nullptr;
        if (sqlite3_prepare_v2(db, esql.c_str(), -1, &est, nullptr) == SQLITE_OK) {
          while (sqlite3_step(est) == SQLITE_ROW) {
            const int64_t total = sqlite3_column_int64(est, 1);
            const int64_t mine = col_has(est, 2) ? sqlite3_column_int64(est, 2) : 0;
            if (mine > 0 && mine == total) editable_groups.insert(sqlite3_column_int64(est, 0));
          }
          sqlite3_finalize(est);
        }
      }
    }
  }
  for (const auto &f : rows) {
    ListVariantInfo vi;
    vi.with_members = with_variant_members;
    vi.elsewhere = elsewhere_ids.count(f.id) != 0;
    if (f.has_variant_group) {
      const auto c = variant_counts.find(f.variant_group_id);
      vi.count = c != variant_counts.end() ? c->second : 0;
      const auto n = masked_names.find(f.variant_group_id);
      if (n != masked_names.end()) {
        vi.has_name = true;
        vi.name = n->second;
      }
      vi.editable = editable_groups.count(f.variant_group_id) != 0;
    }
    cJSON *item = lib_to_json_list_locked(db, f, vi);
    if (item != nullptr) cJSON_AddItemToArray(arr, item);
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

int lib_b64_val(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

bool lib_base64_decode(const std::string &raw, std::vector<uint8_t> *out) {
  int buf = 0, bits = 0;
  out->clear();
  for (unsigned char c : raw) {
    if (c == '=') break;
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    const int v = lib_b64_val(c);
    if (v < 0) return false;
    buf = (buf << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out->push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
    }
  }
  return !out->empty();
}

std::vector<uint8_t> lib_gcode_thumbnail(const uint8_t *data, size_t len) {
  const size_t cap = len < 50000 ? len : 50000;
  const std::string text(reinterpret_cast<const char *>(data), cap);
  bool in_thumb = false;
  bool have_best = false;
  int best_size = 0;
  std::string lines;
  std::vector<uint8_t> result;
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    std::string line = nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
    const size_t b = line.find_first_not_of(" \t\r");
    const size_t e = line.find_last_not_of(" \t\r");
    line = b == std::string::npos ? "" : line.substr(b, e - b + 1);
    if (line.rfind("; thumbnail begin", 0) == 0) {
      in_thumb = true;
      lines.clear();
      const size_t x = line.find('x');
      int width = 0;
      if (x != std::string::npos) {
        size_t s = x;
        while (s > 0 && std::isdigit(static_cast<unsigned char>(line[s - 1]))) s--;
        if (s < x) width = atoi(line.substr(s, x - s).c_str());
      }
      best_size = width;
    } else if (line.rfind("; thumbnail end", 0) == 0) {
      if (in_thumb && !lines.empty()) {
        std::vector<uint8_t> decoded;
        if (lib_base64_decode(lines, &decoded)) {
          if (result.empty() || (best_size > 0 && best_size <= 300 && best_size >= (have_best ? 0 : 0) &&
                                 (!have_best || best_size > 0))) {
            result = decoded;
            have_best = best_size > 0 && best_size <= 300;
          }
        }
      }
      in_thumb = false;
      lines.clear();
    } else if (in_thumb && !line.empty() && line[0] == ';') {
      std::string part = line.substr(1);
      const size_t pb = part.find_first_not_of(" \t");
      if (pb != std::string::npos) lines += part.substr(pb);
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return result;
}

// ---- POST /library/files/extract-zip ---------------------------------------

int64_t extract_folder_find_or_create(const std::string &name, int64_t parent_id, bool has_parent,
                                      const bam_library_actor_t *actor, int *folders_created, bool *ok) {
  *ok = false;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return 0;
  const std::string where = has_parent ? " WHERE name = ?1 AND parent_id = ?2 ORDER BY id;"
                                       : " WHERE name = ?1 AND parent_id IS NULL ORDER BY id;";
  const std::string sql = std::string(kFolderSelect) + where;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    if (has_parent) sqlite3_bind_int64(st, 2, parent_id);
    while (sqlite3_step(st) == SQLITE_ROW) {
      FolderRow f;
      load_folder_row(st, f);
      if (folder_can_write(f, actor)) {
        sqlite3_finalize(st);
        *ok = true;
        return f.id;
      }
    }
    sqlite3_finalize(st);
  }
  const int64_t created_by = actor_uid(actor);
  const bool shared = created_by == 0;
  const char *insert =
      "INSERT INTO library_folders (name, parent_id, created_by_id, shared) VALUES (?1, ?2, ?3, ?4);";
  if (sqlite3_prepare_v2(db, insert, -1, &st, nullptr) != SQLITE_OK) return 0;
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  if (has_parent) sqlite3_bind_int64(st, 2, parent_id); else sqlite3_bind_null(st, 2);
  if (created_by > 0) sqlite3_bind_int64(st, 3, created_by); else sqlite3_bind_null(st, 3);
  sqlite3_bind_int(st, 4, shared ? 1 : 0);
  const bool done = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!done) return 0;
  if (folders_created != nullptr) (*folders_created)++;
  *ok = true;
  return sqlite3_last_insert_rowid(db);
}

cJSON *bam_library_extract_zip_json(const uint8_t *data, size_t len, const char *filename, int64_t folder_id,
                                    bool preserve_structure, bool create_folder_from_zip,
                                    bool generate_stl_thumbnails, bool clears_plate,
                                    const bam_library_actor_t *actor, int *status) {
  (void)generate_stl_thumbnails;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  const std::string base = base_filename(filename != nullptr ? filename : "");
  const std::string lower = to_lower_ascii(base);
  if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, ".zip") != 0) {
    return status_error(400, "Only ZIP files are supported", status);
  }
  if (clears_plate && actor != nullptr && actor->auth_enabled && !actor->clear_plate) {
    return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
  }
  if (folder_id > 0) {
    const char *err = nullptr;
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
      const char *check = folder_writable_check_locked(db, folder_id, actor);
      if (check[0] == '4') return status_error(404, "Folder not found", status);
      if (check[0] == '3') {
        return status_error(403, "You can only add to your own folders and folders shared with everyone", status);
      }
      bool is_external = false, external_readonly = false;
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT is_external, external_readonly FROM library_folders WHERE id = ?1;", -1,
                             &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, folder_id);
        if (sqlite3_step(st) == SQLITE_ROW) {
          is_external = sqlite3_column_int(st, 0) != 0;
          external_readonly = sqlite3_column_int(st, 1) != 0;
        }
        sqlite3_finalize(st);
      }
      if (is_external && external_readonly) err = "readonly";
      else if (is_external) err = "external";
    }
    if (err != nullptr && std::string(err) == "readonly") {
      return status_error(403, "Cannot extract ZIP to a read-only external folder", status);
    }
    if (err != nullptr) {
      return status_error(400, "Cannot extract ZIP directly into an external folder. Extract the ZIP on the "
                               "external mount and run 'Scan External Folder' instead.", status);
    }
  } else {
    folder_id = 0;
  }

  std::vector<bamthreemf::ZipMember> members;
  if (!bamthreemf::zip_read_all(data, len, 16UL * 1024UL * 1024UL, 48UL * 1024UL * 1024UL, &members)) {
    return status_error(400, "Invalid or corrupted ZIP file", status);
  }

  cJSON *root = cJSON_CreateObject();
  cJSON *files_arr = cJSON_CreateArray();
  cJSON *errors_arr = cJSON_CreateArray();
  if (root == nullptr || files_arr == nullptr || errors_arr == nullptr) {
    if (root != nullptr) cJSON_Delete(root);
    if (files_arr != nullptr) cJSON_Delete(files_arr);
    if (errors_arr != nullptr) cJSON_Delete(errors_arr);
    return status_error(500, "ZIP extraction failed", status);
  }
  cJSON_AddItemToObject(root, "files", files_arr);
  cJSON_AddItemToObject(root, "errors", errors_arr);

  int folders_created = 0;
  int64_t zip_folder_id = folder_id;
  if (create_folder_from_zip && !base.empty()) {
    const std::string folder_name = base.size() >= 4 ? base.substr(0, base.size() - 4) : base;
    bool ok = false;
    const int64_t fid = extract_folder_find_or_create(folder_name, folder_id, folder_id > 0, actor,
                                                       &folders_created, &ok);
    if (!ok) {
      cJSON_Delete(root);
      return status_error(500, "ZIP extraction failed", status);
    }
    zip_folder_id = fid;
  }

  std::map<std::string, int64_t> folder_cache;
  for (const auto &member : members) {
    if (member.is_directory) continue;
    if (member.name.size() >= 1 && member.name.back() == '/') continue;
    if (member.name.rfind("__MACOSX", 0) == 0) continue;
    const std::string fname = base_filename(member.name);
    if (fname.empty() || fname[0] == '.') continue;
    int64_t target_folder = zip_folder_id;
    bool folder_ok = true;
    if (preserve_structure) {
      const size_t slash = member.name.find_last_of('/');
      if (slash != std::string::npos && slash > 0) {
        const std::string dir_path = member.name.substr(0, slash);
        int64_t current_parent = zip_folder_id;
        std::string current_path;
        size_t pos = 0;
        while (pos <= dir_path.size() && folder_ok) {
          const size_t next = dir_path.find('/', pos);
          const std::string part = next == std::string::npos ? dir_path.substr(pos)
                                                             : dir_path.substr(pos, next - pos);
          if (!part.empty()) {
            current_path = current_path.empty() ? part : current_path + "/" + part;
            const auto hit = folder_cache.find(current_path);
            if (hit != folder_cache.end()) {
              current_parent = hit->second;
            } else {
              bool ok = false;
              const int64_t fid = extract_folder_find_or_create(part, current_parent, current_parent > 0, actor,
                                                                 &folders_created, &ok);
              if (!ok) {
                folder_ok = false;
                break;
              }
              current_parent = fid;
              folder_cache[current_path] = fid;
            }
          }
          if (next == std::string::npos) break;
          pos = next + 1;
        }
        target_folder = current_parent;
      }
    }
    if (!folder_ok) {
      cJSON *err = cJSON_CreateObject();
      if (err != nullptr) {
        cJSON_AddStringToObject(err, "filename", fname.c_str());
        cJSON_AddStringToObject(err, "error", "Could not create folder");
        cJSON_AddItemToArray(errors_arr, err);
      }
      continue;
    }
    int st = 500;
    cJSON *resp = bam_library_file_create_from_3mf_json(
        member.data.empty() ? nullptr : member.data.data(), member.data.size(), fname.c_str(), clears_plate,
        target_folder, actor, &st);
    if (st == 200 && resp != nullptr) {
      const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(resp, "id");
      cJSON *item = cJSON_CreateObject();
      if (item != nullptr) {
        cJSON_AddStringToObject(item, "filename", fname.c_str());
        cJSON_AddNumberToObject(item, "file_id", cJSON_IsNumber(id_j) ? id_j->valuedouble : 0);
        if (target_folder > 0) cJSON_AddNumberToObject(item, "folder_id", static_cast<double>(target_folder));
        else cJSON_AddNullToObject(item, "folder_id");
        cJSON_AddItemToArray(files_arr, item);
      }
    } else {
      const cJSON *detail = resp != nullptr ? cJSON_GetObjectItemCaseSensitive(resp, "detail") : nullptr;
      const std::string msg = cJSON_IsString(detail) && detail->valuestring != nullptr ? detail->valuestring
                                                                                     : "Extraction failed";
      cJSON *err = cJSON_CreateObject();
      if (err != nullptr) {
        cJSON_AddStringToObject(err, "filename", fname.c_str());
        cJSON_AddStringToObject(err, "error", msg.c_str());
        cJSON_AddItemToArray(errors_arr, err);
      }
    }
    cJSON_Delete(resp);
  }
  cJSON_AddNumberToObject(root, "extracted", cJSON_GetArraySize(files_arr));
  cJSON_AddNumberToObject(root, "folders_created", folders_created);
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_library_file_create_from_3mf_json(const uint8_t *data, size_t len, const char *filename, bool clears_plate,
                                             int64_t folder_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::string reason;
  const std::string name = filename != nullptr ? base_filename(filename) : std::string();
  if (!valid_print_filename(name, &reason)) return status_error(400, reason.c_str(), status);
  const bool auth_enabled = actor != nullptr && actor->auth_enabled;
  const bool can_clear = actor != nullptr && actor->clear_plate;
  if (clears_plate && auth_enabled && !can_clear) {
    return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
  }
  const std::string lower = to_lower_ascii(name);
  const bool is_3mf = lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".3mf") == 0;
  const size_t dot = lower.rfind('.');
  const std::string ext = dot == std::string::npos ? "" : lower.substr(dot);
  std::string meta_text;
  std::string file_type;
  std::string rel_file, rel_thumb;
  std::vector<uint8_t> thumb_bytes;
  const std::string suffix = random_hex(8);
  if (is_3mf) {
    if (data == nullptr || len < 4 || data[0] != 'P' || data[1] != 'K' || data[2] != 3 || data[3] != 4) {
      return status_error(400, kInvalidZipDetail, status);
    }
    bamthreemf::Metadata meta;
    if (!bamthreemf::parse(data, len, &meta)) return status_error(400, kInvalidZipDetail, status);
    cJSON *meta_obj = cJSON_CreateObject();
    if (meta.has_time) cJSON_AddNumberToObject(meta_obj, "print_time_seconds", static_cast<double>(meta.print_time_seconds));
    if (meta.has_grams) cJSON_AddNumberToObject(meta_obj, "filament_used_grams", meta.filament_used_grams);
    if (!meta.filament_type.empty()) cJSON_AddStringToObject(meta_obj, "filament_type", meta.filament_type.c_str());
    if (!meta.filament_color.empty()) cJSON_AddStringToObject(meta_obj, "filament_color", meta.filament_color.c_str());
    if (meta.has_layer) cJSON_AddNumberToObject(meta_obj, "layer_height", meta.layer_height);
    if (meta.has_nozzle) cJSON_AddNumberToObject(meta_obj, "nozzle_diameter", meta.nozzle_diameter);
    if (!meta.bed_type.empty()) cJSON_AddStringToObject(meta_obj, "bed_type", meta.bed_type.c_str());
    if (!meta.sliced_for_model.empty()) cJSON_AddStringToObject(meta_obj, "sliced_for_model", meta.sliced_for_model.c_str());
    if (cJSON_GetArraySize(meta_obj) > 0) {
      char *printed = cJSON_PrintUnformatted(meta_obj);
      if (printed != nullptr) {
        meta_text = printed;
        cJSON_free(printed);
      }
    }
    cJSON_Delete(meta_obj);
    rel_file = "library/library_" + suffix + ".3mf";
    if (!meta.thumbnail_png.empty()) {
      rel_thumb = "library/library_" + suffix + ".png";
      thumb_bytes = meta.thumbnail_png;
    }
    file_type = meta.has_gcode ? "gcode.3mf" : "3mf";
  } else {
    file_type = ext.size() > 1 ? ext.substr(1) : "unknown";
    rel_file = "library/library_" + suffix + ext;
    if (ext == ".gcode" && data != nullptr) {
      thumb_bytes = lib_gcode_thumbnail(data, len);
      if (!thumb_bytes.empty()) rel_thumb = "library/library_" + suffix + ".png";
    } else if ((ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" || ext == ".webp" ||
                ext == ".bmp" || ext == ".tiff" || ext == ".tif") && len > 0 && len < 500000) {
      thumb_bytes.assign(data, data + len);
      rel_thumb = "library/thumbnails/" + random_hex(16) + ext;
    }
    if (data == nullptr && len > 0) return status_error(400, "Invalid request body", status);
  }
  if (!write_file(full_path(rel_file), data, len)) return status_error(500, "Upload failed", status);
  if (!rel_thumb.empty()) {
    if (!write_file(full_path(rel_thumb), thumb_bytes.data(), thumb_bytes.size())) rel_thumb.clear();
  }
  unsigned char hash[32] = {};
  const unsigned char empty_byte = 0;
  mbedtls_sha256(data != nullptr ? data : &empty_byte, data != nullptr ? len : 0, hash, 0);
  std::string hash_hex;
  append_hex(hash_hex, hash, sizeof(hash));

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  if (folder_id > 0) {
    const char *check = folder_writable_check_locked(db, folder_id, actor);
    if (check[0] == '4') return status_error(404, "Folder not found", status);
    if (check[0] == '3') {
      return status_error(403, "You can only add to your own folders and folders shared with everyone", status);
    }
  } else {
    folder_id = 0;
  }
  int64_t duplicate_of = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT id FROM library_files WHERE file_hash = ?1 AND deleted_at IS NULL "
                           "ORDER BY id LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, hash_hex.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) duplicate_of = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  const char *sql =
      "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, file_hash, thumbnail_path, "
      "file_metadata, print_count, notes, clears_plate, created_by_id) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 0, NULL, ?9, ?10);";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Upload failed", status);
  }
  if (folder_id > 0) sqlite3_bind_int64(st, 1, folder_id); else sqlite3_bind_null(st, 1);
  sqlite3_bind_text(st, 2, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, rel_file.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 4, file_type.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 5, static_cast<int64_t>(len));
  sqlite3_bind_text(st, 6, hash_hex.c_str(), -1, SQLITE_TRANSIENT);
  if (!rel_thumb.empty()) sqlite3_bind_text(st, 7, rel_thumb.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 7);
  if (!meta_text.empty()) sqlite3_bind_text(st, 8, meta_text.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 8);
  sqlite3_bind_int(st, 9, clears_plate ? 1 : 0);
  const int64_t created_by = actor_uid(actor);
  if (created_by > 0) sqlite3_bind_int64(st, 10, created_by); else sqlite3_bind_null(st, 10);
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

cJSON *bam_library_file_update_json(int64_t file_id, const cJSON *body, const bam_library_actor_t *actor,
                                    int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  const bool can_modify_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  if (!can_modify_all && !actor_is_owner(actor, f.has_creator, f.created_by_id)) {
    return status_error(403, "You can only update your own files", status);
  }
  std::string filename = f.filename, notes = f.notes, external_url = f.external_url;
  bool clears_plate = f.clears_plate;
  int64_t folder_id = f.has_folder ? f.folder_id : 0;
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
      const int64_t v = static_cast<int64_t>(it->valuedouble);
      if (v <= 0) {
        folder_id = 0;
      } else {
        const char *check = folder_writable_check_locked(db, v, actor);
        if (check[0] == '4') return status_error(404, "Folder not found", status);
        if (check[0] == '3') {
          return status_error(403, "You can only add to your own folders and folders shared with everyone", status);
        }
        folder_id = v;
      }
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
      if (v && !f.clears_plate && actor != nullptr && actor->auth_enabled && !actor->clear_plate) {
        return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
      }
      clears_plate = v;
    }
  }
  const char *sql =
      "UPDATE library_files SET folder_id = ?1, filename = ?2, notes = ?3, external_url = ?4, clears_plate = ?5, "
      "updated_at = CURRENT_TIMESTAMP WHERE id = ?6;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update file", status);
  }
  if (folder_id > 0) sqlite3_bind_int64(st, 1, folder_id); else sqlite3_bind_null(st, 1);
  sqlite3_bind_text(st, 2, filename.c_str(), -1, SQLITE_TRANSIENT);
  if (!notes.empty()) sqlite3_bind_text(st, 3, notes.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 3);
  if (!external_url.empty()) sqlite3_bind_text(st, 4, external_url.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, 4);
  sqlite3_bind_int(st, 5, clears_plate ? 1 : 0);
  sqlite3_bind_int64(st, 6, file_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to update file", status);
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  cJSON *o = lib_to_json_full_locked(db, f);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_file_delete_json(int64_t file_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    LibRow f;
    if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
    const bool can_modify_all = actor == nullptr || !actor->auth_enabled || actor->delete_all;
    if (!can_modify_all && !actor_is_owner(actor, f.has_creator, f.created_by_id)) {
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

// ---- folders ---------------------------------------------------------------

cJSON *bam_library_folders_tree_json(const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<FolderRow> all;
  load_all_folders_locked(db, &all);  // ORDER BY name, id
  std::set<int64_t> visible;
  const bool all_visible = folder_visibility_locked(db, actor, &visible);
  struct Node {
    const FolderRow *folder = nullptr;
    std::vector<size_t> children;
    std::string latest;
  };
  std::vector<Node> nodes;
  std::map<int64_t, size_t> node_by_id;
  std::vector<size_t> roots;
  const int64_t owner_filter = sees_all(actor) ? 0 : actor_uid(actor);
  for (const auto &f : all) {
    if (!all_visible && visible.count(f.id) == 0) continue;
    int64_t count = 0;
    std::string latest_file;
    folder_file_stats_locked(db, f.id, owner_filter, &count, &latest_file);
    std::string latest = (f.has_fs_modified && !f.fs_modified_at.empty()) ? f.fs_modified_at : f.updated_at;
    if (!latest_file.empty() && latest_file > latest) latest = latest_file;
    Node n;
    n.folder = &f;
    n.latest = latest;
    node_by_id[f.id] = nodes.size();
    nodes.push_back(n);
  }
  for (size_t i = 0; i < nodes.size(); i++) {
    const FolderRow *f = nodes[i].folder;
    if (!f->has_parent) {
      roots.push_back(i);
    } else {
      auto pit = node_by_id.find(f->parent_id);
      if (pit != node_by_id.end()) nodes[pit->second].children.push_back(i);
    }
  }
  // Bubble the newest descendant activity up (bottom-up over the tree).
  {
    std::vector<size_t> order;
    for (size_t r = 0; r < roots.size(); r++) {
      std::vector<size_t> st{roots[r]};
      while (!st.empty()) {
        size_t cur = st.back();
        st.pop_back();
        order.push_back(cur);
        for (size_t c : nodes[cur].children) st.push_back(c);
      }
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      Node &n = nodes[*it];
      for (size_t c : n.children) {
        if (nodes[c].latest > n.latest) n.latest = nodes[c].latest;
      }
    }
  }
  struct Builder {
    static cJSON *build(sqlite3 *db, std::vector<Node> &nodes, size_t idx, const bam_library_actor_t *actor) {
      Node &n = nodes[idx];
      cJSON *o = folder_common_json_locked(db, *n.folder, actor, &n.latest);
      if (o == nullptr) return nullptr;
      cJSON *kids = cJSON_AddArrayToObject(o, "children");
      for (size_t c : n.children) {
        cJSON *child = build(db, nodes, c, actor);
        if (child != nullptr) cJSON_AddItemToArray(kids, child);
      }
      return o;
    }
  };
  cJSON *arr = cJSON_CreateArray();
  if (arr != nullptr) {
    for (size_t r : roots) {
      cJSON *o = Builder::build(db, nodes, r, actor);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_library_folder_get_json(int64_t folder_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  return folder_get_locked(db, folder_id, actor, status);
}

cJSON *bam_library_folder_create_json(const cJSON *body, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  const std::string name(name_j->valuestring);
  if (name.empty() || name.size() > 255) return status_error(422, "Invalid request", status);
  int64_t parent_id = 0, project_id = 0, archive_id = 0;
  bool parent_present = false, project_present = false, archive_present = false;
  if (!read_opt_int_field(body, "parent_id", &parent_id, &parent_present) ||
      !read_opt_int_field(body, "project_id", &project_id, &project_present) ||
      !read_opt_int_field(body, "archive_id", &archive_id, &archive_present)) {
    return status_error(422, "Invalid request", status);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  if (parent_present) {
    const char *check = folder_writable_check_locked(db, parent_id, actor);
    if (check[0] == '4') return status_error(404, "Folder not found", status);
    if (check[0] == '3') {
      return status_error(403, "You can only add to your own folders and folders shared with everyone", status);
    }
  } else {
    parent_id = 0;
  }
  if (project_present) return status_error(404, "Project not found", status);
  int64_t link_id = 0;
  std::string link_name;
  if (archive_present && !archive_link_locked(db, archive_id, actor, &link_id, &link_name)) {
    return status_error(404, "Archive not found", status);
  }
  if (archive_present && link_id <= 0) archive_present = false;
  const int64_t created_by = actor_uid(actor);
  const bool shared = created_by == 0;
  const char *sql =
      "INSERT INTO library_folders (name, parent_id, project_id, archive_id, created_by_id, shared) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6);";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to create folder", status);
  }
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  if (parent_present) sqlite3_bind_int64(st, 2, parent_id); else sqlite3_bind_null(st, 2);
  sqlite3_bind_null(st, 3);
  if (archive_present) sqlite3_bind_int64(st, 4, archive_id); else sqlite3_bind_null(st, 4);
  if (created_by > 0) sqlite3_bind_int64(st, 5, created_by); else sqlite3_bind_null(st, 5);
  sqlite3_bind_int(st, 6, shared ? 1 : 0);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to create folder", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  return folder_get_locked(db, new_id, actor, status);
}

cJSON *bam_library_folder_update_json(int64_t folder_id, const cJSON *body, const bam_library_actor_t *actor,
                                      int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  FolderRow f;
  if (!fetch_folder_locked(db, folder_id, &f)) return status_error(404, "Folder not found", status);
  const bool can_modify_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  if (!can_modify_all) {
    if (!sees_all(actor) && !folder_is_visible(db, folder_id, actor)) {
      return status_error(404, "Folder not found", status);
    }
    if (!folder_can_rename(f, actor)) return status_error(403, "Only the folder's owner can change it", status);
    const cJSON *pj = field(body, "project_id");
    const cJSON *aj = field(body, "archive_id");
    const cJSON *sj = field(body, "shared");
    if (pj != nullptr && !cJSON_IsNull(pj)) {
      return status_error(403, "Linking folders requires library:update_all", status);
    }
    if (aj != nullptr && !cJSON_IsNull(aj)) {
      return status_error(403, "Linking folders requires library:update_all", status);
    }
    if (sj != nullptr && !cJSON_IsNull(sj)) {
      return status_error(403, "Sharing folders requires library:update_all", status);
    }
    const cJSON *parj = field(body, "parent_id");
    if (parj != nullptr && !cJSON_IsNull(parj)) {
      if (!is_int_json(parj)) return status_error(422, "Invalid request", status);
      const int64_t v = static_cast<int64_t>(parj->valuedouble);
      if (v > 0) {
        const char *check = folder_writable_check_locked(db, v, actor);
        if (check[0] == '4') return status_error(404, "Folder not found", status);
        if (check[0] == '3') {
          return status_error(403, "You can only add to your own folders and folders shared with everyone", status);
        }
      }
    }
  }
  std::string name = f.name;
  bool shared = f.shared;
  int64_t parent_id = f.has_parent ? f.parent_id : 0;
  bool has_parent = f.has_parent;
  int64_t archive_id = f.has_archive ? f.archive_id : 0;
  bool has_archive = f.has_archive;
  {
    const cJSON *it = field(body, "name");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string v(it->valuestring);
      if (v.empty() || v.size() > 255) return status_error(422, "Invalid request", status);
      name = v;
    }
  }
  {
    const cJSON *it = field(body, "shared");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
      shared = cJSON_IsTrue(it);
    }
  }
  {
    const cJSON *it = field(body, "parent_id");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!is_int_json(it)) return status_error(422, "Invalid request", status);
      const int64_t v = static_cast<int64_t>(it->valuedouble);
      if (v == folder_id) return status_error(400, "Folder cannot be its own parent", status);
      if (v > 0) {
        FolderRow parent;
        if (!fetch_folder_locked(db, v, &parent)) return status_error(404, "Parent folder not found", status);
        int64_t cur = v;
        int guard = 0;
        while (cur > 0 && guard++ < 1000) {
          if (cur == folder_id) return status_error(400, "Cannot move folder into its own subtree", status);
          FolderRow cf;
          if (!fetch_folder_locked(db, cur, &cf) || !cf.has_parent) break;
          cur = cf.parent_id;
        }
        parent_id = v;
        has_parent = true;
      } else {
        parent_id = 0;
        has_parent = false;
      }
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
    const cJSON *it = field(body, "archive_id");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!is_int_json(it)) return status_error(422, "Invalid request", status);
      const int64_t v = static_cast<int64_t>(it->valuedouble);
      if (v == 0) {
        archive_id = 0;
        has_archive = false;
      } else {
        int64_t link_id = 0;
        std::string link_name;
        if (!archive_link_locked(db, v, actor, &link_id, &link_name) || link_id <= 0) {
          return status_error(404, "Archive not found", status);
        }
        archive_id = v;
        has_archive = true;
      }
    }
  }
  const char *sql =
      "UPDATE library_folders SET name = ?1, parent_id = ?2, archive_id = ?3, shared = ?4, "
      "updated_at = CURRENT_TIMESTAMP WHERE id = ?5;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update folder", status);
  }
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  if (has_parent) sqlite3_bind_int64(st, 2, parent_id); else sqlite3_bind_null(st, 2);
  if (has_archive) sqlite3_bind_int64(st, 3, archive_id); else sqlite3_bind_null(st, 3);
  sqlite3_bind_int(st, 4, shared ? 1 : 0);
  sqlite3_bind_int64(st, 5, folder_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to update folder", status);
  return folder_get_locked(db, folder_id, actor, status);
}

cJSON *bam_library_folder_delete_json(int64_t folder_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    FolderRow f;
    if (!fetch_folder_locked(db, folder_id, &f)) return status_error(404, "Folder not found", status);
    const bool can_modify_all = actor == nullptr || !actor->auth_enabled || actor->delete_all;
    if (!can_modify_all) {
      if (!sees_all(actor) && !folder_is_visible(db, folder_id, actor)) {
        return status_error(404, "Folder not found", status);
      }
      const std::string blocker = folder_delete_blocker_locked(db, f, actor);
      if (!blocker.empty()) return status_error(403, blocker.c_str(), status);
    }
    if (!delete_folder_tree_locked(db, folder_id, status)) {
      return status_error(500, "Failed to delete folder", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "success");
    cJSON_AddStringToObject(o, "message", "Folder deleted");
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

// ---- trash + admin purge ---------------------------------------------------

static int trash_int_setting(const char *key, int fallback, int min_v, int max_v) {
  std::string raw;
  if (!setting_get_locked(key, raw)) return fallback;
  char *end = nullptr;
  const long v = strtol(raw.c_str(), &end, 10);
  if (end == raw.c_str() || *end != '\0') return fallback;
  if (v < min_v) return min_v;
  if (v > max_v) return max_v;
  return static_cast<int>(v);
}

static bool trash_bool_setting(const char *key, bool fallback) {
  std::string raw;
  if (!setting_get_locked(key, raw)) return fallback;
  const std::string low = to_lower_ascii(raw);
  if (low == "true") return true;
  if (low == "false") return false;
  return fallback;
}

struct TrashRow {
  int64_t id = 0, file_size = 0, folder_id = 0, created_by_id = 0;
  bool has_folder = false, has_thumb = false, has_creator = false;
  std::string filename, file_path, thumbnail_path, deleted_at;
};

static bool fetch_trashed_locked(sqlite3 *db, int64_t file_id, TrashRow *out) {
  *out = TrashRow{};
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, filename, file_path, thumbnail_path, file_size, folder_id, created_by_id, deleted_at "
      "FROM library_files WHERE id = ?1 AND deleted_at IS NOT NULL LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, file_id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    out->id = sqlite3_column_int64(st, 0);
    out->filename = col_text(st, 1);
    out->file_path = col_text(st, 2);
    out->thumbnail_path = col_opt(st, 3, &out->has_thumb);
    out->file_size = sqlite3_column_int64(st, 4);
    out->has_folder = col_has(st, 5);
    out->folder_id = sqlite3_column_int64(st, 5);
    out->has_creator = col_has(st, 6);
    out->created_by_id = out->has_creator ? sqlite3_column_int64(st, 6) : 0;
    out->deleted_at = col_text(st, 7);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

static bool hard_delete_trashed_locked(sqlite3 *db, const TrashRow &t) {
  if (!t.file_path.empty()) unlink(full_path(t.file_path).c_str());
  if (t.has_thumb && !t.thumbnail_path.empty()) unlink(full_path(t.thumbnail_path).c_str());
  release_file_queue_refs_locked(db, t.id, t.filename);
  exec_sql_locked(("DELETE FROM library_file_tags WHERE file_id = " + std::to_string(t.id) + ";").c_str());
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM library_files WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, t.id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

static std::string purge_clause(bool include_never_printed) {
  std::string c =
      "deleted_at IS NULL AND is_external = 0 AND ((last_printed_at IS NOT NULL AND "
      "last_printed_at < datetime('now', ?1))";
  if (include_never_printed) {
    c += " OR (last_printed_at IS NULL AND created_at < datetime('now', ?1))";
  }
  c += ")";
  return c;
}

static bool trash_row_allowed(const bam_library_actor_t *actor, const TrashRow &t) {
  if (actor == nullptr || !actor->auth_enabled || actor->delete_all) return true;
  return actor_is_owner(actor, t.has_creator, t.created_by_id);
}

// Loads a trashed row and enforces the per-row gate. Returns false with
// *status/*resp already set (404 Trashed file not found / 403 own-only).
static bool load_trashed_gated_locked(sqlite3 *db, int64_t file_id, const bam_library_actor_t *actor, TrashRow *t,
                                      cJSON **resp, int *status) {
  if (!fetch_trashed_locked(db, file_id, t)) {
    *status = 404;
    *resp = status_error(404, "Trashed file not found", nullptr);
    return false;
  }
  if (!trash_row_allowed(actor, *t)) {
    *status = 403;
    *resp = status_error(403, "You can only manage your own trashed files", nullptr);
    return false;
  }
  return true;
}

cJSON *bam_library_trash_list_json(const bam_library_actor_t *actor, int limit, int offset, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (limit < 1 || limit > 500 || offset < 0) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool can_all = actor == nullptr || !actor->auth_enabled || actor->delete_all;
  const int64_t uid = actor_uid(actor);
  const std::string scope = can_all ? std::string() : (" AND f.created_by_id = " + std::to_string(uid));
  const int retention = trash_int_setting("library_trash_retention_days", 30, 1, 365);
  int64_t total = 0;
  {
    const std::string sql =
        "SELECT COUNT(*) FROM library_files f WHERE f.deleted_at IS NOT NULL" + scope + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  cJSON *items = cJSON_CreateArray();
  const std::string sql =
      "SELECT f.id, f.filename, f.file_size, f.thumbnail_path, f.folder_id, fo.name, f.created_by_id, u.username, "
      "f.deleted_at FROM library_files f LEFT JOIN library_folders fo ON fo.id = f.folder_id "
      "LEFT JOIN users u ON u.id = f.created_by_id WHERE f.deleted_at IS NOT NULL" + scope +
      " ORDER BY f.deleted_at DESC, f.id DESC LIMIT ?1 OFFSET ?2;";
  sqlite3_stmt *st = nullptr;
  if (items != nullptr && sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_int(st, 1, limit);
    sqlite3_bind_int(st, 2, offset);
    while (sqlite3_step(st) == SQLITE_ROW) {
      cJSON *o = cJSON_CreateObject();
      bool h = false;
      cJSON_AddNumberToObject(o, "id", sqlite3_column_double(st, 0));
      const std::string fn = col_text(st, 1);
      cJSON_AddStringToObject(o, "filename", fn.c_str());
      cJSON_AddNumberToObject(o, "file_size", sqlite3_column_double(st, 2));
      const std::string thumb = col_opt(st, 3, &h);
      add_nullable_str(o, "thumbnail_path", h, thumb);
      const bool has_folder = col_has(st, 4);
      add_nullable_num(o, "folder_id", has_folder, sqlite3_column_double(st, 4));
      const std::string folder_name = col_opt(st, 5, &h);
      add_nullable_str(o, "folder_name", has_folder && h, folder_name);
      const bool has_creator = col_has(st, 6);
      add_nullable_num(o, "created_by_id", has_creator, sqlite3_column_double(st, 6));
      const std::string uname = col_opt(st, 7, &h);
      add_nullable_str(o, "created_by_username", h, uname);
      const std::string deleted_at = col_text(st, 8);
      cJSON_AddStringToObject(o, "deleted_at", to_iso_datetime(deleted_at).c_str());
      int64_t epoch = 0;
      std::string auto_purge;
      if (parse_sqlite_datetime_epoch(deleted_at, &epoch)) {
        auto_purge = format_sqlite_datetime_utc(epoch + static_cast<int64_t>(retention) * 86400LL);
      }
      if (!auto_purge.empty()) cJSON_AddStringToObject(o, "auto_purge_at", to_iso_datetime(auto_purge).c_str());
      else cJSON_AddNullToObject(o, "auto_purge_at");
      cJSON_AddItemToArray(items, o);
    }
    sqlite3_finalize(st);
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) {
    if (items != nullptr) cJSON_Delete(items);
    return nullptr;
  }
  cJSON_AddItemToObject(root, "items", items);
  cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
  cJSON_AddNumberToObject(root, "retention_days", retention);
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_library_trash_restore_json(int64_t file_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  TrashRow t;
  cJSON *gated = nullptr;
  if (!load_trashed_gated_locked(db, file_id, actor, &t, &gated, status)) return gated;
  if (!exec_sql_locked(("UPDATE library_files SET deleted_at = NULL, updated_at = CURRENT_TIMESTAMP WHERE id = " +
                        std::to_string(file_id) + ";")
                           .c_str())) {
    return status_error(500, "Failed to restore file", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "success");
    cJSON_AddNumberToObject(o, "id", static_cast<double>(file_id));
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_trash_hard_delete_json(int64_t file_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    TrashRow t;
    cJSON *gated = nullptr;
    if (!load_trashed_gated_locked(db, file_id, actor, &t, &gated, status)) return gated;
    if (!hard_delete_trashed_locked(db, t)) return status_error(500, "Failed to delete file", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "status", "success");
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_trash_empty_json(const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  int64_t deleted = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const bool can_all = actor == nullptr || !actor->auth_enabled || actor->delete_all;
    const int64_t uid = actor_uid(actor);
    const std::string scope = can_all ? std::string() : (" AND created_by_id = " + std::to_string(uid));
    std::vector<int64_t> ids;
    sqlite3_stmt *st = nullptr;
    const std::string sql = "SELECT id FROM library_files WHERE deleted_at IS NOT NULL" + scope +
                            " ORDER BY deleted_at, id;";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    for (int64_t id : ids) {
      TrashRow t;
      if (fetch_trashed_locked(db, id, &t) && hard_delete_trashed_locked(db, t)) deleted++;
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddNumberToObject(o, "deleted", static_cast<double>(deleted));
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_trash_settings_get_json(int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "retention_days", trash_int_setting("library_trash_retention_days", 30, 1, 365));
  cJSON_AddBoolToObject(o, "auto_purge_enabled", trash_bool_setting("library_auto_purge_enabled", false));
  cJSON_AddNumberToObject(o, "auto_purge_days", trash_int_setting("library_auto_purge_days", 90, 7, 3650));
  cJSON_AddBoolToObject(o, "auto_purge_include_never_printed",
                        trash_bool_setting("library_auto_purge_include_never_printed", true));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_trash_settings_put_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *ret_j = field(body, "retention_days");
  if (!is_int_json(ret_j)) return status_error(422, "Invalid request", status);
  const int64_t retention = static_cast<int64_t>(ret_j->valuedouble);
  if (retention < 1 || retention > 365) return status_error(422, "Invalid request", status);
  bool enabled = false;
  if (const cJSON *it = field(body, "auto_purge_enabled")) {
    if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
    enabled = cJSON_IsTrue(it);
  }
  int64_t days = 90;
  if (const cJSON *it = field(body, "auto_purge_days")) {
    if (!is_int_json(it)) return status_error(422, "Invalid request", status);
    days = static_cast<int64_t>(it->valuedouble);
    if (days < 7 || days > 3650) return status_error(422, "Invalid request", status);
  }
  bool include_never = true;
  if (const cJSON *it = field(body, "auto_purge_include_never_printed")) {
    if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
    include_never = cJSON_IsTrue(it);
  }
  {
    DbLock lock;
    if (bam_storage_db() == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    if (!setting_set_locked("library_trash_retention_days", std::to_string(retention)) ||
        !setting_set_locked("library_auto_purge_enabled", enabled ? "true" : "false") ||
        !setting_set_locked("library_auto_purge_days", std::to_string(days)) ||
        !setting_set_locked("library_auto_purge_include_never_printed", include_never ? "true" : "false")) {
      return status_error(500, "Failed to save trash settings", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddNumberToObject(o, "retention_days", static_cast<double>(retention));
    cJSON_AddBoolToObject(o, "auto_purge_enabled", enabled);
    cJSON_AddNumberToObject(o, "auto_purge_days", static_cast<double>(days));
    cJSON_AddBoolToObject(o, "auto_purge_include_never_printed", include_never);
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_purge_preview_json(int64_t older_than_days, bool include_never_printed, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (older_than_days < 1 || older_than_days > 3650) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const std::string modifier = "-" + std::to_string(older_than_days) + " days";
  const std::string clause = purge_clause(include_never_printed);
  int64_t count = 0, total_bytes = 0;
  {
    const std::string sql = "SELECT COUNT(*), COALESCE(SUM(file_size), 0) FROM library_files WHERE " + clause + ";";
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
    const std::string sql = "SELECT filename FROM library_files WHERE " + clause + " ORDER BY created_at, id LIMIT 5;";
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
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    if (samples != nullptr) cJSON_Delete(samples);
    return nullptr;
  }
  cJSON_AddNumberToObject(o, "count", static_cast<double>(count));
  cJSON_AddNumberToObject(o, "total_bytes", static_cast<double>(total_bytes));
  cJSON_AddItemToObject(o, "sample_filenames", samples);
  cJSON_AddNumberToObject(o, "older_than_days", static_cast<double>(older_than_days));
  cJSON_AddBoolToObject(o, "include_never_printed", include_never_printed);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_purge_execute_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *days_j = field(body, "older_than_days");
  if (!is_int_json(days_j)) return status_error(422, "Invalid request", status);
  const int64_t days = static_cast<int64_t>(days_j->valuedouble);
  if (days < 1 || days > 3650) return status_error(422, "Invalid request", status);
  bool include_never = true;
  if (const cJSON *it = field(body, "include_never_printed")) {
    if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);
    include_never = cJSON_IsTrue(it);
  }
  int changed = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const std::string modifier = "-" + std::to_string(days) + " days";
    const std::string sql =
        "UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP WHERE " + purge_clause(include_never) + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to purge files", status);
    }
    sqlite3_bind_text(st, 1, modifier.c_str(), -1, SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to purge files", status);
    changed = sqlite3_changes(db);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddNumberToObject(o, "moved_to_trash", static_cast<double>(changed));
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}


// ---- tags (#1268) ----------------------------------------------------------

static std::string tag_name_key(const std::string &raw) {
  std::string s = trim_copy(raw);
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

static bool tag_name_from_body(const cJSON *body, std::string *name_out, int *status) {
  if (body == nullptr || !cJSON_IsObject(body)) {
    if (status != nullptr) *status = 422;
    return false;
  }
  const cJSON *it = field(body, "name");
  if (it == nullptr || !cJSON_IsString(it) || it->valuestring == nullptr) {
    if (status != nullptr) *status = 422;
    return false;
  }
  const std::string raw(it->valuestring);
  if (raw.empty() || raw.size() > 64) {
    if (status != nullptr) *status = 422;
    return false;
  }
  const std::string trimmed = trim_copy(raw);
  if (trimmed.empty()) {
    if (status != nullptr) *status = 422;
    return false;
  }
  *name_out = trimmed;
  return true;
}

static cJSON *tag_to_json(sqlite3_stmt *st) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", sqlite3_column_double(st, 0));
  const std::string name = col_text(st, 1);
  cJSON_AddStringToObject(o, "name", name.c_str());
  cJSON_AddNumberToObject(o, "file_count", sqlite3_column_double(st, 2));
  const std::string created_at = col_text(st, 3);
  const std::string updated_at = col_text(st, 4);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(updated_at).c_str());
  return o;
}

cJSON *bam_library_tags_list_json(const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool own_only = actor != nullptr && actor->auth_enabled && !actor->read_all;
  const int64_t uid = actor_uid(actor);
  std::string sql =
      "SELECT t.id, t.name, "
      "(SELECT COUNT(DISTINCT f.id) FROM library_file_tags ft JOIN library_files f ON f.id = ft.file_id "
      " WHERE ft.tag_id = t.id AND f.deleted_at IS NULL";
  if (own_only) sql += " AND f.created_by_id = " + std::to_string(uid);
  sql += "), t.created_at, t.updated_at FROM library_tags t ORDER BY lower(t.name), t.id;";
  cJSON *arr = cJSON_CreateArray();
  sqlite3_stmt *st = nullptr;
  if (arr != nullptr && sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      cJSON *o = tag_to_json(st);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_library_tag_create_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::string name;
  if (!tag_name_from_body(body, &name, status)) return status_error(422, "Invalid request", status);
  const std::string key = tag_name_key(name);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  {
    sqlite3_stmt *chk = nullptr;
    bool exists = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM library_tags WHERE name_key = ?1 LIMIT 1;", -1, &chk, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_text(chk, 1, key.c_str(), -1, SQLITE_TRANSIENT);
      exists = sqlite3_step(chk) == SQLITE_ROW;
      sqlite3_finalize(chk);
    }
    if (exists) return status_error(409, "Tag with this name already exists", status);
  }
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "INSERT INTO library_tags (name, name_key) VALUES (?1, ?2);", -1, &st, nullptr) !=
      SQLITE_OK) {
    return status_error(500, "Failed to create tag", status);
  }
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, key.c_str(), -1, SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(409, "Tag with this name already exists", status);
  const int64_t new_id = sqlite3_last_insert_rowid(db);
  sqlite3_stmt *sel = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT id, name, 0, created_at, updated_at FROM library_tags WHERE id = ?1 LIMIT 1;", -1,
                         &sel, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to create tag", status);
  }
  sqlite3_bind_int64(sel, 1, new_id);
  cJSON *o = nullptr;
  if (sqlite3_step(sel) == SQLITE_ROW) o = tag_to_json(sel);
  sqlite3_finalize(sel);
  if (o != nullptr && status != nullptr) *status = 201;
  return o;
}

cJSON *bam_library_tag_update_json(int64_t tag_id, const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  std::string name;
  if (!tag_name_from_body(body, &name, status)) return status_error(422, "Invalid request", status);
  const std::string key = tag_name_key(name);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  std::string cur_key;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT name_key FROM library_tags WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) !=
        SQLITE_OK) {
      return status_error(500, "Failed to update tag", status);
    }
    sqlite3_bind_int64(st, 1, tag_id);
    bool found = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
      cur_key = col_text(st, 0);
      found = true;
    }
    sqlite3_finalize(st);
    if (!found) return status_error(404, "Tag not found", status);
  }
  if (key != cur_key) {
    sqlite3_stmt *chk = nullptr;
    bool dup = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM library_tags WHERE name_key = ?1 AND id <> ?2 LIMIT 1;", -1, &chk,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_text(chk, 1, key.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(chk, 2, tag_id);
      dup = sqlite3_step(chk) == SQLITE_ROW;
      sqlite3_finalize(chk);
    }
    if (dup) return status_error(409, "Tag with this name already exists", status);
  }
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE library_tags SET name = ?1, name_key = ?2, updated_at = CURRENT_TIMESTAMP "
                           "WHERE id = ?3;",
                           -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to update tag", status);
    }
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, tag_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(409, "Tag with this name already exists", status);
  }
  // Re-count every association row for the tag (upstream projection counts all
  // association rows, trashed files included).
  sqlite3_stmt *sel = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT t.id, t.name, (SELECT COUNT(*) FROM library_file_tags ft WHERE ft.tag_id = t.id), "
                         "t.created_at, t.updated_at FROM library_tags t WHERE t.id = ?1 LIMIT 1;",
                         -1, &sel, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update tag", status);
  }
  sqlite3_bind_int64(sel, 1, tag_id);
  cJSON *o = nullptr;
  if (sqlite3_step(sel) == SQLITE_ROW) o = tag_to_json(sel);
  sqlite3_finalize(sel);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_tag_delete_json(int64_t tag_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  {
    sqlite3_stmt *chk = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM library_tags WHERE id = ?1 LIMIT 1;", -1, &chk, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(chk, 1, tag_id);
      found = sqlite3_step(chk) == SQLITE_ROW;
      sqlite3_finalize(chk);
    }
    if (!found) return status_error(404, "Tag not found", status);
  }
  exec_sql_locked(("DELETE FROM library_file_tags WHERE tag_id = " + std::to_string(tag_id) + ";").c_str());
  if (!exec_sql_locked(("DELETE FROM library_tags WHERE id = " + std::to_string(tag_id) + ";").c_str())) {
    return status_error(500, "Failed to delete tag", status);
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}

static std::string json_int_array_sql_in(const cJSON *arr, bool *ok) {
  *ok = false;
  if (arr == nullptr || !cJSON_IsArray(arr)) return "";
  std::string out;
  const cJSON *el = nullptr;
  cJSON_ArrayForEach(el, arr) {
    if (!is_int_json(el)) return "";
    if (!out.empty()) out += ",";
    out += std::to_string(static_cast<int64_t>(el->valuedouble));
  }
  *ok = true;
  return out;
}

cJSON *bam_library_tags_bulk_assign_json(const cJSON *body, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *files_j = field(body, "file_ids");
  if (files_j == nullptr || !cJSON_IsArray(files_j) || cJSON_GetArraySize(files_j) < 1) {
    return status_error(422, "Invalid request", status);
  }
  bool ok = false;
  const std::string files_in = json_int_array_sql_in(files_j, &ok);
  if (!ok) return status_error(422, "Invalid request", status);
  std::string tags_in;
  const cJSON *tags_j = field(body, "tag_ids");
  if (tags_j != nullptr && !cJSON_IsNull(tags_j)) {
    tags_in = json_int_array_sql_in(tags_j, &ok);
    if (!ok) return status_error(422, "Invalid request", status);
  }
  std::string action = "add";
  const cJSON *action_j = field(body, "action");
  if (action_j != nullptr && !cJSON_IsNull(action_j)) {
    if (!cJSON_IsString(action_j) || action_j->valuestring == nullptr) {
      return status_error(422, "Invalid request", status);
    }
    action = action_j->valuestring;
    if (action != "add" && action != "remove" && action != "replace") {
      return status_error(422, "Invalid request", status);
    }
  }
  const bool can_update_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  const int64_t uid = actor_uid(actor);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  // Resolve the visible file scope (active rows; own-only callers only theirs).
  std::vector<int64_t> file_ids;
  {
    std::string sql = "SELECT id FROM library_files WHERE deleted_at IS NULL AND id IN (" + files_in + ")";
    if (!can_update_all) sql += " AND created_by_id = " + std::to_string(uid);
    sql += ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) file_ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  if (file_ids.empty()) {
    cJSON_AddNumberToObject(o, "files_updated", 0);
    cJSON_AddNumberToObject(o, "associations_added", 0);
    cJSON_AddNumberToObject(o, "associations_removed", 0);
    if (status != nullptr) *status = 200;
    return o;
  }
  std::vector<int64_t> tag_ids;
  if (!tags_in.empty()) {
    const std::string sql = "SELECT id FROM library_tags WHERE id IN (" + tags_in + ");";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) tag_ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
  }
  int64_t added = 0, removed = 0;
  int64_t files_updated = 0;
  exec_sql_locked("BEGIN IMMEDIATE;");
  bool failed = false;
  if (action == "add") {
    if (!tag_ids.empty()) {
      files_updated = static_cast<int64_t>(file_ids.size());
      for (int64_t fid : file_ids) {
        for (int64_t tid : tag_ids) {
          sqlite3_stmt *st = nullptr;
          if (sqlite3_prepare_v2(db,
                                 "INSERT OR IGNORE INTO library_file_tags (file_id, tag_id) VALUES (?1, ?2);", -1, &st,
                                 nullptr) != SQLITE_OK) {
            failed = true;
            break;
          }
          sqlite3_bind_int64(st, 1, fid);
          sqlite3_bind_int64(st, 2, tid);
          if (sqlite3_step(st) == SQLITE_DONE) added += sqlite3_changes(db);
          sqlite3_finalize(st);
        }
        if (failed) break;
      }
    }
  } else if (action == "remove") {
    if (!tag_ids.empty()) {
      files_updated = static_cast<int64_t>(file_ids.size());
      for (int64_t fid : file_ids) {
        for (int64_t tid : tag_ids) {
          sqlite3_stmt *st = nullptr;
          if (sqlite3_prepare_v2(db, "DELETE FROM library_file_tags WHERE file_id = ?1 AND tag_id = ?2;", -1, &st,
                                 nullptr) != SQLITE_OK) {
            failed = true;
            break;
          }
          sqlite3_bind_int64(st, 1, fid);
          sqlite3_bind_int64(st, 2, tid);
          if (sqlite3_step(st) == SQLITE_DONE) removed += sqlite3_changes(db);
          sqlite3_finalize(st);
        }
        if (failed) break;
      }
    }
  } else {  // replace
    files_updated = static_cast<int64_t>(file_ids.size());
    for (int64_t fid : file_ids) {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "DELETE FROM library_file_tags WHERE file_id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
        failed = true;
        break;
      }
      sqlite3_bind_int64(st, 1, fid);
      if (sqlite3_step(st) == SQLITE_DONE) removed += sqlite3_changes(db);
      sqlite3_finalize(st);
      for (int64_t tid : tag_ids) {
        sqlite3_stmt *ins = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO library_file_tags (file_id, tag_id) VALUES (?1, ?2);", -1,
                               &ins, nullptr) != SQLITE_OK) {
          failed = true;
          break;
        }
        sqlite3_bind_int64(ins, 1, fid);
        sqlite3_bind_int64(ins, 2, tid);
        if (sqlite3_step(ins) == SQLITE_DONE) added += sqlite3_changes(db);
        sqlite3_finalize(ins);
      }
      if (failed) break;
    }
  }
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    cJSON_Delete(o);
    return status_error(500, "Failed to assign tags", status);
  }
  cJSON_AddNumberToObject(o, "files_updated", static_cast<double>(files_updated));
  cJSON_AddNumberToObject(o, "associations_added", static_cast<double>(added));
  cJSON_AddNumberToObject(o, "associations_removed", static_cast<double>(removed));
  if (status != nullptr) *status = 200;
  return o;
}


// ---- variant groups (#671 / #2570) -----------------------------------------

static bool variant_parse_name_field(const cJSON *body, std::string *name, bool *present) {
  const cJSON *it = cJSON_GetObjectItemCaseSensitive(body, "name");
  *present = false;
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string s(it->valuestring);
  if (s.size() > 255) return false;
  *name = s;
  *present = true;
  return true;
}

cJSON *bam_library_variant_group_create_json(const cJSON *body, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *members_j = cJSON_GetObjectItemCaseSensitive(body, "members");
  if (members_j == nullptr || !cJSON_IsArray(members_j) || cJSON_GetArraySize(members_j) < 2) {
    return status_error(422, "Invalid request", status);
  }
  std::vector<VariantMemberInput> inputs;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, members_j) {
    VariantMemberInput mi;
    if (!variant_parse_member_spec(it, &mi)) return status_error(422, "Invalid request", status);
    inputs.push_back(mi);
  }
  std::string name;
  bool has_name = false;
  if (!variant_parse_name_field(body, &name, &has_name)) return status_error(422, "Invalid request", status);
  {
    std::set<int64_t> seen;
    for (const auto &mi : inputs) {
      if (!seen.insert(mi.file_id).second) {
        return status_error(400, "The same file cannot appear twice in a variant group", status);
      }
    }
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool can_update_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  const bool see_all = sees_all(actor);
  std::vector<LibRow> files;
  files.reserve(inputs.size());
  for (const auto &mi : inputs) {
    LibRow f;
    if (!variant_load_file_locked(db, mi.file_id, actor, can_update_all, &f)) {
      const std::string detail = "Library file not found: " + std::to_string(mi.file_id);
      return status_error(404, detail.c_str(), status);
    }
    files.push_back(f);
  }
  for (const auto &f : files) {
    if (f.has_variant_group) {
      const std::string detail = variant_shown_filename(f, actor, see_all) + " already belongs to a variant group";
      return status_error(409, detail.c_str(), status);
    }
  }
  std::map<std::string, std::string> models;
  std::vector<std::pair<int64_t, std::string>> persist_targets;
  for (size_t i = 0; i < files.size(); i++) {
    const LibRow &f = files[i];
    const std::string shown = variant_shown_filename(f, actor, see_all);
    if (!variant_is_sliced_type(f)) {
      const std::string detail =
          shown + " is not a sliced file \xe2\x80\x94 only sliced output can be a print variant";
      return status_error(400, detail.c_str(), status);
    }
    const bool has_explicit = inputs[i].has_target && !inputs[i].target_model.empty();
    const std::string model = variant_resolve_model(f, has_explicit ? &inputs[i].target_model : nullptr);
    if (model.empty()) {
      const std::string detail =
          shown + " does not say which printer it was sliced for \xe2\x80\x94 set its target model explicitly";
      return status_error(400, detail.c_str(), status);
    }
    const auto found = models.find(model);
    if (found != models.end()) {
      const std::string detail = shown + " and " + found->second + " are both sliced for " + model +
                                 " \xe2\x80\x94 variants must target different printers";
      return status_error(400, detail.c_str(), status);
    }
    models[model] = shown;
    if (has_explicit) persist_targets.emplace_back(f.id, model);
  }
  if (!has_name || name.empty()) {
    name = "Variant group";
    for (size_t i = 0; i < files.size(); i++) {
      if (variant_shown_filename(files[i], actor, see_all) == files[i].filename) {
        name = files[i].filename;
        break;
      }
    }
  }
  if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to create variant group", status);
  bool failed = false;
  int64_t gid = 0;
  {
    sqlite3_stmt *ins = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO file_variant_groups (name, created_by_id) VALUES (?1, ?2);", -1, &ins,
                           nullptr) != SQLITE_OK) {
      failed = true;
    } else {
      sqlite3_bind_text(ins, 1, name.c_str(), -1, SQLITE_TRANSIENT);
      const int64_t creator = actor_uid(actor);
      if (creator > 0) sqlite3_bind_int64(ins, 2, creator);
      else sqlite3_bind_null(ins, 2);
      failed = sqlite3_step(ins) != SQLITE_DONE;
      sqlite3_finalize(ins);
      if (!failed) gid = sqlite3_last_insert_rowid(db);
    }
  }
  for (const auto &pt : persist_targets) {
    if (failed) break;
    sqlite3_stmt *u = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE library_files SET variant_target_model = ?1 WHERE id = ?2;", -1, &u,
                           nullptr) != SQLITE_OK) {
      failed = true;
      break;
    }
    sqlite3_bind_text(u, 1, pt.second.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(u, 2, pt.first);
    failed = sqlite3_step(u) != SQLITE_DONE;
    sqlite3_finalize(u);
  }
  for (size_t i = 0; !failed && i < inputs.size(); i++) {
    sqlite3_stmt *u = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE library_files SET variant_group_id = ?1, variant_position = ?2 WHERE id = ?3;",
                           -1, &u, nullptr) != SQLITE_OK) {
      failed = true;
      break;
    }
    sqlite3_bind_int64(u, 1, gid);
    sqlite3_bind_int64(u, 2, static_cast<int64_t>(i));
    sqlite3_bind_int64(u, 3, inputs[i].file_id);
    failed = sqlite3_step(u) != SQLITE_DONE;
    sqlite3_finalize(u);
  }
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    return status_error(500, "Failed to create variant group", status);
  }
  cJSON *o = variant_group_response_locked(db, gid, actor, false, status);
  if (o != nullptr && status != nullptr) *status = 201;
  return o;
}

cJSON *bam_library_variant_group_by_file_json(int64_t file_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  LibRow f;
  if (!variant_load_file_locked(db, file_id, actor, sees_all(actor), &f)) {
    return status_error(404, "Library file not found", status);
  }
  if (!f.has_variant_group) return status_error(404, "File is not part of a variant group", status);
  return variant_group_response_locked(db, f.variant_group_id, actor, false, status);
}

cJSON *bam_library_variant_group_get_json(int64_t group_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  return variant_group_response_locked(db, group_id, actor, true, status);
}

cJSON *bam_library_variant_group_update_json(int64_t group_id, const cJSON *body, const bam_library_actor_t *actor,
                                             int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::string name;
  bool has_name = false;
  if (!variant_parse_name_field(body, &name, &has_name)) return status_error(422, "Invalid request", status);
  bool has_members = false;
  std::vector<int64_t> member_ids;
  {
    const cJSON *mj = cJSON_GetObjectItemCaseSensitive(body, "member_file_ids");
    if (mj != nullptr && !cJSON_IsNull(mj)) {
      if (!cJSON_IsArray(mj)) return status_error(422, "Invalid request", status);
      const cJSON *it = nullptr;
      cJSON_ArrayForEach(it, mj) {
        if (!is_int_json(it)) return status_error(422, "Invalid request", status);
        member_ids.push_back(static_cast<int64_t>(it->valuedouble));
      }
      has_members = true;
    }
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *auth_err = variant_authorize_group_change_locked(db, group_id, actor, status);
  if (auth_err != nullptr) return auth_err;
  const bool can_update_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  if (has_members) {
    std::set<int64_t> current;
    {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT id FROM library_files WHERE variant_group_id = ?1 AND deleted_at IS NULL;", -1,
                             &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, group_id);
        while (sqlite3_step(st) == SQLITE_ROW) current.insert(sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
      }
    }
    const std::set<int64_t> requested(member_ids.begin(), member_ids.end());
    if (requested != current) {
      return status_error(400, "member_file_ids must list exactly the group's current members", status);
    }
    std::set<int64_t> loaded;
    for (int64_t fid : member_ids) {
      LibRow f;
      if (variant_load_file_locked(db, fid, actor, can_update_all, &f)) loaded.insert(fid);
    }
    if (loaded.size() != member_ids.size()) return status_error(404, "Library file not found", status);
  }
  if (has_name || has_members) {
    if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to update variant group", status);
    bool failed = false;
    if (has_name) {
      sqlite3_stmt *u = nullptr;
      if (sqlite3_prepare_v2(db,
                             "UPDATE file_variant_groups SET name = ?1, updated_at = CURRENT_TIMESTAMP WHERE id = ?2;", -1,
                             &u, nullptr) != SQLITE_OK) {
        failed = true;
      } else {
        sqlite3_bind_text(u, 1, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(u, 2, group_id);
        failed = sqlite3_step(u) != SQLITE_DONE;
        sqlite3_finalize(u);
      }
    }
    for (size_t i = 0; has_members && !failed && i < member_ids.size(); i++) {
      sqlite3_stmt *u = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE library_files SET variant_position = ?1 WHERE id = ?2;", -1, &u, nullptr) !=
          SQLITE_OK) {
        failed = true;
        break;
      }
      sqlite3_bind_int64(u, 1, static_cast<int64_t>(i));
      sqlite3_bind_int64(u, 2, member_ids[i]);
      failed = sqlite3_step(u) != SQLITE_DONE;
      sqlite3_finalize(u);
    }
    if (failed || !exec_sql_locked("COMMIT;")) {
      exec_sql_locked("ROLLBACK;");
      return status_error(500, "Failed to update variant group", status);
    }
  }
  return variant_group_response_locked(db, group_id, actor, false, status);
}

cJSON *bam_library_variant_group_add_member_json(int64_t group_id, const cJSON *body,
                                                 const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  VariantMemberInput mi;
  if (!variant_parse_member_spec(body, &mi)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *auth_err = variant_authorize_group_change_locked(db, group_id, actor, status);
  if (auth_err != nullptr) return auth_err;
  const bool can_update_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  const bool see_all = sees_all(actor);
  LibRow f;
  if (!variant_load_file_locked(db, mi.file_id, actor, can_update_all, &f)) {
    return status_error(404, "Library file not found", status);
  }
  const std::string added_name = variant_shown_filename(f, actor, see_all);
  if (f.has_variant_group && f.variant_group_id == group_id) {
    const std::string detail = added_name + " is already in this group";
    return status_error(409, detail.c_str(), status);
  }
  if (f.has_variant_group) {
    const std::string detail = added_name + " already belongs to a variant group";
    return status_error(409, detail.c_str(), status);
  }
  if (!variant_is_sliced_type(f)) {
    const std::string detail =
        added_name + " is not a sliced file \xe2\x80\x94 only sliced output can be a print variant";
    return status_error(400, detail.c_str(), status);
  }
  const bool has_explicit = mi.has_target && !mi.target_model.empty();
  const std::string model = variant_resolve_model(f, has_explicit ? &mi.target_model : nullptr);
  if (model.empty()) {
    const std::string detail =
        added_name + " does not say which printer it was sliced for \xe2\x80\x94 set its target model explicitly";
    return status_error(400, detail.c_str(), status);
  }
  const std::vector<LibRow> existing = variant_load_members_locked(db, group_id, nullptr, true);
  for (const auto &other : existing) {
    if (variant_resolve_model(other, nullptr) == model) {
      const std::string detail = added_name + " and " + variant_shown_filename(other, actor, see_all) +
                                 " are both sliced for " + model +
                                 " \xe2\x80\x94 variants must target different printers";
      return status_error(400, detail.c_str(), status);
    }
  }
  sqlite3_stmt *u = nullptr;
  const char *sql = has_explicit
                        ? "UPDATE library_files SET variant_target_model = ?1, variant_group_id = ?2, "
                          "variant_position = ?3 WHERE id = ?4;"
                        : "UPDATE library_files SET variant_group_id = ?1, variant_position = ?2 WHERE id = ?3;";
  if (sqlite3_prepare_v2(db, sql, -1, &u, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to add variant group member", status);
  }
  if (has_explicit) {
    sqlite3_bind_text(u, 1, model.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(u, 2, group_id);
    sqlite3_bind_int64(u, 3, static_cast<int64_t>(existing.size()));
    sqlite3_bind_int64(u, 4, f.id);
  } else {
    sqlite3_bind_int64(u, 1, group_id);
    sqlite3_bind_int64(u, 2, static_cast<int64_t>(existing.size()));
    sqlite3_bind_int64(u, 3, f.id);
  }
  const bool ok = sqlite3_step(u) == SQLITE_DONE;
  sqlite3_finalize(u);
  if (!ok) return status_error(500, "Failed to add variant group member", status);
  return variant_group_response_locked(db, group_id, actor, false, status);
}

cJSON *bam_library_variant_group_remove_member_json(int64_t group_id, int64_t file_id,
                                                    const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *auth_err = variant_authorize_group_change_locked(db, group_id, actor, status);
  if (auth_err != nullptr) return auth_err;
  const bool can_update_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  LibRow f;
  if (!variant_load_file_locked(db, file_id, actor, can_update_all, &f) || !f.has_variant_group ||
      f.variant_group_id != group_id) {
    return status_error(404, "Variant group not found", status);
  }
  if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to remove variant group member", status);
  bool failed = !exec_sql_locked(("UPDATE library_files SET variant_group_id = NULL, variant_position = 0 WHERE id = " +
                                  std::to_string(file_id) + ";")
                                     .c_str());
  if (!failed) {
    int64_t live = 0;
    sqlite3_stmt *cst = nullptr;
    if (sqlite3_prepare_v2(db,
                           ("SELECT COUNT(*) FROM library_files WHERE variant_group_id = " + std::to_string(group_id) +
                            " AND deleted_at IS NULL;")
                               .c_str(),
                           -1, &cst, nullptr) == SQLITE_OK) {
      if (sqlite3_step(cst) == SQLITE_ROW) live = sqlite3_column_int64(cst, 0);
      sqlite3_finalize(cst);
    }
    if (live < 2) {
      failed =
          !exec_sql_locked(("UPDATE library_files SET variant_group_id = NULL, variant_position = 0 WHERE "
                            "variant_group_id = " + std::to_string(group_id) + ";")
                               .c_str()) ||
          !exec_sql_locked(("DELETE FROM file_variant_groups WHERE id = " + std::to_string(group_id) + ";").c_str());
    }
  }
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    return status_error(500, "Failed to remove variant group member", status);
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}

cJSON *bam_library_variant_group_delete_json(int64_t group_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *auth_err = variant_authorize_group_change_locked(db, group_id, actor, status);
  if (auth_err != nullptr) return auth_err;
  if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to delete variant group", status);
  const bool failed =
      !exec_sql_locked(("UPDATE library_files SET variant_group_id = NULL, variant_position = 0 WHERE "
                        "variant_group_id = " + std::to_string(group_id) + ";")
                           .c_str()) ||
      !exec_sql_locked(("DELETE FROM file_variant_groups WHERE id = " + std::to_string(group_id) + ";").c_str());
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    return status_error(500, "Failed to delete variant group", status);
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}



// ---- bulk operations + stats ------------------------------------------------

static bool library_parse_int_array_field(const cJSON *body, const char *key, bool required,
                                          std::vector<int64_t> *out, bool *present) {
  out->clear();
  *present = false;
  const cJSON *it = cJSON_GetObjectItemCaseSensitive(body, key);
  if (it == nullptr) return !required;
  if (!cJSON_IsArray(it)) return false;
  const cJSON *el = nullptr;
  cJSON_ArrayForEach(el, it) {
    if (!is_int_json(el)) return false;
    out->push_back(static_cast<int64_t>(el->valuedouble));
  }
  *present = true;
  return true;
}

cJSON *bam_library_stats_json(const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool own_only = !sees_all(actor);
  const int64_t uid = actor_uid(actor);
  std::string where = " WHERE f.deleted_at IS NULL";
  if (own_only) where += (uid > 0) ? " AND f.created_by_id = " + std::to_string(uid) : " AND 1 = 0";
  int64_t total_files = 0, total_size = 0, total_prints = 0;
  {
    sqlite3_stmt *st = nullptr;
    const std::string sql =
        "SELECT COUNT(*), COALESCE(SUM(f.file_size), 0), COALESCE(SUM(f.print_count), 0) FROM library_files f" + where +
        ";";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) {
        total_files = sqlite3_column_int64(st, 0);
        total_size = sqlite3_column_int64(st, 1);
        total_prints = sqlite3_column_int64(st, 2);
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *files_by_type = cJSON_CreateObject();
  if (files_by_type == nullptr) return nullptr;
  {
    const std::string sql = "SELECT f.file_type, COUNT(*) FROM library_files f" + where + " GROUP BY f.file_type;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::string ft = col_text(st, 0);
        cJSON_AddNumberToObject(files_by_type, ft.empty() ? "3mf" : ft.c_str(),
                                static_cast<double>(sqlite3_column_int64(st, 1)));
      }
      sqlite3_finalize(st);
    }
  }
  int64_t total_folders = 0;
  {
    std::set<int64_t> visible;
    if (folder_visibility_locked(db, actor, &visible)) {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM library_folders;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) total_folders = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
      }
    } else {
      total_folders = static_cast<int64_t>(visible.size());
    }
  }
  // Disk usage of the mounted microSD volume (FATFS); zero when unavailable.
  uint64_t disk_total = 0, disk_free = 0;
  {
    uint64_t t = 0, f = 0;
    if (esp_vfs_fat_info("/sdcard", &t, &f) == ESP_OK) {
      disk_total = t;
      disk_free = f;
    }
  }
  const uint64_t disk_used = disk_total >= disk_free ? disk_total - disk_free : 0;
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    cJSON_Delete(files_by_type);
    return nullptr;
  }
  cJSON_AddNumberToObject(o, "total_files", static_cast<double>(total_files));
  cJSON_AddNumberToObject(o, "total_folders", static_cast<double>(total_folders));
  cJSON_AddNumberToObject(o, "total_size_bytes", static_cast<double>(total_size));
  cJSON_AddItemToObject(o, "files_by_type", files_by_type);
  cJSON_AddNumberToObject(o, "total_prints", static_cast<double>(total_prints));
  cJSON_AddNumberToObject(o, "disk_free_bytes", static_cast<double>(disk_free));
  cJSON_AddNumberToObject(o, "disk_total_bytes", static_cast<double>(disk_total));
  cJSON_AddNumberToObject(o, "disk_used_bytes", static_cast<double>(disk_used));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_files_move_json(const cJSON *body, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::vector<int64_t> file_ids;
  bool present = false;
  if (!library_parse_int_array_field(body, "file_ids", true, &file_ids, &present)) {
    return status_error(422, "Invalid request", status);
  }
  bool has_folder = false;
  int64_t folder_id = 0;
  {
    const cJSON *fj = cJSON_GetObjectItemCaseSensitive(body, "folder_id");
    if (fj != nullptr && !cJSON_IsNull(fj)) {
      if (!is_int_json(fj)) return status_error(422, "Invalid request", status);
      folder_id = static_cast<int64_t>(fj->valuedouble);
      has_folder = true;
    }
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool can_modify_all = actor == nullptr || !actor->auth_enabled || actor->update_all;
  if (has_folder) {
    if (can_modify_all) {
      FolderRow target;
      if (!fetch_folder_locked(db, folder_id, &target)) return status_error(404, "Folder not found", status);
    } else {
      const char *chk = folder_writable_check_locked(db, folder_id, actor);
      if (chk[0] == '4') return status_error(404, "Folder not found", status);
      if (chk[0] == '3') {
        return status_error(403, "You can only add to your own folders and folders shared with everyone", status);
      }
    }
  }
  cJSON *reasons = cJSON_CreateArray();
  if (reasons == nullptr) return nullptr;
  int64_t moved = 0, skipped = 0;
  if (!exec_sql_locked("BEGIN IMMEDIATE;")) {
    cJSON_Delete(reasons);
    return status_error(500, "Failed to move files", status);
  }
  bool failed = false;
  for (int64_t fid : file_ids) {
    LibRow f;
    if (!fetch_lib_locked(db, fid, &f)) continue;
    if (!can_modify_all && !actor_is_owner(actor, f.has_creator, f.created_by_id)) {
      skipped++;
      cJSON *r = cJSON_CreateObject();
      cJSON_AddNumberToObject(r, "file_id", static_cast<double>(fid));
      cJSON_AddStringToObject(r, "code", "not_owner");
      cJSON_AddStringToObject(r, "reason", "not the file owner");
      cJSON_AddItemToArray(reasons, r);
      continue;
    }
    // Managed -> managed moves stay DB-only in this slice (no external folders).
    const std::string sql =
        has_folder ? "UPDATE library_files SET folder_id = " + std::to_string(folder_id) +
                         ", updated_at = CURRENT_TIMESTAMP WHERE id = " + std::to_string(fid) + ";"
                   : "UPDATE library_files SET folder_id = NULL, updated_at = CURRENT_TIMESTAMP WHERE id = " +
                         std::to_string(fid) + ";";
    if (!exec_sql_locked(sql.c_str())) {
      failed = true;
      break;
    }
    moved++;
  }
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    cJSON_Delete(reasons);
    return status_error(500, "Failed to move files", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    cJSON_Delete(reasons);
    return nullptr;
  }
  cJSON_AddStringToObject(o, "status", "success");
  cJSON_AddNumberToObject(o, "moved", static_cast<double>(moved));
  cJSON_AddNumberToObject(o, "skipped", static_cast<double>(skipped));
  cJSON_AddItemToObject(o, "skipped_reasons", reasons);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_bulk_delete_json(const cJSON *body, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  std::vector<int64_t> file_ids, folder_ids;
  bool present = false;
  if (!library_parse_int_array_field(body, "file_ids", false, &file_ids, &present)) {
    return status_error(422, "Invalid request", status);
  }
  if (!library_parse_int_array_field(body, "folder_ids", false, &folder_ids, &present)) {
    return status_error(422, "Invalid request", status);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool can_modify_all = actor == nullptr || !actor->auth_enabled || actor->delete_all;
  int64_t deleted_files = 0, deleted_folders = 0;
  if (!exec_sql_locked("BEGIN IMMEDIATE;")) return status_error(500, "Failed to delete files", status);
  bool failed = false;
  for (int64_t fid : file_ids) {
    LibRow f;
    if (!fetch_lib_locked(db, fid, &f)) continue;
    if (!can_modify_all && !actor_is_owner(actor, f.has_creator, f.created_by_id)) continue;
    // Managed files go to the trash (upstream soft delete); external files do
    // not exist in this slice.
    const std::string sql =
        "UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP WHERE id = " +
        std::to_string(fid) + ";";
    if (!exec_sql_locked(sql.c_str())) {
      failed = true;
      break;
    }
    deleted_files++;
  }
  for (size_t i = 0; !failed && i < folder_ids.size(); i++) {
    const int64_t fid = folder_ids[i];
    FolderRow folder;
    if (!fetch_folder_locked(db, fid, &folder)) continue;
    if (!can_modify_all) {
      if (!folder_is_visible(db, fid, actor)) continue;
      if (!folder_delete_blocker_locked(db, folder, actor).empty()) continue;
    }
    {
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM library_files WHERE folder_id = ?1 AND deleted_at IS NULL;", -1,
                             &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, fid);
        if (sqlite3_step(st) == SQLITE_ROW) deleted_files += sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
      }
    }
    int sub_status = 500;
    if (!delete_folder_tree_locked(db, fid, &sub_status)) {
      failed = true;
      break;
    }
    deleted_folders++;
  }
  if (failed || !exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    return status_error(500, "Failed to delete files", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "deleted_files", static_cast<double>(deleted_files));
  cJSON_AddNumberToObject(o, "deleted_folders", static_cast<double>(deleted_folders));
  if (status != nullptr) *status = 200;
  return o;
}



// ---- folder lookups + markdown readme --------------------------------------

static std::string utf8_replace_invalid(const std::string &input) {
  std::string out;
  out.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    const unsigned char c = static_cast<unsigned char>(input[i]);
    if (c < 0x80) {
      out += static_cast<char>(c);
      i++;
      continue;
    }
    size_t need = 0;
    uint32_t cp = 0;
    if (c >= 0xC2 && c <= 0xDF) {
      need = 1;
      cp = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
      need = 2;
      cp = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
      need = 3;
      cp = c & 0x07;
    } else {
      out += "\xEF\xBF\xBD";
      i++;
      continue;
    }
    if (i + need >= input.size()) {
      out += "\xEF\xBF\xBD";
      i++;
      continue;
    }
    bool ok = true;
    for (size_t k = 1; k <= need; k++) {
      const unsigned char cc = static_cast<unsigned char>(input[i + k]);
      if ((cc & 0xC0) != 0x80) {
        ok = false;
        break;
      }
      cp = (cp << 6) | (cc & 0x3F);
    }
    const bool overlong = (need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000);
    const bool surrogate = cp >= 0xD800 && cp <= 0xDFFF;
    if (!ok || overlong || surrogate || cp > 0x10FFFF) {
      out += "\xEF\xBF\xBD";
      i++;
      continue;
    }
    out.append(input, i, need + 1);
    i += need + 1;
  }
  return out;
}

cJSON *bam_library_folders_by_project_json(int64_t project_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  std::set<int64_t> visible;
  const bool all_visible = folder_visibility_locked(db, actor, &visible);
  const std::string sql = std::string(kFolderSelect) + " WHERE project_id = " + std::to_string(project_id) +
                          " ORDER BY name, id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      FolderRow f;
      load_folder_row(st, f);
      if (!all_visible && visible.count(f.id) == 0) continue;
      cJSON *o = folder_response_locked(db, f, actor);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_library_folders_by_archive_json(int64_t archive_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  int64_t link_id = 0;
  std::string link_name;
  if (!archive_link_locked(db, archive_id, actor, &link_id, &link_name)) {
    if (status != nullptr) *status = 200;
    return arr;
  }
  std::set<int64_t> visible;
  const bool all_visible = folder_visibility_locked(db, actor, &visible);
  const std::string sql = std::string(kFolderSelect) + " WHERE archive_id = " + std::to_string(archive_id) +
                          " ORDER BY name, id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      FolderRow f;
      load_folder_row(st, f);
      if (!all_visible && visible.count(f.id) == 0) continue;
      cJSON *o = folder_response_locked(db, f, actor);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_library_folder_readme_json(int64_t folder_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  if (!folder_is_visible(db, folder_id, actor)) return status_error(404, "Folder not found", status);
  const bool own_only = !sees_all(actor);
  const int64_t uid = actor_uid(actor);
  if (own_only && uid <= 0) return status_error(404, "No markdown description in folder", status);
  std::string sql =
      "SELECT filename, file_path FROM library_files WHERE folder_id = " + std::to_string(folder_id) +
      " AND deleted_at IS NULL AND lower(filename) LIKE '%.md'";
  if (own_only) sql += " AND created_by_id = " + std::to_string(uid);
  sql += " ORDER BY id;";
  struct Candidate {
    std::string filename, file_path;
    int rank = 2;
    std::string lower;
  };
  bool found = false;
  Candidate best;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    while (sqlite3_step(st) == SQLITE_ROW) {
      Candidate c;
      c.filename = col_text(st, 0);
      c.file_path = col_text(st, 1);
      c.lower = to_lower_ascii(c.filename);
      std::string stem = c.lower;
      const size_t dot = c.lower.rfind('.');
      if (dot != std::string::npos && dot > 0) stem = c.lower.substr(0, dot);
      if (stem == "readme") c.rank = 0;
      else if (stem == "description") c.rank = 1;
      else c.rank = 2;
      if (!found || c.rank < best.rank || (c.rank == best.rank && c.lower < best.lower)) {
        best = c;
        found = true;
      }
    }
    sqlite3_finalize(st);
  }
  if (!found) return status_error(404, "No markdown description in folder", status);
  struct stat sb = {};
  const std::string path = full_path(best.file_path);
  if (stat(path.c_str(), &sb) != 0 || (sb.st_mode & S_IFMT) != S_IFREG) {
    return status_error(404, "Markdown file missing on disk", status);
  }
  std::string raw;
  if (!read_file(path, &raw)) return status_error(500, "Could not read markdown file", status);
  constexpr size_t kReadmeCap = 512 * 1024;
  const bool truncated = raw.size() > kReadmeCap;
  if (truncated) raw.resize(kReadmeCap);
  const std::string content = utf8_replace_invalid(raw);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "filename", best.filename.c_str());
  cJSON_AddStringToObject(o, "content", content.c_str());
  cJSON_AddBoolToObject(o, "truncated", truncated);
  if (status != nullptr) *status = 200;
  return o;
}



std::string lib_photo_ext_lower(const char *filename) {
  std::string base = filename != nullptr ? filename : "";
  const size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) base = base.substr(slash + 1);
  const size_t dot = base.rfind('.');
  if (dot == std::string::npos) return "";
  return to_lower_ascii(base.substr(dot));
}

bool lib_photo_write_list_locked(sqlite3 *db, int64_t file_id, const std::vector<std::string> &photos) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE library_files SET photos = ?1 WHERE id = ?2;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  if (photos.empty()) {
    sqlite3_bind_null(st, 1);
  } else {
    cJSON *arr = lib_photos_json(photos);
    char *printed = arr != nullptr ? cJSON_PrintUnformatted(arr) : nullptr;
    if (arr != nullptr) cJSON_Delete(arr);
    if (printed == nullptr) {
      sqlite3_finalize(st);
      return false;
    }
    sqlite3_bind_text(st, 1, printed, -1, SQLITE_TRANSIENT);
    cJSON_free(printed);
  }
  sqlite3_bind_int64(st, 2, file_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

bool lib_photo_ownership_ok(const LibRow &f, const bam_library_actor_t *actor) {
  if (actor == nullptr || !actor->auth_enabled || actor->update_all) return true;
  const int64_t uid = actor_uid(actor);
  return uid > 0 && f.has_creator && f.created_by_id == uid;
}

cJSON *bam_library_upload_photo_json(int64_t file_id, const uint8_t *data, size_t len, const char *filename,
                                     const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (data == nullptr && len > 0) return status_error(400, "Invalid request body", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Library storage not ready", status);
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  if (!lib_photo_ownership_ok(f, actor)) return status_error(403, "You can only update your own files", status);
  const std::string ext = lib_photo_ext_lower(filename);
  if (ext != ".jpg" && ext != ".jpeg" && ext != ".png" && ext != ".webp") {
    return status_error(400, "File must be an image (.jpg, .jpeg, .png, .webp)", status);
  }
  if (len > 10UL * 1024UL * 1024UL) return status_error(413, "Photo too large (max 10 MB)", status);
  std::vector<std::string> photos = lib_photo_list(f);
  const std::string dir_rel = "library/photos/" + std::to_string(file_id);
  const std::string dir = full_path(dir_rel);
  mkdir(full_path("library").c_str(), 0777);
  mkdir(full_path("library/photos").c_str(), 0777);
  mkdir(dir.c_str(), 0777);
  std::string stored = random_hex(4) + ext;
  for (int attempt = 0; attempt < 5; attempt++) {
    struct stat stbuf = {};
    if (stat(full_path(dir_rel + "/" + stored).c_str(), &stbuf) != 0) break;
    stored = random_hex(4) + ext;
  }
  if (!write_file(full_path(dir_rel + "/" + stored), data, len)) {
    return status_error(500, "Failed to save photo", status);
  }
  photos.push_back(stored);
  if (!lib_photo_write_list_locked(db, file_id, photos)) {
    unlink(full_path(dir_rel + "/" + stored).c_str());
    return status_error(500, "Failed to save photo", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "uploaded");
  cJSON_AddStringToObject(o, "filename", stored.c_str());
  cJSON_AddItemToObject(o, "photos", lib_photos_json(photos));
  if (status != nullptr) *status = 200;
  return o;
}

bool bam_library_get_photo(int64_t file_id, const std::string &filename, std::string *bytes,
                           std::string *content_type, int *status) {
  if (status != nullptr) *status = 404;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    if (status != nullptr) *status = 503;
    return false;
  }
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return false;
  const std::vector<std::string> photos = lib_photo_list(f);
  if (std::find(photos.begin(), photos.end(), filename) == photos.end()) return false;
  std::string raw;
  if (!read_file(full_path("library/photos/" + std::to_string(file_id) + "/" + filename), &raw)) return false;
  *bytes = std::move(raw);
  const std::string ext = lib_photo_ext_lower(filename.c_str());
  if (ext == ".png") *content_type = "image/png";
  else if (ext == ".webp") *content_type = "image/webp";
  else *content_type = "image/jpeg";
  if (status != nullptr) *status = 200;
  return true;
}

cJSON *bam_library_delete_photo_json(int64_t file_id, const std::string &filename,
                                     const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Library storage not ready", status);
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  if (!lib_photo_ownership_ok(f, actor)) return status_error(403, "You can only update your own files", status);
  std::vector<std::string> photos = lib_photo_list(f);
  if (std::find(photos.begin(), photos.end(), filename) == photos.end()) {
    return status_error(404, "Photo not found", status);
  }
  photos.erase(std::remove(photos.begin(), photos.end(), filename), photos.end());
  const std::string path = full_path("library/photos/" + std::to_string(file_id) + "/" + filename);
  struct stat stbuf = {};
  if (stat(path.c_str(), &stbuf) == 0) unlink(path.c_str());
  if (!lib_photo_write_list_locked(db, file_id, photos)) {
    return status_error(500, "Failed to delete photo", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "status", "deleted");
  cJSON_AddItemToObject(o, "photos", lib_photos_json(photos));
  if (status != nullptr) *status = 200;
  return o;
}


cJSON *bam_library_upload_preview_thumbnail_json(int64_t file_id, const uint8_t *data, size_t len,
                                                 const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, "Library storage not ready", status);
  LibRow f;
  if (!fetch_lib_locked(db, file_id, &f)) return status_error(404, "File not found", status);
  if (!lib_photo_ownership_ok(f, actor)) return status_error(403, "You can only update your own files", status);
  const std::string ftype = f.file_type.empty() ? "3mf" : f.file_type;
  if (ftype != "step" && ftype != "stp" && ftype != "pdf" && ftype != "csv" && ftype != "xlsx" &&
      ftype != "ods") {
    return status_error(400, "File type does not accept client-rendered thumbnails", status);
  }
  if (f.has_thumb && !f.thumbnail_path.empty()) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) return nullptr;
    cJSON_AddBoolToObject(o, "updated", false);
    if (status != nullptr) *status = 200;
    return o;
  }
  if (len > 2UL * 1024UL * 1024UL) return status_error(413, "Thumbnail too large", status);
  if (data == nullptr && len > 0) return status_error(400, "Invalid thumbnail image", status);
  const unsigned char png_sig[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  const bool is_png = len >= 8 && memcmp(data, png_sig, 8) == 0;
  if (is_png) {
    if (len < 24 || memcmp(data + 12, "IHDR", 4) != 0) {
      return status_error(400, "Invalid thumbnail image", status);
    }
    const uint32_t w = (static_cast<uint32_t>(data[16]) << 24) | (static_cast<uint32_t>(data[17]) << 16) |
                       (static_cast<uint32_t>(data[18]) << 8) | data[19];
    const uint32_t h = (static_cast<uint32_t>(data[20]) << 24) | (static_cast<uint32_t>(data[21]) << 16) |
                       (static_cast<uint32_t>(data[22]) << 8) | data[23];
    if (w == 0 || h == 0) return status_error(400, "Invalid thumbnail image", status);
    if (std::max(w, h) > 2048) return status_error(400, "Thumbnail image dimensions too large", status);
  } else {
    const bool is_jpeg = len >= 2 && data[0] == 0xFF && data[1] == 0xD8;
    const bool is_gif = len >= 4 && memcmp(data, "GIF8", 4) == 0;
    const bool is_webp = len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0;
    const bool is_bmp = len >= 2 && data[0] == 'B' && data[1] == 'M';
    if (is_jpeg || is_gif || is_webp || is_bmp) {
      return status_error(400, "Thumbnail must be a PNG image", status);
    }
    return status_error(400, "Invalid thumbnail image", status);
  }
  const std::string name = random_hex(16) + ".png";
  const std::string rel = "library/thumbnails/" + name;
  mkdir(full_path("library").c_str(), 0777);
  mkdir(full_path("library/thumbnails").c_str(), 0777);
  if (!write_file(full_path(rel), data, len)) return status_error(500, "Failed to store thumbnail", status);
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE library_files SET thumbnail_path = ?1 WHERE id = ?2 AND thumbnail_path IS NULL;",
                         -1, &st, nullptr) != SQLITE_OK) {
    unlink(full_path(rel).c_str());
    return status_error(500, "Failed to store thumbnail", status);
  }
  sqlite3_bind_text(st, 1, rel.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, file_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) {
    unlink(full_path(rel).c_str());
    return status_error(500, "Failed to store thumbnail", status);
  }
  const int changed = sqlite3_changes(db);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  if (changed == 0) {
    unlink(full_path(rel).c_str());
    cJSON_AddBoolToObject(o, "updated", false);
  } else {
    cJSON_AddBoolToObject(o, "updated", true);
  }
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_library_trash_sweep_retention_json(int retention_days, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (retention_days < 1) retention_days = 1;
  if (retention_days > 365) retention_days = 365;
  int64_t deleted = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    const std::string modifier = "-" + std::to_string(retention_days) + " days";
    std::vector<int64_t> ids;
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT id FROM library_files WHERE deleted_at IS NOT NULL AND deleted_at < datetime('now', ?1) "
        "ORDER BY deleted_at, id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, modifier.c_str(), static_cast<int>(modifier.size()), SQLITE_TRANSIENT);
      while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    for (int64_t id : ids) {
      TrashRow t;
      if (fetch_trashed_locked(db, id, &t) && hard_delete_trashed_locked(db, t)) deleted++;
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddNumberToObject(o, "deleted", static_cast<double>(deleted));
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

}  // extern "C"

cJSON *bam_library_create_external_folder_json(const cJSON *body, const bam_library_actor_t *actor, int *status) {
  (void)actor;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = cJSON_GetObjectItemCaseSensitive(body, "name");
  const cJSON *path_j = cJSON_GetObjectItemCaseSensitive(body, "external_path");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  const std::string name(name_j->valuestring);
  if (name.empty() || name.size() > 255) return status_error(422, "Invalid request", status);
  if (path_j == nullptr || !cJSON_IsString(path_j) || path_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  const std::string ext_path(path_j->valuestring);
  if (ext_path.empty() || ext_path.size() > 500) return status_error(422, "Invalid request", status);
  const cJSON *ro = cJSON_GetObjectItemCaseSensitive(body, "readonly");
  if (ro != nullptr && !cJSON_IsBool(ro)) return status_error(422, "Invalid request", status);
  const cJSON *sh = cJSON_GetObjectItemCaseSensitive(body, "show_hidden");
  if (sh != nullptr && !cJSON_IsBool(sh)) return status_error(422, "Invalid request", status);
  const cJSON *pid = cJSON_GetObjectItemCaseSensitive(body, "parent_id");
  if (pid != nullptr && !cJSON_IsNull(pid)) {
    const bool is_int = cJSON_IsNumber(pid) && std::isfinite(pid->valuedouble) &&
                        std::floor(pid->valuedouble) == pid->valuedouble;
    if (!is_int) return status_error(422, "Invalid request", status);
  }
  // Firmware has no host-filesystem allowlist env: upstream's default deployment
  // behaviour applies (BAMBUDDY_EXTERNAL_ROOTS unset -> external folders disabled).
  return status_error(400,
                      "External folders are not enabled on this deployment. Ask the operator to set "
                      "BAMBUDDY_EXTERNAL_ROOTS=<colon-separated paths>.",
                      status);
}

cJSON *bam_library_scan_external_folder_json(int64_t folder_id, const bam_library_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  FolderRow root;
  if (!fetch_folder_locked(db, folder_id, &root)) return status_error(404, "Folder not found", status);
  if (!sees_all(actor) && !folder_is_visible(db, folder_id, actor)) {
    return status_error(404, "Folder not found", status);
  }
  if (!root.is_external || !root.has_external_path || root.external_path.empty()) {
    return status_error(400, "Not an external folder", status);
  }
  struct stat rst = {};
  if (stat(root.external_path.c_str(), &rst) != 0 || !S_ISDIR(rst.st_mode)) {
    const std::string msg = "External path is not accessible: " + root.external_path;
    return status_error(400, msg.c_str(), status);
  }
  auto mtime_str = [](const std::string &path) -> std::string {
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) return "";
    struct tm tmv = {};
    gmtime_r(&st.st_mtime, &tmv);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
  };
  auto join_path = [](const std::string &a, const std::string &b) -> std::string {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
  };
  auto lower_str = [](std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  };
  auto last_ext = [&](const std::string &name) -> std::string {
    const size_t slash = name.find_last_of("/\\");
    const std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return "";
    return lower_str(base.substr(dot));
  };
  auto scannable = [&](const std::string &name) -> bool {
    const std::string lower = lower_str(name);
    static const char *const exts[] = {".3mf", ".gcode", ".stl", ".obj", ".step", ".stp", ".png", ".jpg",
                                       ".jpeg", ".gif", ".webp", ".svg", ".md", ".pdf", ".csv", ".xlsx", ".ods"};
    for (const char *e : exts) {
      const size_t n = std::strlen(e);
      if (lower.size() >= n && lower.compare(lower.size() - n, n, e) == 0) return true;
    }
    return lower.size() >= 10 && lower.compare(lower.size() - 10, 10, ".gcode.3mf") == 0;
  };
  auto list_children = [&](int64_t parent, std::vector<int64_t> *out) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id FROM library_folders WHERE is_external = 1 AND parent_id = ?1 "
                               "ORDER BY id;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, parent);
      while (sqlite3_step(st) == SQLITE_ROW) out->push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
  };
  std::vector<int64_t> all_ids{folder_id};
  std::map<int64_t, FolderRow> by_id;
  for (size_t i = 0; i < all_ids.size(); i++) {
    std::vector<int64_t> kids;
    list_children(all_ids[i], &kids);
    for (int64_t kid : kids) {
      FolderRow cf;
      if (fetch_folder_locked(db, kid, &cf)) by_id[kid] = cf;
      all_ids.push_back(kid);
    }
  }
  struct ExistingFile {
    int64_t id = 0;
    std::string filename, thumbnail_path;
  };
  std::map<std::string, ExistingFile> existing;
  {
    std::string sql =
        "SELECT id, file_path, filename, thumbnail_path FROM library_files WHERE deleted_at IS NULL "
        "AND is_external = 1 AND folder_id IN (";
    for (size_t i = 0; i < all_ids.size(); i++) sql += i == 0 ? "?" : ",?";
    sql += ");";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      int idx = 1;
      for (int64_t id : all_ids) sqlite3_bind_int64(st, idx++, id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        ExistingFile ef;
        ef.id = sqlite3_column_int64(st, 0);
        std::string fp = col_text(st, 1);
        ef.filename = col_text(st, 2);
        ef.thumbnail_path = col_has(st, 3) ? col_text(st, 3) : "";
        existing[fp] = ef;
      }
      sqlite3_finalize(st);
    }
  }
  std::map<std::string, int64_t> folder_cache;
  folder_cache[""] = folder_id;
  const std::string root_prefix = root.external_path + "/";
  for (auto &kv : by_id) {
    if (!kv.second.has_external_path) continue;
    const std::string &p = kv.second.external_path;
    if (p.size() > root_prefix.size() && p.compare(0, root_prefix.size(), root_prefix) == 0) {
      std::string rel = p.substr(root_prefix.size());
      for (char &c : rel) if (c == '\\') c = '/';
      if (!rel.empty()) folder_cache[rel] = kv.first;
    }
  }
  const bool show_hidden = root.external_show_hidden;
  int added = 0, removed = 0;
  std::set<std::string> found_paths, seen_rel_dirs;
  std::map<int64_t, std::string> folder_mtimes;

  std::function<void(const std::string &, const std::string &)> walk =
      [&](const std::string &full, const std::string &rel) {
        seen_rel_dirs.insert(rel);
        int64_t target_folder = folder_id;
        if (!rel.empty()) {
          auto hit = folder_cache.find(rel);
          if (hit != folder_cache.end()) {
            target_folder = hit->second;
          } else {
            std::string current_path;
            int64_t parent_id = folder_id;
            size_t pos = 0;
            while (pos <= rel.size()) {
              const size_t next = rel.find('/', pos);
              const std::string part = next == std::string::npos ? rel.substr(pos) : rel.substr(pos, next - pos);
              if (!part.empty()) {
                current_path = current_path.empty() ? part : current_path + "/" + part;
                auto h = folder_cache.find(current_path);
                if (h != folder_cache.end()) {
                  parent_id = h->second;
                } else {
                  int64_t found_id = 0;
                  sqlite3_stmt *qs = nullptr;
                  if (sqlite3_prepare_v2(db, "SELECT id FROM library_folders WHERE name = ?1 AND parent_id = ?2 "
                                             "AND is_external = 1 LIMIT 1;", -1, &qs, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(qs, 1, part.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int64(qs, 2, parent_id);
                    if (sqlite3_step(qs) == SQLITE_ROW) found_id = sqlite3_column_int64(qs, 0);
                    sqlite3_finalize(qs);
                  }
                  if (found_id <= 0) {
                    sqlite3_stmt *ins = nullptr;
                    const char *isql =
                        "INSERT INTO library_folders (name, parent_id, is_external, shared, external_path, "
                        "external_readonly, external_show_hidden, created_by_id, created_at, updated_at) "
                        "VALUES (?1, ?2, 1, ?3, ?4, ?5, ?6, ?7, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
                    if (sqlite3_prepare_v2(db, isql, -1, &ins, nullptr) == SQLITE_OK) {
                      const std::string sub_path = join_path(root.external_path, current_path);
                      sqlite3_bind_text(ins, 1, part.c_str(), -1, SQLITE_TRANSIENT);
                      sqlite3_bind_int64(ins, 2, parent_id);
                      sqlite3_bind_int(ins, 3, root.shared ? 1 : 0);
                      sqlite3_bind_text(ins, 4, sub_path.c_str(), -1, SQLITE_TRANSIENT);
                      sqlite3_bind_int(ins, 5, root.external_readonly ? 1 : 0);
                      sqlite3_bind_int(ins, 6, root.external_show_hidden ? 1 : 0);
                      if (root.has_creator) sqlite3_bind_int64(ins, 7, root.created_by_id);
                      else sqlite3_bind_null(ins, 7);
                      if (sqlite3_step(ins) == SQLITE_DONE) found_id = sqlite3_last_insert_rowid(db);
                      sqlite3_finalize(ins);
                    }
                  }
                  if (found_id <= 0) return;
                  folder_cache[current_path] = found_id;
                  parent_id = found_id;
                }
              }
              if (next == std::string::npos) break;
              pos = next + 1;
            }
            target_folder = parent_id;
          }
        }
        const std::string mt = mtime_str(full);
        if (!mt.empty()) folder_mtimes[target_folder] = mt;
        DIR *dir = opendir(full.c_str());
        if (dir == nullptr) return;
        struct dirent *ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
          const std::string name(ent->d_name);
          if (name == "." || name == "..") continue;
          if (!show_hidden && !name.empty() && name[0] == '.') continue;
          const std::string child = join_path(full, name);
          const std::string rel_child = rel.empty() ? name : rel + "/" + name;
          struct stat cst = {};
          if (stat(child.c_str(), &cst) != 0) continue;
          if (S_ISDIR(cst.st_mode)) {
            walk(child, rel_child);
            continue;
          }
          if (!S_ISREG(cst.st_mode)) continue;
          if (!scannable(name)) continue;
          found_paths.insert(child);
          const std::string f_mtime = mtime_str(child);
          auto existing_it = existing.find(child);
          if (existing_it != existing.end()) {
            sqlite3_stmt *us = nullptr;
            if (sqlite3_prepare_v2(db, "UPDATE library_files SET fs_modified_at = ?1 WHERE id = ?2;", -1, &us,
                                   nullptr) == SQLITE_OK) {
              sqlite3_bind_text(us, 1, f_mtime.c_str(), -1, SQLITE_TRANSIENT);
              sqlite3_bind_int64(us, 2, existing_it->second.id);
              sqlite3_step(us);
              sqlite3_finalize(us);
            }
            continue;
          }
          std::string content;
          const bool read_ok = cst.st_size >= 0 && cst.st_size <= 16 * 1024 * 1024 && read_file(child, &content);
          const std::string lower_name = lower_str(name);
          const std::string ext = last_ext(name);
          std::string file_type = "unknown";
          std::string meta_text, rel_thumb;
          std::vector<uint8_t> thumb;
          std::string thumb_ext = ".png";
          const uint8_t *bytes = read_ok ? reinterpret_cast<const uint8_t *>(content.data()) : nullptr;
          const size_t blen = read_ok ? content.size() : 0;
          if (lower_name.size() >= 4 && lower_name.compare(lower_name.size() - 4, 4, ".3mf") == 0) {
            bamthreemf::Metadata meta;
            if (bytes != nullptr && bamthreemf::parse(bytes, blen, &meta)) {
              cJSON *mo = cJSON_CreateObject();
              if (mo != nullptr) {
                if (meta.has_time) cJSON_AddNumberToObject(mo, "print_time_seconds", static_cast<double>(meta.print_time_seconds));
                if (meta.has_grams) cJSON_AddNumberToObject(mo, "filament_used_grams", meta.filament_used_grams);
                if (!meta.filament_type.empty()) cJSON_AddStringToObject(mo, "filament_type", meta.filament_type.c_str());
                if (!meta.filament_color.empty()) cJSON_AddStringToObject(mo, "filament_color", meta.filament_color.c_str());
                if (meta.has_layer) cJSON_AddNumberToObject(mo, "layer_height", meta.layer_height);
                if (meta.has_nozzle) cJSON_AddNumberToObject(mo, "nozzle_diameter", meta.nozzle_diameter);
                if (!meta.bed_type.empty()) cJSON_AddStringToObject(mo, "bed_type", meta.bed_type.c_str());
                if (!meta.sliced_for_model.empty()) cJSON_AddStringToObject(mo, "sliced_for_model", meta.sliced_for_model.c_str());
                if (cJSON_GetArraySize(mo) > 0) {
                  char *printed = cJSON_PrintUnformatted(mo);
                  if (printed != nullptr) {
                    meta_text = printed;
                    cJSON_free(printed);
                  }
                }
                cJSON_Delete(mo);
              }
              if (!meta.thumbnail_png.empty()) thumb = meta.thumbnail_png;
              file_type = meta.has_gcode ? "gcode.3mf" : "3mf";
            } else {
              file_type = "3mf";
            }
          } else if (lower_name.size() >= 6 && lower_name.compare(lower_name.size() - 6, 6, ".gcode") == 0) {
            file_type = "gcode";
            if (bytes != nullptr) thumb = lib_gcode_thumbnail(bytes, blen);
          } else {
            file_type = ext.size() > 1 ? ext.substr(1) : "unknown";
            static const char *const imgs[] = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".tiff", ".tif"};
            bool is_img = false;
            for (const char *ie : imgs) if (ext == ie) is_img = true;
            if (is_img && blen > 0 && blen < 500000) {
              thumb.assign(bytes, bytes + blen);
              thumb_ext = ext;
            }
          }
          if (!thumb.empty()) {
            rel_thumb = "library/thumbnails/" + random_hex(16) + thumb_ext;
            mkdir(full_path("library/thumbnails").c_str(), 0777);
            if (!write_file(full_path(rel_thumb), thumb.data(), thumb.size())) rel_thumb.clear();
          }
          sqlite3_stmt *ins = nullptr;
          const char *isql =
              "INSERT INTO library_files (folder_id, is_external, filename, file_path, file_type, file_size, "
              "file_hash, thumbnail_path, file_metadata, fs_modified_at, created_at, updated_at) "
              "VALUES (?1, 1, ?2, ?3, ?4, ?5, NULL, ?6, ?7, ?8, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
          if (sqlite3_prepare_v2(db, isql, -1, &ins, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(ins, 1, target_folder);
            sqlite3_bind_text(ins, 2, name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 3, child.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 4, file_type.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(ins, 5, static_cast<int64_t>(cst.st_size));
            if (!rel_thumb.empty()) sqlite3_bind_text(ins, 6, rel_thumb.c_str(), -1, SQLITE_TRANSIENT);
            else sqlite3_bind_null(ins, 6);
            if (!meta_text.empty()) sqlite3_bind_text(ins, 7, meta_text.c_str(), -1, SQLITE_TRANSIENT);
            else sqlite3_bind_null(ins, 7);
            sqlite3_bind_text(ins, 8, f_mtime.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(ins) == SQLITE_DONE) added++;
            sqlite3_finalize(ins);
          }
        }
        closedir(dir);
      };
  walk(root.external_path, "");
  for (const auto &kv : existing) {
    if (found_paths.count(kv.first) != 0) continue;
    struct stat st = {};
    if (stat(kv.first.c_str(), &st) == 0) continue;
    if (!kv.second.thumbnail_path.empty()) unlink(full_path(kv.second.thumbnail_path).c_str());
    release_file_queue_refs_locked(db, kv.second.id, kv.second.filename);
    {
      sqlite3_stmt *ds = nullptr;
      if (sqlite3_prepare_v2(db, "DELETE FROM library_file_tags WHERE file_id = ?1;", -1, &ds, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(ds, 1, kv.second.id);
        sqlite3_step(ds);
        sqlite3_finalize(ds);
      }
    }
    {
      sqlite3_stmt *ds = nullptr;
      if (sqlite3_prepare_v2(db, "DELETE FROM library_files WHERE id = ?1;", -1, &ds, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(ds, 1, kv.second.id);
        if (sqlite3_step(ds) == SQLITE_DONE) removed++;
        sqlite3_finalize(ds);
      }
    }
  }
  std::vector<std::pair<std::string, int64_t>> subs;
  for (const auto &kv : folder_cache) {
    if (!kv.first.empty() && kv.second != folder_id) subs.push_back({kv.first, kv.second});
  }
  std::sort(subs.begin(), subs.end(), [](const auto &a, const auto &b) {
    const auto depth = [](const std::string &s) { return std::count(s.begin(), s.end(), '/'); };
    return depth(a.first) > depth(b.first);
  });
  for (const auto &sp : subs) {
    if (seen_rel_dirs.count(sp.first) != 0) continue;
    int64_t files_count = 0, child_count = 0;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM library_files WHERE folder_id = ?1 AND deleted_at IS NULL;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, sp.second);
      if (sqlite3_step(st) == SQLITE_ROW) files_count = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM library_folders WHERE parent_id = ?1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, sp.second);
      if (sqlite3_step(st) == SQLITE_ROW) child_count = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    if (files_count == 0 && child_count == 0) {
      st = nullptr;
      if (sqlite3_prepare_v2(db, "DELETE FROM library_folders WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, sp.second);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
      folder_mtimes.erase(sp.second);
    }
  }
  for (const auto &kv : folder_mtimes) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE library_folders SET fs_modified_at = ?1 WHERE id = ?2;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, kv.second.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 2, kv.first);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "status", "success");
    cJSON_AddNumberToObject(o, "added", added);
    cJSON_AddNumberToObject(o, "removed", removed);
  }
  if (status != nullptr) *status = 200;
  return o;
}
