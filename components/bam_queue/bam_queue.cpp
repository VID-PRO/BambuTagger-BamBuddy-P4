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
#include <map>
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
  bool has_batch = false;
  int64_t batch_id = 0;
  bool has_batch_name = false;
  std::string batch_name;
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
    "p.name, u.username, lf.id, lf.filename, lf.thumbnail_path, lf.file_metadata, b.name "
    "FROM print_queue q "
    "LEFT JOIN print_archives a ON a.id = q.archive_id "
    "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
    "LEFT JOIN printers p ON p.id = q.printer_id "
    "LEFT JOIN users u ON u.id = q.created_by_id "
    "LEFT JOIN print_batches b ON b.id = q.batch_id";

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
  q.has_batch = col_has_local(st, 10);
  q.batch_id = sqlite3_column_int64(st, 10);
  q.has_batch_name = col_has_local(st, 66);
  q.batch_name = col_opt_text(st, 66, &q.has_batch_name);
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

cJSON *queue_json_or_null(const std::string &raw, bool has) {
  if (!has || raw.empty()) return nullptr;
  return cJSON_ParseWithLength(raw.data(), raw.size());
}

cJSON *queue_variants_json(sqlite3 *db, int64_t item_id) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  if (db == nullptr) return arr;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT v.library_file_id, v.target_model, v.position, v.clears_plate, "
                         "v.required_filament_types, v.filament_overrides, v.plate_id, lf.filename "
                         "FROM print_queue_variants v LEFT JOIN library_files lf ON lf.id = v.library_file_id "
                         "WHERE v.queue_item_id = ?1 ORDER BY v.position, v.id;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return arr;
  }
  sqlite3_bind_int64(st, 1, item_id);
  while (sqlite3_step(st) == SQLITE_ROW) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "library_file_id", static_cast<double>(sqlite3_column_int64(st, 0)));
    const std::string model = col_text_local(st, 1);
    cJSON_AddStringToObject(o, "target_model", model.c_str());
    cJSON_AddNumberToObject(o, "position", static_cast<double>(sqlite3_column_int64(st, 2)));
    cJSON_AddBoolToObject(o, "clears_plate", sqlite3_column_int(st, 3) != 0);
    cJSON *req = queue_json_or_null(col_text_local(st, 4), col_has_local(st, 4));
    if (req != nullptr) cJSON_AddItemToObject(o, "required_filament_types", req);
    else cJSON_AddNullToObject(o, "required_filament_types");
    cJSON *ov = queue_json_or_null(col_text_local(st, 5), col_has_local(st, 5));
    if (ov != nullptr) cJSON_AddItemToObject(o, "filament_overrides", ov);
    else cJSON_AddNullToObject(o, "filament_overrides");
    if (col_has_local(st, 6)) cJSON_AddNumberToObject(o, "plate_id", static_cast<double>(sqlite3_column_int64(st, 6)));
    else cJSON_AddNullToObject(o, "plate_id");
    if (col_has_local(st, 7)) cJSON_AddStringToObject(o, "filename", col_text_local(st, 7).c_str());
    else cJSON_AddStringToObject(o, "filename", "");
    cJSON_AddItemToArray(arr, o);
  }
  sqlite3_finalize(st);
  return arr;
}

struct QueueVariantSpec {
  int64_t library_file_id = 0;
  bool has_target = false;
  std::string target_model;
  bool has_plate = false;
  int64_t plate_id = 0;
  bool has_ams = false;
  std::string ams_mapping;
  bool has_nozzle = false;
  std::string nozzle_mapping;
  bool has_rack = false;
  std::string rack_choice;
  bool has_overrides = false;
  std::string overrides;
  std::vector<std::string> override_types;
  bool has_clears = false;
  bool clears = false;
};

struct ResolvedQueueVariant {
  int position = 0;
  int64_t library_file_id = 0;
  std::string file_path;
  std::string target_model;
  bool has_plate = false;
  int64_t plate_id = 0;
  bool has_ams = false;
  std::string ams_mapping;
  bool has_nozzle = false;
  std::string nozzle_mapping;
  bool has_rack = false;
  std::string rack_choice;
  bool has_overrides = false;
  std::string overrides;
  bool has_required = false;
  std::string required_types;
  bool has_time = false;
  int64_t print_time = 0;
  bool clears = false;
  bool file_clears = false;
  bool has_spec_clears = false;
  bool spec_clears = false;
};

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
  if (q.has_batch && q.batch_id > 0) cJSON_AddNumberToObject(o, "batch_id", static_cast<double>(q.batch_id));
  else cJSON_AddNullToObject(o, "batch_id");
  if (q.has_batch_name) cJSON_AddStringToObject(o, "batch_name", q.batch_name.c_str());
  else cJSON_AddNullToObject(o, "batch_name");
  cJSON_AddItemToObject(o, "variants", queue_variants_json(bam_storage_db(), q.id));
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
  std::string sliced_for_model, filament_type, filename, file_path;
};

bool archive_lookup_locked(sqlite3 *db, int64_t archive_id, ArchiveRef *out) {
  *out = ArchiveRef{};
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT created_by_id, deleted_at, sliced_for_model, filament_type, print_time_seconds, filename, file_path "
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
    out->file_path = col_text_local(st, 6);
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

// ---- printer scope (#1727) -------------------------------------------------

const char *const kQueueModelLimitDetail =
    "A caller limited to certain printers must queue to a specific printer, not to any printer of a model";

struct PrinterScope {
  bool unrestricted = true;
  std::vector<int64_t> ids;  // sorted allowed ids when restricted
};

PrinterScope printer_scope_for_caller_locked(const bam_auth_caller_t *caller) {
  PrinterScope scope;
  bool unrestricted = false;
  std::vector<int64_t> ids;
  bam_auth_printer_scope_ids_locked(caller, &unrestricted, &ids);
  scope.unrestricted = unrestricted;
  if (!unrestricted) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    scope.ids = std::move(ids);
  }
  return scope;
}

bam_auth_caller_t queue_actor_to_caller(const bam_queue_actor_t *actor) {
  bam_auth_caller_t caller = {};
  if (actor == nullptr) return caller;
  caller.auth_enabled = actor->auth_enabled;
  caller.via_api_key = actor->via_api_key;
  caller.via_jwt = actor->via_jwt;
  caller.has_user = actor->has_user;
  caller.user_id = actor->user_id;
  std::snprintf(caller.username, sizeof(caller.username), "%.99s", actor->username);
  caller.is_admin = actor->is_admin;
  caller.has_api_key = actor->has_api_key;
  caller.api_key_id = actor->api_key_id;
  return caller;
}

PrinterScope printer_scope_for_actor_locked(const bam_queue_actor_t *actor) {
  if (actor == nullptr) return PrinterScope{};
  const bam_auth_caller_t caller = queue_actor_to_caller(actor);
  return printer_scope_for_caller_locked(&caller);
}

bool scope_allows_printer(const PrinterScope &scope, bool has_printer, int64_t printer_id) {
  if (scope.unrestricted || !has_printer) return true;
  return std::binary_search(scope.ids.begin(), scope.ids.end(), printer_id);
}

bool scope_allows_printer_id(const PrinterScope &scope, int64_t printer_id) {
  if (scope.unrestricted) return true;
  return std::binary_search(scope.ids.begin(), scope.ids.end(), printer_id);
}

bool scope_allows_model_target(const PrinterScope &scope, const bam_queue_actor_t *actor) {
  if (scope.unrestricted || actor == nullptr || !actor->via_api_key) return true;
  return false;
}

std::string printer_scope_in_list(const PrinterScope &scope) {
  std::string in = "(";
  for (size_t i = 0; i < scope.ids.size(); i++) {
    if (i > 0) in += ",";
    in += std::to_string(scope.ids[i]);
  }
  in += ")";
  return in;
}

std::string printer_scope_sql(const PrinterScope &scope, const std::string &column, bool strict) {
  if (scope.unrestricted) return "";
  if (scope.ids.empty()) return strict ? "1 = 0" : "(" + column + " IS NULL)";
  const std::string in = column + " IN " + printer_scope_in_list(scope);
  return strict ? in : "(" + column + " IS NULL OR " + in + ")";
}

bool archive_in_scope_locked(sqlite3 *db, int64_t archive_id, const PrinterScope &scope) {
  if (scope.unrestricted) return true;
  bool has_printer = false;
  int64_t printer_id = 0;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT printer_id FROM print_archives WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) !=
      SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, archive_id);
  if (sqlite3_step(st) == SQLITE_ROW) {
    has_printer = col_has_local(st, 0);
    printer_id = sqlite3_column_int64(st, 0);
  }
  sqlite3_finalize(st);
  if (!has_printer || scope_allows_printer_id(scope, printer_id)) return true;
  if (scope.ids.empty()) return false;
  const std::string sql =
      std::string("SELECT 1 FROM print_log_entries WHERE archive_id = ?1 AND printer_id IS NOT NULL "
                  "AND printer_id IN ") +
      printer_scope_in_list(scope) + " LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, archive_id);
  const bool found = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return found;
}

bool batch_in_scope_locked(sqlite3 *db, int64_t batch_id, const PrinterScope &scope) {
  if (scope.unrestricted) return true;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT printer_id FROM print_queue WHERE batch_id = ?1 AND printer_id IS NOT NULL;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, batch_id);
  bool allowed = true;
  while (sqlite3_step(st) == SQLITE_ROW) {
    if (!scope_allows_printer_id(scope, sqlite3_column_int64(st, 0))) {
      allowed = false;
      break;
    }
  }
  sqlite3_finalize(st);
  return allowed;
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

// Judge one queue source's 3MF filaments against the creator's filament scope
// (#3522). Overrides follow upstream judged_requirements: a slot with an
// override is judged as the override's type and (only for a forced colour
// match) its tray_info_idx; an overridden slot naming no filament id is
// skipped. Returns false and fills *blocked_message on a blocked filament.
bool queue_check_filament_source_locked(int64_t user_id, const std::string &file_path, bool has_plate, int plate_id,
                                        const std::string &overrides_json, std::string *blocked_message) {
  if (file_path.empty()) return true;
  std::vector<uint8_t> bytes;
  if (!queue_read_file(queue_full_path(file_path), &bytes) || bytes.empty()) return true;
  const bamthreemf::FilamentRequirementsResult reqs =
      bamthreemf::extract_filament_requirements(bytes.data(), bytes.size(), plate_id, has_plate, false);
  if (reqs.filaments.empty()) return true;
  cJSON *overrides = nullptr;
  if (!overrides_json.empty()) {
    overrides = cJSON_ParseWithLength(overrides_json.data(), overrides_json.size());
    if (overrides != nullptr && !cJSON_IsArray(overrides)) {
      cJSON_Delete(overrides);
      overrides = nullptr;
    }
  }
  std::map<int64_t, const cJSON *> by_slot;
  if (overrides != nullptr) {
    const cJSON *ov = nullptr;
    cJSON_ArrayForEach(ov, overrides) {
      if (!cJSON_IsObject(ov)) continue;
      const cJSON *slot = field(ov, "slot_id");
      if (!is_int_json(slot)) continue;
      by_slot[static_cast<int64_t>(slot->valuedouble)] = ov;
    }
  }
  std::set<std::string> blocked_names;
  for (const auto &req : reqs.filaments) {
    std::string judged_type = req.type;
    std::string judged_id = req.tray_info_idx;
    const auto it = by_slot.find(static_cast<int64_t>(req.slot_id));
    if (it != by_slot.end()) {
      const cJSON *ov = it->second;
      const cJSON *force = field(ov, "force_color_match");
      const cJSON *tray = field(ov, "tray_info_idx");
      std::string fid;
      if (cJSON_IsTrue(force) && cJSON_IsString(tray) && tray->valuestring != nullptr) {
        fid = trim_copy_local(tray->valuestring);
      }
      if (fid.empty()) continue;
      const cJSON *type = field(ov, "type");
      judged_type = (cJSON_IsString(type) && type->valuestring != nullptr) ? type->valuestring : "";
      judged_id = fid;
    }
    if (filament_scope_allows_locked(user_id, judged_type.c_str(), judged_id.c_str())) continue;
    const std::string kind = trim_copy_local(judged_type);
    const std::string ident = trim_copy_local(judged_id);
    if (!kind.empty() && !ident.empty()) blocked_names.insert(kind + " (" + ident + ")");
    else if (!kind.empty()) blocked_names.insert(kind);
    else if (!ident.empty()) blocked_names.insert(ident);
  }
  if (overrides != nullptr) cJSON_Delete(overrides);
  if (blocked_names.empty()) return true;
  std::string names;
  for (const auto &name : blocked_names) {
    if (!names.empty()) names += ", ";
    names += name;
  }
  *blocked_message = "Your group can't print with: " + names;
  return false;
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
                                 const char *location, const char *label, int64_t owner_user_id,
                                 const PrinterScope &scope) {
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
  {
    const std::string scope_clause = printer_scope_sql(scope, "q.printer_id", false);
    if (!scope_clause.empty()) h.sql += " AND " + scope_clause;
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


std::string queue_compact_json(const cJSON *item) {
  if (item == nullptr) return "";
  char *s = cJSON_PrintUnformatted(item);
  if (s == nullptr) return "";
  std::string out = s;
  cJSON_free(s);
  return out;
}

bool parse_queue_variant_specs(const cJSON *raw, std::vector<QueueVariantSpec> *out, int *err_status,
                               std::string *err_detail) {
  if (raw == nullptr || cJSON_IsNull(raw)) return true;
  if (!cJSON_IsArray(raw)) {
    *err_status = 422;
    *err_detail = "Invalid request";
    return false;
  }
  const cJSON *it = nullptr;
  cJSON_ArrayForEach(it, raw) {
    if (!cJSON_IsObject(it)) {
      *err_status = 422;
      *err_detail = "Invalid request";
      return false;
    }
    QueueVariantSpec spec;
    const cJSON *lid = field(it, "library_file_id");
    if (!is_int_json(lid)) {
      *err_status = 422;
      *err_detail = "Invalid request";
      return false;
    }
    spec.library_file_id = static_cast<int64_t>(lid->valuedouble);
    const cJSON *tm = field(it, "target_model");
    if (tm != nullptr && !cJSON_IsNull(tm)) {
      if (!cJSON_IsString(tm) || tm->valuestring == nullptr || strlen(tm->valuestring) > 50) {
        *err_status = 422;
        *err_detail = "Invalid request";
        return false;
      }
      spec.has_target = true;
      spec.target_model = tm->valuestring;
    }
    const cJSON *pl = field(it, "plate_id");
    if (pl != nullptr && !cJSON_IsNull(pl)) {
      if (!is_int_json(pl)) {
        *err_status = 422;
        *err_detail = "Invalid request";
        return false;
      }
      spec.has_plate = true;
      spec.plate_id = static_cast<int64_t>(pl->valuedouble);
    }
    auto read_int_array = [&](const char *key, bool *has, std::string *out_json) -> bool {
      const cJSON *a = field(it, key);
      if (a == nullptr || cJSON_IsNull(a)) return true;
      if (!cJSON_IsArray(a)) return false;
      const cJSON *e = nullptr;
      cJSON_ArrayForEach(e, a) {
        if (!is_int_json(e)) return false;
      }
      *has = true;
      *out_json = queue_compact_json(a);
      return true;
    };
    if (!read_int_array("ams_mapping", &spec.has_ams, &spec.ams_mapping) ||
        !read_int_array("nozzle_mapping", &spec.has_nozzle, &spec.nozzle_mapping)) {
      *err_status = 422;
      *err_detail = "Invalid request";
      return false;
    }
    const cJSON *rack = field(it, "nozzle_rack_choice");
    if (rack != nullptr && !cJSON_IsNull(rack)) {
      if (!cJSON_IsObject(rack)) {
        *err_status = 422;
        *err_detail = "Invalid request";
        return false;
      }
      const cJSON *rv = nullptr;
      cJSON_ArrayForEach(rv, rack) {
        if (!is_int_json(rv)) {
          *err_status = 422;
          *err_detail = "Invalid request";
          return false;
        }
      }
      spec.has_rack = true;
      spec.rack_choice = queue_compact_json(rack);
    }
    if (field(it, "filament_overrides") != nullptr && !cJSON_IsNull(field(it, "filament_overrides"))) {
      bool ov_ok = read_overrides_field(it, &spec.overrides, &spec.has_overrides, &spec.override_types);
      if (!ov_ok) {
        *err_status = 422;
        *err_detail = "Invalid request";
        return false;
      }
    }
    const cJSON *cl = field(it, "clears_plate");
    if (cl != nullptr && !cJSON_IsNull(cl)) {
      if (!cJSON_IsBool(cl)) {
        *err_status = 422;
        *err_detail = "Invalid request";
        return false;
      }
      spec.has_clears = true;
      spec.clears = cJSON_IsTrue(cl);
    }
    out->push_back(std::move(spec));
  }
  return true;
}

bool resolve_queue_variants_locked(sqlite3 *db, const std::vector<QueueVariantSpec> &specs,
                                   const bam_queue_actor_t *actor, std::vector<ResolvedQueueVariant> *out,
                                   int *err_status, std::string *err_detail) {
  std::set<int64_t> file_ids;
  for (const auto &s : specs) {
    if (!file_ids.insert(s.library_file_id).second) {
      *err_status = 400;
      *err_detail = "The same file cannot be listed twice as a variant";
      return false;
    }
  }
  std::map<std::string, std::string> seen_models;
  bool any_active = false;
  const bool auth = actor != nullptr && actor->auth_enabled;
  const int64_t uid = actor_user_id(actor);
  int position = 0;
  for (const auto &spec : specs) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT created_by_id, deleted_at, filename, file_path, file_metadata, clears_plate "
                           "FROM library_files WHERE id = ?1;",
                           -1, &st, nullptr) != SQLITE_OK) {
      *err_status = 500;
      *err_detail = "Failed to resolve variant";
      return false;
    }
    sqlite3_bind_int64(st, 1, spec.library_file_id);
    bool found = false, deleted = false, has_owner = false;
    int64_t owner = 0;
    std::string filename, file_path, metadata;
    bool file_clears = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
      found = true;
      has_owner = col_has_local(st, 0);
      owner = sqlite3_column_int64(st, 0);
      deleted = col_has_local(st, 1);
      filename = col_text_local(st, 2);
      file_path = col_text_local(st, 3);
      metadata = col_text_local(st, 4);
      file_clears = sqlite3_column_int(st, 5) != 0;
    }
    sqlite3_finalize(st);
    if (!found || deleted) {
      *err_status = 404;
      *err_detail = "Library file not found: " + std::to_string(spec.library_file_id);
      return false;
    }
    if (auth) {
      const bool owns = uid > 0 && has_owner && owner == uid;
      if (!actor->can_library_read_all && !owns) {
        *err_status = 404;
        *err_detail = "Library file not found: " + std::to_string(spec.library_file_id);
        return false;
      }
    }
    std::string sliced_for, filament_type;
    bool has_print_time = false;
    int64_t print_time = 0;
    if (!metadata.empty()) {
      cJSON *meta = cJSON_ParseWithLength(metadata.data(), metadata.size());
      if (meta != nullptr && cJSON_IsObject(meta)) {
        const cJSON *sf = cJSON_GetObjectItemCaseSensitive(meta, "sliced_for_model");
        if (cJSON_IsString(sf) && sf->valuestring != nullptr) sliced_for = sf->valuestring;
        const cJSON *ft = cJSON_GetObjectItemCaseSensitive(meta, "filament_type");
        if (cJSON_IsString(ft) && ft->valuestring != nullptr) filament_type = ft->valuestring;
        has_print_time = metadata_get_int(metadata, "print_time_seconds", &print_time);
        if (has_print_time && print_time <= 0) has_print_time = false;
      }
      if (meta != nullptr) cJSON_Delete(meta);
    }
    std::string model = normalize_model_name(spec.has_target && !spec.target_model.empty() ? spec.target_model
                                                                                             : sliced_for);
    if (model.empty()) {
      *err_status = 400;
      *err_detail = filename + " does not say which printer it was sliced for \xE2\x80\x94 "
                              "set its target model explicitly";
      return false;
    }
    if (!gcode_compatible(sliced_for, model)) {
      *err_status = 400;
      *err_detail = filename + " was sliced for " + sliced_for + " and cannot be dispatched to " + model +
                    " printers";
      return false;
    }
    sqlite3_stmt *ps = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT model FROM printers WHERE lower(model) = lower(?1) AND is_active = 1 "
                           "ORDER BY id LIMIT 1;",
                           -1, &ps, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(ps, 1, model.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(ps) == SQLITE_ROW) {
        const std::string canonical = col_text_local(ps, 0);
        if (!canonical.empty()) model = canonical;
        any_active = true;
      }
      sqlite3_finalize(ps);
    }
    const std::string key = lower_copy_local(model);
    if (seen_models.find(key) != seen_models.end()) {
      *err_status = 400;
      *err_detail = filename + " and " + seen_models[key] + " are both for " + model +
                    " \xE2\x80\x94 variants must target different printers";
      return false;
    }
    seen_models[key] = filename;
    std::set<std::string> types;
    {
      std::vector<uint8_t> bytes;
      if (!file_path.empty() && queue_read_file(queue_full_path(file_path), &bytes) && !bytes.empty()) {
        const bamthreemf::FilamentRequirementsResult fr = bamthreemf::extract_filament_requirements(
            bytes.data(), bytes.size(), spec.has_plate ? static_cast<int>(spec.plate_id) : 0, spec.has_plate,
            false);
        for (const auto &f : fr.filaments) {
          if (!f.type.empty()) types.insert(f.type);
        }
      }
    }
    for (const auto &t : spec.override_types) {
      if (!t.empty()) types.insert(t);
    }
    ResolvedQueueVariant rv;
    rv.position = position++;
    rv.library_file_id = spec.library_file_id;
    rv.file_path = file_path;
    rv.target_model = model;
    rv.has_plate = spec.has_plate;
    rv.plate_id = spec.plate_id;
    rv.has_ams = spec.has_ams;
    rv.ams_mapping = spec.ams_mapping;
    rv.has_nozzle = spec.has_nozzle;
    rv.nozzle_mapping = spec.nozzle_mapping;
    rv.has_rack = spec.has_rack;
    rv.rack_choice = spec.rack_choice;
    rv.has_overrides = spec.has_overrides;
    rv.overrides = spec.overrides;
    if (!types.empty()) {
      rv.has_required = true;
      std::string json = "[";
      bool first = true;
      for (const auto &t : types) {
        if (!first) json += ",";
        first = false;
        json += "\"" + t + "\"";
      }
      json += "]";
      rv.required_types = json;
    }
    rv.has_time = has_print_time;
    rv.print_time = has_print_time ? print_time : 0;
    rv.file_clears = file_clears;
    rv.has_spec_clears = spec.has_clears;
    rv.spec_clears = spec.clears;
    rv.clears = spec.has_clears ? spec.clears : file_clears;
    out->push_back(std::move(rv));
  }
  if (!any_active) {
    *err_status = 400;
    std::string names;
    for (const auto &kv : seen_models) {
      if (!names.empty()) names += ", ";
      names += kv.first;
    }
    *err_detail = "No active printers for any of: " + names;
    return false;
  }
  return true;
}

struct BatchRow {
  int64_t id = 0;
  std::string name;
  bool has_archive = false;
  int64_t archive_id = 0;
  bool has_library = false;
  int64_t library_id = 0;
  int64_t quantity = 1;
  std::string status = "active";
  bool has_project = false;
  int64_t project_id = 0;
  bool has_due = false;
  std::string due_date;
  bool has_notes = false;
  std::string notes;
  bool has_ext_source = false;
  std::string ext_source;
  bool has_ext_ref = false;
  std::string ext_ref;
  std::string created_at;
  std::string completed_at;
  bool has_created_by = false;
  int64_t created_by = 0;
};

struct BatchTarget {
  bool has_plate = false;
  int64_t plate_id = 0;
  bool has_name = false;
  std::string plate_name;
  int64_t qty = 1;
  int64_t sort_order = 0;
};

struct BatchPlateState {
  bool has_plate = false;
  int64_t plate_id = 0;
  bool has_name = false;
  std::string plate_name;
  int64_t qty_target = 0;
  int64_t sort_order = 0;
  int64_t pending = 0, printing = 0, completed = 0, failed = 0, cancelled = 0, skipped = 0;
  bool has_actual = false;
  double actual = 0.0;
  bool has_grams = false;
  double grams = 0.0;
  int64_t time_seconds = 0;
  bool has_source = false;
};

struct BatchProgress {
  std::vector<BatchPlateState> plates;
  bool has_targets = false;
};

struct BatchSummary {
  int64_t pending = 0, printing = 0, completed = 0, failed = 0, cancelled = 0, skipped = 0;
  int64_t target = 0, remaining = 0, dispatchable = 0, time_seconds = 0;
  bool has_actual = false;
  double actual = 0.0;
  bool has_est = false;
  double est = 0.0;
  bool has_grams = false;
  double grams = 0.0;
  bool is_fulfilled = false;
};

bool batch_load_row_locked(sqlite3 *db, int64_t id, BatchRow *out) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT id, name, archive_id, library_file_id, quantity, status, project_id, due_date, "
                         "notes, external_source, external_ref, created_at, completed_at, created_by_id "
                         "FROM print_batches WHERE id = ?1 LIMIT 1;",
                         -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    BatchRow r;
    r.id = sqlite3_column_int64(st, 0);
    r.name = col_text_local(st, 1);
    r.has_archive = col_has_local(st, 2);
    r.archive_id = sqlite3_column_int64(st, 2);
    r.has_library = col_has_local(st, 3);
    r.library_id = sqlite3_column_int64(st, 3);
    r.quantity = sqlite3_column_int64(st, 4);
    if (r.quantity <= 0) r.quantity = 1;
    r.status = col_text_local(st, 5);
    if (r.status.empty()) r.status = "active";
    r.has_project = col_has_local(st, 6);
    r.project_id = sqlite3_column_int64(st, 6);
    r.has_due = col_has_local(st, 7);
    r.due_date = col_text_local(st, 7);
    r.has_notes = col_has_local(st, 8);
    r.notes = col_text_local(st, 8);
    r.has_ext_source = col_has_local(st, 9);
    r.ext_source = col_text_local(st, 9);
    r.has_ext_ref = col_has_local(st, 10);
    r.ext_ref = col_text_local(st, 10);
    r.created_at = col_text_local(st, 11);
    r.completed_at = col_text_local(st, 12);
    r.has_created_by = col_has_local(st, 13);
    r.created_by = sqlite3_column_int64(st, 13);
    *out = std::move(r);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

bool batch_parse_plates(const cJSON *plates, std::vector<BatchTarget> *out, int *err_status, std::string *err) {
  if (plates == nullptr || !cJSON_IsArray(plates)) {
    *err_status = 422;
    *err = "Invalid request";
    return false;
  }
  if (cJSON_GetArraySize(plates) == 0) {
    *err_status = 400;
    *err = "plates must contain at least one plate";
    return false;
  }
  std::set<std::pair<bool, int64_t>> seen;
  bool any_positive = false;
  const cJSON *item = nullptr;
  cJSON_ArrayForEach(item, plates) {
    if (!cJSON_IsObject(item)) {
      *err_status = 422;
      *err = "Invalid request";
      return false;
    }
    BatchTarget t;
    const cJSON *pid = cJSON_GetObjectItemCaseSensitive(item, "plate_id");
    if (pid != nullptr && !cJSON_IsNull(pid)) {
      if (!is_int_json(pid)) {
        *err_status = 422;
        *err = "Invalid request";
        return false;
      }
      t.has_plate = true;
      t.plate_id = static_cast<int64_t>(pid->valuedouble);
    }
    const cJSON *pname = cJSON_GetObjectItemCaseSensitive(item, "plate_name");
    if (pname != nullptr && !cJSON_IsNull(pname)) {
      if (!cJSON_IsString(pname) || pname->valuestring == nullptr) {
        *err_status = 422;
        *err = "Invalid request";
        return false;
      }
      t.has_name = true;
      t.plate_name = pname->valuestring;
    }
    const cJSON *qty = cJSON_GetObjectItemCaseSensitive(item, "quantity_target");
    if (qty != nullptr) {
      if (!is_int_json(qty)) {
        *err_status = 422;
        *err = "Invalid request";
        return false;
      }
      t.qty = static_cast<int64_t>(qty->valuedouble);
      if (t.qty < 0 || t.qty > 999) {
        *err_status = 422;
        *err = "Invalid request";
        return false;
      }
    }
    const cJSON *so = cJSON_GetObjectItemCaseSensitive(item, "sort_order");
    if (so != nullptr) {
      if (!is_int_json(so)) {
        *err_status = 422;
        *err = "Invalid request";
        return false;
      }
      t.sort_order = static_cast<int64_t>(so->valuedouble);
    }
    if (!seen.insert({t.has_plate, t.plate_id}).second) {
      *err_status = 400;
      *err = std::string("Duplicate plate in order: ") + (t.has_plate ? std::to_string(t.plate_id) : "whole file");
      return false;
    }
    if (t.qty > 0) any_positive = true;
    out->push_back(std::move(t));
  }
  if (!any_positive) {
    *err_status = 400;
    *err = "Order must request at least one print";
    return false;
  }
  return true;
}

BatchProgress batch_progress_locked(sqlite3 *db, int64_t batch_id) {
  BatchProgress progress;
  std::vector<BatchPlateState> states;
  std::map<std::pair<bool, int64_t>, size_t> idx;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT plate_id, plate_name, quantity_target, sort_order FROM print_batch_plates "
                           "WHERE batch_id = ?1 ORDER BY sort_order, COALESCE(plate_id, 0), id;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        BatchPlateState p;
        p.has_plate = col_has_local(st, 0);
        p.plate_id = sqlite3_column_int64(st, 0);
        p.has_name = col_has_local(st, 1);
        p.plate_name = p.has_name ? col_text_local(st, 1) : "";
        p.qty_target = sqlite3_column_int64(st, 2);
        p.sort_order = sqlite3_column_int64(st, 3);
        idx[{p.has_plate, p.plate_id}] = states.size();
        states.push_back(std::move(p));
      }
      sqlite3_finalize(st);
    }
  }
  progress.has_targets = !states.empty();
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT plate_id, status, COUNT(*), COALESCE(SUM(print_time_seconds), 0) "
                           "FROM print_queue WHERE batch_id = ?1 GROUP BY plate_id, status;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const bool has_plate = col_has_local(st, 0);
        const int64_t plate_id = sqlite3_column_int64(st, 0);
        const std::string status = col_text_local(st, 1);
        const int64_t count = sqlite3_column_int64(st, 2);
        const int64_t time_sum = sqlite3_column_int64(st, 3);
        const auto key = std::make_pair(has_plate, plate_id);
        auto it = idx.find(key);
        if (it == idx.end()) {
          BatchPlateState p;
          p.has_plate = has_plate;
          p.plate_id = plate_id;
          p.sort_order = has_plate ? plate_id : 0;
          if (status == "pending" || status == "printing" || status == "completed") p.qty_target += count;
          idx[key] = states.size();
          states.push_back(std::move(p));
          it = idx.find(key);
        } else if (!progress.has_targets) {
          if (status == "pending" || status == "printing" || status == "completed") {
            states[it->second].qty_target += count;
          }
        }
        BatchPlateState &p = states[it->second];
        p.has_source = true;
        if (status == "pending") p.pending += count;
        else if (status == "printing") p.printing += count;
        else if (status == "completed") p.completed += count;
        else if (status == "failed") p.failed += count;
        else if (status == "cancelled") p.cancelled += count;
        else if (status == "skipped") p.skipped += count;
        p.time_seconds += time_sum;
      }
      sqlite3_finalize(st);
    }
  }
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT q.plate_id, "
                           "SUM(COALESCE(l.cost, 0.0) + COALESCE(l.energy_cost, 0.0) + COALESCE(l.wear_cost, 0.0)), "
                           "SUM(l.filament_used_grams) FROM print_log_entries l "
                           "JOIN print_queue q ON q.id = l.queue_item_id WHERE q.batch_id = ?1 GROUP BY q.plate_id;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        const auto key = std::make_pair(col_has_local(st, 0), static_cast<int64_t>(sqlite3_column_int64(st, 0)));
        auto it = idx.find(key);
        if (it == idx.end()) continue;
        BatchPlateState &p = states[it->second];
        p.has_actual = col_has_local(st, 1);
        p.actual = sqlite3_column_double(st, 1);
        const bool has_g = col_has_local(st, 2);
        const double g = sqlite3_column_double(st, 2);
        p.has_grams = has_g && g != 0.0;
        p.grams = p.has_grams ? g : 0.0;
      }
      sqlite3_finalize(st);
    }
  }
  std::stable_sort(states.begin(), states.end(), [](const BatchPlateState &a, const BatchPlateState &b) {
    const int64_t a_sort = a.sort_order;
    const int64_t b_sort = b.sort_order;
    if (a_sort != b_sort) return a_sort < b_sort;
    return (a.has_plate ? a.plate_id : 0) < (b.has_plate ? b.plate_id : 0);
  });
  progress.plates = std::move(states);
  return progress;
}

BatchSummary batch_summary(const BatchProgress &progress) {
  BatchSummary s;
  for (const auto &p : progress.plates) {
    const int64_t dispatched = p.pending + p.printing + p.completed;
    const int64_t remaining = std::max<int64_t>(0, p.qty_target - dispatched);
    s.pending += p.pending;
    s.printing += p.printing;
    s.completed += p.completed;
    s.failed += p.failed;
    s.cancelled += p.cancelled;
    s.skipped += p.skipped;
    s.target += p.qty_target;
    s.remaining += remaining;
    if (p.has_source) s.dispatchable += remaining;
    if (p.has_actual) {
      s.has_actual = true;
      s.actual += p.actual;
      if (p.completed > 0) {
        s.has_est = true;
        s.est += p.actual / static_cast<double>(p.completed) * static_cast<double>(remaining);
      }
    }
    if (p.has_grams) {
      s.has_grams = true;
      s.grams += p.grams;
    }
    s.time_seconds += p.time_seconds;
  }
  s.is_fulfilled = s.target > 0 && s.remaining == 0 && s.pending == 0 && s.printing == 0;
  return s;
}

bool batch_refresh_status_locked(sqlite3 *db, int64_t batch_id) {
  BatchRow row;
  if (!batch_load_row_locked(db, batch_id, &row)) return false;
  if (row.status == "cancelled") return false;
  const BatchProgress progress = batch_progress_locked(db, batch_id);
  const BatchSummary sum = batch_summary(progress);
  auto run = [&](const char *sql) -> bool {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, batch_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
  };
  if (row.status == "active" && sum.is_fulfilled) {
    return run("UPDATE print_batches SET status = 'completed', completed_at = CURRENT_TIMESTAMP WHERE id = ?1;");
  }
  if (row.status == "active" && !progress.has_targets && sum.completed == 0) {
    const bool settled = sum.pending == 0 && sum.printing == 0;
    if (settled && sum.cancelled > 0 && sum.failed == 0 && sum.skipped == 0) {
      return run("UPDATE print_batches SET status = 'cancelled' WHERE id = ?1;");
    }
    if (settled && sum.failed > 0 && sum.skipped == 0) {
      return run("UPDATE print_batches SET status = 'failed' WHERE id = ?1;");
    }
  }
  if (row.status == "failed" && (sum.pending > 0 || sum.printing > 0)) {
    return run("UPDATE print_batches SET status = 'active' WHERE id = ?1;");
  }
  if (row.status == "completed" && !sum.is_fulfilled) {
    return run("UPDATE print_batches SET status = 'active', completed_at = NULL WHERE id = ?1;");
  }
  return false;
}

bool batch_validate_source_locked(sqlite3 *db, bool has_archive, int64_t archive_id, bool has_library,
                                  int64_t library_id, const bam_queue_actor_t *actor, const PrinterScope &scope,
                                  int *err_status, std::string *err_detail) {
  const bool auth = actor != nullptr && actor->auth_enabled;
  const int64_t uid = actor_user_id(actor);
  if (has_archive) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT created_by_id, deleted_at FROM print_archives WHERE id = ?1;", -1, &st,
                           nullptr) != SQLITE_OK) {
      *err_status = 500;
      *err_detail = "Failed to validate archive";
      return false;
    }
    sqlite3_bind_int64(st, 1, archive_id);
    bool found = false, deleted = false, has_owner = false;
    int64_t owner = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
      found = true;
      has_owner = col_has_local(st, 0);
      owner = sqlite3_column_int64(st, 0);
      deleted = col_has_local(st, 1);
    }
    sqlite3_finalize(st);
    if (!found || deleted) {
      *err_status = 404;
      *err_detail = "Archive not found";
      return false;
    }
    if (!archive_in_scope_locked(db, archive_id, scope)) {
      *err_status = 404;
      *err_detail = "Archive not found";
      return false;
    }
    if (auth) {
      const bool owns = uid > 0 && has_owner && owner == uid;
      if (!actor->can_archive_read_all && !owns) {
        *err_status = 404;
        *err_detail = "Archive not found";
        return false;
      }
      if (!(actor->can_archive_reprint_all || (owns && actor->can_archive_reprint_own))) {
        *err_status = 403;
        *err_detail = "Permission archives:reprint_own or archives:reprint_all required";
        return false;
      }
    }
  }
  if (has_library) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT created_by_id, deleted_at FROM library_files WHERE id = ?1;", -1, &st,
                           nullptr) != SQLITE_OK) {
      *err_status = 500;
      *err_detail = "Failed to validate library file";
      return false;
    }
    sqlite3_bind_int64(st, 1, library_id);
    bool found = false, deleted = false, has_owner = false;
    int64_t owner = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
      found = true;
      has_owner = col_has_local(st, 0);
      owner = sqlite3_column_int64(st, 0);
      deleted = col_has_local(st, 1);
    }
    sqlite3_finalize(st);
    if (!found || deleted) {
      *err_status = 404;
      *err_detail = "Library file not found";
      return false;
    }
    if (auth) {
      const bool owns = uid > 0 && has_owner && owner == uid;
      if (!actor->can_library_read_all && !owns) {
        *err_status = 404;
        *err_detail = "Library file not found";
        return false;
      }
    }
  }
  return true;
}

bool batch_load_for_write_locked(sqlite3 *db, int64_t batch_id, const bam_queue_actor_t *actor, BatchRow *out) {
  if (!batch_load_row_locked(db, batch_id, out)) return false;
  if (actor != nullptr && actor->auth_enabled && out->has_created_by &&
      out->created_by != actor_user_id(actor) && !actor->can_queue_update_all) {
    return false;
  }
  return true;
}

void batch_add_nullable_str(cJSON *o, const char *key, bool has, const std::string &v) {
  if (has) cJSON_AddStringToObject(o, key, v.c_str()); else cJSON_AddNullToObject(o, key);
}

cJSON *batch_build_response_locked(sqlite3 *db, const BatchRow &row) {
  const BatchProgress progress = batch_progress_locked(db, row.id);
  const BatchSummary sum = batch_summary(progress);
  std::string username;
  bool has_username = false;
  if (row.has_created_by && row.created_by > 0) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT username FROM users WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, row.created_by);
      if (sqlite3_step(st) == SQLITE_ROW) {
        username = col_text_local(st, 0);
        has_username = true;
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(row.id));
  cJSON_AddStringToObject(o, "name", row.name.c_str());
  if (row.has_archive) cJSON_AddNumberToObject(o, "archive_id", static_cast<double>(row.archive_id));
  else cJSON_AddNullToObject(o, "archive_id");
  if (row.has_library) cJSON_AddNumberToObject(o, "library_file_id", static_cast<double>(row.library_id));
  else cJSON_AddNullToObject(o, "library_file_id");
  cJSON_AddNumberToObject(o, "quantity", static_cast<double>(row.quantity));
  cJSON_AddStringToObject(o, "status", row.status.c_str());
  cJSON_AddStringToObject(o, "created_at", to_iso_z(row.created_at).c_str());
  if (row.completed_at.empty()) cJSON_AddNullToObject(o, "completed_at");
  else cJSON_AddStringToObject(o, "completed_at", to_iso_z(row.completed_at).c_str());
  if (row.has_created_by) cJSON_AddNumberToObject(o, "created_by_id", static_cast<double>(row.created_by));
  else cJSON_AddNullToObject(o, "created_by_id");
  if (has_username) cJSON_AddStringToObject(o, "created_by_username", username.c_str());
  else cJSON_AddNullToObject(o, "created_by_username");
  if (row.has_project) cJSON_AddNumberToObject(o, "project_id", static_cast<double>(row.project_id));
  else cJSON_AddNullToObject(o, "project_id");
  if (row.has_due && !row.due_date.empty()) cJSON_AddStringToObject(o, "due_date", to_iso_z(row.due_date).c_str());
  else cJSON_AddNullToObject(o, "due_date");
  batch_add_nullable_str(o, "notes", row.has_notes, row.notes);
  batch_add_nullable_str(o, "external_source", row.has_ext_source, row.ext_source);
  batch_add_nullable_str(o, "external_ref", row.has_ext_ref, row.ext_ref);
  cJSON_AddNumberToObject(o, "pending_count", static_cast<double>(sum.pending));
  cJSON_AddNumberToObject(o, "printing_count", static_cast<double>(sum.printing));
  cJSON_AddNumberToObject(o, "completed_count", static_cast<double>(sum.completed));
  cJSON_AddNumberToObject(o, "failed_count", static_cast<double>(sum.failed));
  cJSON_AddNumberToObject(o, "cancelled_count", static_cast<double>(sum.cancelled));
  cJSON_AddNumberToObject(o, "skipped_count", static_cast<double>(sum.skipped));
  cJSON_AddBoolToObject(o, "has_targets", progress.has_targets);
  cJSON_AddNumberToObject(o, "target_count", static_cast<double>(sum.target));
  cJSON_AddNumberToObject(o, "remaining_count", static_cast<double>(sum.remaining));
  cJSON_AddNumberToObject(o, "dispatchable_count", static_cast<double>(sum.dispatchable));
  if (sum.has_actual) cJSON_AddNumberToObject(o, "actual_cost", sum.actual);
  else cJSON_AddNullToObject(o, "actual_cost");
  if (sum.has_est) cJSON_AddNumberToObject(o, "estimated_remaining_cost", sum.est);
  else cJSON_AddNullToObject(o, "estimated_remaining_cost");
  if (sum.has_grams) cJSON_AddNumberToObject(o, "filament_used_grams", sum.grams);
  else cJSON_AddNullToObject(o, "filament_used_grams");
  cJSON_AddNumberToObject(o, "print_time_seconds", static_cast<double>(sum.time_seconds));
  cJSON *plates = cJSON_CreateArray();
  for (const auto &p : progress.plates) {
    const int64_t dispatched = p.pending + p.printing + p.completed;
    const int64_t remaining = std::max<int64_t>(0, p.qty_target - dispatched);
    const bool can_dispatch = remaining > 0 && p.has_source;
    const bool has_est = p.completed > 0 && p.has_actual;
    const double est = has_est ? p.actual / static_cast<double>(p.completed) * static_cast<double>(remaining) : 0.0;
    cJSON *po = cJSON_CreateObject();
    if (p.has_plate) cJSON_AddNumberToObject(po, "plate_id", static_cast<double>(p.plate_id));
    else cJSON_AddNullToObject(po, "plate_id");
    batch_add_nullable_str(po, "plate_name", p.has_name, p.plate_name);
    cJSON_AddNumberToObject(po, "quantity_target", static_cast<double>(p.qty_target));
    cJSON_AddNumberToObject(po, "dispatched", static_cast<double>(dispatched));
    cJSON_AddNumberToObject(po, "remaining", static_cast<double>(remaining));
    cJSON_AddNumberToObject(po, "pending_count", static_cast<double>(p.pending));
    cJSON_AddNumberToObject(po, "printing_count", static_cast<double>(p.printing));
    cJSON_AddNumberToObject(po, "completed_count", static_cast<double>(p.completed));
    cJSON_AddNumberToObject(po, "failed_count", static_cast<double>(p.failed));
    cJSON_AddNumberToObject(po, "cancelled_count", static_cast<double>(p.cancelled));
    cJSON_AddNumberToObject(po, "skipped_count", static_cast<double>(p.skipped));
    if (p.has_actual) cJSON_AddNumberToObject(po, "actual_cost", p.actual);
    else cJSON_AddNullToObject(po, "actual_cost");
    if (has_est) cJSON_AddNumberToObject(po, "estimated_remaining_cost", est);
    else cJSON_AddNullToObject(po, "estimated_remaining_cost");
    if (p.has_grams) cJSON_AddNumberToObject(po, "filament_used_grams", p.grams);
    else cJSON_AddNullToObject(po, "filament_used_grams");
    cJSON_AddNumberToObject(po, "print_time_seconds", static_cast<double>(p.time_seconds));
    cJSON_AddBoolToObject(po, "can_dispatch", can_dispatch);
    cJSON_AddItemToArray(plates, po);
  }
  cJSON_AddItemToObject(o, "plates", plates);
  return o;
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
      "CREATE TABLE IF NOT EXISTS print_batches ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL, "
      "archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL, "
      "library_file_id INTEGER REFERENCES library_files (id) ON DELETE SET NULL, "
      "quantity INTEGER DEFAULT 1, status VARCHAR(20) DEFAULT 'active', project_id INTEGER, "
      "due_date DATETIME, notes TEXT, external_source VARCHAR(32), external_ref VARCHAR(255), "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, completed_at DATETIME, "
      "created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL);",
      "CREATE UNIQUE INDEX IF NOT EXISTS uq_print_batches_external ON print_batches (external_source, external_ref);",
      "CREATE TABLE IF NOT EXISTS print_batch_plates ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "batch_id INTEGER NOT NULL REFERENCES print_batches (id) ON DELETE CASCADE, "
      "plate_id INTEGER, plate_name VARCHAR(255), quantity_target INTEGER DEFAULT 1 NOT NULL, "
      "sort_order INTEGER DEFAULT 0 NOT NULL, UNIQUE (batch_id, plate_id));",
      "CREATE INDEX IF NOT EXISTS ix_print_batch_plates_batch_id ON print_batch_plates (batch_id);",
      "CREATE TABLE IF NOT EXISTS print_queue_variants ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, queue_item_id INTEGER NOT NULL REFERENCES print_queue (id) ON DELETE CASCADE, "
      "position INTEGER DEFAULT 0, library_file_id INTEGER NOT NULL REFERENCES library_files (id) ON DELETE CASCADE, "
      "target_model VARCHAR(50) NOT NULL, plate_id INTEGER, ams_mapping TEXT, nozzle_mapping TEXT, "
      "nozzle_rack_choice TEXT, filament_overrides TEXT, required_filament_types TEXT, print_time_seconds INTEGER, "
      "clears_plate BOOLEAN NOT NULL DEFAULT 0, attempt_count INTEGER NOT NULL DEFAULT 0, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_print_queue_variants_queue_item_id ON print_queue_variants (queue_item_id);",
      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '22') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 22 THEN '22' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return ESP_FAIL;
  }
  return ESP_OK;
}

cJSON *bam_queue_list_json(bool has_printer_filter, int64_t printer_id, bool has_target_model_filter,
                           const char *target_model_filter, const char *status_csv, int64_t owner_user_id,
                           const bam_auth_caller_t *caller, int *status) {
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
  {
    const PrinterScope scope = printer_scope_for_caller_locked(caller);
    const std::string scope_clause = printer_scope_sql(scope, "q.printer_id", false);
    if (!scope_clause.empty()) sql += " AND " + scope_clause;
  }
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

cJSON *bam_queue_get_json(int64_t item_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
    return status_error(404, "Queue item not found", status);
  }
  cJSON *o = queue_to_json(q);
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_create_json(const cJSON *body, const bam_queue_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);

  bool ok = true;
  bool present = false;
  bool printer_present_field = false;
  bool preheat_present = false, project_present = false, batch_present = false;
  int64_t archive_id = 0, library_file_id = 0, printer_id = 0, plate_id = 0, quantity = 1, insert_position = 0;
  int64_t preheat_chamber = 0, project_id = 0, batch_id = 0;
  ok = ok && read_int_field(body, "archive_id", &archive_id, &present);
  ok = ok && read_int_field(body, "library_file_id", &library_file_id, &present);
  ok = ok && read_int_field(body, "printer_id", &printer_id, &printer_present_field);
  ok = ok && read_int_field(body, "plate_id", &plate_id, &present);
  ok = ok && read_int_field(body, "quantity", &quantity, &present);
  bool ins_pos_present = false;
  ok = ok && read_int_field(body, "insert_position", &insert_position, &ins_pos_present);
  ok = ok && read_int_field(body, "preheat_chamber_target_override", &preheat_chamber, &preheat_present);
  ok = ok && read_int_field(body, "project_id", &project_id, &project_present);
  ok = ok && read_int_field(body, "batch_id", &batch_id, &batch_present);
  if (!ok) return status_error(422, "Invalid request", status);
  const cJSON *variants_json = field(body, "variants");
  if (variants_json != nullptr && !cJSON_IsNull(variants_json) && !cJSON_IsArray(variants_json)) {
    return status_error(422, "Invalid request", status);
  }
  std::vector<QueueVariantSpec> variant_specs;
  {
    int v_err = 422;
    std::string v_detail = "Invalid request";
    if (!parse_queue_variant_specs(variants_json, &variant_specs, &v_err, &v_detail)) {
      return status_error(v_err, v_detail.c_str(), status);
    }
  }
  const bool is_variants = !variant_specs.empty();
  if (is_variants && printer_present_field && printer_id != 0) {
    return status_error(400, "Cannot specify both printer_id and variants â pick a printer or offer "
                             "alternatives", status);
  }
  if (is_variants && (archive_id != 0 || library_file_id != 0)) {
    return status_error(400, "Cannot combine variants with archive_id or library_file_id â the variants "
                             "are the files", status);
  }
  if (plate_id <= 0) plate_id = 0;  // plate_id 0/absent -> null
  if (archive_id <= 0) archive_id = 0;
  if (library_file_id <= 0) library_file_id = 0;
  if (archive_id == 0 && library_file_id == 0 && !is_variants) {
    return status_error(400, "Either archive_id or library_file_id must be provided", status);
  }
  if (archive_id != 0) library_file_id = 0;  // archive takes precedence when both are sent
  const bool use_library = library_file_id != 0;
  if (project_present) return status_error(404, "Project not found", status);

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
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  if (!has_printer && (!target_model.empty() || is_variants) && !scope_allows_model_target(scope, actor)) {
    return status_error(400, kQueueModelLimitDetail, status);
  }
  std::vector<ResolvedQueueVariant> resolved_variants;

  std::string printer_model;
  bool printer_exists = false;
  if (has_printer) {
    if (!scope_allows_printer_id(scope, printer_id)) {
      return status_error(404, "Printer not found", status);
    }
    if (!printer_lookup_locked(db, printer_id, &printer_model, &printer_exists) || !printer_exists) {
      return status_error(400, "Printer not found", status);
    }
  }
  std::string canonical_model;
  if (is_variants) {
    int v_err = 500;
    std::string v_detail;
    if (!resolve_queue_variants_locked(db, variant_specs, actor, &resolved_variants, &v_err, &v_detail)) {
      return status_error(v_err, v_detail.c_str(), status);
    }
    canonical_model = resolved_variants[0].target_model;
  } else if (!target_model.empty()) {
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
  if (is_variants) {
    sliced_for.clear();
    filament_csv.clear();
    bool any_time = false;
    int64_t min_time = 0;
    for (const auto &rv : resolved_variants) {
      if (!rv.has_time) continue;
      if (!any_time || rv.print_time < min_time) min_time = rv.print_time;
      any_time = true;
    }
    has_cached_time = any_time;
    cached_time = any_time ? min_time : 0;
  } else if (use_library) {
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
    if (!archive_lookup_locked(db, archive_id, &archive) || !archive.exists || archive.deleted ||
        !archive_in_scope_locked(db, archive_id, scope)) {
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
  // Filament scope (#3522): check the source file's filaments against the
  // creator's restricted groups before any queue/batch row is written.
  const int64_t filament_uid = actor_user_id(actor);
  if (filament_uid > 0 && filament_scope_restricted_locked(filament_uid)) {
    std::string blocked_message;
    if (!is_variants) {
      const std::string &source_path = use_library ? lib.file_path : archive.file_path;
      const int src_plate = plate_id > 0 ? static_cast<int>(plate_id) : 0;
      const bool src_has_plate = plate_id > 0;
      std::string src_overrides;
      if ((!target_model.empty() || has_printer) && has_overrides) src_overrides = overrides_json;
      if (!queue_check_filament_source_locked(filament_uid, source_path, src_has_plate, src_plate, src_overrides,
                                              &blocked_message)) {
        return status_error(403, blocked_message.c_str(), status);
      }
    } else {
      for (const auto &rv : resolved_variants) {
        const std::string src_overrides = rv.has_overrides ? rv.overrides : std::string();
        if (!queue_check_filament_source_locked(filament_uid, rv.file_path, rv.has_plate,
                                                static_cast<int>(rv.plate_id), src_overrides, &blocked_message)) {
          return status_error(403, blocked_message.c_str(), status);
        }
      }
    }
  }
  if (!is_variants) {
    const std::string gate_model = !canonical_model.empty() ? canonical_model : printer_model;
    const std::string mismatch = gcode_mismatch_message(sliced_for, gate_model);
    if (!mismatch.empty()) return status_error(400, mismatch.c_str(), status);
  }
  // clears_plate: explicit value wins; otherwise a library file's own flag.
  bool eff_clear_plate = false;
  if (is_variants) {
    bool all_clear = true, switches = false;
    for (const auto &rv : resolved_variants) {
      if (!rv.clears) all_clear = false;
      const bool sent = has_clear_plate ? clear_plate : (rv.has_spec_clears && rv.spec_clears);
      if (sent && !rv.file_clears) switches = true;
    }
    eff_clear_plate = has_clear_plate ? clear_plate : all_clear;
    if (switches && actor != nullptr && actor->auth_enabled && !actor->can_clear_plate) {
      return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
    }
  } else {
    eff_clear_plate = (use_library && !has_clear_plate) ? base_clears_plate : clear_plate;
    if (eff_clear_plate && !base_clears_plate && actor != nullptr && actor->auth_enabled && !actor->can_clear_plate) {
      return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
    }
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
  int64_t use_batch_id = 0;
  if (batch_present) {
    sqlite3_stmt *bs = nullptr;
    bool found = false, has_owner = false;
    int64_t owner = 0;
    std::string bstatus;
    if (sqlite3_prepare_v2(db, "SELECT status, created_by_id FROM print_batches WHERE id = ?1;", -1, &bs, nullptr) !=
        SQLITE_OK) {
      return status_error(500, "Failed to create queue item", status);
    }
    sqlite3_bind_int64(bs, 1, batch_id);
    if (sqlite3_step(bs) == SQLITE_ROW) {
      found = true;
      bstatus = col_text_local(bs, 0);
      has_owner = col_has_local(bs, 1);
      owner = sqlite3_column_int64(bs, 1);
    }
    sqlite3_finalize(bs);
    if (!found || !batch_in_scope_locked(db, batch_id, scope)) {
      return status_error(404, "Batch not found", status);
    }
    if (bstatus != "active" && bstatus != "failed") {
      return status_error(400, "Cannot add items to a non-active batch", status);
    }
    if (actor != nullptr && actor->auth_enabled && has_owner && owner != actor_user_id(actor) &&
        !actor->can_queue_update_all) {
      return status_error(404, "Batch not found", status);
    }
    if (bstatus == "failed") {
      sqlite3_stmt *bu = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE print_batches SET status = 'active' WHERE id = ?1;", -1, &bu, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(bu, 1, batch_id);
        sqlite3_step(bu);
        sqlite3_finalize(bu);
      }
    }
    use_batch_id = batch_id;
  } else if (quantity > 1) {
    std::string base = "Batch";
    if (is_variants) {
      sqlite3_stmt *ls = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT filename, file_metadata FROM library_files WHERE id = ?1;", -1, &ls,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(ls, 1, resolved_variants[0].library_file_id);
        if (sqlite3_step(ls) == SQLITE_ROW) {
          std::string meta = col_text_local(ls, 1);
          std::string pn = todo_metadata_print_name(meta);
          if (!pn.empty()) base = pn;
          else {
            std::string fn = col_text_local(ls, 0);
            if (!fn.empty()) base = fn;
          }
        }
        sqlite3_finalize(ls);
      }
    } else if (use_library) {
      sqlite3_stmt *ls = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT filename, file_metadata FROM library_files WHERE id = ?1;", -1, &ls,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(ls, 1, library_file_id);
        if (sqlite3_step(ls) == SQLITE_ROW) {
          std::string meta = col_text_local(ls, 1);
          std::string pn = todo_metadata_print_name(meta);
          if (!pn.empty()) base = pn;
          else {
            std::string fn = col_text_local(ls, 0);
            if (!fn.empty()) base = fn;
          }
        }
        sqlite3_finalize(ls);
      }
    } else {
      sqlite3_stmt *as = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT print_name, filename FROM print_archives WHERE id = ?1;", -1, &as,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(as, 1, archive_id);
        if (sqlite3_step(as) == SQLITE_ROW) {
          std::string pn = col_text_local(as, 0);
          std::string fn = col_text_local(as, 1);
          if (!pn.empty()) base = pn;
          else if (!fn.empty()) base = fn;
        }
        sqlite3_finalize(as);
      }
    }
    auto erase_all = [](std::string &s, const std::string &needle) {
      if (needle.empty()) return;
      size_t pos = 0;
      while ((pos = s.find(needle, pos)) != std::string::npos) s.erase(pos, needle.size());
    };
    erase_all(base, ".gcode.3mf");
    erase_all(base, ".3mf");
    const std::string bname = base + " \xC3\x97" + std::to_string(quantity);
    sqlite3_stmt *bi = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO print_batches (name, archive_id, library_file_id, quantity, status, "
                               "created_by_id) VALUES (?1, ?2, ?3, ?4, 'active', ?5);", -1, &bi, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to create batch", status);
    }
    sqlite3_bind_text(bi, 1, bname.c_str(), -1, SQLITE_TRANSIENT);
    if (use_library) sqlite3_bind_null(bi, 2); else sqlite3_bind_int64(bi, 2, archive_id);
    if (use_library) sqlite3_bind_int64(bi, 3, library_file_id); else sqlite3_bind_null(bi, 3);
    sqlite3_bind_int64(bi, 4, quantity);
    if (created_by > 0) sqlite3_bind_int64(bi, 5, created_by); else sqlite3_bind_null(bi, 5);
    const bool b_ok = sqlite3_step(bi) == SQLITE_DONE;
    sqlite3_finalize(bi);
    if (!b_ok) return status_error(500, "Failed to create batch", status);
    use_batch_id = sqlite3_last_insert_rowid(db);
  }
  int64_t first_id = 0;
  for (int64_t i = 0; i < quantity; i++) {
    const char *sql =
        "INSERT INTO print_queue (printer_id, target_model, target_location, required_filament_types, archive_id, "
        "library_file_id, position, scheduled_time, manual_start, require_previous_success, auto_off_after, "
        "skip_filament_check, ams_mapping, filament_overrides, plate_id, print_time_seconds, gcode_injection, "
        "bed_levelling, flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, "
        "confirm_outcome, clears_plate, preheat_override, preheat_chamber_target_override, label, status, created_by_id, "
        "batch_id) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,"
        "?25,?26,?27,?28,?29,'pending',?30,?31);";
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
    if (use_batch_id > 0) sqlite3_bind_int64(st, 31, use_batch_id); else sqlite3_bind_null(st, 31);
    const bool inserted = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!inserted) return status_error(500, "Failed to create queue item", status);
    const int64_t item_id = sqlite3_last_insert_rowid(db);
    if (i == 0) first_id = item_id;
    if (is_variants) {
      for (const auto &rv : resolved_variants) {
        sqlite3_stmt *vs = nullptr;
        const char *vsql =
            "INSERT INTO print_queue_variants (queue_item_id, position, library_file_id, target_model, plate_id, "
            "ams_mapping, nozzle_mapping, nozzle_rack_choice, filament_overrides, required_filament_types, "
            "print_time_seconds, clears_plate) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12);";
        if (sqlite3_prepare_v2(db, vsql, -1, &vs, nullptr) != SQLITE_OK) {
          return status_error(500, "Failed to create queue item", status);
        }
        sqlite3_bind_int64(vs, 1, item_id);
        sqlite3_bind_int(vs, 2, rv.position);
        sqlite3_bind_int64(vs, 3, rv.library_file_id);
        sqlite3_bind_text(vs, 4, rv.target_model.c_str(), -1, SQLITE_TRANSIENT);
        if (rv.has_plate) sqlite3_bind_int64(vs, 5, rv.plate_id); else sqlite3_bind_null(vs, 5);
        if (rv.has_ams) sqlite3_bind_text(vs, 6, rv.ams_mapping.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(vs, 6);
        if (rv.has_nozzle) sqlite3_bind_text(vs, 7, rv.nozzle_mapping.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(vs, 7);
        if (rv.has_rack) sqlite3_bind_text(vs, 8, rv.rack_choice.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(vs, 8);
        if (rv.has_overrides) sqlite3_bind_text(vs, 9, rv.overrides.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(vs, 9);
        if (rv.has_required) sqlite3_bind_text(vs, 10, rv.required_types.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(vs, 10);
        if (rv.has_time) sqlite3_bind_int64(vs, 11, rv.print_time); else sqlite3_bind_null(vs, 11);
        sqlite3_bind_int(vs, 12, rv.clears ? 1 : 0);
        const bool vok = sqlite3_step(vs) == SQLITE_DONE;
        sqlite3_finalize(vs);
        if (!vok) return status_error(500, "Failed to create queue item", status);
      }
    }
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
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
    return status_error(404, "Queue item not found", status);
  }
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
    if (!eff_has_printer && !eff_target.empty()) {
      const bool starts_model = q.manual_start && manual_start_present && !manual_start_val;
      const bool releases_model = starts_model || q.has_printer || target_model_present;
      if (releases_model && !scope_allows_model_target(scope, actor)) {
        return status_error(400, kQueueModelLimitDetail, status);
      }
    }
  }
  if (!q.clears_plate && n.clears_plate && actor != nullptr && actor->auth_enabled && !actor->can_clear_plate) {
    return status_error(403, "Setting clears_plate requires printers:clear_plate", status);
  }

  // Validate changed printer / model.
  if (printer_present) {
    if (!scope_allows_printer_id(scope, printer_id)) {
      return status_error(404, "Printer not found", status);
    }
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

  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  std::string bulk_printer_model;
  bool bulk_printer_ok = false;
  if (printer_present) {
    if (!scope_allows_printer_id(scope, new_printer_id)) {
      return status_error(404, "Printer not found", status);
    }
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
    if (fetch_queue_locked(db, id, &q) && scope_allows_printer(scope, q.has_printer, q.printer_id)) {
      items.push_back(q);
    }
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
      {
        const bool new_has_printer = printer_present ? true : (printer_null ? false : q.has_printer);
        const bool new_has_target = q.has_target_model && !q.target_model.empty();
        if (!new_has_printer && new_has_target) {
          const bool starts_model = q.manual_start && manual_start_present && !manual_start;
          if ((starts_model || q.has_printer) && !scope_allows_model_target(scope, actor)) {
            skipped++;
            continue;
          }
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
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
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
      if (!scope_allows_printer(scope, q.has_printer, q.printer_id)) continue;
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
          else if (!archive_in_scope_locked(db, q.archive_id, scope)) allowed = false;
          else if (auth) {
            const bool owns = uid > 0 && has_owner && owner == uid;
            if (!actor->can_archive_read_all && !owns) allowed = false;
            if (allowed && !(actor->can_archive_reprint_all || (owns && actor->can_archive_reprint_own))) allowed = false;
          }
        }
      } else {
        std::vector<int64_t> lfids;
        if (q.has_library_file) lfids.push_back(q.library_file_id);
        {
          sqlite3_stmt *vs = nullptr;
          if (sqlite3_prepare_v2(db, "SELECT library_file_id FROM print_queue_variants WHERE queue_item_id = ?1 "
                                     "ORDER BY position, id;", -1, &vs, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(vs, 1, id);
            while (sqlite3_step(vs) == SQLITE_ROW) lfids.push_back(sqlite3_column_int64(vs, 0));
            sqlite3_finalize(vs);
          }
        }
        for (int64_t lfid : lfids) {
          if (!allowed) break;
          sqlite3_stmt *ls = nullptr;
          if (sqlite3_prepare_v2(db, "SELECT created_by_id, deleted_at FROM library_files WHERE id = ?1;", -1, &ls, nullptr) != SQLITE_OK) { allowed = false; break; }
          sqlite3_bind_int64(ls, 1, lfid);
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
      if (allowed && !scope.unrestricted) {
        bool has_variants = false;
        sqlite3_stmt *vs = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM print_queue_variants WHERE queue_item_id = ?1 LIMIT 1;", -1, &vs,
                               nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(vs, 1, id);
          has_variants = sqlite3_step(vs) == SQLITE_ROW;
          sqlite3_finalize(vs);
        }
        const bool keeps_printer = q.has_printer && q.target_model.empty() && !has_variants;
        if (!keeps_printer && !scope_allows_model_target(scope, actor)) allowed = false;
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
      const int64_t new_id = sqlite3_last_insert_rowid(db);
      {
        sqlite3_stmt *cv = nullptr;
        const char *cv_sql =
            "INSERT INTO print_queue_variants (queue_item_id, position, library_file_id, target_model, plate_id, "
            "ams_mapping, nozzle_mapping, nozzle_rack_choice, filament_overrides, required_filament_types, "
            "print_time_seconds, clears_plate, attempt_count) "
            "SELECT ?1, position, library_file_id, target_model, plate_id, ams_mapping, nozzle_mapping, "
            "nozzle_rack_choice, filament_overrides, required_filament_types, print_time_seconds, clears_plate, 0 "
            "FROM print_queue_variants WHERE queue_item_id = ?2 ORDER BY position, id;";
        if (sqlite3_prepare_v2(db, cv_sql, -1, &cv, nullptr) != SQLITE_OK) { db_ok = false; break; }
        sqlite3_bind_int64(cv, 1, new_id);
        sqlite3_bind_int64(cv, 2, id);
        const bool cv_ok = sqlite3_step(cv) == SQLITE_DONE;
        sqlite3_finalize(cv);
        if (!cv_ok) { db_ok = false; break; }
      }
      created.push_back(new_id);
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


cJSON *bam_queue_resume_printer_json(int64_t printer_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  bool exists = false;
  if (!scope_allows_printer_id(scope, printer_id) ||
      !printer_lookup_locked(db, printer_id, nullptr, &exists) || !exists) {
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

cJSON *bam_queue_resume_model_json(const char *model, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  const std::string raw = model != nullptr ? std::string(model) : std::string();
  std::string norm = normalize_model_name(raw);
  if (norm.empty()) norm = raw;
  std::vector<int64_t> ids;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT id FROM printers WHERE lower(model) = lower(?1) AND is_active = 1 ORDER BY id;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, norm.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(st) == SQLITE_ROW) {
      const int64_t pid = sqlite3_column_int64(st, 0);
      if (scope_allows_printer_id(scope, pid)) ids.push_back(pid);
    }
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
    const PrinterScope scope = printer_scope_for_actor_locked(actor);
    QueueRow q;
    if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
      return status_error(404, "Queue item not found", status);
    }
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
    const PrinterScope scope = printer_scope_for_actor_locked(actor);
    QueueRow q;
    if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
      return status_error(404, "Queue item not found", status);
    }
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
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
    return status_error(404, "Queue item not found", status);
  }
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
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
    return status_error(404, "Queue item not found", status);
  }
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
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  QueueRow q;
  if (!fetch_queue_locked(db, item_id, &q) || !scope_allows_printer(scope, q.has_printer, q.printer_id)) {
    return status_error(404, "Queue item not found", status);
  }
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
  if (!q.has_printer && q.has_target_model && !q.target_model.empty() && !scope_allows_model_target(scope, actor)) {
    return status_error(400, kQueueModelLimitDetail, status);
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

cJSON *bam_queue_reorder_json(const cJSON *body, const bam_auth_caller_t *caller, int *status) {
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
    const PrinterScope scope = printer_scope_for_caller_locked(caller);
    sqlite3_stmt *find = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT printer_id FROM print_queue WHERE id = ?1 AND status = 'pending';", -1,
                           &find, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to reorder queue", status);
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_queue SET position = ?1 WHERE id = ?2 AND status = 'pending';", -1, &st,
                           nullptr) != SQLITE_OK) {
      sqlite3_finalize(find);
      return status_error(500, "Failed to reorder queue", status);
    }
    for (const auto &p : pairs) {
      sqlite3_reset(find);
      sqlite3_bind_int64(find, 1, p.first);
      bool in_scope = false;
      if (sqlite3_step(find) == SQLITE_ROW) {
        const bool has_printer = sqlite3_column_type(find, 0) != SQLITE_NULL;
        const int64_t printer_id = sqlite3_column_int64(find, 0);
        in_scope = scope_allows_printer(scope, has_printer, printer_id);
      }
      if (!in_scope) continue;
      sqlite3_reset(st);
      sqlite3_bind_int64(st, 1, p.second);
      sqlite3_bind_int64(st, 2, p.first);
      sqlite3_step(st);
    }
    sqlite3_finalize(st);
    sqlite3_finalize(find);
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

  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  std::string printer_model;
  bool printer_exists = false;
  std::string canonical_model;
  if (has_printer) {
    if (!scope_allows_printer_id(scope, printer_id)) {
      return status_error(404, "Printer not found", status);
    }
    if (!printer_lookup_locked(db, printer_id, &printer_model, &printer_exists) || !printer_exists) {
      return status_error(400, "Printer not found", status);
    }
  } else {
    if (!scope_allows_model_target(scope, actor)) {
      return status_error(400, kQueueModelLimitDetail, status);
    }
    if (!target_model_norm.empty()) {
      if (!active_printer_model_locked(db, target_model_norm, &canonical_model)) {
        return status_error(400, ("No active printers for model: " + target_model_norm).c_str(), status);
      }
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
                              int64_t limit, int64_t offset, int64_t owner_user_id,
                              const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  const HistoryWhere hist = build_history_where(has_printer_filter, printer_id, status_filter, location, label,
                                                owner_user_id, scope);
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
    const HistoryWhere locq = build_history_where(false, 0, nullptr, nullptr, nullptr, owner_user_id, scope);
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
                                    const char *location, const char *label, int64_t owner_user_id,
                                    const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  const HistoryWhere hist = build_history_where(has_printer_filter, printer_id, status_filter, location, label,
                                                owner_user_id, scope);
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
                           bool can_start_unreviewed, int64_t actor_user_id,
                           const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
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
        if (!scope_allows_printer_id(scope, p.id)) continue;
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
    {
      const std::string scope_clause = printer_scope_sql(scope, "q.printer_id", false);
      if (!scope_clause.empty()) sql += " AND " + scope_clause;
    }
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
        if (!has_printer && !target_model.empty() && !scope.unrestricted && caller != nullptr &&
            caller->via_api_key) {
          job.can_start = false;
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


cJSON *bam_queue_batches_list_json(const char *status_filter, const char *external_source, const char *external_ref,
                                   int64_t owner_user_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  if (owner_user_id < 0) {
    if (status != nullptr) *status = 200;
    return arr;
  }
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    cJSON_Delete(arr);
    return status_error(503, kStorageNotReadyDetail, status);
  }
  std::string sql =
      "SELECT b.id FROM print_batches b WHERE "
      "(EXISTS (SELECT 1 FROM print_queue q WHERE q.batch_id = b.id) OR "
      "EXISTS (SELECT 1 FROM print_batch_plates p WHERE p.batch_id = b.id))";
  std::vector<std::string> binds;
  if (status_filter != nullptr && status_filter[0] != '\0') {
    sql += " AND b.status = ?";
    binds.emplace_back(status_filter);
  }
  if (external_source != nullptr) {
    sql += " AND b.external_source = ?";
    binds.emplace_back(external_source);
  }
  if (external_ref != nullptr) {
    sql += " AND b.external_ref = ?";
    binds.emplace_back(external_ref);
  }
  if (owner_user_id > 0) sql += " AND b.created_by_id = " + std::to_string(owner_user_id);
  {
    const PrinterScope scope = printer_scope_for_caller_locked(caller);
    if (!scope.unrestricted) {
      if (scope.ids.empty()) {
        sql += " AND NOT EXISTS (SELECT 1 FROM print_queue q2 WHERE q2.batch_id = b.id "
               "AND q2.printer_id IS NOT NULL)";
      } else {
        sql += " AND NOT EXISTS (SELECT 1 FROM print_queue q2 WHERE q2.batch_id = b.id "
               "AND q2.printer_id IS NOT NULL AND q2.printer_id NOT IN " + printer_scope_in_list(scope) + ")";
      }
    }
  }
  sql += " ORDER BY b.created_at DESC, b.id DESC;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
    for (size_t i = 0; i < binds.size(); i++) {
      sqlite3_bind_text(st, static_cast<int>(i + 1), binds[i].c_str(), -1, SQLITE_TRANSIENT);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      const int64_t id = sqlite3_column_int64(st, 0);
      BatchRow row;
      if (batch_load_row_locked(db, id, &row)) {
        cJSON *resp = batch_build_response_locked(db, row);
        if (resp != nullptr) cJSON_AddItemToArray(arr, resp);
      }
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_queue_batch_get_json(int64_t batch_id, int64_t owner_user_id, const bam_auth_caller_t *caller,
                                int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  BatchRow row;
  if (!batch_load_row_locked(db, batch_id, &row) || !batch_in_scope_locked(db, batch_id, scope)) {
    return status_error(404, "Batch not found", status);
  }
  if (owner_user_id < 0 || (owner_user_id > 0 && (!row.has_created_by || row.created_by != owner_user_id))) {
    return status_error(404, "Batch not found", status);
  }
  cJSON *resp = batch_build_response_locked(db, row);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_queue_batch_create_json(const cJSON *body, const bam_queue_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  const cJSON *name_j = field(body, "name");
  if (name_j == nullptr || !cJSON_IsString(name_j) || name_j->valuestring == nullptr) {
    return status_error(422, "Invalid request", status);
  }
  std::string name = trim_copy_local(name_j->valuestring);
  if (name.empty()) return status_error(400, "Batch name is required", status);
  if (name.size() > 255) name.resize(255);
  int64_t archive_id = 0, library_id = 0, project_id = 0;
  bool archive_present = false, library_present = false, project_present = false;
  bool ok = read_int_field(body, "archive_id", &archive_id, &archive_present);
  ok = ok && read_int_field(body, "library_file_id", &library_id, &library_present);
  ok = ok && read_int_field(body, "project_id", &project_id, &project_present);
  if (!ok) return status_error(422, "Invalid request", status);
  const bool has_archive = archive_present && archive_id != 0;
  const bool has_library = library_present && library_id != 0;
  std::vector<int64_t> item_ids;
  const cJSON *items_j = field(body, "item_ids");
  if (items_j != nullptr && !cJSON_IsNull(items_j)) {
    if (!cJSON_IsArray(items_j)) return status_error(422, "Invalid request", status);
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, items_j) {
      if (!is_int_json(it)) return status_error(422, "Invalid request", status);
      item_ids.push_back(static_cast<int64_t>(it->valuedouble));
    }
  }
  std::vector<BatchTarget> targets;
  const cJSON *plates_j = field(body, "plates");
  const bool plates_present = plates_j != nullptr && !cJSON_IsNull(plates_j);
  if (plates_present) {
    int err_st = 422;
    std::string err;
    if (!batch_parse_plates(plates_j, &targets, &err_st, &err)) {
      return status_error(err_st, err.c_str(), status);
    }
  }
  bool has_notes = false;
  std::string notes;
  const cJSON *notes_j = field(body, "notes");
  if (notes_j != nullptr && !cJSON_IsNull(notes_j)) {
    if (!cJSON_IsString(notes_j) || notes_j->valuestring == nullptr) {
      return status_error(422, "Invalid request", status);
    }
    has_notes = true;
    notes = notes_j->valuestring;
  }
  bool has_due = false;
  std::string due_date;
  const cJSON *due_j = field(body, "due_date");
  if (due_j != nullptr && !cJSON_IsNull(due_j)) {
    if (!cJSON_IsString(due_j) || due_j->valuestring == nullptr ||
        !parse_scheduled_time(due_j->valuestring, &due_date)) {
      return status_error(422, "Invalid request", status);
    }
    has_due = true;
  }
  bool has_ext_source = false, has_ext_ref = false;
  std::string ext_source, ext_ref;
  const cJSON *es_j = field(body, "external_source");
  if (es_j != nullptr && !cJSON_IsNull(es_j)) {
    if (!cJSON_IsString(es_j) || es_j->valuestring == nullptr) {
      return status_error(422, "Invalid request", status);
    }
    ext_source = es_j->valuestring;
    if (ext_source.empty() || ext_source.size() > 32) return status_error(422, "Invalid request", status);
    for (char c : ext_source) {
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
        return status_error(422, "Invalid request", status);
      }
    }
    has_ext_source = true;
  }
  const cJSON *er_j = field(body, "external_ref");
  if (er_j != nullptr && !cJSON_IsNull(er_j)) {
    if (!cJSON_IsString(er_j) || er_j->valuestring == nullptr) {
      return status_error(422, "Invalid request", status);
    }
    ext_ref = er_j->valuestring;
    if (ext_ref.empty() || ext_ref.size() > 255) return status_error(422, "Invalid request", status);
    has_ext_ref = true;
  }
  if (has_ext_source != has_ext_ref) return status_error(422, "Invalid request", status);
  if (project_present) return status_error(404, "Project not found", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  int src_status = 500;
  std::string src_detail;
  if (!batch_validate_source_locked(db, has_archive, archive_id, has_library, library_id, actor, scope, &src_status,
                                    &src_detail)) {
    return status_error(src_status, src_detail.c_str(), status);
  }
  if (has_ext_source) {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id FROM print_batches WHERE external_source = ?1 AND external_ref = ?2 LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, ext_source.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, ext_ref.c_str(), -1, SQLITE_TRANSIENT);
      const bool exists = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
      if (exists) {
        return status_error(409, "A batch for this external_source and external_ref already exists", status);
      }
    }
  }
  uint64_t quantity = item_ids.empty() ? 1 : item_ids.size();
  const int64_t created_by = actor_user_id(actor);
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to create batch", status);
  }
  auto fail = [&](const char *detail) -> cJSON * {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    return status_error(500, detail, status);
  };
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "INSERT INTO print_batches (name, archive_id, library_file_id, quantity, status, project_id, "
                         "due_date, notes, external_source, external_ref, created_by_id) "
                         "VALUES (?1, ?2, ?3, ?4, 'active', NULL, ?5, ?6, ?7, ?8, ?9);",
                         -1, &st, nullptr) != SQLITE_OK) {
    return fail("Failed to create batch");
  }
  sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
  if (has_archive) sqlite3_bind_int64(st, 2, archive_id); else sqlite3_bind_null(st, 2);
  if (has_library) sqlite3_bind_int64(st, 3, library_id); else sqlite3_bind_null(st, 3);
  sqlite3_bind_int64(st, 4, static_cast<int64_t>(quantity));
  if (has_due) sqlite3_bind_text(st, 5, due_date.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 5);
  if (has_notes) sqlite3_bind_text(st, 6, notes.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 6);
  if (has_ext_source) sqlite3_bind_text(st, 7, ext_source.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 7);
  if (has_ext_ref) sqlite3_bind_text(st, 8, ext_ref.c_str(), -1, SQLITE_TRANSIENT); else sqlite3_bind_null(st, 8);
  if (created_by > 0) sqlite3_bind_int64(st, 9, created_by); else sqlite3_bind_null(st, 9);
  const bool ins_ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  if (!ins_ok) return fail("Failed to create batch");
  const int64_t batch_id = sqlite3_last_insert_rowid(db);
  if (plates_present) {
    int64_t sum_qty = 0;
    for (const auto &target : targets) {
      sqlite3_stmt *ps = nullptr;
      if (sqlite3_prepare_v2(db,
                             "INSERT INTO print_batch_plates (batch_id, plate_id, plate_name, quantity_target, "
                             "sort_order) VALUES (?1, ?2, ?3, ?4, ?5);",
                             -1, &ps, nullptr) != SQLITE_OK) {
        return fail("Failed to create batch");
      }
      sqlite3_bind_int64(ps, 1, batch_id);
      if (target.has_plate) sqlite3_bind_int64(ps, 2, target.plate_id); else sqlite3_bind_null(ps, 2);
      if (target.has_name) sqlite3_bind_text(ps, 3, target.plate_name.c_str(), -1, SQLITE_TRANSIENT);
      else sqlite3_bind_null(ps, 3);
      sqlite3_bind_int64(ps, 4, target.qty);
      sqlite3_bind_int64(ps, 5, target.sort_order);
      const bool p_ok = sqlite3_step(ps) == SQLITE_DONE;
      sqlite3_finalize(ps);
      if (!p_ok) return fail("Failed to create batch");
      sum_qty += target.qty;
    }
    quantity = static_cast<uint64_t>(std::max<int64_t>(1, sum_qty));
    sqlite3_stmt *us = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_batches SET quantity = ?1 WHERE id = ?2;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, static_cast<int64_t>(quantity));
      sqlite3_bind_int64(us, 2, batch_id);
      sqlite3_step(us);
      sqlite3_finalize(us);
    }
  }
  if (!item_ids.empty()) {
    int64_t assigned = 0;
    std::set<int64_t> seen_ids;
    const bool auth = actor != nullptr && actor->auth_enabled;
    const bool can_all = actor != nullptr && actor->can_queue_update_all;
    const int64_t uid = actor_user_id(actor);
    for (int64_t item_id : item_ids) {
      if (!seen_ids.insert(item_id).second) continue;
      sqlite3_stmt *qs = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT status, batch_id, created_by_id, printer_id FROM print_queue WHERE id = ?1;",
                             -1, &qs, nullptr) != SQLITE_OK) {
        return fail("Failed to create batch");
      }
      sqlite3_bind_int64(qs, 1, item_id);
      bool eligible = false;
      if (sqlite3_step(qs) == SQLITE_ROW) {
        const std::string stt = col_text_local(qs, 0);
        const bool has_batch = col_has_local(qs, 1);
        const bool has_creator = col_has_local(qs, 2);
        const int64_t creator = sqlite3_column_int64(qs, 2);
        const bool has_printer = col_has_local(qs, 3);
        const int64_t item_printer_id = sqlite3_column_int64(qs, 3);
        eligible = stt == "pending" && !has_batch;
        if (eligible && !scope_allows_printer(scope, has_printer, item_printer_id)) eligible = false;
        if (eligible && auth && !can_all && (!has_creator || creator != uid)) eligible = false;
      }
      sqlite3_finalize(qs);
      if (!eligible) continue;
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE print_queue SET batch_id = ?1 WHERE id = ?2;", -1, &up, nullptr) !=
          SQLITE_OK) {
        return fail("Failed to create batch");
      }
      sqlite3_bind_int64(up, 1, batch_id);
      sqlite3_bind_int64(up, 2, item_id);
      const bool up_ok = sqlite3_step(up) == SQLITE_DONE;
      sqlite3_finalize(up);
      if (!up_ok) return fail("Failed to create batch");
      assigned++;
    }
    sqlite3_stmt *us = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_batches SET quantity = ?1 WHERE id = ?2;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, std::max<int64_t>(1, assigned));
      sqlite3_bind_int64(us, 2, batch_id);
      sqlite3_step(us);
      sqlite3_finalize(us);
    }
  }
  if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    return status_error(500, "Failed to create batch", status);
  }
  BatchRow row;
  if (!batch_load_row_locked(db, batch_id, &row)) return status_error(500, "Failed to create batch", status);
  cJSON *resp = batch_build_response_locked(db, row);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_queue_batch_update_json(int64_t batch_id, const cJSON *body, const bam_queue_actor_t *actor,
                                   int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  BatchRow row;
  if (!batch_load_for_write_locked(db, batch_id, actor, &row) || !batch_in_scope_locked(db, batch_id, scope)) {
    return status_error(404, "Batch not found", status);
  }
  bool has_name = false, has_status = false, has_proj = false, proj_null = false, has_due = false, due_null = false;
  bool has_notes = false, notes_null = false, plates_present = false;
  std::string name, new_status, due, notes;
  int64_t project_id = 0;
  const cJSON *j = nullptr;
  j = field(body, "name");
  if (j != nullptr && !cJSON_IsNull(j)) {
    if (!cJSON_IsString(j) || j->valuestring == nullptr) return status_error(422, "Invalid request", status);
    name = trim_copy_local(j->valuestring);
    if (name.empty()) return status_error(400, "Batch name is required", status);
    if (name.size() > 255) name.resize(255);
    has_name = true;
  }
  j = field(body, "status");
  if (j != nullptr && !cJSON_IsNull(j)) {
    if (!cJSON_IsString(j) || j->valuestring == nullptr) return status_error(422, "Invalid request", status);
    new_status = j->valuestring;
    if (new_status != "active" && new_status != "cancelled") {
      return status_error(422, "Invalid request", status);
    }
    has_status = true;
  }
  j = field(body, "project_id");
  if (j != nullptr) {
    if (cJSON_IsNull(j)) {
      has_proj = true;
      proj_null = true;
    } else {
      if (!is_int_json(j)) return status_error(422, "Invalid request", status);
      project_id = static_cast<int64_t>(j->valuedouble);
      return status_error(404, "Project not found", status);
    }
  }
  j = field(body, "due_date");
  if (j != nullptr) {
    if (cJSON_IsNull(j)) {
      has_due = true;
      due_null = true;
    } else {
      if (!cJSON_IsString(j) || j->valuestring == nullptr || !parse_scheduled_time(j->valuestring, &due)) {
        return status_error(422, "Invalid request", status);
      }
      has_due = true;
    }
  }
  j = field(body, "notes");
  if (j != nullptr) {
    if (cJSON_IsNull(j)) {
      has_notes = true;
      notes_null = true;
    } else {
      if (!cJSON_IsString(j) || j->valuestring == nullptr) return status_error(422, "Invalid request", status);
      has_notes = true;
      notes = j->valuestring;
    }
  }
  std::vector<BatchTarget> targets;
  j = field(body, "plates");
  if (j != nullptr && !cJSON_IsNull(j)) {
    int err_st = 422;
    std::string err;
    if (!batch_parse_plates(j, &targets, &err_st, &err)) return status_error(err_st, err.c_str(), status);
    plates_present = true;
  }
  if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to update batch", status);
  }
  auto rollback = [&]() { sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr); };
  auto run_one = [&](const char *sql, const std::string *text, int64_t num, bool null_num) -> bool {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    if (text != nullptr) sqlite3_bind_text(st, 1, text->c_str(), -1, SQLITE_TRANSIENT);
    else if (null_num) sqlite3_bind_null(st, 1);
    else sqlite3_bind_int64(st, 1, num);
    sqlite3_bind_int64(st, 2, batch_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
  };
  if (has_name && !run_one("UPDATE print_batches SET name = ?1 WHERE id = ?2;", &name, 0, false)) {
    rollback();
    return status_error(500, "Failed to update batch", status);
  }
  if (has_status && !run_one("UPDATE print_batches SET status = ?1 WHERE id = ?2;", &new_status, 0, false)) {
    rollback();
    return status_error(500, "Failed to update batch", status);
  }
  if (has_proj && !run_one(proj_null ? "UPDATE print_batches SET project_id = NULL WHERE id = ?2;"
                                     : "UPDATE print_batches SET project_id = ?1 WHERE id = ?2;",
                           nullptr, project_id, true)) {
    rollback();
    return status_error(500, "Failed to update batch", status);
  }
  if (has_due && !run_one(due_null ? "UPDATE print_batches SET due_date = NULL WHERE id = ?2;"
                                   : "UPDATE print_batches SET due_date = ?1 WHERE id = ?2;",
                          due_null ? nullptr : &due, 0, true)) {
    rollback();
    return status_error(500, "Failed to update batch", status);
  }
  if (has_notes && !run_one(notes_null ? "UPDATE print_batches SET notes = NULL WHERE id = ?2;"
                                       : "UPDATE print_batches SET notes = ?1 WHERE id = ?2;",
                            notes_null ? nullptr : &notes, 0, true)) {
    rollback();
    return status_error(500, "Failed to update batch", status);
  }
  if (plates_present) {
    struct Existing { bool has_plate = false; int64_t plate_id = 0; bool has_name = false; std::string plate_name; bool used = false; };
    std::vector<Existing> existing;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT plate_id, plate_name FROM print_batch_plates WHERE batch_id = ?1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        Existing e;
        e.has_plate = col_has_local(st, 0);
        e.plate_id = sqlite3_column_int64(st, 0);
        e.has_name = col_has_local(st, 1);
        e.plate_name = e.has_name ? col_text_local(st, 1) : "";
        existing.push_back(std::move(e));
      }
      sqlite3_finalize(st);
    }
    int64_t sum_qty = 0;
    for (const auto &target : targets) {
      sum_qty += target.qty;
      int found = -1;
      for (size_t i = 0; i < existing.size(); i++) {
        if (!existing[i].used && existing[i].has_plate == target.has_plate &&
            (!target.has_plate || existing[i].plate_id == target.plate_id)) {
          found = static_cast<int>(i);
          break;
        }
      }
      if (found >= 0) {
        Existing &e = existing[static_cast<size_t>(found)];
        e.used = true;
        const bool new_has_name = target.has_name || e.has_name;
        const std::string new_name = target.has_name ? target.plate_name : e.plate_name;
        sqlite3_stmt *up = nullptr;
        if (sqlite3_prepare_v2(db,
                               "UPDATE print_batch_plates SET plate_name = ?1, quantity_target = ?2, sort_order = ?3 "
                               "WHERE batch_id = ?4 AND plate_id IS ?5;",
                               -1, &up, nullptr) != SQLITE_OK) {
          rollback();
          return status_error(500, "Failed to update batch", status);
        }
        if (new_has_name) sqlite3_bind_text(up, 1, new_name.c_str(), -1, SQLITE_TRANSIENT);
        else sqlite3_bind_null(up, 1);
        sqlite3_bind_int64(up, 2, target.qty);
        sqlite3_bind_int64(up, 3, target.sort_order);
        sqlite3_bind_int64(up, 4, batch_id);
        if (target.has_plate) sqlite3_bind_int64(up, 5, target.plate_id); else sqlite3_bind_null(up, 5);
        const bool ok = sqlite3_step(up) == SQLITE_DONE;
        sqlite3_finalize(up);
        if (!ok) {
          rollback();
          return status_error(500, "Failed to update batch", status);
        }
      } else {
        sqlite3_stmt *in = nullptr;
        if (sqlite3_prepare_v2(db,
                               "INSERT INTO print_batch_plates (batch_id, plate_id, plate_name, quantity_target, "
                               "sort_order) VALUES (?1, ?2, ?3, ?4, ?5);",
                               -1, &in, nullptr) != SQLITE_OK) {
          rollback();
          return status_error(500, "Failed to update batch", status);
        }
        sqlite3_bind_int64(in, 1, batch_id);
        if (target.has_plate) sqlite3_bind_int64(in, 2, target.plate_id); else sqlite3_bind_null(in, 2);
        if (target.has_name) sqlite3_bind_text(in, 3, target.plate_name.c_str(), -1, SQLITE_TRANSIENT);
        else sqlite3_bind_null(in, 3);
        sqlite3_bind_int64(in, 4, target.qty);
        sqlite3_bind_int64(in, 5, target.sort_order);
        const bool ok = sqlite3_step(in) == SQLITE_DONE;
        sqlite3_finalize(in);
        if (!ok) {
          rollback();
          return status_error(500, "Failed to update batch", status);
        }
      }
    }
    for (const auto &e : existing) {
      if (e.used) continue;
      sqlite3_stmt *del = nullptr;
      if (sqlite3_prepare_v2(db, "DELETE FROM print_batch_plates WHERE batch_id = ?1 AND plate_id IS ?2;", -1, &del,
                             nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(del, 1, batch_id);
        if (e.has_plate) sqlite3_bind_int64(del, 2, e.plate_id); else sqlite3_bind_null(del, 2);
        sqlite3_step(del);
        sqlite3_finalize(del);
      }
    }
    sqlite3_stmt *us = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_batches SET quantity = ?1 WHERE id = ?2;", -1, &us, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(us, 1, std::max<int64_t>(1, sum_qty));
      sqlite3_bind_int64(us, 2, batch_id);
      sqlite3_step(us);
      sqlite3_finalize(us);
    }
  }
  batch_refresh_status_locked(db, batch_id);
  if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
    rollback();
    return status_error(500, "Failed to update batch", status);
  }
  BatchRow updated;
  if (!batch_load_row_locked(db, batch_id, &updated)) return status_error(500, "Failed to update batch", status);
  cJSON *resp = batch_build_response_locked(db, updated);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

cJSON *bam_queue_batch_delete_json(int64_t batch_id, const bam_auth_caller_t *caller, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_caller_locked(caller);
  BatchRow row;
  if (!batch_load_row_locked(db, batch_id, &row) || !batch_in_scope_locked(db, batch_id, scope)) {
    return status_error(404, "Batch not found", status);
  }
  sqlite3_stmt *st = nullptr;
  int cancelled = 0;
  if (sqlite3_prepare_v2(db,
                         "UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP "
                         "WHERE batch_id = ?1 AND status = 'pending';",
                         -1, &st, nullptr) != SQLITE_OK) {
    return status_error(500, "Failed to cancel batch", status);
  }
  sqlite3_bind_int64(st, 1, batch_id);
  if (sqlite3_step(st) == SQLITE_DONE) cancelled = sqlite3_changes(db);
  sqlite3_finalize(st);
  if (sqlite3_prepare_v2(db, "UPDATE print_batches SET status = 'cancelled' WHERE id = ?1;", -1, &st, nullptr) ==
      SQLITE_OK) {
    sqlite3_bind_int64(st, 1, batch_id);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  const std::string msg = "Batch cancelled, " + std::to_string(cancelled) + " pending items cancelled";
  cJSON_AddStringToObject(o, "message", msg.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_batch_ungroup_json(int64_t batch_id, const bam_queue_actor_t *actor, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  BatchRow row;
  if (!batch_load_row_locked(db, batch_id, &row) || !batch_in_scope_locked(db, batch_id, scope)) {
    return status_error(404, "Batch not found", status);
  }
  const bool auth = actor != nullptr && actor->auth_enabled;
  const bool can_all = !auth || actor->can_queue_update_all;
  const int64_t uid = actor_user_id(actor);
  if (!can_all && (!row.has_created_by || row.created_by != uid)) {
    return status_error(404, "Batch not found", status);
  }
  std::vector<std::pair<int64_t, bool>> items;
  std::vector<int64_t> owners;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, created_by_id FROM print_queue WHERE batch_id = ?1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) {
        items.emplace_back(sqlite3_column_int64(st, 0), col_has_local(st, 1));
        owners.push_back(col_has_local(st, 1) ? sqlite3_column_int64(st, 1) : 0);
      }
      sqlite3_finalize(st);
    }
  }
  int ungrouped = 0;
  int remaining = 0;
  for (size_t i = 0; i < items.size(); i++) {
    if (!can_all && (!items[i].second || owners[i] != uid)) {
      remaining++;
      continue;
    }
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE print_queue SET batch_id = NULL WHERE id = ?1;", -1, &up, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(up, 1, items[i].first);
      sqlite3_step(up);
      sqlite3_finalize(up);
    }
    ungrouped++;
  }
  if (remaining == 0) {
    for (const char *sql : {"DELETE FROM print_batch_plates WHERE batch_id = ?1;",
                            "DELETE FROM print_batches WHERE id = ?1;"}) {
      sqlite3_stmt *del = nullptr;
      if (sqlite3_prepare_v2(db, sql, -1, &del, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(del, 1, batch_id);
        sqlite3_step(del);
        sqlite3_finalize(del);
      }
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "ungrouped_count", ungrouped);
  const std::string msg = "Ungrouped " + std::to_string(ungrouped) + " item(s)";
  cJSON_AddStringToObject(o, "message", msg.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_queue_batch_dispatch_json(int64_t batch_id, const cJSON *body, const bam_queue_actor_t *actor,
                                     int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return status_error(503, kStorageNotReadyDetail, status);
  if (body == nullptr || !cJSON_IsObject(body)) return status_error(422, "Invalid request", status);
  int64_t plate_filter = 0;
  bool plate_filter_present = false;
  bool only_plate = false;
  int64_t limit = 0;
  bool limit_present = false;
  if (!read_int_field(body, "plate_id", &plate_filter, &plate_filter_present)) {
    return status_error(422, "Invalid request", status);
  }
  if (!read_bool_field(body, "only_plate", &only_plate, nullptr, nullptr)) {
    return status_error(422, "Invalid request", status);
  }
  if (!read_int_field(body, "limit", &limit, &limit_present)) {
    return status_error(422, "Invalid request", status);
  }
  if (limit_present && (limit < 1 || limit > 999)) return status_error(422, "Invalid request", status);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return status_error(503, kStorageNotReadyDetail, status);
  const PrinterScope scope = printer_scope_for_actor_locked(actor);
  BatchRow row;
  if (!batch_load_for_write_locked(db, batch_id, actor, &row) || !batch_in_scope_locked(db, batch_id, scope)) {
    return status_error(404, "Batch not found", status);
  }
  if (row.status == "cancelled") return status_error(400, "Cannot dispatch a cancelled batch", status);
  {
    std::vector<int64_t> archive_ids;
    std::vector<int64_t> library_ids;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT DISTINCT archive_id FROM print_queue WHERE batch_id = ?1 AND archive_id IS NOT NULL;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) archive_ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "SELECT DISTINCT library_file_id FROM print_queue WHERE batch_id = ?1 AND library_file_id IS NOT NULL;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, batch_id);
      while (sqlite3_step(st) == SQLITE_ROW) library_ids.push_back(sqlite3_column_int64(st, 0));
      sqlite3_finalize(st);
    }
    for (int64_t archive_id : archive_ids) {
      bool exists_active = false;
      sqlite3_stmt *as = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT deleted_at FROM print_archives WHERE id = ?1;", -1, &as, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(as, 1, archive_id);
        if (sqlite3_step(as) == SQLITE_ROW) exists_active = !col_has_local(as, 0);
        sqlite3_finalize(as);
      }
      if (!exists_active) continue;
      int err_st = 500;
      std::string err_detail;
      if (!batch_validate_source_locked(db, true, archive_id, false, 0, actor, scope, &err_st, &err_detail)) {
        return status_error(err_st, err_detail.c_str(), status);
      }
    }
    for (int64_t library_id : library_ids) {
      int err_st = 500;
      std::string err_detail;
      if (!batch_validate_source_locked(db, false, 0, true, library_id, actor, scope, &err_st, &err_detail)) {
        return status_error(err_st, err_detail.c_str(), status);
      }
    }
  }
  const BatchProgress progress = batch_progress_locked(db, batch_id);
  if (progress.has_targets) {
    if (sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
      return status_error(500, "Failed to dispatch batch", status);
    }
    std::vector<BatchPlateState> stranded;
    int created = 0;
    std::vector<int64_t> created_ids;
    const bool review = review_required_for(actor);
    const int64_t dispatcher_uid = actor_user_id(actor);
    for (const auto &plate : progress.plates) {
      const int64_t dispatched = plate.pending + plate.printing + plate.completed;
      const int64_t remaining = std::max<int64_t>(0, plate.qty_target - dispatched);
      if (remaining <= 0) continue;
      if (only_plate) {
        if (plate.has_plate != plate_filter_present ||
            (plate.has_plate && plate.plate_id != plate_filter)) {
          continue;
        }
      }
      if (limit_present && created >= limit) break;
      int64_t source_id = 0;
      bool has_source_id = false;
      {
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id FROM print_queue WHERE batch_id = ?1 AND plate_id IS ?2 "
                                   "ORDER BY id DESC LIMIT 1;",
                               -1, &st, nullptr) == SQLITE_OK) {
          sqlite3_bind_int64(st, 1, batch_id);
          if (plate.has_plate) sqlite3_bind_int64(st, 2, plate.plate_id); else sqlite3_bind_null(st, 2);
          if (sqlite3_step(st) == SQLITE_ROW) {
            source_id = sqlite3_column_int64(st, 0);
            has_source_id = true;
          }
          sqlite3_finalize(st);
        }
      }
      if (!has_source_id) {
        stranded.push_back(plate);
        continue;
      }
      int64_t wanted = remaining;
      if (limit_present) wanted = std::min(wanted, limit - created);
      int64_t max_pos = 0;
      {
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(position), 0) FROM print_queue WHERE status = 'pending';", -1,
                               &st, nullptr) == SQLITE_OK) {
          if (sqlite3_step(st) == SQLITE_ROW) max_pos = sqlite3_column_int64(st, 0);
          sqlite3_finalize(st);
        }
      }
      int64_t position = max_pos + 1;
      for (int64_t k = 0; k < wanted; k++) {
        sqlite3_stmt *ins = nullptr;
        const char *sql =
            "INSERT INTO print_queue (printer_id, target_model, target_location, required_filament_types, archive_id, "
            "library_file_id, cost_center_id, estimated_cost, project_id, batch_id, position, manual_start, "
            "require_previous_success, auto_off_after, skip_filament_check, ams_mapping, slicer_ams_mapping, "
            "filament_overrides, plate_id, print_time_seconds, gcode_injection, bed_levelling, flow_cali, "
            "vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, clears_plate, "
            "preheat_override, preheat_chamber_target_override, label, status, created_by_id) "
            "SELECT CASE WHEN printer_id IS NOT NULL AND target_model IS NOT NULL THEN NULL ELSE printer_id END, "
            "target_model, target_location, required_filament_types, archive_id, library_file_id, cost_center_id, "
            "estimated_cost, project_id, ?1, ?2, CASE WHEN ?3 = 1 THEN 1 ELSE manual_start END, "
            "require_previous_success, auto_off_after, "
            "CASE WHEN printer_id IS NOT NULL AND target_model IS NOT NULL THEN 0 ELSE skip_filament_check END, "
            "CASE WHEN printer_id IS NOT NULL AND target_model IS NOT NULL THEN NULL ELSE ams_mapping END, "
            "slicer_ams_mapping, filament_overrides, plate_id, print_time_seconds, gcode_injection, bed_levelling, "
            "flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, "
            "clears_plate, preheat_override, preheat_chamber_target_override, label, 'pending', "
            "COALESCE(?4, created_by_id) FROM print_queue WHERE id = ?5;";
        if (sqlite3_prepare_v2(db, sql, -1, &ins, nullptr) != SQLITE_OK) {
          sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
          return status_error(500, "Failed to dispatch batch", status);
        }
        sqlite3_bind_int64(ins, 1, batch_id);
        sqlite3_bind_int64(ins, 2, position);
        sqlite3_bind_int(ins, 3, review ? 1 : 0);
        if (dispatcher_uid > 0) sqlite3_bind_int64(ins, 4, dispatcher_uid); else sqlite3_bind_null(ins, 4);
        sqlite3_bind_int64(ins, 5, source_id);
        const bool ok = sqlite3_step(ins) == SQLITE_DONE;
        sqlite3_finalize(ins);
        if (!ok) {
          sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
          return status_error(500, "Failed to dispatch batch", status);
        }
        created++;
        created_ids.push_back(sqlite3_last_insert_rowid(db));
        position++;
      }
    }
    if (created == 0 && !stranded.empty()) {
      std::string names;
      for (size_t i = 0; i < stranded.size(); i++) {
        if (i > 0) names += ", ";
        const auto &p = stranded[i];
        if (p.has_name && !p.plate_name.empty()) names += p.plate_name;
        else names += "Plate " + std::to_string(p.has_plate ? p.plate_id : 1);
      }
      const std::string verb = stranded.size() > 1 ? "have" : "has";
      const std::string detail = names + " " + verb + " no queued or finished run to copy settings from. "
                                 "Queue the plate once from the file, then dispatch the rest from here.";
      sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
      return status_error(400, detail.c_str(), status);
    }
    // Clones inherit their template targets; the dispatcher must be allowed them (#1727).
    if (!created_ids.empty() && !scope.unrestricted) {
      for (int64_t cid : created_ids) {
        sqlite3_stmt *cs = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT printer_id FROM print_queue WHERE id = ?1;", -1, &cs, nullptr) !=
            SQLITE_OK) {
          sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
          return status_error(500, "Failed to dispatch batch", status);
        }
        sqlite3_bind_int64(cs, 1, cid);
        bool has_row = false, has_printer = false;
        int64_t clone_printer_id = 0;
        if (sqlite3_step(cs) == SQLITE_ROW) {
          has_row = true;
          has_printer = col_has_local(cs, 0);
          clone_printer_id = sqlite3_column_int64(cs, 0);
        }
        sqlite3_finalize(cs);
        if (!has_row) continue;
        if (has_printer && !scope_allows_printer_id(scope, clone_printer_id)) {
          sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
          return status_error(404, "Printer not found", status);
        }
        if (!has_printer && !scope_allows_model_target(scope, actor)) {
          sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
          return status_error(400, kQueueModelLimitDetail, status);
        }
      }
    }
    if (created > 0) batch_refresh_status_locked(db, batch_id);
    if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
      sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
      return status_error(500, "Failed to dispatch batch", status);
    }
  }
  BatchRow updated;
  if (!batch_load_row_locked(db, batch_id, &updated)) return status_error(500, "Failed to dispatch batch", status);
  cJSON *resp = batch_build_response_locked(db, updated);
  if (resp != nullptr && status != nullptr) *status = 200;
  return resp;
}

}  // extern "C"
