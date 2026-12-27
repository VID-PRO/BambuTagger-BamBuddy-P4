// Phase 2c print queue core (schema v11, table print_queue). Subset of upstream
// models/print_queue.py + api/routes/print_queue.py; see docs/QUEUE.md.
//
// Covered: list/filter, get, create (quantity, insert_at_top/insert_position,
// archive ownership + reprint gate, cross-model G-code gate), PATCH pending
// items (null semantics, ownership, manual_start review gate, clears_plate
// permission, G-code gate), delete, cancel, reorder.
// Deferred: dispatch/start/stop (MQTT/FTPS), scheduler, batches, variants,
// library files, history, todo, bulk update, duplicate, projects/cost centers.

#include "bam_queue.h"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "bam_threemf.h"

using namespace bamauth;

namespace {

std::string s_data_dir;

std::string trim_copy_local(const std::string &s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) b++;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
  return s.substr(b, e - b);
}

std::string lower_copy_local(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Mirrors upstream utils/printer_models.py normalize_model_name: internal
// codes / "Bambu Lab ..." names resolve to short names, unknown spellings get
// the "Bambu Lab " prefix stripped, everything else is trimmed and kept.
std::string normalize_model_name(const std::string &raw) {
  std::string s = trim_copy_local(raw);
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
  const std::string lower = lower_copy_local(s);
  if (lower.rfind("bambu lab ", 0) == 0) {
    s = trim_copy_local(s.substr(10));
  }
  return s;
}

std::string gcode_model_key(const std::string &raw) {
  const std::string resolved = normalize_model_name(raw);
  std::string key;
  for (char c : resolved) {
    if (c == ' ' || c == '-') continue;
    key += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  if (key == "X1CARBON") return "X1C";
  if (key == "A1M") return "A1MINI";
  return key;
}

bool gcode_compatible(const std::string &sliced_for, const std::string &target) {
  if (sliced_for.empty() || target.empty()) return true;
  const std::string a = gcode_model_key(sliced_for);
  const std::string b = gcode_model_key(target);
  if (a == b) return true;
  static const char *const kFamily[] = {"X1", "X1C", "X1E", "P1P", "P1S"};
  const auto in_family = [](const std::string &k) {
    for (const char *f : kFamily) {
      if (k == f) return true;
    }
    return false;
  };
  return in_family(a) && in_family(b);
}

std::string gcode_mismatch_message(const std::string &sliced_for, const std::string &target) {
  if (gcode_compatible(sliced_for, target)) return "";
  return "File was sliced for " + sliced_for + " and cannot be dispatched to " + target + " printers";
}

// "2026-12-27 10:00:00" -> "2026-12-27T10:00:00Z" (upstream UTCDatetime serializer).
std::string to_iso_z(std::string s) {
  if (s.empty()) return s;
  if (s.size() > 10 && s[10] == ' ') s[10] = 'T';
  if (s.back() != 'Z') s += "Z";
  return s;
}

// Accepts ISO "YYYY-MM-DD[T ]HH:MM:SS[.frac][Z|+-HH:MM]" and stores naive UTC.
bool parse_scheduled_time(const std::string &raw, std::string *out) {
  const std::string s = trim_copy_local(raw);
  if (s.size() < 19) return false;
  const auto digit = [&](size_t i) { return i < s.size() && s[i] >= '0' && s[i] <= '9'; };
  for (size_t i : {0u, 1u, 2u, 3u}) if (!digit(i)) return false;
  if (s[4] != '-' || !digit(5) || !digit(6) || s[7] != '-' || !digit(8) || !digit(9)) return false;
  if (s[10] != 'T' && s[10] != ' ') return false;
  if (!digit(11) || !digit(12) || s[13] != ':' || !digit(14) || !digit(15) || s[16] != ':' || !digit(17) ||
      !digit(18)) {
    return false;
  }
  const int Y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
  const int M = (s[5] - '0') * 10 + (s[6] - '0');
  const int D = (s[8] - '0') * 10 + (s[9] - '0');
  const int h = (s[11] - '0') * 10 + (s[12] - '0');
  const int mi = (s[14] - '0') * 10 + (s[15] - '0');
  const int sec = (s[17] - '0') * 10 + (s[18] - '0');
  if (Y < 1970 || Y > 2200 || M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || mi > 59 || sec > 60) return false;
  size_t pos = 19;
  if (pos + 1 < s.size() && s[pos] == '.') {
    size_t p = pos + 1;
    while (p < s.size() && s[p] >= '0' && s[p] <= '9') p++;
    if (p == pos + 1) return false;
    pos = p;
  }
  int offset_seconds = 0;
  if (pos < s.size()) {
    if (s[pos] == 'Z' || s[pos] == 'z') {
      pos++;
    } else if (s[pos] == '+' || s[pos] == '-') {
      const int sign = s[pos] == '+' ? 1 : -1;
      if (pos + 5 >= s.size() + 0 && pos + 5 > s.size() - 1) return false;
      if (!digit(pos + 1) || !digit(pos + 2) || s[pos + 3] != ':' || !digit(pos + 4) || !digit(pos + 5)) return false;
      const int oh = (s[pos + 1] - '0') * 10 + (s[pos + 2] - '0');
      const int om = (s[pos + 4] - '0') * 10 + (s[pos + 5] - '0');
      if (oh > 23 || om > 59) return false;
      offset_seconds = sign * (oh * 3600 + om * 60);
      pos += 6;
    } else {
      return false;
    }
  }
  while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) pos++;
  if (pos != s.size()) return false;
  const int64_t epoch = days_from_civil(Y, static_cast<unsigned>(M), static_cast<unsigned>(D)) * 86400LL +
                        h * 3600LL + mi * 60LL + sec - offset_seconds;
  *out = format_sqlite_datetime_utc(epoch);
  return true;
}

// ---- queue row -------------------------------------------------------------

struct QueueRow {
  int64_t id = 0, position = 0;
  bool has_printer = false, has_archive = false, has_created_by = false, has_plate = false;
  int64_t printer_id = 0, archive_id = 0, created_by_id = 0, plate_id = 0;
  bool has_scheduled = false, has_started = false, has_completed = false, has_preheat_chamber = false;
  int64_t preheat_chamber = 0;
  std::string scheduled_time, started_at, completed_at, created_at;
  bool manual_start = false, require_previous_success = false, auto_off_after = false, been_jumped = false,
       gcode_injection = false, vibration_cali = true, layer_inspect = false, timelapse = false, use_ams = true,
       confirm_outcome = false, clears_plate = false, gate_acknowledged = false, filament_short = false,
       skip_filament_check = false;
  bool has_target_model = false, has_target_location = false, has_required_types = false, has_waiting = false,
       has_ams = false, has_overrides = false, has_preheat_note = false, has_label = false, has_error = false;
  std::string target_model, target_location, required_filament_types, waiting_reason, ams_mapping, filament_overrides,
      bed_levelling = "auto", flow_cali = "auto", nozzle_offset_cali = "auto", preheat_override = "inherit",
      preheat_note, label, status = "pending", error_message;
  // library file (queue.library_file_id)
  bool has_library_file = false, has_lf_row = false, has_lf_thumb = false, has_lf_meta = false;
  int64_t library_file_id = 0;
  std::string lf_filename, lf_thumbnail, lf_metadata;
  // joined: archive
  bool has_a_row = false, a_deleted = false, has_a_print_name = false, has_a_thumbnail = false, has_a_time = false,
       has_a_grams = false, has_a_layer = false, has_a_nozzle = false, has_a_bed = false, has_a_model = false;
  std::string a_filename, a_print_name, a_thumbnail, a_filament_type, a_filament_color, a_bed_type,
      a_sliced_for_model;
  int64_t a_print_time = 0;
  double a_grams = 0.0, a_layer = 0.0, a_nozzle = 0.0;
  bool has_p_name = false;
  std::string p_name;
  bool has_u_name = false;
  std::string u_username;
};

const char *kQueueSelect =
    "SELECT q.id, q.printer_id, q.target_model, q.target_location, q.required_filament_types, q.waiting_reason, "
    "q.archive_id, q.library_file_id, q.cost_center_id, q.estimated_cost, q.batch_id, q.position, q.scheduled_time, "
    "q.manual_start, q.require_previous_success, q.auto_off_after, q.ams_mapping, q.filament_overrides, q.plate_id, "
    "q.print_time_seconds, q.been_jumped, q.gcode_injection, q.dispatch_attempts, q.cleanup_library_after_dispatch, "
    "q.bed_levelling, q.flow_cali, q.vibration_cali, q.layer_inspect, q.timelapse, q.use_ams, q.nozzle_offset_cali, "
    "q.confirm_outcome, q.clears_plate, q.preheat_override, q.preheat_chamber_target_override, q.preheat_note, "
    "q.label, q.status, q.dispatching_at, q.gate_acknowledged, q.filament_short, q.skip_filament_check, "
    "q.started_at, q.completed_at, q.error_message, q.created_at, q.created_by_id, "
    "a.id, a.filename, a.print_name, a.thumbnail_path, a.deleted_at, a.print_time_seconds, a.filament_used_grams, "
    "a.filament_type, a.filament_color, a.layer_height, a.nozzle_diameter, a.sliced_for_model, a.bed_type, "
    "p.name, u.username, lf.id, lf.filename, lf.thumbnail_path, lf.file_metadata "
    "FROM print_queue q "
    "LEFT JOIN print_archives a ON a.id = q.archive_id "
    "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
    "LEFT JOIN printers p ON p.id = q.printer_id "
    "LEFT JOIN users u ON u.id = q.created_by_id";

std::string col_text_local(sqlite3_stmt *st, int i) {
  const unsigned char *t = sqlite3_column_text(st, i);
  return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, i)))
                      : std::string();
}
bool col_has_local(sqlite3_stmt *st, int i) { return sqlite3_column_type(st, i) != SQLITE_NULL; }
std::string col_opt_text(sqlite3_stmt *st, int i, bool *has) {
  *has = col_has_local(st, i);
  return *has ? col_text_local(st, i) : std::string();
}

void load_queue_row(sqlite3_stmt *st, QueueRow &q) {
  q = QueueRow{};
  q.id = sqlite3_column_int64(st, 0);
  q.has_printer = col_has_local(st, 1);
  q.printer_id = sqlite3_column_int64(st, 1);
  q.target_model = col_opt_text(st, 2, &q.has_target_model);
  q.target_location = col_opt_text(st, 3, &q.has_target_location);
  q.required_filament_types = col_opt_text(st, 4, &q.has_required_types);
  q.waiting_reason = col_opt_text(st, 5, &q.has_waiting);
  q.has_archive = col_has_local(st, 6);
  q.archive_id = sqlite3_column_int64(st, 6);
  q.has_library_file = col_has_local(st, 7);
  q.library_file_id = sqlite3_column_int64(st, 7);
  q.position = sqlite3_column_int64(st, 11);
  q.scheduled_time = col_opt_text(st, 12, &q.has_scheduled);
  q.manual_start = sqlite3_column_int(st, 13) != 0;
  q.require_previous_success = sqlite3_column_int(st, 14) != 0;
  q.auto_off_after = sqlite3_column_int(st, 15) != 0;
  q.ams_mapping = col_opt_text(st, 16, &q.has_ams);
  q.filament_overrides = col_opt_text(st, 17, &q.has_overrides);
  q.has_plate = col_has_local(st, 18);
  q.plate_id = sqlite3_column_int64(st, 18);
  q.been_jumped = sqlite3_column_int(st, 20) != 0;
  q.gcode_injection = sqlite3_column_int(st, 21) != 0;
  {
    const std::string b = col_text_local(st, 24);
    q.bed_levelling = b.empty() ? "auto" : b;
  }
  {
    const std::string b = col_text_local(st, 25);
    q.flow_cali = b.empty() ? "auto" : b;
  }
  q.vibration_cali = sqlite3_column_int(st, 26) != 0;
  q.layer_inspect = sqlite3_column_int(st, 27) != 0;
  q.timelapse = sqlite3_column_int(st, 28) != 0;
  q.use_ams = sqlite3_column_int(st, 29) != 0;
  {
    const std::string b = col_text_local(st, 30);
    q.nozzle_offset_cali = b.empty() ? "auto" : b;
  }
  q.confirm_outcome = sqlite3_column_int(st, 31) != 0;
  q.clears_plate = sqlite3_column_int(st, 32) != 0;
  {
    const std::string b = col_text_local(st, 33);
    q.preheat_override = b.empty() ? "inherit" : b;
  }
  q.has_preheat_chamber = col_has_local(st, 34);
  q.preheat_chamber = sqlite3_column_int64(st, 34);
  q.preheat_note = col_opt_text(st, 35, &q.has_preheat_note);
  q.label = col_opt_text(st, 36, &q.has_label);
  {
    const std::string b = col_text_local(st, 37);
    q.status = b.empty() ? "pending" : b;
  }
  q.gate_acknowledged = sqlite3_column_int(st, 39) != 0;
  q.filament_short = sqlite3_column_int(st, 40) != 0;
  q.skip_filament_check = sqlite3_column_int(st, 41) != 0;
  q.started_at = col_opt_text(st, 42, &q.has_started);
  q.completed_at = col_opt_text(st, 43, &q.has_completed);
  q.error_message = col_opt_text(st, 44, &q.has_error);
  q.created_at = col_text_local(st, 45);
  q.has_created_by = col_has_local(st, 46);
  q.created_by_id = sqlite3_column_int64(st, 46);
  q.has_a_row = col_has_local(st, 47);
  if (q.has_a_row) {
    q.a_filename = col_text_local(st, 48);
    q.a_print_name = col_opt_text(st, 49, &q.has_a_print_name);
    q.a_thumbnail = col_opt_text(st, 50, &q.has_a_thumbnail);
    q.a_deleted = col_has_local(st, 51);
    q.has_a_time = col_has_local(st, 52);
    q.a_print_time = sqlite3_column_int64(st, 52);
    q.has_a_grams = col_has_local(st, 53);
    q.a_grams = sqlite3_column_double(st, 53);
    q.a_filament_type = col_text_local(st, 54);
    q.a_filament_color = col_text_local(st, 55);
    q.has_a_layer = col_has_local(st, 56);
    q.a_layer = sqlite3_column_double(st, 56);
    q.has_a_nozzle = col_has_local(st, 57);
    q.a_nozzle = sqlite3_column_double(st, 57);
    q.a_sliced_for_model = col_text_local(st, 58);
    q.a_bed_type = col_opt_text(st, 59, &q.has_a_bed);
  }
  q.p_name = col_opt_text(st, 60, &q.has_p_name);
  q.u_username = col_opt_text(st, 61, &q.has_u_name);
  q.has_lf_row = col_has_local(st, 62);
  if (q.has_lf_row) {
    q.lf_filename = col_text_local(st, 63);
    q.lf_thumbnail = col_opt_text(st, 64, &q.has_lf_thumb);
    q.lf_metadata = col_opt_text(st, 65, &q.has_lf_meta);
  }
}

// ---- JSON helpers ----------------------------------------------------------

const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }

bool is_int_json(const cJSON *it) {
  return it != nullptr && cJSON_IsNumber(it) && std::isfinite(it->valuedouble) &&
         std::floor(it->valuedouble) == it->valuedouble && std::fabs(it->valuedouble) <= 9.0e15;
}

// Presence/null/value readers: absent and explicit null both leave has=false.
bool read_int_field(const cJSON *b, const char *k, int64_t *out, bool *present) {
  const cJSON *it = field(b, k);
  if (present != nullptr) *present = it != nullptr && !cJSON_IsNull(it);
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!is_int_json(it)) return false;
  *out = static_cast<int64_t>(it->valuedouble);
  return true;
}

// For bool columns: absent/null -> false (Pydantic bool | None = None).
bool read_bool_field(const cJSON *b, const char *k, bool *out, bool *present, bool *is_null) {
  const cJSON *it = field(b, k);
  if (is_null != nullptr) *is_null = it != nullptr && cJSON_IsNull(it);
  if (it == nullptr || cJSON_IsNull(it)) {
    if (present != nullptr) *present = false;
    return true;
  }
  if (!cJSON_IsBool(it)) return false;
  if (present != nullptr) *present = true;
  *out = cJSON_IsTrue(it);
  return true;
}

bool read_str_field(const cJSON *b, const char *k, std::string *out, bool *present, bool *is_null, size_t max_len) {
  const cJSON *it = field(b, k);
  if (is_null != nullptr) *is_null = it != nullptr && cJSON_IsNull(it);
  if (it == nullptr || cJSON_IsNull(it)) {
    if (present != nullptr) *present = false;
    return true;
  }
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string v = it->valuestring;
  if (v.size() > max_len) return false;
  if (present != nullptr) *present = true;
  *out = v;
  return true;
}

// Tri-state off/on/auto with upstream _coerce_tristate legacy coercion.
bool read_tristate_field(const cJSON *b, const char *k, std::string *out, bool *present, bool *is_null) {
  const cJSON *it = field(b, k);
  if (is_null != nullptr) *is_null = it != nullptr && cJSON_IsNull(it);
  if (it == nullptr || cJSON_IsNull(it)) {
    if (present != nullptr) *present = false;
    return true;
  }
  if (present != nullptr) *present = true;
  if (cJSON_IsBool(it)) {
    *out = cJSON_IsTrue(it) ? "on" : "off";
    return true;
  }
  if (cJSON_IsNumber(it) && is_int_json(it)) {
    const int v = static_cast<int>(it->valuedouble);
    *out = v == 0 ? "off" : (v == 1 ? "on" : "auto");
    return true;
  }
  if (cJSON_IsString(it) && it->valuestring != nullptr) {
    const std::string low = lower_copy_local(trim_copy_local(it->valuestring));
    if (low == "true" || low == "1") {
      *out = "on";
      return true;
    }
    if (low == "false" || low == "0") {
      *out = "off";
      return true;
    }
    if (low == "off" || low == "on" || low == "auto") {
      *out = low;
      return true;
    }
  }
  return false;
}

bool read_label_field(const cJSON *b, const char *k, std::string *out, bool *present, bool *is_null) {
  const cJSON *it = field(b, k);
  if (is_null != nullptr) *is_null = it != nullptr && cJSON_IsNull(it);
  if (it == nullptr || cJSON_IsNull(it)) {
    if (present != nullptr) *present = false;
    return true;
  }
  if (!cJSON_IsString(it) || it->valuestring == nullptr) return false;
  const std::string v = trim_copy_local(it->valuestring);
  if (v.size() > 100) return false;
  if (present != nullptr) *present = true;
  *out = v;
  return true;
}

// ams_mapping: list[int]; empty list clears (stored NULL).
bool read_int_list_field(const cJSON *b, const char *k, std::string *out_json, bool *present, bool *is_null) {
  const cJSON *it = field(b, k);
  if (is_null != nullptr) *is_null = it != nullptr && cJSON_IsNull(it);
  out_json->clear();
  if (it == nullptr || cJSON_IsNull(it)) {
    if (present != nullptr) *present = false;
    return true;
  }
  if (!cJSON_IsArray(it)) return false;
  if (cJSON_GetArraySize(it) > 128) return false;
  const int n = cJSON_GetArraySize(it);
  *present = true;
  if (n == 0) return true;  // stored NULL
  cJSON *copy = cJSON_CreateArray();
  if (copy == nullptr) return false;
  const cJSON *el = nullptr;
  cJSON_ArrayForEach(el, it) {
    if (!is_int_json(el) || std::fabs(el->valuedouble) > 1000000.0) {
      cJSON_Delete(copy);
      return false;
    }
    cJSON_AddItemToArray(copy, cJSON_CreateNumber(el->valuedouble));
  }
  char *text = cJSON_PrintUnformatted(copy);
  cJSON_Delete(copy);
  if (text == nullptr) return false;
  *out_json = text;
  cJSON_free(text);
  return true;
}

// filament_overrides: list[dict]; empty/absent clears, shapes validated, the
// JSON text is stored compact. `types_out` collects override "type" values.
bool read_overrides_field(const cJSON *b, std::string *out_json, bool *present, std::vector<std::string> *types_out) {
  const cJSON *it = field(b, "filament_overrides");
  out_json->clear();
  if (present != nullptr) *present = false;
  if (it == nullptr || cJSON_IsNull(it)) return true;
  if (!cJSON_IsArray(it) || cJSON_GetArraySize(it) > 64) return false;
  const int n = cJSON_GetArraySize(it);
  if (n == 0) return true;
  const cJSON *el = nullptr;
  cJSON_ArrayForEach(el, it) {
    if (!cJSON_IsObject(el)) return false;
    const cJSON *slot = field(el, "slot_id");
    if (slot != nullptr && !cJSON_IsNull(slot) && (!is_int_json(slot) || slot->valuedouble < 1)) return false;
    const cJSON *type = field(el, "type");
    if (type != nullptr && !cJSON_IsNull(type)) {
      if (!cJSON_IsString(type) || type->valuestring == nullptr) return false;
      if (types_out != nullptr && type->valuestring[0] != '\0') types_out->push_back(type->valuestring);
    }
    const cJSON *color = field(el, "color");
    if (color != nullptr && !cJSON_IsNull(color) && !cJSON_IsString(color)) return false;
  }
  char *text = cJSON_PrintUnformatted(it);
  if (text == nullptr) return false;
  *out_json = text;
  cJSON_free(text);
  if (present != nullptr) *present = true;
  return true;
}

void add_nullable_str(cJSON *o, const char *k, bool has, const std::string &v) {
  if (has) cJSON_AddStringToObject(o, k, v.c_str()); else cJSON_AddNullToObject(o, k);
}
void add_nullable_num(cJSON *o, const char *k, bool has, double v) {
  if (has) cJSON_AddNumberToObject(o, k, v); else cJSON_AddNullToObject(o, k);
}
void add_ts(cJSON *o, const char *k, bool has, const std::string &v) {
  if (has && !v.empty()) cJSON_AddStringToObject(o, k, to_iso_z(v).c_str()); else cJSON_AddNullToObject(o, k);
}
void add_json_text(cJSON *o, const char *k, const std::string &raw, int expect_array, bool expect_object) {
  if (raw.empty()) {
    cJSON_AddNullToObject(o, k);
    return;
  }
  cJSON *parsed = cJSON_ParseWithLength(raw.data(), raw.size());
  if (parsed == nullptr || (expect_array && !cJSON_IsArray(parsed)) || (expect_object && !cJSON_IsObject(parsed))) {
    if (parsed != nullptr) cJSON_Delete(parsed);
    cJSON_AddNullToObject(o, k);
    return;
  }
  cJSON_AddItemToObject(o, k, parsed);
}
void add_nonempty_str(cJSON *o, const char *k, const std::string &v) {
  if (!v.empty()) cJSON_AddStringToObject(o, k, v.c_str()); else cJSON_AddNullToObject(o, k);
}

cJSON *queue_to_json(const QueueRow &q) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(q.id));
  add_nullable_num(o, "printer_id", q.has_printer, static_cast<double>(q.printer_id));
  add_nullable_str(o, "target_model", q.has_target_model, q.target_model);
  add_nullable_str(o, "target_location", q.has_target_location, q.target_location);
  add_json_text(o, "required_filament_types", q.has_required_types ? q.required_filament_types : "", true, false);
  add_json_text(o, "filament_overrides", q.has_overrides ? q.filament_overrides : "", true, false);
  add_nullable_str(o, "waiting_reason", q.has_waiting, q.waiting_reason);
  cJSON_AddItemToObject(o, "gate_failed_models", cJSON_CreateArray());
  add_nullable_num(o, "archive_id", q.has_archive, static_cast<double>(q.archive_id));
  add_nullable_num(o, "library_file_id", q.has_library_file, static_cast<double>(q.library_file_id));
  cJSON_AddNullToObject(o, "cost_center_id");
  cJSON_AddNullToObject(o, "cost_center_name");
  cJSON_AddNullToObject(o, "estimated_cost");
  cJSON_AddNumberToObject(o, "position", static_cast<double>(q.position));
  add_ts(o, "scheduled_time", q.has_scheduled, q.scheduled_time);
  cJSON_AddBoolToObject(o, "require_previous_success", q.require_previous_success);
  cJSON_AddBoolToObject(o, "auto_off_after", q.auto_off_after);
  cJSON_AddBoolToObject(o, "manual_start", q.manual_start);
  cJSON_AddBoolToObject(o, "filament_short", q.filament_short);
  cJSON_AddBoolToObject(o, "skip_filament_check", q.skip_filament_check);
  add_json_text(o, "ams_mapping", q.has_ams ? q.ams_mapping : "", true, false);
  add_nullable_num(o, "plate_id", q.has_plate, static_cast<double>(q.plate_id));
  cJSON_AddStringToObject(o, "bed_levelling", q.bed_levelling.c_str());
  cJSON_AddStringToObject(o, "flow_cali", q.flow_cali.c_str());
  cJSON_AddBoolToObject(o, "vibration_cali", q.vibration_cali);
  cJSON_AddBoolToObject(o, "layer_inspect", q.layer_inspect);
  cJSON_AddBoolToObject(o, "timelapse", q.timelapse);
  cJSON_AddBoolToObject(o, "use_ams", q.use_ams);
  cJSON_AddStringToObject(o, "nozzle_offset_cali", q.nozzle_offset_cali.c_str());
  cJSON_AddBoolToObject(o, "confirm_outcome", q.confirm_outcome);
  cJSON_AddBoolToObject(o, "clears_plate", q.clears_plate);
  cJSON_AddStringToObject(o, "preheat_override", q.preheat_override.c_str());
  add_nullable_num(o, "preheat_chamber_target_override", q.has_preheat_chamber,
                   static_cast<double>(q.preheat_chamber));
  add_json_text(o, "preheat_note", q.has_preheat_note ? q.preheat_note : "", false, true);
  add_nullable_str(o, "label", q.has_label, q.label);
  cJSON_AddStringToObject(o, "status", q.status.c_str());
  add_ts(o, "started_at", q.has_started, q.started_at);
  add_ts(o, "completed_at", q.has_completed, q.completed_at);
  add_nullable_str(o, "error_message", q.has_error, q.error_message);
  add_ts(o, "created_at", true, q.created_at);

  const bool live_archive = q.has_archive && q.has_a_row && !q.a_deleted;
  cJSON_AddBoolToObject(o, "archive_deleted", q.has_archive && q.has_a_row && q.a_deleted);
  if (live_archive) {
    const std::string aname = q.has_a_print_name && !q.a_print_name.empty() ? q.a_print_name : q.a_filename;
    cJSON_AddStringToObject(o, "archive_name", aname.c_str());
    add_nullable_str(o, "archive_thumbnail", q.has_a_thumbnail, q.a_thumbnail);
  } else {
    cJSON_AddNullToObject(o, "archive_name");
    cJSON_AddNullToObject(o, "archive_thumbnail");
  }
  cJSON *lf_meta = nullptr;
  if (q.has_library_file && q.has_lf_row && q.has_lf_meta && !q.lf_metadata.empty()) {
    cJSON *parsed = cJSON_ParseWithLength(q.lf_metadata.data(), q.lf_metadata.size());
    if (parsed != nullptr && cJSON_IsObject(parsed)) lf_meta = parsed;
    else if (parsed != nullptr) cJSON_Delete(parsed);
  }
  if (q.has_library_file && q.has_lf_row) {
    const cJSON *lpn = lf_meta != nullptr ? cJSON_GetObjectItemCaseSensitive(lf_meta, "print_name") : nullptr;
    if (cJSON_IsString(lpn) && lpn->valuestring != nullptr && lpn->valuestring[0] != '\0') {
      cJSON_AddStringToObject(o, "library_file_name", lpn->valuestring);
    } else {
      cJSON_AddStringToObject(o, "library_file_name", q.lf_filename.c_str());
    }
    add_nullable_str(o, "library_file_thumbnail", q.has_lf_thumb, q.lf_thumbnail);
  } else {
    cJSON_AddNullToObject(o, "library_file_name");
    cJSON_AddNullToObject(o, "library_file_thumbnail");
  }
  add_nullable_str(o, "printer_name", q.has_p_name, q.p_name);
  if (live_archive) {
    add_nullable_num(o, "print_time_seconds", q.has_a_time, static_cast<double>(q.a_print_time));
    add_nullable_num(o, "filament_used_grams", q.has_a_grams, q.a_grams);
    add_nonempty_str(o, "filament_type", q.a_filament_type);
    add_nonempty_str(o, "filament_color", q.a_filament_color);
    add_nullable_num(o, "layer_height", q.has_a_layer, q.a_layer);
    add_nullable_num(o, "nozzle_diameter", q.has_a_nozzle, q.a_nozzle);
    add_nonempty_str(o, "sliced_for_model", q.a_sliced_for_model);
    add_nullable_str(o, "bed_type", q.has_a_bed, q.a_bed_type);
  } else if (lf_meta != nullptr) {
    const cJSON *pt = cJSON_GetObjectItemCaseSensitive(lf_meta, "print_time_seconds");
    const cJSON *fg = cJSON_GetObjectItemCaseSensitive(lf_meta, "filament_used_grams");
    const cJSON *ft = cJSON_GetObjectItemCaseSensitive(lf_meta, "filament_type");
    const cJSON *fc = cJSON_GetObjectItemCaseSensitive(lf_meta, "filament_color");
    const cJSON *lh = cJSON_GetObjectItemCaseSensitive(lf_meta, "layer_height");
    const cJSON *nd = cJSON_GetObjectItemCaseSensitive(lf_meta, "nozzle_diameter");
    const cJSON *sf = cJSON_GetObjectItemCaseSensitive(lf_meta, "sliced_for_model");
    const cJSON *bt = cJSON_GetObjectItemCaseSensitive(lf_meta, "bed_type");
    if (cJSON_IsNumber(pt)) cJSON_AddNumberToObject(o, "print_time_seconds", pt->valuedouble);
    else cJSON_AddNullToObject(o, "print_time_seconds");
    if (cJSON_IsNumber(fg)) cJSON_AddNumberToObject(o, "filament_used_grams", fg->valuedouble);
    else cJSON_AddNullToObject(o, "filament_used_grams");
    if (cJSON_IsString(ft) && ft->valuestring != nullptr && ft->valuestring[0] != '\0')
      cJSON_AddStringToObject(o, "filament_type", ft->valuestring);
    else cJSON_AddNullToObject(o, "filament_type");
    if (cJSON_IsString(fc) && fc->valuestring != nullptr && fc->valuestring[0] != '\0')
      cJSON_AddStringToObject(o, "filament_color", fc->valuestring);
    else cJSON_AddNullToObject(o, "filament_color");
    if (cJSON_IsNumber(lh)) cJSON_AddNumberToObject(o, "layer_height", lh->valuedouble);
    else cJSON_AddNullToObject(o, "layer_height");
    if (cJSON_IsNumber(nd)) cJSON_AddNumberToObject(o, "nozzle_diameter", nd->valuedouble);
    else cJSON_AddNullToObject(o, "nozzle_diameter");
    if (cJSON_IsString(sf) && sf->valuestring != nullptr && sf->valuestring[0] != '\0')
      cJSON_AddStringToObject(o, "sliced_for_model", sf->valuestring);
    else cJSON_AddNullToObject(o, "sliced_for_model");
    if (cJSON_IsString(bt) && bt->valuestring != nullptr && bt->valuestring[0] != '\0')
      cJSON_AddStringToObject(o, "bed_type", bt->valuestring);
    else cJSON_AddNullToObject(o, "bed_type");
  } else {
    cJSON_AddNullToObject(o, "print_time_seconds");
    cJSON_AddNullToObject(o, "filament_used_grams");
    cJSON_AddNullToObject(o, "filament_type");
    cJSON_AddNullToObject(o, "filament_color");
    cJSON_AddNullToObject(o, "layer_height");
    cJSON_AddNullToObject(o, "nozzle_diameter");
    cJSON_AddNullToObject(o, "sliced_for_model");
    cJSON_AddNullToObject(o, "bed_type");
  }
  if (lf_meta != nullptr) cJSON_Delete(lf_meta);
  cJSON_AddBoolToObject(o, "archive_has_slicer_ams_mapping", false);
  cJSON_AddNullToObject(o, "slicer_ams_mapping");
  add_nullable_num(o, "created_by_id", q.has_created_by, static_cast<double>(q.created_by_id));
  add_nullable_str(o, "created_by_username", q.has_u_name, q.u_username);
  cJSON_AddNullToObject(o, "batch_id");
  cJSON_AddNullToObject(o, "batch_name");
  cJSON_AddItemToObject(o, "variants", cJSON_CreateArray());
  cJSON_AddBoolToObject(o, "been_jumped", q.been_jumped);
  cJSON_AddBoolToObject(o, "gcode_injection", q.gcode_injection);
  cJSON_AddBoolToObject(o, "cleanup_library_after_dispatch", false);
  cJSON_AddNullToObject(o, "nozzle_mapping");
  cJSON_AddNullToObject(o, "nozzle_rack_choice");
  cJSON_AddNullToObject(o, "color_substitutions");
  return o;
}

cJSON *status_error(int code, const char *detail, int *status) {
  return error_body(code, detail, status, nullptr, false);
}

bool fetch_queue_locked(sqlite3 *db, int64_t id, QueueRow *out) {
  const std::string sql = std::string(kQueueSelect) + " WHERE q.id = ?1 LIMIT 1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_queue_row(st, *out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *fetch_queue_json_locked(sqlite3 *db, int64_t id, int *status) {
  QueueRow q;
  if (!fetch_queue_locked(db, id, &q)) return status_error(404, "Queue item not found", status);
  cJSON *o = queue_to_json(q);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

bool printer_lookup_locked(sqlite3 *db, int64_t printer_id, std::string *model_out, bool *exists_out) {
  sqlite3_stmt *st = nullptr;
  *exists_out = false;
  if (sqlite3_prepare_v2(db, "SELECT model FROM printers WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, printer_id);
  bool ok = true;
  if (sqlite3_step(st) == SQLITE_ROW) {
    *exists_out = true;
    if (model_out != nullptr) {
      const unsigned char *t = sqlite3_column_text(st, 0);
      *model_out = t != nullptr ? reinterpret_cast<const char *>(t) : "";
    }
  }
  sqlite3_finalize(st);
  return ok;
}

bool active_printer_model_locked(sqlite3 *db, const std::string &model, std::string *canonical_out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT model FROM printers WHERE lower(model) = lower(?1) AND is_active = 1 "
                         "ORDER BY id LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, model.c_str(), -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *t = sqlite3_column_text(st, 0);
    *canonical_out = t != nullptr ? reinterpret_cast<const char *>(t) : model;
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

struct ArchiveRef {
  bool exists = false;
  bool deleted = false;
  bool has_creator = false;
  int64_t created_by = 0;
  bool has_time = false;
  int64_t print_time = 0;
  std::string sliced_for_model, filament_type, filename;
};

bool archive_lookup_locked(sqlite3 *db, int64_t archive_id, ArchiveRef *out) {
  *out = ArchiveRef{};
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT created_by_id, deleted_at, sliced_for_model, filament_type, print_time_seconds, filename "
      "FROM print_archives WHERE id = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, archive_id);
  if (sqlite3_step(st) == SQLITE_ROW) {
    out->exists = true;
    out->has_creator = col_has_local(st, 0);
    out->created_by = sqlite3_column_int64(st, 0);
    out->deleted = col_has_local(st, 1);
    {
      const unsigned char *t = sqlite3_column_text(st, 2);
      out->sliced_for_model = t != nullptr ? reinterpret_cast<const char *>(t) : "";
    }
    {
      const unsigned char *t = sqlite3_column_text(st, 3);
      out->filament_type = t != nullptr ? reinterpret_cast<const char *>(t) : "";
    }
    out->has_time = col_has_local(st, 4);
    out->print_time = sqlite3_column_int64(st, 4);
    {
      const unsigned char *t = sqlite3_column_text(st, 5);
      out->filename = t != nullptr ? reinterpret_cast<const char *>(t) : "";
    }
  }
  sqlite3_finalize(st);
  return true;
}

struct LibRef {
  bool exists = false, deleted = false, has_creator = false, clears_plate = false, has_meta = false, has_thumb = false;
  bool has_variant_target = false, has_project = false;
  int64_t created_by = 0, project_id = 0;
  std::string filename, thumbnail_path, metadata, variant_target_model, file_path, file_type;
};

bool library_lookup_locked(sqlite3 *db, int64_t library_id, LibRef *out) {
  *out = LibRef{};
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT created_by_id, deleted_at, filename, thumbnail_path, file_metadata, clears_plate, "
      "variant_target_model, file_path, project_id, file_type FROM library_files WHERE id = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, library_id);
  if (sqlite3_step(st) == SQLITE_ROW) {
    out->exists = true;
    out->has_creator = col_has_local(st, 0);
    out->created_by = sqlite3_column_int64(st, 0);
    out->deleted = col_has_local(st, 1);
    out->filename = col_text_local(st, 2);
    out->thumbnail_path = col_opt_text(st, 3, &out->has_thumb);
    out->metadata = col_opt_text(st, 4, &out->has_meta);
    out->clears_plate = sqlite3_column_int(st, 5) != 0;
    out->variant_target_model = col_opt_text(st, 6, &out->has_variant_target);
    out->file_path = col_text_local(st, 7);
    out->has_project = col_has_local(st, 8);
    out->project_id = out->has_project ? sqlite3_column_int64(st, 8) : 0;
    out->file_type = col_text_local(st, 9);
  }
  sqlite3_finalize(st);
  return true;
}

bool metadata_get_str(const std::string &raw, const char *key, std::string *out) {
  out->clear();
  if (raw.empty()) return false;
  cJSON *m = cJSON_ParseWithLength(raw.data(), raw.size());
  if (m == nullptr) return false;
  bool ok = false;
  if (cJSON_IsObject(m)) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, key);
    if (cJSON_IsString(it) && it->valuestring != nullptr) {
      *out = it->valuestring;
      ok = true;
    }
  }
  cJSON_Delete(m);
  return ok;
}

bool metadata_get_int(const std::string &raw, const char *key, int64_t *out) {
  *out = 0;
  if (raw.empty()) return false;
  cJSON *m = cJSON_ParseWithLength(raw.data(), raw.size());
  if (m == nullptr) return false;
  bool ok = false;
  if (cJSON_IsObject(m)) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(m, key);
    if (is_int_json(it) && it->valuedouble > 0) {
      *out = static_cast<int64_t>(it->valuedouble);
      ok = true;
    }
  }
  cJSON_Delete(m);
  return ok;
}

// Archive (or library file metadata) sliced_for_model for the G-code gate.
bool queue_item_sliced_for_locked(sqlite3 *db, const QueueRow &q, std::string *out) {
  out->clear();
  if (q.has_archive) {
    ArchiveRef ar;
    if (archive_lookup_locked(db, q.archive_id, &ar) && ar.exists && !ar.deleted) {
      *out = ar.sliced_for_model;
      return true;
    }
    return false;
  }
  if (q.has_library_file) {
    LibRef lr;
    if (library_lookup_locked(db, q.library_file_id, &lr) && lr.exists && !lr.deleted && lr.has_meta) {
      metadata_get_str(lr.metadata, "sliced_for_model", out);
      return true;
    }
  }
  return false;
}

void bind_opt_text(sqlite3_stmt *st, int idx, bool has, const std::string &v) {
  if (has) sqlite3_bind_text(st, idx, v.c_str(), -1, SQLITE_TRANSIENT);
  else sqlite3_bind_null(st, idx);
}

int64_t actor_user_id(const bam_queue_actor_t *actor) {
  if (actor == nullptr || !actor->auth_enabled || !actor->has_user || actor->user_id <= 0) return 0;
  return actor->user_id;
}

bool actor_owns(const bam_queue_actor_t *actor, bool has_creator, int64_t creator_id) {
  const int64_t uid = actor_user_id(actor);
  return uid > 0 && has_creator && creator_id == uid;
}

// Jobs queued by a caller who may neither start unreviewed jobs nor manage
// every queue job wait for review (upstream review_required).
bool review_required_for(const bam_queue_actor_t *actor) {
  return actor != nullptr && actor->auth_enabled && !actor->can_start_unreviewed && !actor->can_queue_update_all;
}


// ---- library add-to-queue helpers -------------------------------------------

std::string queue_full_path(const std::string &rel) {
  if (rel.empty() || rel[0] == '/' || s_data_dir.empty()) return rel;
  return s_data_dir + "/" + rel;
}

bool queue_ends_with(const std::string &s, const std::string &suffix) {
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// is_sliced_file: `.gcode` suffix or ".gcode." anywhere in the name.
bool queue_is_sliced_filename(const std::string &lower) {
  return queue_ends_with(lower, ".gcode") || lower.find(".gcode.") != std::string::npos;
}

std::string queue_resolve_variant_model(const LibRef &lib) {
  std::string raw;
  if (lib.has_variant_target && !lib.variant_target_model.empty()) raw = lib.variant_target_model;
  else if (lib.has_meta) metadata_get_str(lib.metadata, "sliced_for_model", &raw);
  return normalize_model_name(raw);
}

bool queue_setting_bool(const char *key, bool fallback) {
  std::string raw;
  if (!setting_get_locked(key, raw)) return fallback;
  return lower_copy_local(raw) == "true";
}

std::string queue_tristate_setting(const char *key, const std::string &fallback) {
  std::string raw;
  if (!setting_get_locked(key, raw)) return fallback;
  const std::string low = trim_copy_local(lower_copy_local(raw));
  if (low == "on" || low == "off" || low == "auto") return low;
  if (low == "true" || low == "1") return "on";
  if (low == "false" || low == "0") return "off";
  return fallback;
}

bool queue_read_file(const std::string &path, std::vector<uint8_t> *out) {
  out->clear();
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  uint8_t buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out->insert(out->end(), buf, buf + n);
  const bool ok = std::ferror(f) == 0;
  std::fclose(f);
  return ok;
}

bool queue_is_regular_file(const std::string &path) {
  struct stat st = {};
  if (stat(path.c_str(), &st) != 0) return false;
  return (st.st_mode & S_IFMT) == S_IFREG;
}

std::string queue_required_types_json(const std::vector<std::string> &types) {
  if (types.empty()) return "";
  std::string json = "[";
  for (size_t i = 0; i < types.size(); i++) {
    if (i > 0) json += ",";
    json += "\"";
    for (char c : types[i]) {
      if (c == '"' || c == '\\') json += '\\';
      json += c;
    }
    json += "\"";
  }
  json += "]";
  return json;
}


bool persist_queue_row_locked(sqlite3 *db, int64_t item_id, const QueueRow &n) {
  const char *sql =
      "UPDATE print_queue SET printer_id = ?1, target_model = ?2, target_location = ?3, position = ?4, "
      "scheduled_time = ?5, manual_start = ?6, require_previous_success = ?7, auto_off_after = ?8, ams_mapping = ?9, "
      "filament_overrides = ?10, plate_id = ?11, skip_filament_check = ?12, bed_levelling = ?13, flow_cali = ?14, "
      "vibration_cali = ?15, layer_inspect = ?16, timelapse = ?17, use_ams = ?18, nozzle_offset_cali = ?19, "
      "confirm_outcome = ?20, clears_plate = ?21, preheat_override = ?22, preheat_chamber_target_override = ?23, "
      "label = ?24, gcode_injection = ?25 WHERE id = ?26;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  if (n.has_printer) sqlite3_bind_int64(st, 1, n.printer_id); else sqlite3_bind_null(st, 1);
  bind_opt_text(st, 2, n.has_target_model && !n.target_model.empty(), n.target_model);
  bind_opt_text(st, 3, n.has_target_location, n.target_location);
  sqlite3_bind_int64(st, 4, n.position);
  bind_opt_text(st, 5, n.has_scheduled, n.scheduled_time);
  sqlite3_bind_int(st, 6, n.manual_start ? 1 : 0);
  sqlite3_bind_int(st, 7, n.require_previous_success ? 1 : 0);
  sqlite3_bind_int(st, 8, n.auto_off_after ? 1 : 0);
  bind_opt_text(st, 9, n.has_ams && !n.ams_mapping.empty(), n.ams_mapping);
  bind_opt_text(st, 10, n.has_overrides && !n.filament_overrides.empty(), n.filament_overrides);
  if (n.has_plate) sqlite3_bind_int64(st, 11, n.plate_id); else sqlite3_bind_null(st, 11);
  sqlite3_bind_int(st, 12, n.skip_filament_check ? 1 : 0);
  sqlite3_bind_text(st, 13, n.bed_levelling.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 14, n.flow_cali.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 15, n.vibration_cali ? 1 : 0);
  sqlite3_bind_int(st, 16, n.layer_inspect ? 1 : 0);
  sqlite3_bind_int(st, 17, n.timelapse ? 1 : 0);
  sqlite3_bind_int(st, 18, n.use_ams ? 1 : 0);
  sqlite3_bind_text(st, 19, n.nozzle_offset_cali.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 20, n.confirm_outcome ? 1 : 0);
  sqlite3_bind_int(st, 21, n.clears_plate ? 1 : 0);
  sqlite3_bind_text(st, 22, n.preheat_override.c_str(), -1, SQLITE_TRANSIENT);
  if (n.has_preheat_chamber) sqlite3_bind_int64(st, 23, n.preheat_chamber); else sqlite3_bind_null(st, 23);
  bind_opt_text(st, 24, n.has_label && !n.label.empty(), n.label);
  sqlite3_bind_int(st, 25, n.gcode_injection ? 1 : 0);
  sqlite3_bind_int64(st, 26, item_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

struct HistoryWhere {
  std::string sql;
  std::vector<std::string> binds;
};

HistoryWhere build_history_where(bool has_printer, int64_t printer_id, const char *status_filter,
                                 const char *location, const char *label, int64_t owner_user_id) {
  HistoryWhere h;
  const std::string sf = status_filter != nullptr ? status_filter : "";
  std::vector<std::string> statuses;
  if (sf.empty()) {
    statuses = {"completed", "failed", "skipped", "cancelled"};
  } else if (sf == "completed" || sf == "failed" || sf == "skipped" || sf == "cancelled") {
    statuses.push_back(sf);
  }
  if (statuses.empty()) {
    h.sql = " WHERE 0=1";
    return h;
  }
  h.sql = " WHERE q.status IN (";
  for (size_t i = 0; i < statuses.size(); i++) {
    if (i > 0) h.sql += ",";
    h.sql += "?";
    h.binds.push_back(statuses[i]);
  }
  h.sql += ")";
  if (owner_user_id > 0) {
    h.sql += " AND q.created_by_id = " + std::to_string(owner_user_id);
  } else if (owner_user_id < 0) {
    h.sql += " AND 1=0";
  }
  if (has_printer) {
    if (printer_id == -1) {
      h.sql += " AND q.printer_id IS NULL";
    } else {
      h.sql += " AND q.printer_id = " + std::to_string(printer_id);
    }
  }
  const std::string loc = location != nullptr ? location : "";
  if (!loc.empty()) {
    h.sql += " AND (q.target_location = ? OR ((q.target_location IS NULL OR q.target_location = '') "
             "AND q.printer_id IN (SELECT id FROM printers WHERE location = ?)))";
    h.binds.push_back(loc);
    h.binds.push_back(loc);
  }
  const std::string raw_label = label != nullptr ? label : "";
  const std::string needle = trim_copy_local(raw_label);
  if (!needle.empty()) {
    std::string escaped;
    for (char c : needle) {
      if (c == '\\' || c == '%' || c == '_') escaped += '\\';
      escaped += c;
    }
    h.sql += " AND lower(coalesce(q.label, '')) LIKE ? ESCAPE '\\'";
    h.binds.push_back("%" + lower_copy_local(escaped) + "%");
  }
  return h;
}

void bind_text_binds(sqlite3_stmt *st, const std::vector<std::string> &binds, size_t start) {
  for (size_t i = 0; i < binds.size(); i++) {
    sqlite3_bind_text(st, static_cast<int>(start + i), binds[i].c_str(), -1, SQLITE_TRANSIENT);
  }
}

struct TodoPrinterRow {
  int64_t id = 0;
  std::string name, model, location;
  bool active = false;
  bool has_capacity = false;
  int64_t capacity = 0;
  bool has_remaining = false;
  int64_t remaining = 0;
};

struct TodoJob {
  int64_t id = 0;
  std::string name;
  std::set<int64_t> printer_ids;
  bool has_pinned = false;
  int64_t pinned_id = 0;
  bool has_model_label = false;
  std::string model_key;
  std::string model_label;
  bool manual_start = false;
  bool can_start = false;
  bool has_trashed = false;
  std::string trashed_file;
};

struct TodoJobRef {
  int64_t id = 0;
  std::string name;
  bool can_start = false;
};

struct TodoEntry {
  std::string kind;
  std::string subkey;
  std::vector<TodoJobRef> jobs;
  bool has_detail = false;
  std::string detail;
  bool has_capacity = false;
  int64_t plate_capacity = 0;
};

struct TodoGroup {
  bool has_printer = false;
  int64_t printer_id = 0;
  std::string model_key;
  std::string printer_name;
  bool has_target_model = false;
  std::string target_model;
  bool has_printer_model = false;
  std::string printer_model;
  size_t first_index = 0;
  std::vector<TodoEntry> entries;
};

std::string todo_model_key(const std::string &raw) {
  if (trim_copy_local(raw).empty()) return "";
  return lower_copy_local(normalize_model_name(raw));
}

bool todo_scheduled_later(const std::string &raw) {
  if (raw.empty()) return false;
  std::string norm;
  if (!parse_scheduled_time(raw, &norm)) return false;
  const std::string now = format_sqlite_datetime_utc(time(nullptr));
  return norm > now;
}

std::string todo_metadata_print_name(const std::string &raw) {
  if (raw.empty()) return "";
  cJSON *obj = cJSON_ParseWithLength(raw.data(), raw.size());
  if (obj == nullptr) return "";
  std::string out;
  if (cJSON_IsObject(obj)) {
    const cJSON *pn = cJSON_GetObjectItemCaseSensitive(obj, "print_name");
    if (cJSON_IsString(pn) && pn->valuestring != nullptr && pn->valuestring[0] != '\0') out = pn->valuestring;
  }
  cJSON_Delete(obj);
  return out;
}

TodoGroup &todo_group_for(std::vector<TodoGroup> &groups, bool has_printer, int64_t printer_id,
                          const std::string &model_key, bool has_model_label, const std::string &model_label,
                          size_t index, const std::map<int64_t, std::string> &printer_names,
                          const std::map<int64_t, std::string> &printer_models) {
  for (auto &g : groups) {
    if (g.has_printer == has_printer) {
      if (has_printer && g.printer_id == printer_id) {
        g.first_index = std::min(g.first_index, index);
        return g;
      }
      if (!has_printer && g.model_key == model_key) {
        g.first_index = std::min(g.first_index, index);
        return g;
      }
    }
  }
  TodoGroup g;
  g.has_printer = has_printer;
  g.printer_id = printer_id;
  g.model_key = model_key;
  if (has_printer) {
    const auto it = printer_names.find(printer_id);
    g.printer_name = it != printer_names.end() ? it->second : "";
    const auto mit = printer_models.find(printer_id);
    if (mit != printer_models.end() && !mit->second.empty()) {
      g.has_printer_model = true;
      g.printer_model = mit->second;
    }
  } else {
    g.printer_name = has_model_label ? model_label : "";
    if (has_model_label) {
      g.has_target_model = true;
      g.target_model = model_label;
      g.has_printer_model = true;
      g.printer_model = model_label;
    }
  }
  g.first_index = index;
  groups.push_back(std::move(g));
  return groups.back();
}

void todo_add_entry(TodoGroup &group, const std::string &kind, const std::string &subkey, const TodoJob &job,
                    bool has_detail, const std::string &detail, bool has_capacity, int64_t capacity) {
  TodoEntry *entry = nullptr;
  for (auto &e : group.entries) {
    if (e.kind == kind && e.subkey == subkey) {
      entry = &e;
      break;
    }
  }
  if (entry == nullptr) {
    TodoEntry e;
    e.kind = kind;
    e.subkey = subkey;
    e.has_detail = has_detail;
    e.detail = detail;
    e.has_capacity = has_capacity;
    e.plate_capacity = capacity;
    group.entries.push_back(std::move(e));
    entry = &group.entries.back();
  } else {
    if (has_detail) {
      entry->has_detail = true;
      entry->detail = detail;
    }
    if (has_capacity) {
      entry->has_capacity = true;
      entry->plate_capacity = capacity;
    }
  }
  for (const auto &j : entry->jobs) {
    if (j.id == job.id) return;
  }
  TodoJobRef ref;
  ref.id = job.id;
  ref.name = job.name;
  ref.can_start = kind == "start_staged" && job.can_start;
  entry->jobs.push_back(std::move(ref));
}

int todo_kind_rank(const std::string &kind) {
  static const char *const kOrder[] = {"plate_clear",         "plate_changer_empty", "no_sd_card",
                                       "sensor_interlock",    "power_on_failed",     "last_print_failed",
                                       "restore_file",        "load_filament",       "start_staged"};
  for (int i = 0; i < 9; i++) {
    if (kind == kOrder[i]) return i;
  }
  return 9;
}

}  // namespace

extern "C" {

esp_err_t bam_queue_init(const char *data_dir) {
  if (bam_storage_db() == nullptr || data_dir == nullptr) return ESP_ERR_INVALID_STATE;
  s_data_dir = data_dir;
  DbLock lock;
  const char *stmts[] = {
      "CREATE TABLE IF NOT EXISTS print_queue ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "printer_id INTEGER REFERENCES printers (id) ON DELETE CASCADE, "
      "target_model VARCHAR(50), target_location VARCHAR(100), "
      "required_filament_types TEXT, waiting_reason TEXT, "
      "archive_id INTEGER REFERENCES print_archives (id) ON DELETE CASCADE, "
      "library_file_id INTEGER, cost_center_id INTEGER, estimated_cost REAL, project_id INTEGER, batch_id INTEGER, "
      "position INTEGER NOT NULL DEFAULT 0, scheduled_time DATETIME, "
      "manual_start BOOLEAN NOT NULL DEFAULT 0, require_previous_success BOOLEAN NOT NULL DEFAULT 0, "
      "auto_off_after BOOLEAN NOT NULL DEFAULT 0, ams_mapping TEXT, slicer_ams_mapping TEXT, filament_overrides TEXT, "
      "plate_id INTEGER, print_time_seconds INTEGER, been_jumped BOOLEAN NOT NULL DEFAULT 0, "
      "gcode_injection BOOLEAN NOT NULL DEFAULT 0, dispatch_attempts INTEGER NOT NULL DEFAULT 0, "
      "cleanup_library_after_dispatch BOOLEAN NOT NULL DEFAULT 0, "
      "bed_levelling VARCHAR(8) NOT NULL DEFAULT 'auto', flow_cali VARCHAR(8) NOT NULL DEFAULT 'auto', "
      "vibration_cali BOOLEAN NOT NULL DEFAULT 1, layer_inspect BOOLEAN NOT NULL DEFAULT 0, "
      "timelapse BOOLEAN NOT NULL DEFAULT 0, use_ams BOOLEAN NOT NULL DEFAULT 1, "
      "nozzle_offset_cali VARCHAR(8) NOT NULL DEFAULT 'auto', "
      "confirm_outcome BOOLEAN NOT NULL DEFAULT 0, clears_plate BOOLEAN NOT NULL DEFAULT 0, "
      "preheat_override VARCHAR(10) NOT NULL DEFAULT 'inherit', preheat_chamber_target_override INTEGER, "
      "preheat_note TEXT, label VARCHAR(100), status VARCHAR(20) NOT NULL DEFAULT 'pending', "
      "dispatching_at DATETIME, gate_acknowledged BOOLEAN NOT NULL DEFAULT 0, "
      "filament_short BOOLEAN NOT NULL DEFAULT 0, skip_filament_check BOOLEAN NOT NULL DEFAULT 0, "
      "started_at DATETIME, completed_at DATETIME, error_message TEXT, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL);",
      "CREATE INDEX IF NOT EXISTS ix_print_queue_printer_id ON print_queue (printer_id);",
      "CREATE INDEX IF NOT EXISTS ix_print_queue_archive_id ON print_queue (archive_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '11') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 11 THEN '11' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  return ESP_OK;
}

cJSON *bam_queue_list_json(bool has_printer_filter, int64_t printer_id, bool has_target_model_filter,
                           const char *target_model_filter, const char *status_csv, int64_t owner_user_id,
                           int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    cJSON_Delete(arr);
    return status_error(503, kStorageNotReadyDetail, status);
  }
  const std::string tm = target_model_filter != nullptr ? target_model_filter : "";
  std::vector<std::string> statuses;
  bool has_status_filter = false;
  if (status_csv != nullptr) {
    has_status_filter = true;
    size_t pos = 0;
    const std::string csv(status_csv);
    while (pos <= csv.size()) {
      const size_t comma = csv.find(',', pos);
      const std::string part = trim_copy_local(csv.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
      if (!part.empty()) statuses.push_back(part);
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
    if (statuses.empty()) {
      if (status != nullptr) *status = 200;
      return arr;
    }
  }
  std::vector<std::string> binds;
  std::string sql = std::string(kQueueSelect) + " WHERE 1=1";
  if (has_printer_filter) {
    if (printer_id == -1) {
      sql += " AND q.printer_id IS NULL";
    } else {
      std::string effective_model = tm;
      if (effective_model.empty()) {
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT model FROM printers WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(st, 1, printer_id);
          if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *t = sqlite3_column_text(st, 0);
            if (t != nullptr) effective_model = reinterpret_cast<const char *>(t);
          }
          sqlite3_finalize(st);
        }
      }
      if (!effective_model.empty()) {
        sql += " AND (q.printer_id = " + std::to_string(printer_id) +
               " OR (q.printer_id IS NULL AND q.target_model IS NOT NULL AND lower(q.target_model) = lower(?)))";
        binds.push_back(effective_model);
      } else {
        sql += " AND q.printer_id = " + std::to_string(printer_id);
      }
    }
  } else if (has_target_model_filter && !tm.empty()) {
    sql += " AND q.target_model IS NOT NULL AND lower(q.target_model) = lower(?)";
    binds.push_back(tm);
  }
  if (has_status_filter) {
    sql += " AND q.status IN (";
    for (size_t i = 0; i < statuses.size(); i++) {
      if (i > 0) sql += ",";
      sql += "?";
      binds.push_back(statuses[i]);
    }
    sql += ")";
  }
  if (owner_user_id > 0) sql += " AND q.created_by_id = " + std::to_string(owner_user_id);
  sql += " ORDER BY q.position, q.id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    for (size_t i = 0; i < binds.size(); i++) {
      sqlite3_bind_text(st, static_cast<int>(i + 1), binds[i].c_str(), -1, SQLITE_TRANSIENT);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      QueueRow q;
      load_queue_row(st, q);
      cJSON_AddItemToArray(arr, queue_to_json(q));
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_queue_get_json(int64_t item_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  return fetch_queue_json_locked(db, item_id, status);
}

cJSON *bam_queue_create_json(const cJSON *body, const bam_queue_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  bool ok = true;
  bool present = false;
  bool preheat_present = false, project_present = false, batch_present = false;
  int64_t archive_id = 0, library_file_id = 0, printer_id = 0, plate_id = 0, quantity = 1, insert_position = 0;
  int64_t preheat_chamber = 0, project_id = 0, batch_id = 0;
  ok = ok && read_int_field(body, "archive_id", &archive_id, &present);
  ok = ok && read_int_field(body, "library_file_id", &library_file_id, &present);
  ok = ok && read_int_field(body, "printer_id", &printer_id, &present);
  ok = ok && read_int_field(body, "plate_id", &plate_id, &present);
  ok = ok && read_int_field(body, "quantity", &quantity, &present);
  bool ins_pos_present = false;
  ok = ok && read_int_field(body, "insert_position", &insert_position, &ins_pos_present);
  ok = ok && read_int_field(body, "preheat_chamber_target_override", &preheat_chamber, &preheat_present);
  ok = ok && read_int_field(body, "project_id", &project_id, &project_present);
  ok = ok && read_int_field(body, "batch_id", &batch_id, &batch_present);
  if (!ok) return status_error(422, "Invalid request", status);
  if (plate_id <= 0) plate_id = 0;  // plate_id 0/absent -> null
  if (archive_id <= 0) archive_id = 0;
  if (library_file_id <= 0) library_file_id = 0;
  if (archive_id == 0 && library_file_id == 0) {
    return status_error(400, "Either archive_id or library_file_id must be provided", status);
  }
  if (archive_id != 0) library_file_id = 0;  // archive takes precedence when both are sent
  const bool use_library = library_file_id != 0;
  if (project_present) return status_error(404, "Project not found", status);
  if (batch_present) return status_error(404, "Batch not found", status);

  const bool has_printer = field(body, "printer_id") != nullptr && !cJSON_IsNull(field(body, "printer_id"));
  std::string target_model_raw, target_location, bed_levelling = "auto", flow_cali = "auto", nozzle_offset_cali = "auto",
                                            preheat_override = "inherit", label, ams_mapping, overrides_json,
                                            scheduled_time;
  bool has_target_location = false, has_label = false, has_ams = false, has_overrides = false, has_clear_plate = false,
       clear_plate = false, manual_start = false, require_prev = false, auto_off = false, skip_fil_check = false,
       vibration_cali = true, layer_inspect = false, timelapse = false, use_ams = true, confirm_outcome = false,
       gcode_injection = false, insert_at_top = false;
  bool is_null = false, ts_present = false;
  ok = ok && read_str_field(body, "target_model", &target_model_raw, &present, &is_null, 50);
  ok = ok && read_str_field(body, "target_location", &target_location, &has_target_location, &is_null, 100);
  ok = ok && read_bool_field(body, "require_previous_success", &require_prev, nullptr, nullptr);
  ok = ok && read_bool_field(body, "auto_off_after", &auto_off, nullptr, nullptr);
  ok = ok && read_bool_field(body, "manual_start", &manual_start, nullptr, nullptr);
  ok = ok && read_bool_field(body, "skip_filament_check", &skip_fil_check, nullptr, nullptr);
  ok = ok && read_bool_field(body, "vibration_cali", &vibration_cali, nullptr, nullptr);
  ok = ok && read_bool_field(body, "layer_inspect", &layer_inspect, nullptr, nullptr);
  ok = ok && read_bool_field(body, "timelapse", &timelapse, nullptr, nullptr);
  ok = ok && read_bool_field(body, "use_ams", &use_ams, nullptr, nullptr);
  ok = ok && read_bool_field(body, "confirm_outcome", &confirm_outcome, nullptr, nullptr);
  ok = ok && read_bool_field(body, "clears_plate", &clear_plate, &has_clear_plate, &is_null);
  ok = ok && read_bool_field(body, "gcode_injection", &gcode_injection, nullptr, nullptr);
  ok = ok && read_bool_field(body, "insert_at_top", &insert_at_top, nullptr, nullptr);
  ok = ok && read_tristate_field(body, "bed_levelling", &bed_levelling, nullptr, nullptr);
  ok = ok && read_tristate_field(body, "flow_cali", &flow_cali, nullptr, nullptr);
  ok = ok && read_tristate_field(body, "nozzle_offset_cali", &nozzle_offset_cali, nullptr, nullptr);
  ok = ok && read_label_field(body, "label", &label, &has_label, &is_null);
  ok = ok && read_int_list_field(body, "ams_mapping", &ams_mapping, &has_ams, &is_null);
  if (!ok) return status_error(422, "Invalid request", status);
  std::vector<std::string> override_types;
  {
    bool ov_ok = read_overrides_field(body, &overrides_json, &has_overrides, &override_types);
    if (!ov_ok) return status_error(422, "Invalid request", status);
    if (has_printer == false && target_model_raw.empty()) {
      has_overrides = false;
      overrides_json.clear();
    }
  }
  {
    const cJSON *it = field(body, "preheat_override");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string v(it->valuestring);
      if (v != "inherit" && v != "on" && v != "off") return status_error(422, "Invalid request", status);
      preheat_override = v;
    }
  }
  {
    const cJSON *it = field(body, "scheduled_time");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr ||
          !parse_scheduled_time(it->valuestring, &scheduled_time)) {
        return status_error(422, "Invalid request", status);
      }
      ts_present = true;
    }
  }
  if (preheat_present && (preheat_chamber < 0 || preheat_chamber > 65)) {
    return status_error(422, "Invalid request", status);
  }
  const bool has_preheat_chamber = preheat_present;
  if (quantity < 1) quantity = 1;
  if (quantity > 100) return status_error(422, "Invalid request", status);

  const std::string target_model = normalize_model_name(target_model_raw);
  if (has_printer && !target_model.empty()) {
    return status_error(400, "Cannot specify both printer_id and target_model", status);
  }

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);

  std::string printer_model;
  bool printer_exists = false;
  if (has_printer) {
    if (!printer_lookup_locked(db, printer_id, &printer_model, &printer_exists) || !printer_exists) {
      return status_error(400, "Printer not found", status);
    }
  }
  std::string canonical_model;
  if (!target_model.empty()) {
    if (!active_printer_model_locked(db, target_model, &canonical_model)) {
      return status_error(400, ("No active printers for model: " + target_model).c_str(), status);
    }
  }

  ArchiveRef archive;
  LibRef lib;
  std::string sliced_for, filament_csv;
  bool has_cached_time = false;
  int64_t cached_time = 0;
  bool base_clears_plate = false;
  if (use_library) {
    if (!library_lookup_locked(db, library_file_id, &lib) || !lib.exists || lib.deleted) {
      return status_error(404, "Library file not found", status);
    }
    if (actor != nullptr && actor->auth_enabled) {
      const bool owns = actor_owns(actor, lib.has_creator, lib.created_by);
      if (!actor->can_library_read_all && !owns) return status_error(404, "Library file not found", status);
    }
    if (lib.has_meta) {
      metadata_get_str(lib.metadata, "sliced_for_model", &sliced_for);
      metadata_get_str(lib.metadata, "filament_type", &filament_csv);
      has_cached_time = metadata_get_int(lib.metadata, "print_time_seconds", &cached_time);
    }
    base_clears_plate = lib.clears_plate;
  } else {
    if (!archive_lookup_locked(db, archive_id, &archive) || !archive.exists || archive.deleted) {
      return status_error(404, "Archive not found", status);
    }
    if (actor != nullptr && actor->auth_enabled) {
      const bool owns = actor_owns(actor, archive.has_creator, archive.created_by);
      if (!actor->can_archive_read_all && !owns) return status_error(404, "Archive not found", status);
      if (!(actor->can_archive_reprint_all || (owns && actor->can_archive_reprint_own))) {
        return status_error(403, "Permission archives:reprint_own or archives:reprint_all required", status);
      }
    }
    sliced_for = archive.sliced_for_model;
    filament_csv = archive.filament_type;
    has_cached_time = archive.has_time;
    cached_time = archive.print_time;
  }
  {
    const std::string gate_model = !canonical_model.empty() ? canonical_model : printer_model;
    const std::string mismatch = gcode_mismatch_message(sliced_for, gate_model);
    if (!mismatch.empty()) return status_error(400, mismatch.c_str(), status);
  }
  // clears_plate: explicit value wins; otherwise a library file's own flag.
  const bool eff_clear_plate = (use_library && !has_clear_plate) ? base_clears_plate : clear_plate;
  if (eff_clear_plate && !base_clears_plate && actor != nullptr && actor->auth_enabled && !actor->can_clear_plate) {
    return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
  }

  // required_filament_types: archive/library filament types + override types,
  // sorted unique, for model-targeted jobs.
  std::string required_types;
  if (!canonical_model.empty()) {
    std::set<std::string> types;
    size_t pos = 0;
    while (pos <= filament_csv.size()) {
      const size_t comma = filament_csv.find(',', pos);
      const std::string t = trim_copy_local(filament_csv.substr(
          pos, comma == std::string::npos ? std::string::npos : comma - pos));
      if (!t.empty()) types.insert(t);
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
    for (const auto &t : override_types) types.insert(t);
    if (!types.empty()) {
      std::string json = "[";
      bool first = true;
      for (const auto &t : types) {
        if (!first) json += ",";
        first = false;
        json += "\"" + t + "\"";
      }
      json += "]";
      required_types = json;
    }
  }

  // Reviewer gate: without queue:start_unreviewed / queue:update_all jobs are
  // staged for manual start (upstream review_required).
  const bool review_required = review_required_for(actor);
  if (review_required) manual_start = true;

  int64_t max_pos = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(position), 0) FROM print_queue WHERE status = 'pending';", -1, &st,
                           nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) max_pos = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  int64_t start_position = max_pos + 1;
  if (insert_at_top || ins_pos_present) {
    int64_t insert_pos = ins_pos_present ? std::max<int64_t>(1, insert_position) : 1;
    insert_pos = std::min(insert_pos, max_pos + 1);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_queue SET position = position + ?1 WHERE status = 'pending' AND position >= ?2;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, quantity);
      sqlite3_bind_int64(st, 2, insert_pos);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    start_position = insert_pos;
  }

  const int64_t created_by = actor_user_id(actor);
  int64_t first_id = 0;
  for (int64_t i = 0; i < quantity; i++) {
    const char *sql =
        "INSERT INTO print_queue (printer_id, target_model, target_location, required_filament_types, archive_id, "
        "library_file_id, position, scheduled_time, manual_start, require_previous_success, auto_off_after, "
        "skip_filament_check, ams_mapping, filament_overrides, plate_id, print_time_seconds, gcode_injection, "
        "bed_levelling, flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, "
        "confirm_outcome, clears_plate, preheat_override, preheat_chamber_target_override, label, status, created_by_id) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25,?26,"
        "?27,?28,?29,'pending',?30);";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to create queue item", status);
    }
    if (has_printer) sqlite3_bind_int64(st, 1, printer_id); else sqlite3_bind_null(st, 1);
    bind_opt_text(st, 2, !canonical_model.empty(), canonical_model);
    bind_opt_text(st, 3, has_target_location, target_location);
    bind_opt_text(st, 4, !required_types.empty(), required_types);
    if (use_library) sqlite3_bind_null(st, 5); else sqlite3_bind_int64(st, 5, archive_id);
    if (use_library) sqlite3_bind_int64(st, 6, library_file_id); else sqlite3_bind_null(st, 6);
    sqlite3_bind_int64(st, 7, start_position + i);
    bind_opt_text(st, 8, ts_present, scheduled_time);
    sqlite3_bind_int(st, 9, manual_start ? 1 : 0);
    sqlite3_bind_int(st, 10, require_prev ? 1 : 0);
    sqlite3_bind_int(st, 11, auto_off ? 1 : 0);
    sqlite3_bind_int(st, 12, skip_fil_check ? 1 : 0);
    bind_opt_text(st, 13, has_ams && !ams_mapping.empty(), ams_mapping);
    bind_opt_text(st, 14, has_overrides && !overrides_json.empty(), overrides_json);
    if (plate_id > 0) sqlite3_bind_int64(st, 15, plate_id); else sqlite3_bind_null(st, 15);
    if (has_cached_time) sqlite3_bind_int64(st, 16, cached_time); else sqlite3_bind_null(st, 16);
    sqlite3_bind_int(st, 17, gcode_injection ? 1 : 0);
    sqlite3_bind_text(st, 18, bed_levelling.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 19, flow_cali.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 20, vibration_cali ? 1 : 0);
    sqlite3_bind_int(st, 21, layer_inspect ? 1 : 0);
    sqlite3_bind_int(st, 22, timelapse ? 1 : 0);
    sqlite3_bind_int(st, 23, use_ams ? 1 : 0);
    sqlite3_bind_text(st, 24, nozzle_offset_cali.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 25, confirm_outcome ? 1 : 0);
    sqlite3_bind_int(st, 26, eff_clear_plate ? 1 : 0);
    sqlite3_bind_text(st, 27, preheat_override.c_str(), -1, SQLITE_TRANSIENT);
    if (has_preheat_chamber) sqlite3_bind_int64(st, 28, preheat_chamber); else sqlite3_bind_null(st, 28);
    bind_opt_text(st, 29, has_label && !label.empty(), label);
    if (created_by > 0) sqlite3_bind_int64(st, 30, created_by); else sqlite3_bind_null(st, 30);
    const bool inserted = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!inserted) return status_error(500, "Failed to create queue item", status);
    if (i == 0) first_id = sqlite3_last_insert_rowid(db);
  }
  return fetch_queue_json_locked(db, first_id, status);
}

cJSON *bam_queue_update_json(int64_t item_id, const cJSON *body, const bam_queue_actor_t *actor, bool can_modify_all,
                             int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q)) return status_error(404, "Queue item not found", status);
  if (!can_modify_all) {
    if (!actor_owns(actor, q.has_created_by, q.created_by_id)) {
      return status_error(403, "You can only update your own queue items", status);
    }
  }
  if (q.status != "pending") return status_error(400, "Can only update pending items", status);

  QueueRow n = q;
  bool ok = true;
  bool is_null = false;
  int64_t printer_id = 0, position = 0, plate_id = 0, preheat_chamber = 0;
  bool printer_present = false, position_present = false, plate_present = false, preheat_present = false;
  std::string target_model_raw, target_location, scheduled_time, ams_mapping, overrides_json, label;
  bool target_model_present = false, target_location_present = false, label_present = false, ams_present = false,
       overrides_present = false, ts_present = false, bool_present = true, bool_null = false;
  bool bval = false;
  ok = ok && read_int_field(body, "printer_id", &printer_id, &printer_present);
  ok = ok && read_int_field(body, "position", &position, &position_present);
  ok = ok && read_int_field(body, "plate_id", &plate_id, &plate_present);
  ok = ok && read_int_field(body, "preheat_chamber_target_override", &preheat_chamber, &preheat_present);
  ok = ok && read_str_field(body, "target_model", &target_model_raw, &target_model_present, &is_null, 50);
  ok = ok && read_str_field(body, "target_location", &target_location, &target_location_present, &is_null, 100);
  ok = ok && read_label_field(body, "label", &label, &label_present, &is_null);
  ok = ok && read_int_list_field(body, "ams_mapping", &ams_mapping, &ams_present, &is_null);
  if (!ok) return status_error(422, "Invalid request", status);

  bool manual_start_present = false, manual_start_val = false;
#define READ_BOOL_UPDATE(KEY, FIELD)                                                                      \
  do {                                                                                                    \
    ok = ok && read_bool_field(body, KEY, &bval, &bool_present, &bool_null);                              \
    if (!ok) return status_error(422, "Invalid request", status);                                         \
    if (bool_present) n.FIELD = bval;                                                                     \
  } while (0)
  READ_BOOL_UPDATE("require_previous_success", require_previous_success);
  READ_BOOL_UPDATE("auto_off_after", auto_off_after);
  manual_start_present = field(body, "manual_start") != nullptr && !cJSON_IsNull(field(body, "manual_start"));
  if (manual_start_present) {
    if (!cJSON_IsBool(field(body, "manual_start"))) return status_error(422, "Invalid request", status);
    manual_start_val = cJSON_IsTrue(field(body, "manual_start"));
  }
  READ_BOOL_UPDATE("skip_filament_check", skip_filament_check);
  READ_BOOL_UPDATE("vibration_cali", vibration_cali);
  READ_BOOL_UPDATE("layer_inspect", layer_inspect);
  READ_BOOL_UPDATE("timelapse", timelapse);
  READ_BOOL_UPDATE("use_ams", use_ams);
  READ_BOOL_UPDATE("confirm_outcome", confirm_outcome);
  READ_BOOL_UPDATE("clears_plate", clears_plate);
  READ_BOOL_UPDATE("gcode_injection", gcode_injection);
#undef READ_BOOL_UPDATE
  {
    std::string tri;
    bool tp = false, tnull = false;
    if (!read_tristate_field(body, "bed_levelling", &tri, &tp, &tnull)) return status_error(422, "Invalid request", status);
    if (tp) n.bed_levelling = tri;
    if (!read_tristate_field(body, "flow_cali", &tri, &tp, &tnull)) return status_error(422, "Invalid request", status);
    if (tp) n.flow_cali = tri;
    if (!read_tristate_field(body, "nozzle_offset_cali", &tri, &tp, &tnull)) {
      return status_error(422, "Invalid request", status);
    }
    if (tp) n.nozzle_offset_cali = tri;
  }
  if (field(body, "preheat_override") != nullptr && !cJSON_IsNull(field(body, "preheat_override"))) {
    const cJSON *it = field(body, "preheat_override");
    if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
    const std::string v(it->valuestring);
    if (v != "inherit" && v != "on" && v != "off") return status_error(422, "Invalid request", status);
    n.preheat_override = v;
  }
  {
    const cJSON *it = field(body, "scheduled_time");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr ||
          !parse_scheduled_time(it->valuestring, &scheduled_time)) {
        return status_error(422, "Invalid request", status);
      }
      ts_present = true;
    } else if (it != nullptr && cJSON_IsNull(it)) {
      n.has_scheduled = false;
      n.scheduled_time.clear();
    }
  }
  if (preheat_present) {
    if (preheat_chamber < 0 || preheat_chamber > 65) return status_error(422, "Invalid request", status);
    n.has_preheat_chamber = true;
    n.preheat_chamber = preheat_chamber;
  } else if (field(body, "preheat_chamber_target_override") != nullptr &&
             cJSON_IsNull(field(body, "preheat_chamber_target_override"))) {
    n.has_preheat_chamber = false;
    n.preheat_chamber = 0;
  }
  {
    bool ov_ok = read_overrides_field(body, &overrides_json, &overrides_present, nullptr);
    if (!ov_ok) return status_error(422, "Invalid request", status);
  }

  // manual_start false: clearing the review gate needs queue:start_unreviewed
  // or update-all (upstream may_start_queue_item).
  if (q.manual_start && manual_start_present && !manual_start_val) {
    const bool may_start = can_modify_all || actor == nullptr || !actor->auth_enabled ||
                           (!review_required_for(actor) &&
                            (!q.has_created_by || q.created_by_id == actor_user_id(actor)));
    if (!may_start) return status_error(403, "This job waits for review: someone who can manage all queue jobs has to start it", status);
  }
  if (manual_start_present) n.manual_start = manual_start_val;
  // Mutual exclusion on the values the item would have after this edit.
  {
    bool eff_has_printer = q.has_printer;
    if (printer_present) eff_has_printer = printer_id != 0;
    else if (field(body, "printer_id") != nullptr && cJSON_IsNull(field(body, "printer_id"))) eff_has_printer = false;
    std::string eff_target;
    if (target_model_present) eff_target = normalize_model_name(target_model_raw);
    else if (field(body, "target_model") != nullptr && cJSON_IsNull(field(body, "target_model"))) eff_target.clear();
    else if (q.has_target_model) eff_target = q.target_model;
    if (eff_has_printer && !eff_target.empty()) {
      return status_error(400, "Cannot specify both printer_id and target_model", status);
    }
  }
  if (!q.clears_plate && n.clears_plate && actor != nullptr && actor->auth_enabled && !actor->can_clear_plate) {
    return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
  }

  // Validate changed printer / model.
  if (printer_present) {
    if (printer_id <= 0) return status_error(400, "Printer not found", status);
    std::string p_model;
    bool p_exists = false;
    if (!printer_lookup_locked(db, printer_id, &p_model, &p_exists) || !p_exists) {
      return status_error(400, "Printer not found", status);
    }
    std::string item_sliced_for;
    queue_item_sliced_for_locked(db, q, &item_sliced_for);
    {
      const std::string mismatch = gcode_mismatch_message(item_sliced_for, p_model);
      if (!mismatch.empty()) return status_error(400, mismatch.c_str(), status);
    }
    n.has_printer = true;
    n.printer_id = printer_id;
  } else if (field(body, "printer_id") != nullptr && cJSON_IsNull(field(body, "printer_id"))) {
    n.has_printer = false;
    n.printer_id = 0;
  }
  if (target_model_present) {
    const std::string norm = normalize_model_name(target_model_raw);
    if (norm.empty()) {
      n.has_target_model = false;
      n.target_model.clear();
    } else {
      std::string canonical;
      if (!active_printer_model_locked(db, norm, &canonical)) {
        return status_error(400, ("No active printers for model: " + norm).c_str(), status);
      }
        std::string item_sliced_for;
        queue_item_sliced_for_locked(db, q, &item_sliced_for);
        const std::string mismatch = gcode_mismatch_message(item_sliced_for, canonical);
        if (!mismatch.empty()) return status_error(400, mismatch.c_str(), status);
      n.has_target_model = true;
      n.target_model = canonical;
    }
  } else if (field(body, "target_model") != nullptr && cJSON_IsNull(field(body, "target_model"))) {
    n.has_target_model = false;
    n.target_model.clear();
  }
  if (target_location_present) {
    n.has_target_location = true;
    n.target_location = target_location;
  } else if (field(body, "target_location") != nullptr && cJSON_IsNull(field(body, "target_location"))) {
    n.has_target_location = false;
    n.target_location.clear();
  }
  // Moving to a model-based job drops printer-resolved values (upstream).
  if (n.has_target_model && !n.target_model.empty() && !n.has_printer) {
    n.has_ams = false;
    n.ams_mapping.clear();
    if (q.has_printer && field(body, "skip_filament_check") == nullptr) n.skip_filament_check = false;
  }
  if (ams_present) {
    n.has_ams = !ams_mapping.empty();
    n.ams_mapping = ams_mapping;
  } else if (field(body, "ams_mapping") != nullptr && cJSON_IsNull(field(body, "ams_mapping"))) {
    n.has_ams = false;
    n.ams_mapping.clear();
  }
  if (overrides_present) {
    n.has_overrides = !overrides_json.empty();
    n.filament_overrides = overrides_json;
  } else if (field(body, "filament_overrides") != nullptr && cJSON_IsNull(field(body, "filament_overrides"))) {
    n.has_overrides = false;
    n.filament_overrides.clear();
  }
  if (plate_present) {
    if (plate_id <= 0) {
      n.has_plate = false;
      n.plate_id = 0;
    } else {
      n.has_plate = true;
      n.plate_id = plate_id;
    }
  } else if (field(body, "plate_id") != nullptr && cJSON_IsNull(field(body, "plate_id"))) {
    n.has_plate = false;
    n.plate_id = 0;
  }
  if (position_present) n.position = position;
  if (label_present) {
    n.has_label = !label.empty();
    n.label = label;
  } else if (field(body, "label") != nullptr && cJSON_IsNull(field(body, "label"))) {
    n.has_label = false;
    n.label.clear();
  }
  if (ts_present) {
    n.has_scheduled = true;
    n.scheduled_time = scheduled_time;
  }

  const char *sql =
      "UPDATE print_queue SET printer_id = ?1, target_model = ?2, target_location = ?3, position = ?4, "
      "scheduled_time = ?5, manual_start = ?6, require_previous_success = ?7, auto_off_after = ?8, ams_mapping = ?9, "
      "filament_overrides = ?10, plate_id = ?11, skip_filament_check = ?12, bed_levelling = ?13, flow_cali = ?14, "
      "vibration_cali = ?15, layer_inspect = ?16, timelapse = ?17, use_ams = ?18, nozzle_offset_cali = ?19, "
      "confirm_outcome = ?20, clears_plate = ?21, preheat_override = ?22, preheat_chamber_target_override = ?23, "
      "label = ?24, gcode_injection = ?25 WHERE id = ?26;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update queue item", status);
  }
  if (n.has_printer) sqlite3_bind_int64(st, 1, n.printer_id); else sqlite3_bind_null(st, 1);
  bind_opt_text(st, 2, n.has_target_model && !n.target_model.empty(), n.target_model);
  bind_opt_text(st, 3, n.has_target_location, n.target_location);
  sqlite3_bind_int64(st, 4, n.position);
  bind_opt_text(st, 5, n.has_scheduled, n.scheduled_time);
  sqlite3_bind_int(st, 6, n.manual_start ? 1 : 0);
  sqlite3_bind_int(st, 7, n.require_previous_success ? 1 : 0);
  sqlite3_bind_int(st, 8, n.auto_off_after ? 1 : 0);
  bind_opt_text(st, 9, n.has_ams && !n.ams_mapping.empty(), n.ams_mapping);
  bind_opt_text(st, 10, n.has_overrides && !n.filament_overrides.empty(), n.filament_overrides);
  if (n.has_plate) sqlite3_bind_int64(st, 11, n.plate_id); else sqlite3_bind_null(st, 11);
  sqlite3_bind_int(st, 12, n.skip_filament_check ? 1 : 0);
  sqlite3_bind_text(st, 13, n.bed_levelling.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 14, n.flow_cali.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 15, n.vibration_cali ? 1 : 0);
  sqlite3_bind_int(st, 16, n.layer_inspect ? 1 : 0);
  sqlite3_bind_int(st, 17, n.timelapse ? 1 : 0);
  sqlite3_bind_int(st, 18, n.use_ams ? 1 : 0);
  sqlite3_bind_text(st, 19, n.nozzle_offset_cali.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 20, n.confirm_outcome ? 1 : 0);
  sqlite3_bind_int(st, 21, n.clears_plate ? 1 : 0);
  sqlite3_bind_text(st, 22, n.preheat_override.c_str(), -1, SQLITE_TRANSIENT);
  if (n.has_preheat_chamber) sqlite3_bind_int64(st, 23, n.preheat_chamber); else sqlite3_bind_null(st, 23);
  bind_opt_text(st, 24, n.has_label && !n.label.empty(), n.label);
  sqlite3_bind_int(st, 25, n.gcode_injection ? 1 : 0);
  sqlite3_bind_int64(st, 26, item_id);
  const bool updated = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!updated) return status_error(500, "Failed to update queue item", status);
  return fetch_queue_json_locked(db, item_id, status);
}


cJSON *bam_queue_bulk_update_json(const cJSON *body, const bam_queue_actor_t *actor, bool can_modify_all, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  // Schema validation first (Pydantic would reject malformed payloads before
  // the route's empty-ids / empty-fields checks).
  const cJSON *ids = field(body, "item_ids");
  if (ids == nullptr || !cJSON_IsArray(ids)) return status_error(422, "Invalid request", status);
  std::vector<int64_t> item_ids;
  {
    const cJSON *el = nullptr;
    cJSON_ArrayForEach(el, ids) {
      if (!is_int_json(el)) return status_error(422, "Invalid request", status);
      item_ids.push_back(static_cast<int64_t>(el->valuedouble));
    }
  }

  const cJSON *printer_it = field(body, "printer_id");
  bool printer_present = false, printer_null = false;
  int64_t new_printer_id = 0;
  if (printer_it != nullptr) {
    if (cJSON_IsNull(printer_it)) {
      printer_null = true;
    } else {
      if (!is_int_json(printer_it)) return status_error(422, "Invalid request", status);
      printer_present = true;
      new_printer_id = static_cast<int64_t>(printer_it->valuedouble);
    }
  }
  const cJSON *sched_it = field(body, "scheduled_time");
  bool sched_present = false, sched_null = false;
  std::string sched_val;
  if (sched_it != nullptr) {
    if (cJSON_IsNull(sched_it)) {
      sched_null = true;
    } else {
      if (!cJSON_IsString(sched_it) || sched_it->valuestring == nullptr ||
          !parse_scheduled_time(sched_it->valuestring, &sched_val)) {
        return status_error(422, "Invalid request", status);
      }
      sched_present = true;
    }
  }

#define BULK_BOOL(KEY, VAR)                                                                              \
  bool VAR##_present = false, VAR = false;                                                               \
  {                                                                                                      \
    const cJSON *it = field(body, KEY);                                                                  \
    if (it != nullptr && !cJSON_IsNull(it)) {                                                            \
      if (!cJSON_IsBool(it)) return status_error(422, "Invalid request", status);                        \
      VAR##_present = true;                                                                              \
      VAR = cJSON_IsTrue(it);                                                                            \
    }                                                                                                    \
  }
  BULK_BOOL("require_previous_success", require_prev)
  BULK_BOOL("auto_off_after", auto_off)
  BULK_BOOL("manual_start", manual_start)
  BULK_BOOL("vibration_cali", vibration_cali)
  BULK_BOOL("layer_inspect", layer_inspect)
  BULK_BOOL("timelapse", timelapse)
  BULK_BOOL("use_ams", use_ams)
  BULK_BOOL("confirm_outcome", confirm_outcome)
  BULK_BOOL("clears_plate", clears_plate)
  BULK_BOOL("gcode_injection", gcode_injection)
#undef BULK_BOOL

  bool bed_present = false, flow_present = false, nozzle_present = false;
  std::string bed_val, flow_val, nozzle_val;
  {
    bool isnull = false;
    if (!read_tristate_field(body, "bed_levelling", &bed_val, &bed_present, &isnull)) {
      return status_error(422, "Invalid request", status);
    }
    if (!read_tristate_field(body, "flow_cali", &flow_val, &flow_present, &isnull)) {
      return status_error(422, "Invalid request", status);
    }
    if (!read_tristate_field(body, "nozzle_offset_cali", &nozzle_val, &nozzle_present, &isnull)) {
      return status_error(422, "Invalid request", status);
    }
  }
  bool preheat_override_present = false;
  std::string preheat_override_val;
  {
    const cJSON *it = field(body, "preheat_override");
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsString(it) || it->valuestring == nullptr) return status_error(422, "Invalid request", status);
      const std::string v(it->valuestring);
      if (v != "inherit" && v != "on" && v != "off") return status_error(422, "Invalid request", status);
      preheat_override_present = true;
      preheat_override_val = v;
    }
  }
  const cJSON *pch_it = field(body, "preheat_chamber_target_override");
  bool pch_present = false, pch_null = false;
  int64_t pch_val = 0;
  if (pch_it != nullptr) {
    if (cJSON_IsNull(pch_it)) {
      pch_null = true;
    } else {
      if (!is_int_json(pch_it)) return status_error(422, "Invalid request", status);
      pch_present = true;
      pch_val = static_cast<int64_t>(pch_it->valuedouble);
      if (pch_val < 0 || pch_val > 65) return status_error(422, "Invalid request", status);
    }
  }
  const cJSON *label_it = field(body, "label");
  bool label_present = false, label_null = false;
  std::string label_val;
  if (label_it != nullptr) {
    if (cJSON_IsNull(label_it)) {
      label_null = true;
    } else {
      if (!cJSON_IsString(label_it) || label_it->valuestring == nullptr) {
        return status_error(422, "Invalid request", status);
      }
      const std::string v = trim_copy_local(label_it->valuestring);
      if (v.size() > 100) return status_error(422, "Invalid request", status);
      label_present = true;
      label_val = v;
    }
  }
  const cJSON *cc_it = field(body, "cost_center_id");
  bool cc_any = false;
  if (cc_it != nullptr) {
    cc_any = true;
    if (!cJSON_IsNull(cc_it) && !is_int_json(cc_it)) return status_error(422, "Invalid request", status);
  }
  const cJSON *ec_it = field(body, "estimated_cost");
  bool ec_any = false;
  if (ec_it != nullptr) {
    ec_any = true;
    if (!cJSON_IsNull(ec_it)) {
      bool ok = cJSON_IsNumber(ec_it) && std::isfinite(ec_it->valuedouble);
      if (!ok && cJSON_IsString(ec_it) && ec_it->valuestring != nullptr) {
        const std::string s = trim_copy_local(ec_it->valuestring);
        if (!s.empty()) {
          char *endp = nullptr;
          const double d = strtod(s.c_str(), &endp);
          ok = endp != s.c_str() && *endp == '\0' && std::isfinite(d);
        }
      }
      if (!ok) return status_error(422, "Invalid request", status);
    }
  }

  if (item_ids.empty()) return status_error(400, "No item IDs provided", status);
  const bool any_field =
      printer_present || printer_null || sched_present || sched_null || pch_present || pch_null ||
      label_present || label_null || cc_any || ec_any || require_prev_present || auto_off_present ||
      manual_start_present || vibration_cali_present || layer_inspect_present || timelapse_present ||
      use_ams_present || confirm_outcome_present || clears_plate_present || gcode_injection_present ||
      bed_present || flow_present || nozzle_present || preheat_override_present;
  if (!any_field) return status_error(400, "No fields to update", status);

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);

  std::string bulk_printer_model;
  bool bulk_printer_ok = false;
  if (printer_present) {
    bool exists = false;
    if (!printer_lookup_locked(db, new_printer_id, &bulk_printer_model, &exists) || !exists) {
      return status_error(400, "Printer not found", status);
    }
    bulk_printer_ok = true;
  }

  std::vector<QueueRow> items;
  std::set<int64_t> seen;
  for (int64_t id : item_ids) {
    if (!seen.insert(id).second) continue;
    QueueRow q;
    if (fetch_queue_locked(db, id, &q)) items.push_back(q);
  }

  // Switching clears_plate on for any eligible pending row needs the
  // permission before anything is changed (all-or-nothing pre-check).
  if (clears_plate_present && clears_plate) {
    bool needs_permission = false;
    for (const auto &q : items) {
      if (q.status != "pending") continue;
      if (!can_modify_all && !actor_owns(actor, q.has_created_by, q.created_by_id)) continue;
      if (!q.clears_plate) {
        needs_permission = true;
        break;
      }
    }
    if (needs_permission && actor != nullptr && actor->auth_enabled && !actor->can_clear_plate) {
      return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
    }
  }

  const bool printer_change = printer_present || printer_null;
  int updated = 0, skipped = 0, mismatched = 0;
  bool db_ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (db_ok) {
    for (const auto &q : items) {
      if (q.status != "pending") {
        skipped++;
        continue;
      }
      if (!can_modify_all && !actor_owns(actor, q.has_created_by, q.created_by_id)) {
        skipped++;
        continue;
      }
      if (q.manual_start && manual_start_present && !manual_start) {
        const bool may_start = can_modify_all || actor == nullptr || !actor->auth_enabled ||
                               (!review_required_for(actor) &&
                                (!q.has_created_by || q.created_by_id == actor_user_id(actor)));
        if (!may_start) {
          skipped++;
          continue;
        }
      }
      const int64_t old_pid = q.has_printer ? q.printer_id : 0;
      const int64_t new_pid = printer_present ? new_printer_id : (printer_null ? 0 : old_pid);
      const bool rebinds = printer_change && new_pid != old_pid;
      if (rebinds && printer_present && bulk_printer_ok) {
        std::string sliced_for;
        queue_item_sliced_for_locked(db, q, &sliced_for);
        if (!gcode_mismatch_message(sliced_for, bulk_printer_model).empty()) {
          mismatched++;
          continue;
        }
      }
      QueueRow n = q;
      if (rebinds) {
        n.has_target_model = false;
        n.target_model.clear();
        n.has_target_location = false;
        n.target_location.clear();
        n.has_ams = false;
        n.ams_mapping.clear();
        n.skip_filament_check = false;
      }
      if (printer_present) {
        n.has_printer = true;
        n.printer_id = new_printer_id;
      } else if (printer_null) {
        n.has_printer = false;
        n.printer_id = 0;
      }
      if (require_prev_present) n.require_previous_success = require_prev;
      if (auto_off_present) n.auto_off_after = auto_off;
      if (manual_start_present) n.manual_start = manual_start;
      if (vibration_cali_present) n.vibration_cali = vibration_cali;
      if (layer_inspect_present) n.layer_inspect = layer_inspect;
      if (timelapse_present) n.timelapse = timelapse;
      if (use_ams_present) n.use_ams = use_ams;
      if (confirm_outcome_present) n.confirm_outcome = confirm_outcome;
      if (clears_plate_present) n.clears_plate = clears_plate;
      if (gcode_injection_present) n.gcode_injection = gcode_injection;
      if (bed_present) n.bed_levelling = bed_val;
      if (flow_present) n.flow_cali = flow_val;
      if (nozzle_present) n.nozzle_offset_cali = nozzle_val;
      if (preheat_override_present) n.preheat_override = preheat_override_val;
      if (pch_present) {
        n.has_preheat_chamber = true;
        n.preheat_chamber = pch_val;
      } else if (pch_null) {
        n.has_preheat_chamber = false;
        n.preheat_chamber = 0;
      }
      if (sched_present) {
        n.has_scheduled = true;
        n.scheduled_time = sched_val;
      } else if (sched_null) {
        n.has_scheduled = false;
        n.scheduled_time.clear();
      }
      if (label_present) {
        n.has_label = !label_val.empty();
        n.label = label_val;
      } else if (label_null) {
        n.has_label = false;
        n.label.clear();
      }
      if (!persist_queue_row_locked(db, q.id, n)) {
        db_ok = false;
        break;
      }
      updated++;
    }
  }
  if (db_ok) db_ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (!db_ok) {
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return status_error(500, "Failed to update queue items", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "updated_count", updated);
  cJSON_AddNumberToObject(o, "skipped_count", skipped + mismatched);
  std::string msg = "Updated " + std::to_string(updated) + " items";
  if (skipped > 0) msg += ", skipped " + std::to_string(skipped) + " non-pending/not-owned";
  if (mismatched > 0 && bulk_printer_ok) {
    msg += ", skipped " + std::to_string(mismatched) + " sliced for a model " + bulk_printer_model + " can't run";
  }
  cJSON_AddStringToObject(o, "message", msg.c_str());
  if (status != nullptr) *status = 200;
  return o;
}


cJSON *bam_queue_duplicate_json(const cJSON *body, const bam_queue_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *ids = field(body, "item_ids");
  if (ids == nullptr || !cJSON_IsArray(ids)) return status_error(422, "Invalid request", status);
  const int n_ids = cJSON_GetArraySize(ids);
  if (n_ids < 1 || n_ids > 500) return status_error(422, "Invalid request", status);
  std::vector<int64_t> unique_ids;
  std::set<int64_t> seen;
  const cJSON *el = nullptr;
  cJSON_ArrayForEach(el, ids) {
    if (!is_int_json(el)) return status_error(422, "Invalid request", status);
    const int64_t v = static_cast<int64_t>(el->valuedouble);
    if (seen.insert(v).second) unique_ids.push_back(v);
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const bool auth = actor != nullptr && actor->auth_enabled;
  const bool can_read_all = !auth || actor->can_queue_read_all;
  const bool can_read_own = !auth || actor->can_queue_read_own || actor->can_queue_read_all;
  const int64_t uid = actor_user_id(actor);
  std::vector<int64_t> created;
  bool db_ok = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (db_ok) {
    sqlite3_stmt *pos_st = nullptr;
    int64_t position = 0;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(position), -1) + 1 FROM print_queue;", -1, &pos_st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(pos_st) == SQLITE_ROW) position = sqlite3_column_int64(pos_st, 0);
      sqlite3_finalize(pos_st);
    }
    for (int64_t id : unique_ids) {
      QueueRow q;
      if (!fetch_queue_locked(db, id, &q)) continue;
      if (!can_read_all && !(can_read_own && actor_owns(actor, q.has_created_by, q.created_by_id))) continue;
      if (q.status != "pending" && q.status != "printing" && q.status != "completed" && q.status != "failed" &&
          q.status != "cancelled" && q.status != "skipped") continue;
      bool cleanup = false;
      {
        sqlite3_stmt *cs = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT cleanup_library_after_dispatch FROM print_queue WHERE id = ?1;", -1, &cs, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(cs, 1, id);
          if (sqlite3_step(cs) == SQLITE_ROW) cleanup = sqlite3_column_int(cs, 0) != 0;
          sqlite3_finalize(cs);
        }
      }
      if (cleanup && !q.has_archive) continue;
      bool allowed = true;
      if (q.has_archive) {
        sqlite3_stmt *as = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT created_by_id, deleted_at FROM print_archives WHERE id = ?1;", -1, &as, nullptr) != SQLITE_OK) allowed = false;
        else {
          sqlite3_bind_int64(as, 1, q.archive_id);
          bool found = false, deleted = false, has_owner = false; int64_t owner = 0;
          if (sqlite3_step(as) == SQLITE_ROW) {
            found = true;
            deleted = sqlite3_column_type(as, 1) != SQLITE_NULL;
            has_owner = sqlite3_column_type(as, 0) != SQLITE_NULL;
            owner = sqlite3_column_int64(as, 0);
          }
          sqlite3_finalize(as);
          if (!found || deleted) allowed = false;
          else if (auth) {
            const bool owns = uid > 0 && has_owner && owner == uid;
            if (!actor->can_archive_read_all && !owns) allowed = false;
            if (allowed && !(actor->can_archive_reprint_all || (owns && actor->can_archive_reprint_own))) allowed = false;
          }
        }
      } else if (q.has_library_file) {
        sqlite3_stmt *ls = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT created_by_id, deleted_at FROM library_files WHERE id = ?1;", -1, &ls, nullptr) != SQLITE_OK) allowed = false;
        else {
          sqlite3_bind_int64(ls, 1, q.library_file_id);
          bool found = false, deleted = false, has_owner = false; int64_t owner = 0;
          if (sqlite3_step(ls) == SQLITE_ROW) {
            found = true;
            deleted = sqlite3_column_type(ls, 1) != SQLITE_NULL;
            has_owner = sqlite3_column_type(ls, 0) != SQLITE_NULL;
            owner = sqlite3_column_int64(ls, 0);
          }
          sqlite3_finalize(ls);
          if (!found || deleted) allowed = false;
          else if (auth && !actor->can_library_read_all && !(uid > 0 && has_owner && owner == uid)) allowed = false;
        }
      }
      if (!allowed) continue;
      bool manual_start = q.manual_start;
      if (q.filament_short || q.has_waiting) manual_start = false;
      if (review_required_for(actor)) manual_start = true;
      const char *sql =
          "INSERT INTO print_queue (printer_id, target_model, target_location, required_filament_types, waiting_reason, "
          "archive_id, library_file_id, cost_center_id, estimated_cost, project_id, batch_id, position, scheduled_time, "
          "manual_start, require_previous_success, auto_off_after, skip_filament_check, ams_mapping, slicer_ams_mapping, filament_overrides, "
          "plate_id, print_time_seconds, been_jumped, gcode_injection, dispatch_attempts, cleanup_library_after_dispatch, "
          "bed_levelling, flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, "
          "clears_plate, preheat_override, preheat_chamber_target_override, preheat_note, label, status, started_at, "
          "completed_at, error_message, created_by_id) "
          "SELECT CASE WHEN target_model IS NOT NULL THEN NULL ELSE printer_id END, target_model, target_location, "
          "required_filament_types, NULL, archive_id, library_file_id, cost_center_id, estimated_cost, project_id, NULL, ?, NULL, ?, "
          "require_previous_success, auto_off_after, CASE WHEN target_model IS NOT NULL THEN 0 ELSE skip_filament_check END, CASE WHEN target_model IS NOT NULL THEN NULL ELSE ams_mapping END, "
          "slicer_ams_mapping, filament_overrides, plate_id, print_time_seconds, 0, gcode_injection, 0, "
          "cleanup_library_after_dispatch, bed_levelling, flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, "
          "nozzle_offset_cali, confirm_outcome, clears_plate, preheat_override, preheat_chamber_target_override, preheat_note, "
          "label, 'pending', NULL, NULL, NULL, ? FROM print_queue WHERE id = ?;";
      sqlite3_stmt *st = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) { db_ok = false; break; }
      sqlite3_bind_int64(st, 1, position);
      sqlite3_bind_int(st, 2, manual_start ? 1 : 0);
      if (uid > 0) sqlite3_bind_int64(st, 3, uid); else sqlite3_bind_null(st, 3);
      sqlite3_bind_int64(st, 4, id);
      const bool inserted = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (!inserted) { db_ok = false; break; }
      created.push_back(sqlite3_last_insert_rowid(db));
      position++;
    }
  }
  if (db_ok) db_ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
  if (!db_ok) {
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return status_error(500, "Failed to duplicate queue items", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON *arr = cJSON_CreateArray();
  for (int64_t cid : created) cJSON_AddItemToArray(arr, cJSON_CreateNumber(static_cast<double>(cid)));
  cJSON_AddItemToObject(o, "created_ids", arr);
  cJSON_AddNumberToObject(o, "skipped_count", static_cast<double>(unique_ids.size() - created.size()));
  if (status != nullptr) *status = 200;
  return o;
}


cJSON *bam_queue_resume_printer_json(int64_t printer_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  bool exists = false;
  if (!printer_lookup_locked(db, printer_id, nullptr, &exists) || !exists) {
    return status_error(404, "Printer not found", status);
  }
  int acknowledged = 0, restored = 0;
  if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE print_queue SET gate_acknowledged = 1 WHERE printer_id = ?1 AND "
                           "status IN ('failed', 'aborted') AND gate_acknowledged = 0;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer_id);
      if (sqlite3_step(st) == SQLITE_DONE) acknowledged = sqlite3_changes(db);
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db,
                           "UPDATE print_queue SET status = 'pending', error_message = NULL, completed_at = NULL "
                           "WHERE printer_id = ?1 AND status = 'skipped' AND "
                           "error_message = 'Previous print failed or was aborted';",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, printer_id);
      if (sqlite3_step(st) == SQLITE_DONE) restored = sqlite3_changes(db);
      sqlite3_finalize(st);
    }
    if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
      sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
      return status_error(500, "Failed to resume queue", status);
    }
  } else {
    return status_error(500, "Failed to resume queue", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "acknowledged", acknowledged);
  cJSON_AddNumberToObject(o, "restored", restored);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_resume_model_json(const char *model, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const std::string raw = model != nullptr ? std::string(model) : std::string();
  std::string norm = normalize_model_name(raw);
  if (norm.empty()) norm = raw;
  std::vector<int64_t> ids;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id FROM printers WHERE lower(model) = lower(?1) AND is_active = 1 ORDER BY id;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, norm.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(st, 0));
    sqlite3_finalize(st);
  }
  int acknowledged = 0;
  if (!ids.empty()) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK) {
      for (int64_t pid : ids) {
        if (sqlite3_prepare_v2(db,
                               "UPDATE print_queue SET gate_acknowledged = 1 WHERE printer_id = ?1 AND "
                               "status IN ('failed', 'aborted') AND gate_acknowledged = 0;",
                               -1, &st, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(st, 1, pid);
          if (sqlite3_step(st) == SQLITE_DONE) acknowledged += sqlite3_changes(db);
          sqlite3_finalize(st);
        }
      }
      if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return status_error(500, "Failed to resume queue", status);
      }
    } else {
      return status_error(500, "Failed to resume queue", status);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "acknowledged", acknowledged);
  cJSON_AddNumberToObject(o, "printers", static_cast<double>(ids.size()));
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_delete_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    QueueRow q;
    if (!fetch_queue_locked(db, item_id, &q)) return status_error(404, "Queue item not found", status);
    if (!can_modify_all && !actor_owns(actor, q.has_created_by, q.created_by_id)) {
      return status_error(403, "You can only delete your own queue items", status);
    }
    if (q.status == "printing") return status_error(400, "Cannot delete item that is currently printing", status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM print_queue WHERE id = ?1;", -1, &st, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to delete queue item", status);
    }
    sqlite3_bind_int64(st, 1, item_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return status_error(500, "Failed to delete queue item", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    cJSON_AddStringToObject(o, "message", "Queue item deleted");
    cJSON_AddBoolToObject(o, "deleted", true);
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_cancel_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    QueueRow q;
    if (!fetch_queue_locked(db, item_id, &q)) return status_error(404, "Queue item not found", status);
    if (!can_modify_all && !actor_owns(actor, q.has_created_by, q.created_by_id)) {
      return status_error(403, "You can only cancel your own queue items", status);
    }
    if (q.status != "pending") {
      return status_error(400, ("Cannot cancel item with status '" + q.status + "'").c_str(), status);
    }
    const bool ok = exec_sql_locked(
        ("UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP WHERE id = " +
         std::to_string(item_id) + ";")
            .c_str());
    if (!ok) return status_error(500, "Failed to cancel queue item", status);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "message", "Queue item cancelled");
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}


cJSON *bam_queue_start_now_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q)) return status_error(404, "Queue item not found", status);
  if (!can_modify_all && !actor_owns(actor, q.has_created_by, q.created_by_id)) {
    return status_error(403, "You can only start your own queue items", status);
  }
  return status_error(409, "This job is not preheating", status);
}

cJSON *bam_queue_stop_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all,
                           int64_t *closed_archive_id, int *status) {
  if (closed_archive_id != nullptr) *closed_archive_id = 0;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q)) return status_error(404, "Queue item not found", status);
  if (!can_modify_all && !actor_owns(actor, q.has_created_by, q.created_by_id)) {
    return status_error(403, "You can only stop your own queue items", status);
  }
  if (q.status != "printing") {
    const std::string detail = "Can only stop items that are printing, current status: '" + q.status + "'";
    return status_error(400, detail.c_str(), status);
  }
  if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to stop queue item", status);
  }
  bool ok = true;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP, "
                           "error_message = 'Stopped by user (printer was offline)' WHERE id = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) ok = false;
    else {
      sqlite3_bind_int64(st, 1, item_id);
      ok = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
    }
  }
  int64_t closed = 0;
  if (ok && q.has_archive) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "UPDATE print_archives SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP, "
                           "failure_reason = 'userCancelled' WHERE id = ?1 AND status = 'printing';",
                           -1, &st, nullptr) != SQLITE_OK) ok = false;
    else {
      sqlite3_bind_int64(st, 1, q.archive_id);
      ok = sqlite3_step(st) == SQLITE_DONE;
      if (ok && sqlite3_changes(db) > 0) closed = q.archive_id;
      sqlite3_finalize(st);
    }
  }
  if (!ok || sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return status_error(500, "Failed to stop queue item", status);
  }
  if (closed_archive_id != nullptr) *closed_archive_id = closed;
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "message", "Queue item cancelled (printer was offline)");
  if (status != nullptr) *status = 200;
  return o;
}


cJSON *bam_queue_start_json(int64_t item_id, const bam_queue_actor_t *actor, bool can_modify_all,
                            bool skip_filament_check, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q)) return status_error(404, "Queue item not found", status);
  const int64_t uid = actor_user_id(actor);
  if (!can_modify_all && actor != nullptr && actor->auth_enabled && q.has_created_by &&
      (uid <= 0 || q.created_by_id != uid)) {
    return status_error(403, "You can only start your own queue items", status);
  }
  const bool may_start = can_modify_all || actor == nullptr || !actor->auth_enabled ||
                         (!review_required_for(actor) && (!q.has_created_by || q.created_by_id == uid));
  if (!may_start) {
    return status_error(403, "This job waits for review: someone who can manage all queue jobs has to start it",
                        status);
  }
  if (q.status != "pending") {
    const std::string detail = "Can only start pending items, current status: '" + q.status + "'";
    return status_error(400, detail.c_str(), status);
  }
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "UPDATE print_queue SET manual_start = 0, filament_short = 0, "
      "skip_filament_check = CASE WHEN ?1 THEN 1 ELSE skip_filament_check END, "
      "created_by_id = COALESCE(created_by_id, ?2) WHERE id = ?3;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to start queue item", status);
  }
  sqlite3_bind_int(st, 1, skip_filament_check ? 1 : 0);
  if (uid > 0) sqlite3_bind_int64(st, 2, uid); else sqlite3_bind_null(st, 2);
  sqlite3_bind_int64(st, 3, item_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to start queue item", status);
  return fetch_queue_json_locked(db, item_id, status);
}

cJSON *bam_queue_reorder_json(const cJSON *body, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *items = field(body, "items");
  if (items == nullptr || !cJSON_IsArray(items)) return status_error(422, "Invalid request", status);
  const int count = cJSON_GetArraySize(items);
  if (count > 1000) return status_error(422, "Invalid request", status);
  std::vector<std::pair<int64_t, int64_t>> pairs;
  std::set<int64_t> positions;
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, items) {
    if (!cJSON_IsObject(it)) return status_error(422, "Invalid request", status);
    const cJSON *id_j = field(it, "id");
    const cJSON *pos_j = field(it, "position");
    if (!is_int_json(id_j) || !is_int_json(pos_j)) return status_error(422, "Invalid request", status);
    const int64_t id = static_cast<int64_t>(id_j->valuedouble);
    const int64_t pos = static_cast<int64_t>(pos_j->valuedouble);
    if (!positions.insert(pos).second) return status_error(422, "Invalid request", status);
    pairs.emplace_back(id, pos);
  }
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_queue SET position = ?1 WHERE id = ?2 AND status = 'pending';", -1, &st,
                           nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to reorder queue", status);
    }
    for (const auto &p : pairs) {
      sqlite3_reset(st);
      sqlite3_bind_int64(st, 1, p.second);
      sqlite3_bind_int64(st, 2, p.first);
      sqlite3_step(st);
    }
    sqlite3_finalize(st);
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) {
    const std::string msg = "Reordered " + std::to_string(count) + " items";
    cJSON_AddStringToObject(o, "message", msg.c_str());
  }
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}


cJSON *bam_queue_add_library_files_json(const cJSON *body, const bam_queue_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  const cJSON *file_ids_j = field(body, "file_ids");
  if (file_ids_j == nullptr || !cJSON_IsArray(file_ids_j) || cJSON_GetArraySize(file_ids_j) < 1) {
    return status_error(422, "Invalid request", status);
  }
  std::vector<int64_t> file_ids;
  {
    const cJSON *el = nullptr;
    cJSON_ArrayForEach(el, file_ids_j) {
      if (!is_int_json(el)) return status_error(422, "Invalid request", status);
      file_ids.push_back(static_cast<int64_t>(el->valuedouble));
    }
  }
  int64_t printer_id = 0;
  bool has_printer = false;
  if (!read_int_field(body, "printer_id", &printer_id, &has_printer)) {
    return status_error(422, "Invalid request", status);
  }
  std::string target_model_raw;
  bool tm_present = false, tm_null = false;
  if (!read_str_field(body, "target_model", &target_model_raw, &tm_present, &tm_null, 100000)) {
    return status_error(422, "Invalid request", status);
  }
  std::string target_model_norm = normalize_model_name(target_model_raw);
  if (has_printer && !target_model_norm.empty()) {
    return status_error(400, "Cannot specify both printer_id and target_model", status);
  }

  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);

  std::string printer_model;
  bool printer_exists = false;
  std::string canonical_model;
  if (has_printer) {
    if (!printer_lookup_locked(db, printer_id, &printer_model, &printer_exists) || !printer_exists) {
      return status_error(400, "Printer not found", status);
    }
  } else if (!target_model_norm.empty()) {
    if (!active_printer_model_locked(db, target_model_norm, &canonical_model)) {
      return status_error(400, ("No active printers for model: " + target_model_norm).c_str(), status);
    }
  }

  cJSON *added = cJSON_CreateArray();
  cJSON *errors = cJSON_CreateArray();
  if (added == nullptr || errors == nullptr) {
    if (added != nullptr) cJSON_Delete(added);
    if (errors != nullptr) cJSON_Delete(errors);
    return nullptr;
  }
  const bool review_required = review_required_for(actor);
  const bool confirm_outcome = queue_setting_bool("default_confirm_outcome", false);
  const std::string bed_levelling = queue_tristate_setting("default_bed_levelling", "auto");
  const std::string flow_cali = queue_tristate_setting("default_flow_cali", "auto");
  const std::string nozzle_offset_cali = queue_tristate_setting("default_nozzle_offset_cali", "auto");
  const bool vibration_cali = queue_setting_bool("default_vibration_cali", true);
  const bool layer_inspect = queue_setting_bool("default_layer_inspect", false);
  const bool timelapse = queue_setting_bool("default_timelapse", false);
  int64_t max_position = 0;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(position), 0) FROM print_queue;", -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) max_position = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  const int64_t created_by = actor_user_id(actor);
  auto add_error = [&](int64_t fid, const std::string &filename, const std::string &error) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "file_id", static_cast<double>(fid));
    cJSON_AddStringToObject(e, "filename", filename.c_str());
    cJSON_AddStringToObject(e, "error", error.c_str());
    cJSON_AddItemToArray(errors, e);
  };

  if (!exec_sql_locked("BEGIN IMMEDIATE;")) {
    cJSON_Delete(added);
    cJSON_Delete(errors);
    return status_error(500, "Failed to create queue item", status);
  }
  for (size_t i = 0; i < file_ids.size(); i++) {
    const int64_t fid = file_ids[i];
    LibRef lib;
    bool loaded = library_lookup_locked(db, fid, &lib);
    bool visible = loaded && lib.exists && !lib.deleted;
    if (visible && actor != nullptr && actor->auth_enabled && !actor->can_library_read_all) {
      const int64_t uid = actor_user_id(actor);
      visible = uid > 0 && lib.has_creator && lib.created_by == uid;
    }
    if (!visible) {
      add_error(fid, "(not found)", "File not found");
      continue;
    }
    const std::string lower_name = lower_copy_local(lib.filename);
    const bool is_3mf = queue_ends_with(lower_name, ".3mf");
    if (!is_3mf && !queue_is_sliced_filename(lower_name)) {
      add_error(fid, lib.filename, "Not a sliced file. Only .gcode or .gcode.3mf files can be printed.");
      continue;
    }
    const std::string disk_path = queue_full_path(lib.file_path);
    if (!queue_is_regular_file(disk_path)) {
      add_error(fid, lib.filename, "File not found on disk");
      continue;
    }
    std::vector<uint8_t> data;
    const bool read_ok = queue_read_file(disk_path, &data);
    bamthreemf::Metadata meta;
    const bool zip_ok = read_ok && !data.empty() && bamthreemf::parse(data.data(), data.size(), &meta);
    const bool has_gcode = zip_ok && meta.has_gcode;
    if (is_3mf) {
      if (zip_ok && !has_gcode) {
        add_error(fid, lib.filename,
                  lib.filename + " isn't sliced yet. Slice it first, then print the sliced file.");
        continue;
      }
      if (!has_gcode && !queue_is_sliced_filename(lower_name)) {
        add_error(fid, lib.filename, "Not a sliced file. Only .gcode or .gcode.3mf files can be printed.");
        continue;
      }
    }
    std::string sliced_for;
    if (lib.has_meta) metadata_get_str(lib.metadata, "sliced_for_model", &sliced_for);
    const std::string gate_model = has_printer ? printer_model : canonical_model;
    const std::string mismatch = gcode_mismatch_message(sliced_for, gate_model);
    if (!mismatch.empty()) {
      add_error(fid, lib.filename, mismatch);
      continue;
    }
    std::string item_target_model;
    if (!has_printer) {
      if (!canonical_model.empty()) {
        item_target_model = canonical_model;
      } else {
        const std::string inferred = queue_resolve_variant_model(lib);
        if (!inferred.empty()) {
          std::string resolved;
          if (active_printer_model_locked(db, inferred, &resolved)) item_target_model = resolved;
        }
      }
    }
    int printed_plate = 0;
    if (is_3mf && read_ok && !data.empty()) printed_plate = bamthreemf::default_multi_plate_id(data.data(), data.size());
    std::string required_types;
    if (!item_target_model.empty() && read_ok && !data.empty()) {
      const std::vector<std::string> types =
          bamthreemf::used_filament_types(data.data(), data.size(), printed_plate);
      required_types = queue_required_types_json(types);
    }
    const int64_t position = max_position + 1;
    const char *sql =
        "INSERT INTO print_queue (printer_id, target_model, required_filament_types, plate_id, library_file_id, "
        "project_id, position, status, confirm_outcome, clears_plate, created_by_id, manual_start, bed_levelling, "
        "flow_cali, nozzle_offset_cali, vibration_cali, layer_inspect, timelapse) "
        "VALUES (?1,?2,?3,?4,?5,?6,?7,'pending',?8,?9,?10,?11,?12,?13,?14,?15,?16,?17);";
    sqlite3_stmt *st = nullptr;
    bool inserted = false;
    int64_t new_id = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      if (has_printer) sqlite3_bind_int64(st, 1, printer_id); else sqlite3_bind_null(st, 1);
      bind_opt_text(st, 2, !item_target_model.empty(), item_target_model);
      bind_opt_text(st, 3, !required_types.empty(), required_types);
      if (printed_plate > 0) sqlite3_bind_int64(st, 4, printed_plate); else sqlite3_bind_null(st, 4);
      sqlite3_bind_int64(st, 5, fid);
      if (lib.has_project && lib.project_id > 0) sqlite3_bind_int64(st, 6, lib.project_id);
      else sqlite3_bind_null(st, 6);
      sqlite3_bind_int64(st, 7, position);
      sqlite3_bind_int(st, 8, confirm_outcome ? 1 : 0);
      sqlite3_bind_int(st, 9, lib.clears_plate ? 1 : 0);
      if (created_by > 0) sqlite3_bind_int64(st, 10, created_by); else sqlite3_bind_null(st, 10);
      sqlite3_bind_int(st, 11, review_required ? 1 : 0);
      sqlite3_bind_text(st, 12, bed_levelling.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 13, flow_cali.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 14, nozzle_offset_cali.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int(st, 15, vibration_cali ? 1 : 0);
      sqlite3_bind_int(st, 16, layer_inspect ? 1 : 0);
      sqlite3_bind_int(st, 17, timelapse ? 1 : 0);
      inserted = sqlite3_step(st) == SQLITE_DONE;
      sqlite3_finalize(st);
      if (inserted) new_id = sqlite3_last_insert_rowid(db);
    }
    if (!inserted) {
      add_error(fid, lib.filename, "Failed to create queue item");
      continue;
    }
    max_position = position;
    cJSON *a = cJSON_CreateObject();
    cJSON_AddNumberToObject(a, "file_id", static_cast<double>(fid));
    cJSON_AddStringToObject(a, "filename", lib.filename.c_str());
    cJSON_AddNumberToObject(a, "queue_item_id", static_cast<double>(new_id));
    cJSON_AddItemToArray(added, a);
  }
  const int added_count = cJSON_GetArraySize(added);
  if (!exec_sql_locked("COMMIT;")) {
    exec_sql_locked("ROLLBACK;");
    cJSON_Delete(added);
    cJSON_Delete(errors);
    return status_error(500, "Failed to create queue item", status);
  }
  if (added_count == 0 && cJSON_GetArraySize(errors) > 0) {
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
      cJSON_Delete(added);
      cJSON_Delete(errors);
      return nullptr;
    }
    cJSON *detail = cJSON_CreateObject();
    cJSON_AddStringToObject(detail, "message", "No files could be added to the queue.");
    cJSON_AddItemToObject(detail, "errors", errors);
    cJSON_AddItemToObject(o, "detail", detail);
    cJSON_Delete(added);
    if (status != nullptr) *status = 400;
    return o;
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) {
    cJSON_Delete(added);
    cJSON_Delete(errors);
    return nullptr;
  }
  cJSON_AddItemToObject(o, "added", added);
  cJSON_AddItemToObject(o, "errors", errors);
  if (status != nullptr) *status = 200;
  return o;
}


cJSON *bam_queue_history_json(bool has_printer_filter, int64_t printer_id, const char *status_filter,
                              const char *location, const char *label, const char *sort_by, bool reverse,
                              int64_t limit, int64_t offset, int64_t owner_user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const HistoryWhere hist = build_history_where(has_printer_filter, printer_id, status_filter, location, label,
                                                owner_user_id);
  int64_t total = 0;
  {
    const std::string sql = "SELECT COUNT(*) FROM print_queue q" + hist.sql + ";";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      bind_text_binds(st, hist.binds, 1);
      if (sqlite3_step(st) == SQLITE_ROW) total = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
  }
  std::vector<std::string> locations;
  {
    const HistoryWhere locq = build_history_where(false, 0, nullptr, nullptr, nullptr, owner_user_id);
    const std::string sql = "SELECT DISTINCT q.target_location FROM print_queue q" + locq.sql +
                            " AND q.target_location IS NOT NULL AND q.target_location != '';";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      bind_text_binds(st, locq.binds, 1);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::string v = col_text_local(st, 0);
        if (!v.empty()) locations.push_back(v);
      }
      sqlite3_finalize(st);
    }
    std::sort(locations.begin(), locations.end());
  }
  const std::string sb = sort_by != nullptr ? sort_by : "date";
  std::string order;
  if (sb == "name") {
    const char *archive_name =
        "CASE WHEN a.deleted_at IS NULL THEN COALESCE(NULLIF(a.print_name, ''), a.filename) ELSE NULL END";
    order = std::string("lower(coalesce(nullif(") + archive_name + ", ''), lf.filename, '')) " +
            (reverse ? "DESC" : "ASC") + ", q.id " + (reverse ? "ASC" : "DESC");
  } else if (sb == "printer") {
    order = std::string("lower(coalesce(p.name, '')) ") + (reverse ? "DESC" : "ASC") + ", q.id " +
            (reverse ? "ASC" : "DESC");
  } else {
    order = std::string("coalesce(q.completed_at, q.created_at) ") + (reverse ? "ASC" : "DESC") + ", q.id " +
            (reverse ? "ASC" : "DESC");
  }
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  cJSON *items = cJSON_CreateArray();
  const std::string sql = std::string(kQueueSelect) + hist.sql + " ORDER BY " + order + " LIMIT ? OFFSET ?;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    bind_text_binds(st, hist.binds, 1);
    const int base = static_cast<int>(hist.binds.size()) + 1;
    sqlite3_bind_int64(st, base, limit);
    sqlite3_bind_int64(st, base + 1, offset);
    while (sqlite3_step(st) == SQLITE_ROW) {
      QueueRow q;
      load_queue_row(st, q);
      cJSON_AddItemToArray(items, queue_to_json(q));
    }
    sqlite3_finalize(st);
  }
  cJSON_AddItemToObject(root, "items", items);
  cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
  cJSON *loc_arr = cJSON_CreateArray();
  for (const auto &v : locations) cJSON_AddItemToArray(loc_arr, cJSON_CreateString(v.c_str()));
  cJSON_AddItemToObject(root, "locations", loc_arr);
  if (status != nullptr) *status = 200;
  return root;
}

cJSON *bam_queue_history_clear_json(bool has_printer_filter, int64_t printer_id, const char *status_filter,
                                    const char *location, const char *label, int64_t owner_user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const HistoryWhere hist = build_history_where(has_printer_filter, printer_id, status_filter, location, label,
                                                owner_user_id);
  const std::string sql =
      "DELETE FROM print_queue WHERE id IN (SELECT q.id FROM print_queue q" + hist.sql + ");";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to clear queue history", status);
  }
  bind_text_binds(st, hist.binds, 1);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ok) return status_error(500, "Failed to clear queue history", status);
  const int cleared = sqlite3_changes(db);
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "cleared", cleared);
  cJSON_AddNumberToObject(o, "kept", 0);
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_todo_json(int64_t owner_user_id, bool auth_enabled, bool can_update_all, bool can_update_own,
                           bool can_start_unreviewed, int64_t actor_user_id, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  std::vector<TodoPrinterRow> printers;
  std::map<int64_t, std::string> printer_names;
  std::map<int64_t, std::string> printer_models;
  std::map<int64_t, int64_t> plate_changer_empty;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT id, name, model, location, is_active, plate_capacity, plates_remaining "
                           "FROM printers ORDER BY id;",
                           -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        TodoPrinterRow p;
        p.id = sqlite3_column_int64(st, 0);
        p.name = col_text_local(st, 1);
        p.model = col_text_local(st, 2);
        p.location = col_text_local(st, 3);
        p.active = sqlite3_column_int(st, 4) != 0;
        p.has_capacity = col_has_local(st, 5);
        p.capacity = sqlite3_column_int64(st, 5);
        p.has_remaining = col_has_local(st, 6);
        p.remaining = sqlite3_column_int64(st, 6);
        if (p.has_capacity && (!p.has_remaining || p.remaining <= 0)) {
          plate_changer_empty[p.id] = p.capacity;
        }
        printer_names[p.id] = p.name;
        if (!p.model.empty()) printer_models[p.id] = p.model;
        printers.push_back(std::move(p));
      }
      sqlite3_finalize(st);
    }
  }
  std::vector<TodoJob> jobs;
  {
    std::string sql =
        "SELECT q.id, q.printer_id, q.target_model, q.target_location, q.manual_start, q.created_by_id, "
        "q.archive_id, q.library_file_id, q.scheduled_time, a.id, a.print_name, a.filename, a.deleted_at, "
        "lf.id, lf.filename, lf.file_metadata, lf.deleted_at "
        "FROM print_queue q LEFT JOIN print_archives a ON a.id = q.archive_id "
        "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
        "WHERE q.status = 'pending'";
    if (owner_user_id > 0) sql += " AND q.created_by_id = " + std::to_string(owner_user_id);
    else if (owner_user_id < 0) sql += " AND 1=0";
    sql += " ORDER BY q.position, q.id;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const std::string scheduled = col_text_local(st, 8);
        if (todo_scheduled_later(scheduled)) continue;
        TodoJob job;
        job.id = sqlite3_column_int64(st, 0);
        const bool has_printer = col_has_local(st, 1);
        const int64_t printer_id = sqlite3_column_int64(st, 1);
        const bool has_target_model = col_has_local(st, 2);
        const std::string target_model = col_text_local(st, 2);
        const bool has_target_location = col_has_local(st, 3);
        const std::string target_location = col_text_local(st, 3);
        job.manual_start = sqlite3_column_int(st, 4) != 0;
        const bool has_creator = col_has_local(st, 5);
        const int64_t creator_id = sqlite3_column_int64(st, 5);
        const bool has_archive_id = col_has_local(st, 6);
        const int64_t archive_id = sqlite3_column_int64(st, 6);
        const bool has_library_id = col_has_local(st, 7);
        const int64_t library_id = sqlite3_column_int64(st, 7);
        const bool has_a = col_has_local(st, 9);
        const std::string a_print_name = col_text_local(st, 10);
        const std::string a_filename = col_text_local(st, 11);
        const bool a_deleted = col_has_local(st, 12);
        const bool has_lf = col_has_local(st, 13);
        const std::string lf_filename = col_text_local(st, 14);
        const std::string lf_metadata = col_text_local(st, 15);
        const bool lf_deleted = col_has_local(st, 16);
        std::string display;
        if (has_a && !a_deleted) {
          display = !a_print_name.empty() ? a_print_name : a_filename;
        }
        if (display.empty() && has_lf) {
          display = todo_metadata_print_name(lf_metadata);
          if (display.empty()) display = lf_filename;
        }
        if (display.empty()) {
          if (has_archive_id) display = "File #" + std::to_string(archive_id);
          else if (has_library_id) display = "File #" + std::to_string(library_id);
          else display = "#" + std::to_string(job.id);
        }
        job.name = display;
        if (has_printer) {
          if (printer_names.find(printer_id) == printer_names.end()) continue;
          job.has_pinned = true;
          job.pinned_id = printer_id;
          job.printer_ids.insert(printer_id);
        } else {
          const std::string key = todo_model_key(target_model);
          job.model_key = key;
          if (has_target_model && !target_model.empty()) {
            job.has_model_label = true;
            job.model_label = target_model;
          }
          if (!key.empty()) {
            for (const auto &p : printers) {
              if (!p.active || p.model.empty()) continue;
              if (todo_model_key(p.model) != key) continue;
              if (has_target_location && !target_location.empty() && p.location != target_location) continue;
              job.printer_ids.insert(p.id);
            }
          }
        }
        if (has_lf && lf_deleted) {
          job.has_trashed = true;
          job.trashed_file = lf_filename;
        }
        if (job.manual_start) {
          if (!auth_enabled || can_update_all) {
            job.can_start = true;
          } else if (can_update_own && can_start_unreviewed) {
            job.can_start = !has_creator || (actor_user_id > 0 && creator_id == actor_user_id);
          }
        }
        jobs.push_back(std::move(job));
      }
      sqlite3_finalize(st);
    }
  }
  std::map<int64_t, size_t> index_of;
  for (size_t i = 0; i < jobs.size(); i++) index_of[jobs[i].id] = i;
  std::vector<TodoGroup> groups;
  for (const auto &kv : plate_changer_empty) {
    std::vector<const TodoJob *> waiting;
    for (const auto &job : jobs) {
      if (job.printer_ids.find(kv.first) != job.printer_ids.end() && !job.has_trashed) waiting.push_back(&job);
    }
    if (waiting.empty()) continue;
    TodoGroup &g = todo_group_for(groups, true, kv.first, "", false, "", index_of[waiting[0]->id], printer_names,
                                  printer_models);
    for (const TodoJob *job : waiting) {
      todo_add_entry(g, "plate_changer_empty", "", *job, false, "", true, kv.second);
    }
  }
  for (size_t i = 0; i < jobs.size(); i++) {
    const TodoJob &job = jobs[i];
    if (job.has_trashed) {
      if (!job.has_pinned || printer_names.find(job.pinned_id) != printer_names.end()) {
        TodoGroup &g = todo_group_for(groups, job.has_pinned, job.pinned_id, job.model_key, job.has_model_label,
                                      job.model_label, i, printer_names, printer_models);
        todo_add_entry(g, "restore_file", job.trashed_file, job, true, job.trashed_file, false, 0);
      }
      continue;
    }
    if (job.manual_start) {
      TodoGroup &g = todo_group_for(groups, job.has_pinned, job.pinned_id, job.model_key, job.has_model_label,
                                    job.model_label, i, printer_names, printer_models);
      todo_add_entry(g, "start_staged", "", job, false, "", false, 0);
    }
  }
  std::stable_sort(groups.begin(), groups.end(), [](const TodoGroup &a, const TodoGroup &b) {
    return a.first_index < b.first_index;
  });
  cJSON *root = cJSON_CreateObject();
  if (root == nullptr) return nullptr;
  cJSON *group_arr = cJSON_CreateArray();
  int total_entries = 0;
  for (const auto &g : groups) {
    cJSON *go = cJSON_CreateObject();
    if (g.has_printer) cJSON_AddNumberToObject(go, "printer_id", static_cast<double>(g.printer_id));
    else cJSON_AddNullToObject(go, "printer_id");
    cJSON_AddStringToObject(go, "printer_name", g.printer_name.c_str());
    if (g.has_target_model) cJSON_AddStringToObject(go, "target_model", g.target_model.c_str());
    else cJSON_AddNullToObject(go, "target_model");
    if (g.has_printer_model) cJSON_AddStringToObject(go, "printer_model", g.printer_model.c_str());
    else cJSON_AddNullToObject(go, "printer_model");
    cJSON *entries = cJSON_CreateArray();
    for (int rank = 0; rank < 10; rank++) {
      for (const auto &e : g.entries) {
        if (todo_kind_rank(e.kind) != rank) continue;
        cJSON *eo = cJSON_CreateObject();
        cJSON_AddStringToObject(eo, "kind", e.kind.c_str());
        cJSON *jarr = cJSON_CreateArray();
        for (const auto &jr : e.jobs) {
          cJSON *jo = cJSON_CreateObject();
          cJSON_AddNumberToObject(jo, "id", static_cast<double>(jr.id));
          cJSON_AddStringToObject(jo, "name", jr.name.c_str());
          cJSON_AddBoolToObject(jo, "can_start", jr.can_start);
          cJSON_AddItemToArray(jarr, jo);
        }
        cJSON_AddItemToObject(eo, "jobs", jarr);
        if (e.has_detail) cJSON_AddStringToObject(eo, "detail", e.detail.c_str());
        else cJSON_AddNullToObject(eo, "detail");
        cJSON_AddItemToObject(eo, "printers", cJSON_CreateArray());
        if (e.has_capacity) cJSON_AddNumberToObject(eo, "plate_capacity", static_cast<double>(e.plate_capacity));
        else cJSON_AddNullToObject(eo, "plate_capacity");
        cJSON_AddItemToObject(eo, "filaments", cJSON_CreateArray());
        cJSON_AddItemToArray(entries, eo);
        total_entries++;
      }
    }
    cJSON_AddItemToObject(go, "entries", entries);
    cJSON_AddItemToArray(group_arr, go);
  }
  cJSON_AddNumberToObject(root, "count", total_entries);
  cJSON_AddItemToObject(root, "groups", group_arr);
  if (status != nullptr) *status = 200;
  return root;
}

}  // extern "C"
