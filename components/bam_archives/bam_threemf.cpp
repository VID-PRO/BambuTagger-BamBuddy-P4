#include "bam_threemf.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

#include "cJSON.h"
#include "esp_rom_sys.h"
#include "miniz.h"

namespace bamthreemf {
namespace {

constexpr uint32_t kSigEocd = 0x06054b50;
constexpr uint32_t kSigCentral = 0x02014b50;
constexpr uint32_t kSigLocal = 0x04034b50;
constexpr size_t kMaxEntrySize = 4 * 1024 * 1024;
constexpr size_t kMaxThumbSize = 2 * 1024 * 1024;

uint16_t rd16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

std::string lower_ascii(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

struct ZipEntry {
  uint16_t method = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_offset = 0;
};

struct ZipIndex {
  const uint8_t *data = nullptr;
  size_t len = 0;
  std::vector<std::pair<std::string, ZipEntry>> entries;

  const ZipEntry *find(const char *name) const {
    for (const auto &e : entries) {
      if (e.first == name) return &e.second;
    }
    return nullptr;
  }
};

bool parse_zip(const uint8_t *data, size_t len, ZipIndex &index) {
  if (data == nullptr || len < 22) return false;
  const size_t min_pos = len > 65557 ? len - 65557 : 0;
  size_t eocd = SIZE_MAX;
  for (size_t pos = len - 22;; pos--) {
    if (rd32(data + pos) == kSigEocd) {
      eocd = pos;
      break;
    }
    if (pos == min_pos) break;
  }
  if (eocd == SIZE_MAX) return false;
  const uint16_t total = rd16(data + eocd + 10);
  const uint32_t cd_offset = rd32(data + eocd + 16);
  if (cd_offset >= len) return false;
  index.data = data;
  index.len = len;
  size_t p = cd_offset;
  for (uint16_t i = 0; i < total && p + 46 <= len; i++) {
    if (rd32(data + p) != kSigCentral) break;
    ZipEntry e;
    e.method = rd16(data + p + 10);
    e.comp_size = rd32(data + p + 20);
    e.uncomp_size = rd32(data + p + 24);
    const uint16_t nlen = rd16(data + p + 28);
    const uint16_t elen = rd16(data + p + 30);
    const uint16_t clen = rd16(data + p + 32);
    e.local_offset = rd32(data + p + 42);
    if (p + 46 + nlen > len) break;
    index.entries.emplace_back(std::string(reinterpret_cast<const char *>(data + p + 46), nlen), e);
    p += 46 + nlen + elen + clen;
  }
  return !index.entries.empty();
}

bool extract_entry(const ZipIndex &index, const ZipEntry &e, size_t max_size, std::vector<uint8_t> &out) {
  out.clear();
  if (e.uncomp_size == 0 || e.uncomp_size > max_size || e.local_offset + 30 > index.len) return false;
  const uint8_t *l = index.data + e.local_offset;
  if (rd32(l) != kSigLocal) return false;
  const uint16_t nlen = rd16(l + 26);
  const uint16_t elen = rd16(l + 28);
  const size_t data_off = static_cast<size_t>(e.local_offset) + 30 + nlen + elen;
  if (data_off + e.comp_size > index.len) return false;
  const uint8_t *src = index.data + data_off;
  if (e.method == 0) {
    if (e.comp_size != e.uncomp_size) return false;
    out.assign(src, src + e.comp_size);
    return true;
  }
  if (e.method == 8) {
    out.resize(e.uncomp_size);
    const size_t got = tinfl_decompress_mem_to_mem(out.data(), out.size(), src, e.comp_size, 0);
    if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || got != e.uncomp_size) {
      out.clear();
      return false;
    }
    return true;
  }
  return false;
}

std::string text_of(const std::vector<uint8_t> &bytes) {
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

// Finds `attr="value"` inside [begin, end) of an XML tag; returns "" if absent.
std::string xml_attr(const std::string &xml, size_t begin, size_t end, const char *attr) {
  const std::string needle = std::string(" ") + attr + "=\"";
  size_t p = xml.find(needle, begin);
  if (p == std::string::npos || p >= end) {
    const std::string needle2 = std::string("\t") + attr + "=\"";
    p = xml.find(needle2, begin);
    if (p == std::string::npos || p >= end) return "";
  }
  p += needle.size();
  const size_t q = xml.find('"', p);
  if (q == std::string::npos || q > end) return "";
  return xml.substr(p, q - p);
}

std::string xml_unescape(std::string s) {
  struct Ent { const char *from; const char *to; } table[] = {
      {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
  for (const auto &e : table) {
    const std::string from = e.from;
    size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
      s.replace(p, from.size(), e.to);
      p += strlen(e.to);
    }
  }
  return s;
}

std::string clean_display_name(const std::string &raw) {
  std::string out;
  for (unsigned char c : raw) {
    if (c < 0x20 || c == 0x7F) continue;
    out += static_cast<char>(c);
  }
  while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) out.erase(out.begin());
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  return out;
}

void append_unique(std::string &csv, std::set<std::string> &seen, const std::string &value) {
  if (value.empty() || seen.count(value) != 0) return;
  seen.insert(value);
  if (!csv.empty()) csv += ",";
  csv += value;
}

void parse_slice_info(const std::string &xml, Metadata &out) {
  out.has_slice_info = true;
  std::set<std::string> types;
  std::set<std::string> colors;
  double total_seconds = 0.0;
  double total_grams = 0.0;
  bool any_time = false;
  bool any_grams = false;
  size_t pos = 0;
  while ((pos = xml.find("<plate", pos)) != std::string::npos) {
    const size_t tag_end = xml.find('>', pos);
    if (tag_end == std::string::npos) break;
    size_t plate_end = xml.find("</plate>", tag_end);
    if (plate_end == std::string::npos) plate_end = xml.size();
    // Metadata key/value pairs inside this plate.
    double plate_weight = 0.0;
    bool has_weight = false;
    double plate_filament_g = 0.0;
    size_t m = tag_end;
    while (true) {
      const size_t meta = xml.find("<metadata", m);
      if (meta == std::string::npos || meta >= plate_end) break;
      const size_t me = xml.find('>', meta);
      if (me == std::string::npos || me > plate_end) break;
      const std::string key = xml_attr(xml, meta, me, "key");
      const std::string value = xml_unescape(xml_attr(xml, meta, me, "value"));
      if (key == "prediction") {
        char *end = nullptr;
        const long long secs = strtoll(value.c_str(), &end, 10);
        if (end != value.c_str() && secs > 0) {
          total_seconds += static_cast<double>(secs);
          any_time = true;
        }
      } else if (key == "weight") {
        char *end = nullptr;
        const double w = strtod(value.c_str(), &end);
        if (end != value.c_str() && std::isfinite(w) && w >= 0) {
          plate_weight = w;
          has_weight = true;
        }
      } else if ((key == "bed_type" || key == "curr_bed_type") && !value.empty()) {
        if (out.bed_type.empty()) out.bed_type = value;
      }
      m = me + 1;
    }
    // Filaments inside this plate.
    size_t f = tag_end;
    while (true) {
      const size_t fil = xml.find("<filament", f);
      if (fil == std::string::npos || fil >= plate_end) break;
      const size_t fe = xml.find('>', fil);
      if (fe == std::string::npos || fe > plate_end) break;
      const std::string type = xml_unescape(xml_attr(xml, fil, fe, "type"));
      const std::string color = xml_unescape(xml_attr(xml, fil, fe, "color"));
      const std::string used_s = xml_attr(xml, fil, fe, "used_g");
      char *end = nullptr;
      const double used = used_s.empty() ? 0.0 : strtod(used_s.c_str(), &end);
      if (std::isfinite(used) && used > 0) plate_filament_g += used;
      append_unique(out.filament_type, types, type);
      append_unique(out.filament_color, colors, color);
      f = fe + 1;
    }
    if (has_weight) {
      total_grams += plate_weight;
      any_grams = true;
    } else if (plate_filament_g > 0) {
      total_grams += plate_filament_g;
      any_grams = true;
    }
    pos = plate_end + 1;
  }
  if (any_time) {
    out.print_time_seconds = static_cast<int64_t>(std::llround(total_seconds));
    out.has_time = out.print_time_seconds > 0;
  }
  if (any_grams) {
    out.filament_used_grams = std::round(total_grams * 100.0) / 100.0;
    out.has_grams = true;
  }
}

double json_first_number(const cJSON *item) {
  if (item == nullptr) return 0.0;
  if (cJSON_IsNumber(item)) return item->valuedouble;
  if (cJSON_IsString(item) && item->valuestring != nullptr) {
    char *end = nullptr;
    const double v = strtod(item->valuestring, &end);
    return (end != item->valuestring && std::isfinite(v)) ? v : 0.0;
  }
  if (cJSON_IsArray(item)) {
    const cJSON *first = cJSON_GetArrayItem(item, 0);
    return json_first_number(first);
  }
  return 0.0;
}

void parse_project_settings(const std::string &json, Metadata &out) {
  cJSON *root = cJSON_ParseWithLength(json.data(), json.size());
  if (root == nullptr || !cJSON_IsObject(root)) {
    if (root != nullptr) cJSON_Delete(root);
    return;
  }
  const auto text = [&](const char *key) -> std::string {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsString(it) && it->valuestring != nullptr) return it->valuestring;
    return "";
  };
  const std::string model = text("printer_model");
  if (!model.empty()) out.sliced_for_model = model;
  const std::string title = text("title");
  if (!title.empty()) out.print_name = clean_display_name(title);
  const double layer = json_first_number(cJSON_GetObjectItemCaseSensitive(root, "layer_height"));
  if (layer > 0 && std::isfinite(layer)) {
    out.layer_height = layer;
    out.has_layer = true;
  }
  const double nozzle = json_first_number(cJSON_GetObjectItemCaseSensitive(root, "nozzle_diameter"));
  if (nozzle > 0 && std::isfinite(nozzle)) {
    out.nozzle_diameter = nozzle;
    out.has_nozzle = true;
  }
  cJSON_Delete(root);
}

}  // namespace

bool parse(const uint8_t *data, size_t len, Metadata *out) {
  if (data == nullptr || out == nullptr) return false;
  *out = Metadata{};
  ZipIndex index;
  if (!parse_zip(data, len, index)) return false;
  // Upstream names_carry_gcode: any *.gcode member (Bambu Studio writes
  // Metadata/plate_N.gcode) means the zip is sliced output ("gcode.3mf").
  for (const auto &e : index.entries) {
    const std::string lower = lower_ascii(e.first);
    if (lower.size() >= 6 && lower.compare(lower.size() - 6, 6, ".gcode") == 0) {
      out->has_gcode = true;
      break;
    }
  }
  std::vector<uint8_t> bytes;
  if (const ZipEntry *e = index.find("Metadata/slice_info.config")) {
    if (extract_entry(index, *e, kMaxEntrySize, bytes)) parse_slice_info(text_of(bytes), *out);
  }
  if (const ZipEntry *e = index.find("Metadata/project_settings.config")) {
    if (extract_entry(index, *e, kMaxEntrySize, bytes)) parse_project_settings(text_of(bytes), *out);
  }
  const ZipEntry *thumb = index.find("Metadata/plate_1.png");
  if (thumb == nullptr) thumb = index.find("Metadata/thumbnail.png");
  if (thumb != nullptr && extract_entry(index, *thumb, kMaxThumbSize, bytes)) {
    if (bytes.size() >= 8 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') {
      out->thumbnail_png = bytes;
    }
  }
  return true;
}

bool zip_read_all(const uint8_t *data, size_t len, size_t max_entry_size, size_t max_total_size,
                  std::vector<ZipMember> *out) {
  if (out == nullptr) return false;
  out->clear();
  if (data == nullptr) return false;
  ZipIndex index;
  if (!parse_zip(data, len, index)) {
    if (len < 22) return false;
    const size_t min_pos = len > 65557 ? len - 65557 : 0;
    for (size_t pos = len - 22;; pos--) {
      if (rd32(data + pos) == kSigEocd) return rd16(data + pos + 10) == 0;
      if (pos == min_pos) break;
    }
    return false;
  }
  size_t total = 0;
  for (const auto &entry : index.entries) {
    ZipMember m;
    m.name = entry.first;
    m.is_directory = !m.name.empty() && m.name.back() == '/';
    if (!m.is_directory) {
      const uint32_t usize = entry.second.uncomp_size;
      if (usize > max_entry_size || total + usize > max_total_size) {
        out->clear();
        return false;
      }
      if (usize == 0) {
        m.data.clear();
      } else {
        if (!extract_entry(index, entry.second, max_entry_size, m.data)) {
          out->clear();
          return false;
        }
        total += m.data.size();
      }
    }
    out->push_back(std::move(m));
  }
  return true;
}

namespace {

// Plate index encoded in a `...plate_<n>.gcode` member, or -1 (upstream
// `_plate_number_of`: zero-padded `plate_01.gcode` resolves to 1).
int gcode_plate_number_of(const std::string &name) {
  const std::string marker = "plate_";
  const std::string suffix = ".gcode";
  if (name.size() < marker.size() + suffix.size()) return -1;
  if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return -1;
  const size_t idx = name.rfind(marker);
  if (idx == std::string::npos) return -1;
  const size_t start = idx + marker.size();
  const size_t end = name.size() - suffix.size();
  if (start >= end || end - start > 9) return -1;
  long v = 0;
  for (size_t i = start; i < end; i++) {
    const char c = name[i];
    if (c < '0' || c > '9') return -1;
    v = v * 10 + (c - '0');
  }
  return static_cast<int>(v);
}

}  // namespace

GcodeResult extract_gcode(const uint8_t *data, size_t len, int plate, bool metadata_only,
                          std::vector<uint8_t> *out) {
  if (out != nullptr) out->clear();
  if (data == nullptr || out == nullptr) return GcodeResult::kZipError;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return GcodeResult::kZipError;
  struct Candidate {
    const std::string *name = nullptr;
    int plate = -1;
    const ZipEntry *entry = nullptr;
  };
  std::vector<Candidate> candidates;
  for (const auto &e : index.entries) {
    const std::string &name = e.first;
    if (name.size() < 6 || name.compare(name.size() - 6, 6, ".gcode") != 0) continue;
    if (metadata_only && name.rfind("Metadata/", 0) != 0) continue;
    candidates.push_back({&name, gcode_plate_number_of(name), &e.second});
  }
  if (candidates.empty()) return GcodeResult::kNoGcode;
  const Candidate *selected = nullptr;
  if (plate > 0) {
    for (const auto &c : candidates) {
      if (c.plate == plate) {
        selected = &c;
        break;
      }
    }
    if (selected == nullptr) return GcodeResult::kPlateNotFound;
  } else {
    const Candidate *best = nullptr;
    for (const auto &c : candidates) {
      if (c.plate < 0) continue;
      if (best == nullptr || c.plate < best->plate || (c.plate == best->plate && *c.name < *best->name)) {
        best = &c;
      }
    }
    selected = best != nullptr ? best : &candidates.front();
  }
  if (selected->entry->uncomp_size > kMaxGcodeBytes) return GcodeResult::kTooLarge;
  if (selected->entry->uncomp_size == 0) return GcodeResult::kOk;
  std::vector<uint8_t> bytes;
  if (!extract_entry(index, *selected->entry, kMaxGcodeBytes, bytes)) return GcodeResult::kZipError;
  out->swap(bytes);
  return GcodeResult::kOk;
}

namespace {

bool gcode_member_plate(const std::string &name, int *plate_out) {
  const std::string prefix = "Metadata/plate_";
  const std::string suffix = ".gcode";
  if (name.size() <= prefix.size() + suffix.size()) return false;
  if (name.compare(0, prefix.size(), prefix) != 0) return false;
  if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
  const std::string digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
  if (digits.empty() || digits.size() > 9) return false;
  int v = 0;
  for (char c : digits) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  *plate_out = v;
  return true;
}

bool parse_int_string(const std::string &s, int *out) {
  if (s.empty() || s.size() > 9) return false;
  size_t i = 0;
  bool neg = false;
  if (s[0] == '-') {
    neg = true;
    i = 1;
    if (s.size() == 1) return false;
  }
  int v = 0;
  for (; i < s.size(); i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    v = v * 10 + (s[i] - '0');
  }
  *out = neg ? -v : v;
  return true;
}

bool slice_filament_used(const std::string &xml, size_t begin, size_t end, double used_g) {
  if (used_g > 0) return true;
  for (const char *flag : {"directly_used", "used_for_object", "used_for_support"}) {
    std::string v = xml_attr(xml, begin, end, flag);
    size_t b = 0, e = v.size();
    while (b < e && (v[b] == ' ' || v[b] == '\t' || v[b] == '\r' || v[b] == '\n')) b++;
    while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t' || v[e - 1] == '\r' || v[e - 1] == '\n')) e--;
    v = v.substr(b, e - b);
    for (char &c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "true") return true;
  }
  return false;
}

void collect_filaments_in_range(const std::string &xml, size_t begin, size_t end, std::set<std::string> *types) {
  size_t f = begin;
  while (true) {
    const size_t fil = xml.find("<filament", f);
    if (fil == std::string::npos || fil >= end) break;
    const size_t fe = xml.find('>', fil);
    if (fe == std::string::npos || fe > end) break;
    const std::string type = xml_unescape(xml_attr(xml, fil, fe, "type"));
    const std::string used_s = xml_attr(xml, fil, fe, "used_g");
    char *endp = nullptr;
    const double used = used_s.empty() ? 0.0 : strtod(used_s.c_str(), &endp);
    const double grams = (endp != used_s.c_str() && std::isfinite(used)) ? used : 0.0;
    if (!type.empty() && slice_filament_used(xml, fil, fe, grams)) types->insert(type);
    f = fe + 1;
  }
}

}  // namespace

int default_multi_plate_id(const uint8_t *data, size_t len) {
  if (data == nullptr || len < 22) return 0;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return 0;
  int count = 0;
  int min_plate = 0;
  for (const auto &e : index.entries) {
    int plate = 0;
    if (!gcode_member_plate(e.first, &plate)) continue;
    count++;
    if (min_plate == 0 || plate < min_plate) min_plate = plate;
  }
  return count >= 2 ? min_plate : 0;
}

std::vector<std::string> used_filament_types(const uint8_t *data, size_t len, int plate_id) {
  std::vector<std::string> out;
  if (data == nullptr || len < 22) return out;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return out;
  const ZipEntry *e = index.find("Metadata/slice_info.config");
  if (e == nullptr) return out;
  std::vector<uint8_t> bytes;
  if (!extract_entry(index, *e, kMaxEntrySize, bytes)) return out;
  const std::string xml = text_of(bytes);
  std::set<std::string> types;
  if (plate_id <= 0) {
    collect_filaments_in_range(xml, 0, xml.size(), &types);
  } else {
    size_t pos = 0;
    while ((pos = xml.find("<plate", pos)) != std::string::npos) {
      const size_t tag_end = xml.find('>', pos);
      if (tag_end == std::string::npos) break;
      size_t plate_end = xml.find("</plate>", tag_end);
      if (plate_end == std::string::npos) plate_end = xml.size();
      int idx = 0;
      bool saw_index = false;
      size_t m = tag_end;
      while (true) {
        const size_t meta = xml.find("<metadata", m);
        if (meta == std::string::npos || meta >= plate_end) break;
        const size_t me = xml.find('>', meta);
        if (me == std::string::npos || me > plate_end) break;
        if (xml_attr(xml, meta, me, "key") == "index") {
          saw_index = parse_int_string(xml_unescape(xml_attr(xml, meta, me, "value")), &idx);
          break;
        }
        m = me + 1;
      }
      if (saw_index && idx == plate_id) {
        collect_filaments_in_range(xml, tag_end, plate_end, &types);
        break;
      }
      pos = plate_end + 1;
    }
  }
  for (const auto &t : types) out.push_back(t);
  return out;
}


namespace {

std::string trim_ws(const std::string &s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
  return s.substr(b, e - b);
}

bool starts_with_str(const std::string &s, const char *prefix) {
  const size_t n = strlen(prefix);
  return s.size() >= n && s.compare(0, n, prefix) == 0;
}

bool ends_with_str(const std::string &s, const char *suffix) {
  const size_t n = strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool all_digits(const std::string &s) {
  if (s.empty() || s.size() > 9) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

int digits_to_int(const std::string &s) {
  int v = 0;
  for (char c : s) v = v * 10 + (c - '0');
  return v;
}

// Finds `<tag` at or after `from` whose following character is whitespace, '>' or '/'.
size_t find_xml_tag(const std::string &xml, const char *tag, size_t from, size_t end) {
  const std::string needle(tag);
  size_t pos = from;
  while ((pos = xml.find(needle, pos)) != std::string::npos && pos < end) {
    const size_t after = pos + needle.size();
    if (after >= xml.size() || xml[after] == '>' || xml[after] == '/' || xml[after] == ' ' || xml[after] == '\t' ||
        xml[after] == '\r' || xml[after] == '\n') {
      return pos;
    }
    pos = after;
  }
  return std::string::npos;
}

bool plate_member_index(const std::string &name, int *out) {
  const std::string prefix = "Metadata/plate_";
  if (!starts_with_str(name, prefix.c_str()) || name.size() <= prefix.size() + 4) return false;
  std::string digits;
  if (ends_with_str(name, ".json") && name.size() > prefix.size() + 5) {
    digits = name.substr(prefix.size(), name.size() - prefix.size() - 5);
  } else if (ends_with_str(name, ".png") && name.size() > prefix.size() + 4) {
    digits = name.substr(prefix.size(), name.size() - prefix.size() - 4);
  } else {
    return false;
  }
  if (!all_digits(digits)) return false;
  *out = digits_to_int(digits);
  return true;
}

// Python-compatible strict int()/float() helpers (used where upstream lets a
// ValueError abort the whole plates payload).
bool parse_py_int(const std::string &raw, int64_t *out) {
  const std::string s = trim_ws(raw);
  if (s.empty() || s.size() > 30) return false;
  size_t i = 0;
  if (s[i] == '+' || s[i] == '-') i++;
  if (i == s.size()) return false;
  for (size_t k = i; k < s.size(); k++) {
    if (s[k] < '0' || s[k] > '9') return false;
  }
  *out = strtoll(s.c_str(), nullptr, 10);
  return true;
}

bool parse_py_float(const std::string &raw, double *out) {
  const std::string s = trim_ws(raw);
  if (s.empty()) return false;
  char *endp = nullptr;
  const double v = strtod(s.c_str(), &endp);
  if (endp == s.c_str() || endp != s.c_str() + s.size()) return false;
  *out = v;
  return true;
}

bool utf8_valid_strict(const std::string &s) {
  size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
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
      return false;
    }
    if (i + need >= s.size()) return false;
    for (size_t k = 1; k <= need; k++) {
      const unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000)) return false;
    if (cp >= 0xD800 && cp <= 0xDFFF) return false;
    if (cp > 0x10FFFF) return false;
    i += need + 1;
  }
  return true;
}

// Light well-formedness check mirroring ElementTree rejecting malformed XML
// (upstream lets the parse error abort the whole plates payload).
bool xml_well_formed(const std::string &xml) {
  if (!utf8_valid_strict(xml)) return false;
  std::vector<std::string> stack;
  bool root_seen = false, root_closed = false;
  size_t i = 0;
  while (i < xml.size()) {
    if (xml[i] != '<') {
      const size_t lt = xml.find('<', i);
      const size_t end = lt == std::string::npos ? xml.size() : lt;
      if (stack.empty()) {
        for (size_t k = i; k < end; k++) {
          if (!std::isspace(static_cast<unsigned char>(xml[k]))) return false;
        }
      }
      i = end;
      continue;
    }
    if (xml.compare(i, 4, "<!--") == 0) {
      const size_t e = xml.find("-->", i + 4);
      if (e == std::string::npos) return false;
      i = e + 3;
      continue;
    }
    if (xml.compare(i, 9, "<![CDATA[") == 0) {
      if (stack.empty()) return false;
      const size_t e = xml.find("]]>", i + 9);
      if (e == std::string::npos) return false;
      i = e + 3;
      continue;
    }
    if (xml.compare(i, 2, "<?") == 0) {
      const size_t e = xml.find("?>", i + 2);
      if (e == std::string::npos) return false;
      i = e + 2;
      continue;
    }
    if (xml.compare(i, 2, "<!") == 0) {
      const size_t e = xml.find('>', i + 2);
      if (e == std::string::npos) return false;
      i = e + 1;
      continue;
    }
    if (xml.compare(i, 2, "</") == 0) {
      const size_t e = xml.find('>', i + 2);
      if (e == std::string::npos) return false;
      const std::string name = trim_ws(xml.substr(i + 2, e - (i + 2)));
      if (stack.empty() || stack.back() != name) return false;
      stack.pop_back();
      if (stack.empty()) root_closed = true;
      i = e + 1;
      continue;
    }
    size_t j = i + 1;
    char quote = 0;
    for (; j < xml.size(); j++) {
      const char c = xml[j];
      if (quote != 0) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '>') {
        break;
      }
    }
    if (j >= xml.size() || quote != 0) return false;
    size_t ne = i + 1;
    while (ne < j && !std::isspace(static_cast<unsigned char>(xml[ne])) && xml[ne] != '/') ne++;
    const std::string name = xml.substr(i + 1, ne - (i + 1));
    if (name.empty()) return false;
    bool self_closing = false;
    size_t k = j;
    while (k > ne && std::isspace(static_cast<unsigned char>(xml[k - 1]))) k--;
    if (k > ne && xml[k - 1] == '/') self_closing = true;
    if (stack.empty()) {
      if (root_closed || root_seen) return false;
      root_seen = true;
    }
    if (!self_closing) stack.push_back(name);
    else if (stack.empty()) root_closed = true;
    i = j + 1;
  }
  return stack.empty() && root_seen && root_closed;
}


// ---- project_settings / mixed filaments / filament requirements helpers ----

cJSON *parse_project_settings(const ZipIndex &index) {
  const ZipEntry *e = index.find("Metadata/project_settings.config");
  if (e == nullptr) return nullptr;
  std::vector<uint8_t> bytes;
  if (!extract_entry(index, *e, kMaxEntrySize, bytes)) return nullptr;
  const std::string text(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  if (!utf8_valid_strict(text)) return nullptr;
  cJSON *doc = cJSON_ParseWithLength(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  if (doc == nullptr) return nullptr;
  if (!cJSON_IsObject(doc)) {
    cJSON_Delete(doc);
    return nullptr;
  }
  return doc;
}

std::string json_per_slot(const cJSON *proj, const char *key, int slot_id) {
  if (proj == nullptr || slot_id <= 0) return "";
  const cJSON *arr = cJSON_GetObjectItemCaseSensitive(proj, key);
  if (!cJSON_IsArray(arr)) return "";
  if (slot_id > cJSON_GetArraySize(arr)) return "";
  const cJSON *item = cJSON_GetArrayItem(arr, slot_id - 1);
  if (cJSON_IsString(item) && item->valuestring != nullptr) return std::string(item->valuestring);
  return "";
}

bool json_flag_is_one(const cJSON *item) {
  if (cJSON_IsString(item) && item->valuestring != nullptr && std::string(item->valuestring) == "1") return true;
  // Python str(1) == "1"; JSON number 1 == "1", bool true is "True" (not mixed).
  if (cJSON_IsNumber(item) && item->valuedouble == 1.0) return true;
  return false;
}

std::set<int> mixed_slot_ids(const cJSON *proj) {
  std::set<int> out;
  if (proj == nullptr) return out;
  const cJSON *arr = cJSON_GetObjectItemCaseSensitive(proj, "filament_is_mixed");
  if (!cJSON_IsArray(arr)) return out;
  int i = 0;
  cJSON *it = nullptr;
  cJSON_ArrayForEach(it, arr) {
    i++;
    if (json_flag_is_one(it)) out.insert(i);
  }
  return out;
}

// Python `_ints`: comma-separated ints, whitespace-only/empty -> false.
bool parse_csv_ints(const std::string &raw, std::vector<int> *out) {
  out->clear();
  if (trim_ws(raw).empty()) return false;
  size_t start = 0;
  while (start <= raw.size()) {
    const size_t comma = raw.find(',', start);
    const std::string part = comma == std::string::npos ? raw.substr(start) : raw.substr(start, comma - start);
    int64_t v = 0;
    if (!parse_py_int(part, &v)) {
      out->clear();
      return false;
    }
    out->push_back(static_cast<int>(v));
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return true;
}

// Python `_floats`: comma-separated floats, whitespace-only/empty -> false.
bool parse_csv_floats(const std::string &raw, std::vector<double> *out) {
  out->clear();
  if (trim_ws(raw).empty()) return false;
  size_t start = 0;
  while (start <= raw.size()) {
    const size_t comma = raw.find(',', start);
    const std::string part = comma == std::string::npos ? raw.substr(start) : raw.substr(start, comma - start);
    double v = 0.0;
    if (!parse_py_float(part, &v)) {
      out->clear();
      return false;
    }
    out->push_back(v);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return true;
}

void fill_mixed_recipe(const cJSON *proj, MixedFilament *mf) {
  std::vector<double> ratios;
  parse_csv_floats(json_per_slot(proj, "filament_mixed_sublayer_ratios", mf->slot_id), &ratios);
  if (ratios.size() == mf->components.size()) mf->ratios = ratios;
  else mf->ratios.clear();
  if (json_per_slot(proj, "filament_mixed_gradient", mf->slot_id) == "1") {
    std::vector<double> span;
    if (parse_csv_floats(json_per_slot(proj, "filament_mixed_gradient_range", mf->slot_id), &span) &&
        span.size() == 2) {
      mf->has_gradient = true;
      mf->gradient_start = span[0];
      mf->gradient_end = span[1];
    }
  }
}

std::vector<MixedFilament> project_mixed_filaments(const cJSON *proj, const std::set<int> *used_slots) {
  std::vector<MixedFilament> out;
  for (int slot : mixed_slot_ids(proj)) {
    if (used_slots != nullptr && used_slots->count(slot) == 0) continue;
    std::vector<int> comps;
    if (!parse_csv_ints(json_per_slot(proj, "filament_mixed_components", slot), &comps) || comps.empty()) continue;
    MixedFilament mf;
    mf.slot_id = slot;
    mf.type = json_per_slot(proj, "filament_type", slot);
    mf.color = json_per_slot(proj, "filament_colour", slot);
    mf.components = comps;
    fill_mixed_recipe(proj, &mf);
    out.push_back(mf);
  }
  return out;
}

std::vector<MixedFilament> extract_mixed_from_slice(const cJSON *proj, const ZipIndex &index, int plate_id,
                                                    bool has_plate) {
  std::vector<MixedFilament> out;
  const ZipEntry *e = index.find("Metadata/slice_info.config");
  if (e == nullptr) return out;
  std::vector<uint8_t> bytes;
  if (!extract_entry(index, *e, kMaxEntrySize, bytes)) return out;
  const std::string xml = text_of(bytes);
  if (!xml_well_formed(xml)) return out;
  std::map<int, MixedFilament> by_slot;
  size_t pos = 0;
  while ((pos = find_xml_tag(xml, "<plate", pos, xml.size())) != std::string::npos) {
    const size_t tag_end = xml.find('>', pos);
    if (tag_end == std::string::npos) break;
    size_t plate_end = xml.find("</plate>", tag_end);
    if (plate_end == std::string::npos) plate_end = xml.size();
    int plate_index = 0;
    bool has_index = false;
    size_t m = tag_end;
    while ((m = find_xml_tag(xml, "<metadata", m, plate_end)) != std::string::npos) {
      const size_t me = xml.find('>', m);
      if (me == std::string::npos || me > plate_end) break;
      if (xml_attr(xml, m, me, "key") == "index") {
        const std::string v = xml_unescape(xml_attr(xml, m, me, "value"));
        int64_t idx64 = 0;
        if (parse_py_int(v, &idx64)) {
          plate_index = static_cast<int>(idx64);
          has_index = true;
        }
        break;
      }
      m = me + 1;
    }
    if (!has_plate || (has_index && plate_index == plate_id)) {
      size_t f = tag_end;
      while ((f = find_xml_tag(xml, "<mixed_filament", f, plate_end)) != std::string::npos) {
        const size_t fe = xml.find('>', f);
        if (fe == std::string::npos || fe > plate_end) break;
        int64_t sid = 0;
        const std::string id_raw = xml_unescape(xml_attr(xml, f, fe, "id"));
        if (parse_py_int(id_raw, &sid)) {
          std::vector<int> comps;
          const std::string comps_raw = xml_unescape(xml_attr(xml, f, fe, "components"));
          if (parse_csv_ints(comps_raw, &comps) && !comps.empty() &&
              by_slot.find(static_cast<int>(sid)) == by_slot.end()) {
            MixedFilament mf;
            mf.slot_id = static_cast<int>(sid);
            mf.type = xml_unescape(xml_attr(xml, f, fe, "type"));
            mf.color = xml_unescape(xml_attr(xml, f, fe, "color"));
            mf.components = comps;
            fill_mixed_recipe(proj, &mf);
            by_slot[mf.slot_id] = mf;
          }
        }
        f = fe + 1;
      }
    }
    pos = tag_end + 1;
  }
  for (const auto &kv : by_slot) out.push_back(kv.second);
  return out;
}

bool has_layer_height_profile(const ZipIndex &index) {
  const ZipEntry *e = index.find("Metadata/layer_heights_profile.txt");
  if (e == nullptr) return false;
  std::vector<uint8_t> bytes;
  if (!extract_entry(index, *e, kMaxEntrySize, bytes)) return false;
  for (uint8_t c : bytes) {
    if (!std::isspace(static_cast<unsigned char>(c))) return true;
  }
  return false;
}

std::vector<FilamentReq> extract_project_filaments(const cJSON *proj) {
  std::vector<FilamentReq> out;
  if (proj == nullptr) return out;
  const cJSON *types = cJSON_GetObjectItemCaseSensitive(proj, "filament_type");
  const cJSON *colors = cJSON_GetObjectItemCaseSensitive(proj, "filament_colour");
  const int ntypes = cJSON_IsArray(types) ? cJSON_GetArraySize(types) : 0;
  const int ncolors = cJSON_IsArray(colors) ? cJSON_GetArraySize(colors) : 0;
  const int slot_count = std::max(ntypes, ncolors);
  const cJSON *mixed = cJSON_GetObjectItemCaseSensitive(proj, "filament_is_mixed");
  const int nmixed = cJSON_IsArray(mixed) ? cJSON_GetArraySize(mixed) : 0;
  for (int i = 0; i < slot_count; i++) {
    if (i < nmixed && json_flag_is_one(cJSON_GetArrayItem(mixed, i))) continue;
    FilamentReq f;
    f.slot_id = i + 1;
    f.used_in_plate = true;
    f.has_tray_info_idx = false;
    if (i < ntypes) {
      const cJSON *t = cJSON_GetArrayItem(types, i);
      if (cJSON_IsString(t) && t->valuestring != nullptr) f.type = t->valuestring;
    }
    if (i < ncolors) {
      const cJSON *c = cJSON_GetArrayItem(colors, i);
      if (cJSON_IsString(c) && c->valuestring != nullptr) f.color = c->valuestring;
    }
    out.push_back(f);
  }
  return out;
}

std::vector<FilamentReq> expand_to_project_slots(const cJSON *proj, const std::vector<FilamentReq> &used) {
  const std::vector<FilamentReq> project = extract_project_filaments(proj);
  if (project.empty()) return used;
  std::map<int, FilamentReq> by_slot;
  for (const auto &u : used) by_slot[u.slot_id] = u;
  std::vector<FilamentReq> out;
  for (auto slot : project) {
    auto it = by_slot.find(slot.slot_id);
    if (it != by_slot.end()) {
      FilamentReq known = it->second;
      known.used_in_plate = true;
      out.push_back(known);
      by_slot.erase(it);
    } else {
      slot.used_in_plate = false;
      out.push_back(slot);
    }
  }
  for (const auto &kv : by_slot) {
    FilamentReq leftover = kv.second;
    leftover.used_in_plate = true;
    out.push_back(leftover);
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const FilamentReq &a, const FilamentReq &b) { return a.slot_id < b.slot_id; });
  return out;
}


// ---- plate metadata extras: presets, build volume, design overrides --------

std::string lower_ascii_copy(const std::string &s) {
  std::string out = s;
  for (auto &c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool first_settings_id(const cJSON *value, std::string *out) {
  if (value == nullptr) return false;
  if (cJSON_IsString(value) && value->valuestring != nullptr) {
    const std::string t = trim_ws(value->valuestring);
    if (!t.empty()) {
      *out = t;
      return true;
    }
    return false;
  }
  if (cJSON_IsArray(value)) {
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, value) {
      if (cJSON_IsString(item) && item->valuestring != nullptr) {
        const std::string t = trim_ws(item->valuestring);
        if (!t.empty()) {
          *out = t;
          return true;
        }
      }
    }
  }
  return false;
}

bool compute_build_volume(const cJSON *project, double *ox, double *oy, double *oz) {
  if (project == nullptr) return false;
  std::vector<double> xs, ys;
  const cJSON *area = cJSON_GetObjectItemCaseSensitive(project, "printable_area");
  if (cJSON_IsArray(area)) {
    const cJSON *corner = nullptr;
    cJSON_ArrayForEach(corner, area) {
      if (!cJSON_IsString(corner) || corner->valuestring == nullptr) continue;
      const std::string s = corner->valuestring;
      const size_t xpos = s.find('x');
      if (xpos == std::string::npos || s.find('x', xpos + 1) != std::string::npos) continue;
      double x = 0.0, y = 0.0;
      if (!parse_py_float(s.substr(0, xpos), &x) || !parse_py_float(s.substr(xpos + 1), &y)) continue;
      if (!std::isfinite(x) || !std::isfinite(y)) continue;
      xs.push_back(x);
      ys.push_back(y);
    }
  }
  double width = 0.0, depth = 0.0;
  bool has_area = false;
  if (!xs.empty()) {
    const auto xr = std::minmax_element(xs.begin(), xs.end());
    const auto yr = std::minmax_element(ys.begin(), ys.end());
    width = *xr.second - *xr.first;
    depth = *yr.second - *yr.first;
    has_area = width > 0.0 && depth > 0.0;
  }
  const cJSON *height = cJSON_GetObjectItemCaseSensitive(project, "printable_height");
  if (cJSON_IsArray(height)) {
    height = cJSON_GetArraySize(height) > 0 ? cJSON_GetArrayItem(height, 0) : nullptr;
  }
  double z = 0.0;
  bool has_height = false;
  if (cJSON_IsNumber(height)) {
    z = height->valuedouble;
    has_height = std::isfinite(z) && z > 0.0;
  } else if (cJSON_IsString(height) && height->valuestring != nullptr) {
    double parsed = 0.0;
    if (parse_py_float(height->valuestring, &parsed)) {
      z = parsed;
      has_height = std::isfinite(z) && z > 0.0;
    }
  }
  if (!has_area && !has_height) return false;
  *ox = has_area ? width : 256.0;
  *oy = has_area ? depth : 256.0;
  *oz = has_height ? z : 256.0;
  return true;
}

bool is_printer_coupled(const std::string &key) {
  static const char *const kExact[] = {
      "default_acceleration", "independent_support_layer_height", "precise_z_height",
      "travel_acceleration", "enable_wrapping_detection"};
  for (const char *e : kExact) {
    if (key == e) return true;
  }
  static const char *const kSubstrings[] = {
      "prime_tower", "_speed", "speed_", "acceleration", "_accel", "jerk", "fan_speed", "_temperature",
      "temperature_"};
  const std::string lower = lower_ascii_copy(key);
  for (const char *token : kSubstrings) {
    if (lower.find(token) != std::string::npos) return true;
  }
  return false;
}

bool is_preset_defining(const std::string &key) {
  return key == "layer_height" || key == "initial_layer_print_height";
}

void split_changed_keys(const cJSON *item, std::vector<std::string> *out) {
  out->clear();
  if (!cJSON_IsString(item) || item->valuestring == nullptr) return;
  const std::string s = item->valuestring;
  size_t start = 0;
  while (start <= s.size()) {
    const size_t semi = s.find(';', start);
    const std::string part = semi == std::string::npos ? s.substr(start) : s.substr(start, semi - start);
    const std::string t = trim_ws(part);
    if (!t.empty()) out->push_back(t);
    if (semi == std::string::npos) break;
    start = semi + 1;
  }
}

void extract_design_overrides(const cJSON *project, std::vector<PlateDesignOverride> *out) {
  out->clear();
  if (project == nullptr) return;
  const cJSON *changed = cJSON_GetObjectItemCaseSensitive(project, "different_settings_to_system");
  if (!cJSON_IsArray(changed) || cJSON_GetArraySize(changed) == 0) return;
  const cJSON *filaments = cJSON_GetObjectItemCaseSensitive(project, "filament_settings_id");
  if (cJSON_IsArray(filaments) && cJSON_GetArraySize(changed) != cJSON_GetArraySize(filaments) + 2) return;
  std::vector<std::string> keys;
  split_changed_keys(cJSON_GetArrayItem(changed, 0), &keys);
  for (const auto &key : keys) {
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(project, key.c_str());
    if (value == nullptr) continue;
    char *raw = cJSON_PrintUnformatted(value);
    if (raw == nullptr) continue;
    PlateDesignOverride o;
    o.key = key;
    o.value_json = raw;
    cJSON_free(raw);
    o.printer_coupled = is_printer_coupled(key);
    o.preset_defining = is_preset_defining(key);
    out->push_back(o);
  }
  std::stable_sort(out->begin(), out->end(),
                   [](const PlateDesignOverride &a, const PlateDesignOverride &b) { return a.key < b.key; });
}

std::string format_py_float(double d) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%.15g", d);
  std::string s(buf);
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      s.find('E') == std::string::npos) {
    s += ".0";
  }
  return s;
}

bool is_filament_setting_key(const std::string &key) {
  return key == "nozzle_temperature" || key == "nozzle_temperature_initial_layer" ||
         key == "filament_flow_ratio" || key == "filament_retraction_length" ||
         key == "filament_max_volumetric_speed";
}

// Python `_DECIMAL` from filament_setting_overrides.py (ASCII plain decimal).
bool match_plain_decimal(const std::string &s) {
  size_t i = 0;
  if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
  size_t n1 = 0;
  while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
    i++;
    n1++;
  }
  if (i < s.size() && s[i] == '.') {
    i++;
    size_t n2 = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
      i++;
      n2++;
    }
    if (n1 == 0 && n2 == 0) return false;
  } else if (n1 == 0) {
    return false;
  }
  if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
    i++;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
    size_t ne = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
      i++;
      ne++;
    }
    if (ne == 0) return false;
  }
  return i == s.size();
}

bool normalise_filament_setting(const std::string &key, const cJSON *raw, std::string *out) {
  bool integer = false;
  double minv = 0.0, maxv = 0.0;
  bool min_excl = false;
  if (key == "nozzle_temperature" || key == "nozzle_temperature_initial_layer") {
    integer = true;
    minv = 165.0;
    maxv = 360.0;
  } else if (key == "filament_flow_ratio") {
    minv = 0.0;
    maxv = 2.0;
    min_excl = true;
  } else if (key == "filament_retraction_length") {
    minv = 0.0;
    maxv = 20.0;
  } else if (key == "filament_max_volumetric_speed") {
    minv = 0.0;
    maxv = 200.0;
    min_excl = true;
  } else {
    return false;
  }
  if (raw == nullptr || cJSON_IsBool(raw)) return false;
  double number = 0.0;
  bool is_float = false;
  if (cJSON_IsString(raw)) {
    const std::string text = trim_ws(raw->valuestring != nullptr ? raw->valuestring : "");
    if (!match_plain_decimal(text)) return false;
    const bool has_dot_or_exp = text.find('.') != std::string::npos || text.find('e') != std::string::npos ||
                                text.find('E') != std::string::npos;
    if (!has_dot_or_exp) {
      errno = 0;
      char *endp = nullptr;
      const long long iv = strtoll(text.c_str(), &endp, 10);
      if (errno == ERANGE || endp == text.c_str()) return false;
      number = static_cast<double>(iv);
      is_float = false;
    } else {
      char *endp = nullptr;
      const double d = strtod(text.c_str(), &endp);
      if (endp == text.c_str() || !std::isfinite(d)) return false;
      number = d;
      is_float = true;
    }
  } else if (cJSON_IsNumber(raw)) {
    number = raw->valuedouble;
    if (!std::isfinite(number)) return false;
    // cJSON does not keep int vs float lexical type; integral numbers behave as ints.
    is_float = !(std::floor(number) == number && std::fabs(number) < 9e15);
  } else {
    return false;
  }
  if (integer) {
    if (is_float && std::floor(number) != number) return false;
    const double iv = std::floor(number);
    if (iv < minv || iv > maxv) return false;
    *out = std::to_string(static_cast<long long>(iv));
    return true;
  }
  if (min_excl) {
    if (!(number > minv) || number > maxv) return false;
  } else {
    if (number < minv || number > maxv) return false;
  }
  *out = is_float ? format_py_float(number) : std::to_string(static_cast<long long>(number));
  return true;
}

bool json_owner_matches(const cJSON *owner, int slot1) {
  const std::string want = std::to_string(slot1);
  if (cJSON_IsString(owner) && owner->valuestring != nullptr) return std::string(owner->valuestring) == want;
  if (cJSON_IsNumber(owner)) {
    const double d = owner->valuedouble;
    if (std::floor(d) == d && std::fabs(d) < 9e15) return std::to_string(static_cast<long long>(d)) == want;
    return format_py_float(d) == want;
  }
  if (cJSON_IsBool(owner)) return std::string(cJSON_IsTrue(owner) ? "True" : "False") == want;
  return false;
}

void config_slot_entries(const cJSON *config, const std::string &key, int slot, int count,
                         std::vector<std::pair<std::string, const cJSON *>> *out) {
  out->clear();
  const cJSON *values = cJSON_GetObjectItemCaseSensitive(config, key.c_str());
  if (!cJSON_IsArray(values)) return;
  const int n = cJSON_GetArraySize(values);
  const cJSON *names = cJSON_GetObjectItemCaseSensitive(config, "filament_extruder_variant");
  if (!cJSON_IsArray(names) || cJSON_GetArraySize(names) != n) names = nullptr;
  auto variant_name = [&](int i) -> std::string {
    if (names == nullptr || i < 0 || i >= n) return "";
    const cJSON *nm = cJSON_GetArrayItem(names, i);
    if (cJSON_IsString(nm) && nm->valuestring != nullptr && nm->valuestring[0] != '\0') {
      return nm->valuestring;
    }
    return "";
  };
  if (n == count) {
    out->emplace_back(variant_name(slot), cJSON_GetArrayItem(values, slot));
    return;
  }
  const cJSON *owners = cJSON_GetObjectItemCaseSensitive(config, "filament_self_index");
  if (cJSON_IsArray(owners) && cJSON_GetArraySize(owners) == n) {
    for (int i = 0; i < n; i++) {
      if (json_owner_matches(cJSON_GetArrayItem(owners, i), slot + 1)) {
        out->emplace_back(variant_name(i), cJSON_GetArrayItem(values, i));
      }
    }
  }
}

void extract_file_filament_overrides(
    const cJSON *project, std::vector<std::vector<std::pair<std::string, std::string>>> *out) {
  out->clear();
  if (project == nullptr) return;
  const cJSON *changed = cJSON_GetObjectItemCaseSensitive(project, "different_settings_to_system");
  const cJSON *filaments = cJSON_GetObjectItemCaseSensitive(project, "filament_settings_id");
  if (!cJSON_IsArray(changed) || !cJSON_IsArray(filaments)) return;
  if (cJSON_GetArraySize(changed) != cJSON_GetArraySize(filaments) + 2) return;
  const int count = cJSON_GetArraySize(filaments);
  for (int slot = 0; slot < count; slot++) {
    std::vector<std::pair<std::string, std::string>> values;
    std::vector<std::string> keys;
    split_changed_keys(cJSON_GetArrayItem(changed, slot + 1), &keys);
    for (const auto &key : keys) {
      if (!is_filament_setting_key(key)) continue;
      std::vector<std::pair<std::string, const cJSON *>> entries;
      config_slot_entries(project, key, slot, count, &entries);
      if (entries.empty()) continue;
      bool any_usable = false;
      std::string first_value;
      for (const auto &en : entries) {
        const cJSON *raw = en.second;
        if (cJSON_IsString(raw) && raw->valuestring != nullptr && std::string(raw->valuestring) == "nil") continue;
        std::string norm;
        if (normalise_filament_setting(key, raw, &norm)) {
          any_usable = true;
          first_value = norm;
          break;
        }
      }
      if (!any_usable) continue;
      bool updated = false;
      for (auto &kv : values) {
        if (kv.first == key) {
          kv.second = first_value;
          updated = true;
          break;
        }
      }
      if (!updated) values.emplace_back(key, first_value);
    }
    out->push_back(values);
  }
}

}  // namespace

PlatesResult extract_plates(const uint8_t *data, size_t len) {
  PlatesResult result;
  if (data == nullptr || len < 22) return result;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return result;
  result.valid_zip = true;
  cJSON *project = parse_project_settings(index);
  result.has_mixed_filaments = !mixed_slot_ids(project).empty();
  if (project != nullptr) {
    std::string v;
    if (first_settings_id(cJSON_GetObjectItemCaseSensitive(project, "printer_settings_id"), &v)) {
      result.has_embedded_printer = true;
      result.embedded_printer = v;
    }
    if (first_settings_id(cJSON_GetObjectItemCaseSensitive(project, "print_settings_id"), &v)) {
      result.has_embedded_process = true;
      result.embedded_process = v;
    }
    result.has_build_volume = compute_build_volume(project, &result.build_volume_x, &result.build_volume_y,
                                                   &result.build_volume_z);
    extract_design_overrides(project, &result.design_overrides);
    extract_file_filament_overrides(project, &result.design_filament_setting_overrides);
  }

  // Plate index discovery: numbered plate G-code members first; only when the
  // archive holds no `Metadata/plate_*.gcode` at all falls back to plate JSON/PNG.
  bool any_gcode_member = false;
  std::set<int> index_set;
  for (const auto &e : index.entries) {
    const std::string &name = e.first;
    if (starts_with_str(name, "Metadata/plate_") && ends_with_str(name, ".gcode")) {
      any_gcode_member = true;
      if (name.size() > 15 + 6) {
        const std::string digits = name.substr(15, name.size() - 6 - 15);
        if (all_digits(digits)) index_set.insert(digits_to_int(digits));
      }
    }
  }
  result.has_gcode = any_gcode_member;
  if (!any_gcode_member) {
    for (const auto &e : index.entries) {
      int idx = 0;
      if (plate_member_index(e.first, &idx)) index_set.insert(idx);
    }
  }
  if (index_set.empty()) {
    result.early_minimal = true;
    cJSON_Delete(project);
    return result;
  }

  // model_settings.config: custom plate names + plate -> object id assignment.
  std::map<int, std::string> plate_names;
  std::map<int, std::vector<std::string>> plate_object_ids;
  std::map<std::string, std::string> object_names_by_id;
  if (const ZipEntry *e = index.find("Metadata/model_settings.config")) {
    std::vector<uint8_t> bytes;
    if (extract_entry(index, *e, kMaxEntrySize, bytes)) {
      const std::string xml = text_of(bytes);
      size_t pos = 0;
      while ((pos = find_xml_tag(xml, "<object", pos, xml.size())) != std::string::npos) {
        const size_t tag_end = xml.find('>', pos);
        if (tag_end == std::string::npos) break;
        const std::string id = xml_attr(xml, pos, tag_end, "id");
        size_t close = xml.find("</object>", tag_end);
        if (close == std::string::npos) close = xml.size();
        if (!id.empty()) {
          size_t m = tag_end;
          while ((m = find_xml_tag(xml, "<metadata", m, close)) != std::string::npos) {
            const size_t me = xml.find('>', m);
            if (me == std::string::npos || me > close) break;
            if (xml_attr(xml, m, me, "key") == "name") {
              const std::string val = xml_unescape(xml_attr(xml, m, me, "value"));
              if (!val.empty()) object_names_by_id[id] = val;
              break;
            }
            m = me + 1;
          }
        }
        pos = tag_end + 1;
      }
      pos = 0;
      while ((pos = find_xml_tag(xml, "<plate", pos, xml.size())) != std::string::npos) {
        const size_t tag_end = xml.find('>', pos);
        if (tag_end == std::string::npos) break;
        size_t plate_end = xml.find("</plate>", tag_end);
        if (plate_end == std::string::npos) plate_end = xml.size();
        int plater_id = -1;
        std::string plater_name;
        size_t m = tag_end;
        while ((m = find_xml_tag(xml, "<metadata", m, plate_end)) != std::string::npos) {
          const size_t me = xml.find('>', m);
          if (me == std::string::npos || me > plate_end) break;
          const std::string k = xml_attr(xml, m, me, "key");
          const std::string v = xml_unescape(xml_attr(xml, m, me, "value"));
          if (k == "plater_id") {
            int tmp = 0;
            if (parse_int_string(trim_ws(v), &tmp)) plater_id = tmp;
          } else if (k == "plater_name") {
            const std::string t = trim_ws(v);
            if (!t.empty()) plater_name = t;
          }
          m = me + 1;
        }
        if (plater_id > 0 && !plater_name.empty()) plate_names[plater_id] = plater_name;
        if (plater_id > 0) {
          size_t inst = tag_end;
          while ((inst = find_xml_tag(xml, "<model_instance", inst, plate_end)) != std::string::npos) {
            const size_t ie = xml.find('>', inst);
            if (ie == std::string::npos || ie > plate_end) break;
            size_t iend = xml.find("</model_instance>", ie);
            if (iend == std::string::npos || iend > plate_end) iend = plate_end;
            size_t mm = ie;
            while ((mm = find_xml_tag(xml, "<metadata", mm, iend)) != std::string::npos) {
              const size_t mme = xml.find('>', mm);
              if (mme == std::string::npos || mme > iend) break;
              if (xml_attr(xml, mm, mme, "key") == "object_id") {
                const std::string oid = xml_unescape(xml_attr(xml, mm, mme, "value"));
                if (!oid.empty()) {
                  auto &vec = plate_object_ids[plater_id];
                  if (std::find(vec.begin(), vec.end(), oid) == vec.end()) vec.push_back(oid);
                }
              }
              mm = mme + 1;
            }
            inst = ie + 1;
          }
        }
        pos = tag_end + 1;
      }
    }
  }

  // slice_info.config: per-plate metadata/filaments/objects keyed by `index`.
  // Upstream decodes it as UTF-8, parses it with ElementTree and lets conversion
  // errors (bad filament id / used_m) abort the whole plates payload, so any of
  // those failures here returns the full-shape response with plates=[].
  std::map<int, PlateInfo> slice_meta;
  if (const ZipEntry *e = index.find("Metadata/slice_info.config")) {
    std::vector<uint8_t> bytes;
    if (extract_entry(index, *e, kMaxEntrySize, bytes)) {
      const std::string xml = text_of(bytes);
      if (!xml_well_formed(xml)) {
        cJSON_Delete(project);
        return result;
      }
      bool abort_plates = false;
      size_t pos = 0;
      while (!abort_plates && (pos = find_xml_tag(xml, "<plate", pos, xml.size())) != std::string::npos) {
        const size_t tag_end = xml.find('>', pos);
        if (tag_end == std::string::npos) break;
        size_t plate_end = xml.find("</plate>", tag_end);
        if (plate_end == std::string::npos) plate_end = xml.size();
        int plate_index = 0;
        bool has_index = false;
        PlateInfo info;
        size_t m = tag_end;
        while ((m = find_xml_tag(xml, "<metadata", m, plate_end)) != std::string::npos) {
          const size_t me = xml.find('>', m);
          if (me == std::string::npos || me > plate_end) break;
          const std::string k = xml_attr(xml, m, me, "key");
          const std::string v = xml_unescape(xml_attr(xml, m, me, "value"));
          if (k == "index") {
            int64_t tmp = 0;
            if (parse_py_int(v, &tmp)) {
              plate_index = static_cast<int>(tmp);
              has_index = true;
            }
          } else if (k == "prediction") {
            int64_t secs = 0;
            if (parse_py_int(v, &secs)) {
              info.has_time = true;
              info.print_time_seconds = secs;
            }
          } else if (k == "weight") {
            double w = 0.0;
            if (parse_py_float(v, &w)) {
              info.has_weight = true;
              info.filament_used_grams = w;
            }
          } else if (k == "curr_bed_type") {
            if (!v.empty()) {
              info.has_bed_type = true;
              info.bed_type = trim_ws(v);
            }
          }
          m = me + 1;
        }
        if (has_index) {
          // Filaments in this plate.
          size_t f = tag_end;
          while ((f = find_xml_tag(xml, "<filament", f, plate_end)) != std::string::npos) {
            const size_t fe = xml.find('>', f);
            if (fe == std::string::npos || fe > plate_end) break;
            const std::string id_raw = xml_attr(xml, f, fe, "id");
            const std::string grams_raw = xml_attr(xml, f, fe, "used_g");
            double grams = 0.0;
            if (!parse_py_float(grams_raw, &grams)) grams = 0.0;
            if (slice_filament_used(xml, f, fe, grams) && !id_raw.empty()) {
              int64_t slot = 0;
              if (!parse_py_int(id_raw, &slot)) {
                abort_plates = true;
                break;
              }
              const std::string raw_m = xml_attr(xml, f, fe, "used_m");
              double used_m = 0.0;
              if (!raw_m.empty() && !parse_py_float(raw_m, &used_m)) {
                abort_plates = true;
                break;
              }
              PlateFilament pf;
              pf.slot_id = static_cast<int>(slot);
              pf.type = xml_unescape(xml_attr(xml, f, fe, "type"));
              pf.color = xml_unescape(xml_attr(xml, f, fe, "color"));
              pf.tray_info_idx = xml_attr(xml, f, fe, "tray_info_idx");
              pf.used_grams = std::round(grams * 10.0) / 10.0;
              pf.used_meters = used_m;
              info.filaments.push_back(pf);
            }
            f = fe + 1;
          }
          if (abort_plates) break;
          std::sort(info.filaments.begin(), info.filaments.end(),
                    [](const PlateFilament &a, const PlateFilament &b) { return a.slot_id < b.slot_id; });
          // Direct <object name="..."> children.
          size_t ob = tag_end;
          while ((ob = find_xml_tag(xml, "<object", ob, plate_end)) != std::string::npos) {
            const size_t oe = xml.find('>', ob);
            if (oe == std::string::npos || oe > plate_end) break;
            const std::string oname = xml_unescape(xml_attr(xml, ob, oe, "name"));
            if (!oname.empty() && std::find(info.objects.begin(), info.objects.end(), oname) == info.objects.end()) {
              info.objects.push_back(oname);
            }
            ob = oe + 1;
          }
          info.index = plate_index;
          slice_meta[plate_index] = info;
        }
        pos = tag_end + 1;
      }
      if (abort_plates) {
        cJSON_Delete(project);
        return result;
      }
    }
  }

  // Metadata/plate_<n>.json bbox_objects fallback for object names.
  std::map<int, std::vector<std::string>> plate_json_objects;
  for (const auto &e : index.entries) {
    int idx = 0;
    if (!ends_with_str(e.first, ".json") || !plate_member_index(e.first, &idx)) continue;
    std::vector<uint8_t> bytes;
    if (!extract_entry(index, e.second, kMaxEntrySize, bytes)) continue;
    cJSON *root = cJSON_ParseWithLength(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (root == nullptr) continue;
    if (cJSON_IsObject(root)) {
      const cJSON *bbox = cJSON_GetObjectItemCaseSensitive(root, "bbox_objects");
      const cJSON *it = nullptr;
      if (cJSON_IsArray(bbox)) {
        cJSON_ArrayForEach(it, bbox) {
          if (!cJSON_IsObject(it)) continue;
          const cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "name");
          if (!cJSON_IsString(nm) || nm->valuestring == nullptr || nm->valuestring[0] == '\0') continue;
          auto &vec = plate_json_objects[idx];
          if (std::find(vec.begin(), vec.end(), nm->valuestring) == vec.end()) vec.push_back(nm->valuestring);
        }
      }
    }
    cJSON_Delete(root);
  }

  for (int idx : index_set) {
    PlateInfo p;
    p.index = idx;
    auto mit = slice_meta.find(idx);
    if (mit != slice_meta.end()) p = mit->second;
    const std::string thumb_name = "Metadata/plate_" + std::to_string(idx) + ".png";
    p.has_thumbnail = index.find(thumb_name.c_str()) != nullptr;
    if (p.objects.empty()) {
      auto jit = plate_json_objects.find(idx);
      if (jit != plate_json_objects.end()) p.objects = jit->second;
    }
    if (p.objects.empty()) {
      auto oit = plate_object_ids.find(idx);
      if (oit != plate_object_ids.end()) {
        for (const auto &oid : oit->second) {
          auto nit = object_names_by_id.find(oid);
          p.objects.push_back(nit != object_names_by_id.end() ? nit->second : ("Object " + oid));
        }
      }
    }
    std::string name;
    auto nit = plate_names.find(idx);
    if (nit != plate_names.end()) name = nit->second;
    if (name.empty() && !p.objects.empty()) name = p.objects.front();
    if (!name.empty()) {
      p.has_name = true;
      p.name = name;
    }
    result.plates.push_back(p);
  }
  if (!result.has_gcode) {
    // Unsliced project: every plate gets the project's mixes (upstream scopes
    // by 3MF solid paint_color geometry, not parsed on the P4).
    if (result.has_mixed_filaments) {
      const std::vector<MixedFilament> mixes = project_mixed_filaments(project, nullptr);
      for (auto &p : result.plates) p.mixed_filaments = mixes;
    }
  } else {
    for (auto &p : result.plates) p.mixed_filaments = extract_mixed_from_slice(project, index, p.index, true);
  }
  cJSON_Delete(project);
  return result;
}

bool extract_plate_thumbnail(const uint8_t *data, size_t len, int64_t plate_index, std::vector<uint8_t> *out) {
  if (out != nullptr) out->clear();
  if (data == nullptr || out == nullptr || len < 22) return false;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return false;
  const std::string name = "Metadata/plate_" + std::to_string(plate_index) + ".png";
  const ZipEntry *e = index.find(name.c_str());
  if (e == nullptr) return false;
  if (e->uncomp_size == 0) return true;
  std::vector<uint8_t> bytes;
  if (!extract_entry(index, *e, kMaxThumbSize, bytes)) return false;
  out->swap(bytes);
  return true;
}



PlatePreviewResult extract_plate_preview(const uint8_t *data, size_t len, std::vector<uint8_t> *out) {
  if (out == nullptr) return PlatePreviewResult::kNotFound;
  out->clear();
  if (data == nullptr || len < 22) return PlatePreviewResult::kInvalidZip;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return PlatePreviewResult::kInvalidZip;
  int plate_num = 1;
  if (const ZipEntry *se = index.find("Metadata/slice_info.config")) {
    std::vector<uint8_t> bytes;
    if (se->uncomp_size > 0 && extract_entry(index, *se, 4 * 1024 * 1024, bytes)) {
      const std::string xml = text_of(bytes);
      const size_t plate_pos = xml.find("<plate");
      if (plate_pos != std::string::npos) {
        const size_t plate_end = xml.find("</plate>", plate_pos);
        const size_t limit = plate_end == std::string::npos ? xml.size() : plate_end;
        size_t pos = plate_pos;
        while ((pos = xml.find("<metadata", pos)) != std::string::npos && pos < limit) {
          const size_t tag_end = xml.find('>', pos);
          if (tag_end == std::string::npos || tag_end > limit) break;
          const std::string key = xml_attr(xml, pos, tag_end, "key");
          const std::string value = xml_attr(xml, pos, tag_end, "value");
          if (key == "index") {
            char *end = nullptr;
            const long v = strtol(value.c_str(), &end, 10);
            if (!value.empty() && end != value.c_str() && *end == '\0') plate_num = static_cast<int>(v);
            break;
          }
          pos = tag_end + 1;
        }
      }
    }
  }
  auto try_extract = [&](const std::string &name) -> bool {
    const ZipEntry *e = index.find(name.c_str());
    if (e == nullptr) return false;
    if (e->uncomp_size == 0) return false;
    std::vector<uint8_t> bytes;
    if (!extract_entry(index, *e, 16 * 1024 * 1024, bytes)) return false;
    out->swap(bytes);
    return true;
  };
  if (try_extract("Metadata/plate_" + std::to_string(plate_num) + ".png")) return PlatePreviewResult::kOk;
  if (try_extract("Metadata/plate_1.png")) return PlatePreviewResult::kOk;
  if (try_extract("Metadata/thumbnail.png")) return PlatePreviewResult::kOk;
  for (const auto &entry : index.entries) {
    const std::string &name = entry.first;
    if (name.rfind("Metadata/plate_", 0) == 0 && name.size() > 4 &&
        name.compare(name.size() - 4, 4, ".png") == 0 && name.find("_small") == std::string::npos) {
      if (try_extract(name)) return PlatePreviewResult::kOk;
    }
  }
  return PlatePreviewResult::kNotFound;
}

FilamentRequirementsResult extract_filament_requirements(const uint8_t *data, size_t len, int plate_id,
                                                         bool has_plate, bool full_slots) {
  FilamentRequirementsResult res;
  if (data == nullptr || len < 22) return res;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return res;
  cJSON *project = parse_project_settings(index);

  // Mixed slots and the layer-height flag are computed before slice_info parsing
  // (upstream reads them first and each helper swallows its own errors).
  res.mixed_filaments = extract_mixed_from_slice(project, index, plate_id, has_plate);
  res.variable_layer_height = has_layer_height_profile(index);

  std::vector<FilamentReq> used;
  bool aborted = false;
  const ZipEntry *se = index.find("Metadata/slice_info.config");
  if (se != nullptr) {
    std::vector<uint8_t> bytes;
    std::string xml;
    bool ok = false;
    if (extract_entry(index, *se, kMaxEntrySize, bytes)) {
      xml = text_of(bytes);
      ok = xml_well_formed(xml);
    }
    if (!ok) {
      aborted = true;
    } else {
      auto collect_from = [&](size_t begin, size_t end) {
        size_t f = begin;
        while ((f = find_xml_tag(xml, "<filament", f, end)) != std::string::npos) {
          const size_t fe = xml.find('>', f);
          if (fe == std::string::npos || fe > end) break;
          const std::string id_raw = xml_unescape(xml_attr(xml, f, fe, "id"));
          const std::string used_g_raw = xml_attr(xml, f, fe, "used_g");
          double grams = 0.0;
          if (!parse_py_float(used_g_raw.empty() ? std::string("0") : used_g_raw, &grams)) grams = 0.0;
          if (slice_filament_used(xml, f, fe, grams) && !id_raw.empty()) {
            int64_t slot = 0;
            if (!parse_py_int(id_raw, &slot)) {
              aborted = true;
              break;
            }
            const std::string used_m_raw = xml_attr(xml, f, fe, "used_m");
            double used_m = 0.0;
            if (!used_m_raw.empty() && !parse_py_float(used_m_raw, &used_m)) {
              aborted = true;
              break;
            }
            FilamentReq r;
            r.slot_id = static_cast<int>(slot);
            r.type = xml_unescape(xml_attr(xml, f, fe, "type"));
            r.color = xml_unescape(xml_attr(xml, f, fe, "color"));
            r.tray_info_idx = xml_unescape(xml_attr(xml, f, fe, "tray_info_idx"));
            r.has_tray_info_idx = true;
            r.used_grams = std::round(grams * 10.0) / 10.0;
            r.used_meters = used_m;
            r.used_in_plate = true;
            used.push_back(r);
          }
          f = fe + 1;
        }
      };
      if (has_plate) {
        size_t pos = 0;
        while (!aborted && (pos = find_xml_tag(xml, "<plate", pos, xml.size())) != std::string::npos) {
          const size_t tag_end = xml.find('>', pos);
          if (tag_end == std::string::npos) break;
          size_t plate_end = xml.find("</plate>", tag_end);
          if (plate_end == std::string::npos) plate_end = xml.size();
          int plate_index = 0;
          bool has_index = false;
          size_t m = tag_end;
          while ((m = find_xml_tag(xml, "<metadata", m, plate_end)) != std::string::npos) {
            const size_t me = xml.find('>', m);
            if (me == std::string::npos || me > plate_end) break;
            if (xml_attr(xml, m, me, "key") == "index") {
              std::string raw = xml_unescape(xml_attr(xml, m, me, "value"));
              if (raw.empty()) raw = "0";
              int64_t v = 0;
              if (parse_py_int(raw, &v)) {
                plate_index = static_cast<int>(v);
                has_index = true;
              }
              break;
            }
            m = me + 1;
          }
          if (has_index && plate_index == plate_id) {
            collect_from(tag_end, plate_end);
            break;
          }
          pos = tag_end + 1;
        }
      } else {
        collect_from(0, xml.size());
      }
    }
  }
  if (!aborted) {
    if (full_slots && !used.empty()) used = expand_to_project_slots(project, used);
    if (used.empty()) {
      std::vector<FilamentReq> project_filaments = extract_project_filaments(project);
      // mark_used_through_mixes without geometry/sidecar data: used_slot_ids
      // is unknown, so every project row counts as used and all project mixes
      // are returned.
      if (res.mixed_filaments.empty()) res.mixed_filaments = project_mixed_filaments(project, nullptr);
      for (auto &f : project_filaments) f.used_in_plate = true;
      used = project_filaments;
    }
    std::stable_sort(used.begin(), used.end(),
                     [](const FilamentReq &a, const FilamentReq &b) { return a.slot_id < b.slot_id; });
  }
  res.filaments = used;
  cJSON_Delete(project);
  return res;
}



ArchiveCapabilities extract_capabilities(const uint8_t *data, size_t len) {
  ArchiveCapabilities out;
  if (data == nullptr || len < 22) return out;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return out;
  out.valid_zip = true;
  cJSON *project = parse_project_settings(index);
  // Mesh detection: any *.model member with <mesh or <vertex.
  for (const auto &e : index.entries) {
    if (!ends_with_str(e.first, ".model")) continue;
    std::vector<uint8_t> bytes;
    if (!extract_entry(index, e.second, kMaxEntrySize, bytes)) continue;
    const std::string xml = text_of(bytes);
    if (xml.find("<vertex") != std::string::npos || xml.find("<mesh") != std::string::npos) {
      out.has_model = true;
      break;
    }
  }
  for (const auto &e : index.entries) {
    if (ends_with_str(e.first, ".gcode")) {
      out.has_gcode = true;
      break;
    }
  }
  if (project != nullptr) {
    double x = 0.0, y = 0.0, z = 0.0;
    if (compute_build_volume(project, &x, &y, &z)) {
      out.build_volume_x = x;
      out.build_volume_y = y;
      out.build_volume_z = z;
    }
  }
  // Sliced filament tool colors.
  std::vector<std::string> slice_colors;
  if (const ZipEntry *se = index.find("Metadata/slice_info.config")) {
    std::vector<uint8_t> bytes;
    if (extract_entry(index, *se, kMaxEntrySize, bytes)) {
      const std::string xml = text_of(bytes);
      if (xml_well_formed(xml)) {
        std::map<int, std::string> by_tool;
        size_t f = 0;
        while ((f = find_xml_tag(xml, "<filament", f, xml.size())) != std::string::npos) {
          const size_t fe = xml.find('>', f);
          if (fe == std::string::npos) break;
          const std::string fid = xml_unescape(xml_attr(xml, f, fe, "id"));
          const std::string color = xml_unescape(xml_attr(xml, f, fe, "color"));
          double grams = 0.0;
          if (!parse_py_float(xml_attr(xml, f, fe, "used_g"), &grams)) grams = 0.0;
          if (!fid.empty() && !color.empty()) {
            int64_t id = 0;
            if (parse_py_int(fid, &id) && id - 1 >= 0 && grams > 0.0) {
              by_tool[static_cast<int>(id - 1)] = color;
            }
          }
          f = fe + 1;
        }
        size_t m = 0;
        while ((m = find_xml_tag(xml, "<mixed_filament", m, xml.size())) != std::string::npos) {
          const size_t me = xml.find('>', m);
          if (me == std::string::npos) break;
          const std::string sid = xml_unescape(xml_attr(xml, m, me, "id"));
          const std::string color = xml_unescape(xml_attr(xml, m, me, "color"));
          int64_t slot = 0;
          if (parse_py_int(sid, &slot) && slot >= 1 && !color.empty()) {
            if (by_tool.find(static_cast<int>(slot - 1)) == by_tool.end()) by_tool[static_cast<int>(slot - 1)] = color;
          }
          m = me + 1;
        }
        if (!by_tool.empty()) {
          const int max_tool = by_tool.rbegin()->first;
          for (int i = 0; i <= max_tool; i++) {
            auto it = by_tool.find(i);
            slice_colors.push_back(it != by_tool.end() ? it->second : std::string("#00AE42"));
          }
        }
      }
    }
  }
  if (!slice_colors.empty()) {
    out.filament_colors = slice_colors;
  } else if (project != nullptr) {
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(project, "filament_colour");
    if (cJSON_IsArray(arr)) {
      const cJSON *it = nullptr;
      cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring != nullptr && it->valuestring[0] != '\0') {
          out.filament_colors.push_back(it->valuestring);
        }
      }
    }
  }
  cJSON_Delete(project);
  return out;
}

namespace {

bool entry_payload(const ZipIndex &index, const ZipEntry &e, const uint8_t **src, size_t *src_len) {
  if (e.local_offset + 30 > index.len) return false;
  const uint8_t *l = index.data + e.local_offset;
  if (rd32(l) != kSigLocal) return false;
  const uint16_t nlen = rd16(l + 26);
  const uint16_t elen = rd16(l + 28);
  const size_t data_off = static_cast<size_t>(e.local_offset) + 30 + nlen + elen;
  if (data_off + e.comp_size > index.len) return false;
  *src = index.data + data_off;
  *src_len = e.comp_size;
  return true;
}

struct MeshFilter {
  std::string out;
  std::string pending;
  bool in_mesh = false;
  bool overflow = false;
  size_t cap = 0;
};

void mesh_filter_feed(MeshFilter &f, const uint8_t *p, size_t n) {
  if (f.overflow) return;
  std::string data = f.pending;
  f.pending.clear();
  data.append(reinterpret_cast<const char *>(p), n);
  const std::string open_tag = "<mesh";
  const std::string close_tag = "</mesh>";
  size_t pos = 0;
  while (true) {
    if (f.in_mesh) {
      const size_t end = data.find(close_tag, pos);
      if (end == std::string::npos) {
        const size_t keep = data.size() > close_tag.size() ? data.size() - close_tag.size() + 1 : 0;
        f.pending = data.substr(std::max(pos, keep));
        break;
      }
      pos = end + close_tag.size();
      f.in_mesh = false;
    } else {
      const size_t start = data.find(open_tag, pos);
      if (start == std::string::npos) {
        const size_t keep = data.size() > open_tag.size() ? data.size() - open_tag.size() + 1 : 0;
        const size_t k = std::max(pos, keep);
        f.out.append(data, pos, k - pos);
        f.pending = data.substr(k);
        break;
      }
      f.out.append(data, pos, start - pos);
      pos = start + open_tag.size();
      f.in_mesh = true;
    }
    if (f.cap > 0 && f.out.size() > f.cap) {
      f.overflow = true;
      f.out.clear();
      f.pending.clear();
      return;
    }
  }
  if (f.cap > 0 && f.out.size() > f.cap) {
    f.overflow = true;
    f.out.clear();
    f.pending.clear();
  }
}

int mesh_filter_cb(const void *buf, int len, void *user) {
  MeshFilter *f = static_cast<MeshFilter *>(user);
  mesh_filter_feed(*f, static_cast<const uint8_t *>(buf), static_cast<size_t>(len));
  return f->overflow ? 0 : 1;
}

bool extract_model_filtered(const ZipIndex &index, const ZipEntry &e, size_t cap, std::string *out) {
  const uint8_t *src = nullptr;
  size_t src_len = 0;
  if (!entry_payload(index, e, &src, &src_len)) return false;
  MeshFilter f;
  f.cap = cap;
  if (e.method == 0) {
    if (e.comp_size != e.uncomp_size) return false;
    mesh_filter_feed(f, src, src_len);
  } else if (e.method == 8) {
    size_t in_len = src_len;
    const int rc = tinfl_decompress_mem_to_callback(src, &in_len, mesh_filter_cb, &f, 0);
    if (rc <= 0) return false;
  } else {
    return false;
  }
  if (f.overflow) return false;
  if (!f.in_mesh) f.out += f.pending;
  *out = std::move(f.out);
  return true;
}

std::string html_unescape_once(const std::string &s) {
  struct Named {
    const char *name;
    const char *value;
  };
  static const Named kNamed[] = {
      {"amp", "&"},        {"lt", "<"},          {"gt", ">"},         {"quot", "\""},
      {"apos", "'"},       {"nbsp", "\xC2\xA0"}, {"copy", "\xC2\xA9"}, {"reg", "\xC2\xAE"},
      {"trade", "\xE2\x84\xA2"}, {"hellip", "\xE2\x80\xA6"}, {"mdash", "\xE2\x80\x94"},
      {"ndash", "\xE2\x80\x93"}, {"lsquo", "\xE2\x80\x98"}, {"rsquo", "\xE2\x80\x99"},
      {"ldquo", "\xE2\x80\x9C"}, {"rdquo", "\xE2\x80\x9D"}, {"laquo", "\xC2\xAB"},
      {"raquo", "\xC2\xBB"}, {"bull", "\xE2\x80\xA2"}, {"middot", "\xC2\xB7"},
      {"deg", "\xC2\xB0"}, {"plusmn", "\xC2\xB1"}, {"times", "\xC3\x97"},
      {"divide", "\xC3\xB7"}, {"euro", "\xE2\x82\xAC"}, {"pound", "\xC2\xA3"},
      {"yen", "\xC2\xA5"}, {"cent", "\xC2\xA2"}, {"sect", "\xC2\xA7"},
      {"para", "\xC2\xB6"}, {"frac12", "\xC2\xBD"}, {"frac14", "\xC2\xBC"},
      {"frac34", "\xC2\xBE"}, {"sup2", "\xC2\xB2"}, {"sup3", "\xC2\xB3"},
      {"micro", "\xC2\xB5"}, {"acute", "\xC2\xB4"}, {"uml", "\xC2\xA8"},
      {"or", "\xE2\x88\xA8"}, {"trans", "\xE2\x88\x87"}, {"rarr", "\xE2\x86\x92"},
      {"larr", "\xE2\x86\x90"}, {"uarr", "\xE2\x86\x91"}, {"darr", "\xE2\x86\x93"},
      {"harr", "\xE2\x86\x94"}, {"minus", "\xE2\x88\x92"}, {"le", "\xE2\x89\xA4"},
      {"ge", "\xE2\x89\xA5"}, {"ne", "\xE2\x89\xA0"}, {"asymp", "\xE2\x89\x88"},
      {"infin", "\xE2\x88\x9E"}, {"check", "\xE2\x9C\x93"}, {"cross", "\xE2\x9C\x97"},
  };
  auto append_utf8 = [](std::string &out, uint32_t cp) {
    if (cp <= 0x7F) {
      out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  };
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    if (s[i] != '&') {
      out += s[i++];
      continue;
    }
    const size_t semi = s.find(';', i + 1);
    if (semi == std::string::npos || semi - i > 32) {
      out += s[i++];
      continue;
    }
    const std::string ent = s.substr(i + 1, semi - i - 1);
    if (!ent.empty() && ent[0] == '#') {
      bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
      size_t k = hex ? 2 : 1;
      uint32_t cp = 0;
      bool any = false;
      bool ok = true;
      for (; k < ent.size(); k++) {
        const char c = ent[k];
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0) {
          ok = false;
          break;
        }
        any = true;
        if (cp <= 0x10FFFF) cp = cp * (hex ? 16 : 10) + static_cast<uint32_t>(d);
      }
      if (ok && any) {
        if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        append_utf8(out, cp);
        i = semi + 1;
        continue;
      }
      out += s[i++];
      continue;
    }
    bool found = false;
    for (const auto &n : kNamed) {
      if (ent == n.name) {
        out += n.value;
        found = true;
        break;
      }
    }
    if (found) {
      i = semi + 1;
      continue;
    }
    out += s[i++];
  }
  return out;
}

std::string trim_python_strip(const std::string &s) {
  size_t b = 0, e = s.size();
  auto is_ws_at = [&s](size_t pos, size_t *len) -> bool {
    const unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c <= 0x20) {
      *len = 1;
      return true;
    }
    if (c == 0xC2 && pos + 1 < s.size() && static_cast<unsigned char>(s[pos + 1]) == 0xA0) {
      *len = 2;
      return true;
    }
    return false;
  };
  while (b < e) {
    size_t n = 0;
    if (!is_ws_at(b, &n) || b + n > e) break;
    b += n;
  }
  while (e > b) {
    if (static_cast<unsigned char>(s[e - 1]) <= 0x20) {
      e--;
      continue;
    }
    if (e >= b + 2 && static_cast<unsigned char>(s[e - 2]) == 0xC2 &&
        static_cast<unsigned char>(s[e - 1]) == 0xA0) {
      e -= 2;
      continue;
    }
    break;
  }
  return s.substr(b, e - b);
}

std::string decode_project_value(const std::string &raw) {
  std::string decoded = trim_python_strip(raw);
  for (int iter = 0; iter < 16; iter++) {
    const std::string next = html_unescape_once(decoded);
    if (next == decoded) break;
    decoded = next;
  }
  std::string out;
  out.reserve(decoded.size());
  for (size_t i = 0; i < decoded.size(); i++) {
    if (i + 1 < decoded.size() && static_cast<unsigned char>(decoded[i]) == 0xC2 &&
        static_cast<unsigned char>(decoded[i + 1]) == 0xA0) {
      out += ' ';
      i++;
    } else {
      out += decoded[i];
    }
  }
  return out;
}

std::string html_escape_quoted(const std::string &s) {
  std::string out;
  out.reserve(s.size());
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

bool starts_with_project_prefix(const std::string &s, const char *prefix) {
  const size_t n = std::strlen(prefix);
  return s.size() >= n && s.compare(0, n, prefix) == 0;
}

void append_u16(std::vector<uint8_t> &out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void append_u32(std::vector<uint8_t> &out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

uint32_t crc32_bytes(const uint8_t *data, size_t len) {
  static uint32_t table[256];
  static bool ready = false;
  if (!ready) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    ready = true;
  }
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) c = table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

}  // namespace

ProjectPage extract_project_page(const uint8_t *data, size_t len) {
  ProjectPage out;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return out;
  out.valid_zip = true;
  if (const ZipEntry *model = index.find("3D/3dmodel.model")) {
    std::string xml;
    if (extract_model_filtered(index, *model, 8 * 1024 * 1024, &xml)) {
      struct FieldMap {
        const char *xml_name;
        const char *key;
      };
      static const FieldMap kFields[] = {
          {"Title", "title"},
          {"Description", "description"},
          {"Designer", "designer"},
          {"DesignerUserId", "designer_user_id"},
          {"License", "license"},
          {"Copyright", "copyright"},
          {"CreationDate", "creation_date"},
          {"ModificationDate", "modification_date"},
          {"Origin", "origin"},
          {"ProfileTitle", "profile_title"},
          {"ProfileDescription", "profile_description"},
          {"ProfileCover", "profile_cover"},
          {"ProfileUserId", "profile_user_id"},
          {"ProfileUserName", "profile_user_name"},
          {"DesignModelId", "design_model_id"},
          {"DesignProfileId", "design_profile_id"},
          {"DesignRegion", "design_region"},
      };
      size_t from = 0;
      while (from < xml.size()) {
        const size_t p = xml.find("<metadata", from);
        if (p == std::string::npos) break;
        size_t q = p + 9;
        if (q >= xml.size() || !std::isspace(static_cast<unsigned char>(xml[q]))) {
          from = p + 9;
          continue;
        }
        while (q < xml.size() && std::isspace(static_cast<unsigned char>(xml[q]))) q++;
        if (xml.compare(q, 6, "name=\"") != 0) {
          from = p + 9;
          continue;
        }
        const size_t name_start = q + 6;
        const size_t name_end = xml.find('"', name_start);
        if (name_end == std::string::npos) break;
        const size_t tag_end = xml.find('>', name_end);
        if (tag_end == std::string::npos) break;
        const size_t value_start = tag_end + 1;
        const size_t lt = xml.find('<', value_start);
        if (lt == std::string::npos) break;
        if (xml.compare(lt, 11, "</metadata>") != 0) {
          from = p + 9;
          continue;
        }
        const std::string xml_name = xml.substr(name_start, name_end - name_start);
        const std::string raw_value = xml.substr(value_start, lt - value_start);
        for (const auto &fm : kFields) {
          if (xml_name == fm.xml_name) {
            const std::string decoded = decode_project_value(raw_value);
            if (decoded.empty()) out.fields.erase(fm.key);
            else out.fields[fm.key] = decoded;
            break;
          }
        }
        from = lt + 11;
      }
    }
  }
  const char *kModelPrefix = "Auxiliaries/Model Pictures/";
  const char *kProfilePrefix = "Auxiliaries/Profile Pictures/";
  const char *kThumbPrefix = "Auxiliaries/.thumbnails/";
  for (const auto &entry : index.entries) {
    const std::string &name = entry.first;
    if (starts_with_project_prefix(name, kModelPrefix)) {
      if (name.size() > std::strlen(kModelPrefix) && name.back() != '/') out.model_pictures.push_back(name);
    } else if (starts_with_project_prefix(name, kProfilePrefix)) {
      if (name.size() > std::strlen(kProfilePrefix) && name.back() != '/') out.profile_pictures.push_back(name);
    } else if (starts_with_project_prefix(name, kThumbPrefix)) {
      if (name.size() > std::strlen(kThumbPrefix) && name.back() != '/') out.thumbnails.push_back(name);
    }
  }
  return out;
}

bool extract_zip_entry_bytes(const uint8_t *data, size_t len, const std::string &name, size_t max_size,
                             std::vector<uint8_t> *out) {
  if (out == nullptr) return false;
  ZipIndex index;
  if (!parse_zip(data, len, index)) return false;
  for (const auto &entry : index.entries) {
    if (entry.first != name) continue;
    const ZipEntry &e = entry.second;
    if (e.uncomp_size > max_size) return false;
    if (e.uncomp_size == 0) {
      out->clear();
      return true;
    }
    return extract_entry(index, e, max_size, *out);
  }
  return false;
}

bool rewrite_zip_replace_entry(const uint8_t *data, size_t len, const std::string &entry_name,
                               const uint8_t *new_data, size_t new_len, std::vector<uint8_t> *out) {
  if (out == nullptr) return false;
  ZipIndex index;
  if (!parse_zip(data, len, index) || index.entries.size() > 0xFFFF) return false;
  struct Written {
    std::string name;
    uint32_t crc = 0;
    uint32_t size = 0;
    uint32_t offset = 0;
  };
  std::vector<Written> written;
  written.reserve(index.entries.size());
  std::vector<uint8_t> buf;
  auto fail = [&buf]() {
    buf.clear();
    buf.shrink_to_fit();
    return false;
  };
  for (const auto &entry : index.entries) {
    const std::string &name = entry.first;
    const ZipEntry &e = entry.second;
    std::vector<uint8_t> content;
    if (name == entry_name) {
      if (new_len > 0xFFFFFFFFu || new_len > 32 * 1024 * 1024) return fail();
      if (new_data != nullptr && new_len > 0) content.assign(new_data, new_data + new_len);
    } else if (e.uncomp_size > 0) {
      if (e.uncomp_size > 32 * 1024 * 1024 || !extract_entry(index, e, 32 * 1024 * 1024, content)) return fail();
    }
    if (content.size() > 0xFFFFFFFFu || name.size() > 0xFFFF) return fail();
    Written w;
    w.name = name;
    w.size = static_cast<uint32_t>(content.size());
    w.crc = crc32_bytes(content.data(), content.size());
    w.offset = static_cast<uint32_t>(buf.size());
    if (buf.size() + 30 + name.size() + content.size() > 0xFFFFFFFFu) return fail();
    append_u32(buf, kSigLocal);
    append_u16(buf, 20);
    append_u16(buf, 0x0800);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0x21);
    append_u32(buf, w.crc);
    append_u32(buf, w.size);
    append_u32(buf, w.size);
    append_u16(buf, static_cast<uint16_t>(name.size()));
    append_u16(buf, 0);
    buf.insert(buf.end(), name.begin(), name.end());
    buf.insert(buf.end(), content.begin(), content.end());
    written.push_back(std::move(w));
  }
  const uint32_t cd_offset = static_cast<uint32_t>(buf.size());
  for (const auto &w : written) {
    if (buf.size() + 46 + w.name.size() > 0xFFFFFFFFu) return fail();
    append_u32(buf, kSigCentral);
    append_u16(buf, 20);
    append_u16(buf, 20);
    append_u16(buf, 0x0800);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0x21);
    append_u32(buf, w.crc);
    append_u32(buf, w.size);
    append_u32(buf, w.size);
    append_u16(buf, static_cast<uint16_t>(w.name.size()));
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u32(buf, 0);
    append_u32(buf, w.offset);
    buf.insert(buf.end(), w.name.begin(), w.name.end());
  }
  const uint32_t cd_size = static_cast<uint32_t>(buf.size()) - cd_offset;
  append_u32(buf, kSigEocd);
  append_u16(buf, 0);
  append_u16(buf, 0);
  append_u16(buf, static_cast<uint16_t>(written.size()));
  append_u16(buf, static_cast<uint16_t>(written.size()));
  append_u32(buf, cd_size);
  append_u32(buf, cd_offset);
  append_u16(buf, 0);
  *out = std::move(buf);
  return true;
}

bool build_zip_store(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &entries,
                     std::vector<uint8_t> *out) {
  if (out == nullptr || entries.size() > 0xFFFF) return false;
  struct Written {
    std::string name;
    uint32_t crc = 0;
    uint32_t size = 0;
    uint32_t offset = 0;
  };
  std::vector<Written> written;
  written.reserve(entries.size());
  std::vector<uint8_t> buf;
  auto fail = [&buf]() {
    buf.clear();
    buf.shrink_to_fit();
    return false;
  };
  for (const auto &entry : entries) {
    const std::string &name = entry.first;
    const std::vector<uint8_t> &content = entry.second;
    if (content.size() > 0xFFFFFFFFu || name.size() > 0xFFFF) return fail();
    Written w;
    w.name = name;
    w.size = static_cast<uint32_t>(content.size());
    w.crc = crc32_bytes(content.data(), content.size());
    w.offset = static_cast<uint32_t>(buf.size());
    if (buf.size() + 30 + name.size() + content.size() > 0xFFFFFFFFu) return fail();
    append_u32(buf, kSigLocal);
    append_u16(buf, 20);
    append_u16(buf, 0x0800);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0x21);
    append_u32(buf, w.crc);
    append_u32(buf, w.size);
    append_u32(buf, w.size);
    append_u16(buf, static_cast<uint16_t>(name.size()));
    append_u16(buf, 0);
    buf.insert(buf.end(), name.begin(), name.end());
    buf.insert(buf.end(), content.begin(), content.end());
    written.push_back(std::move(w));
  }
  const uint32_t cd_offset = static_cast<uint32_t>(buf.size());
  for (const auto &w : written) {
    if (buf.size() + 46 + w.name.size() > 0xFFFFFFFFu) return fail();
    append_u32(buf, kSigCentral);
    append_u16(buf, 20);
    append_u16(buf, 20);
    append_u16(buf, 0x0800);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0x21);
    append_u32(buf, w.crc);
    append_u32(buf, w.size);
    append_u32(buf, w.size);
    append_u16(buf, static_cast<uint16_t>(w.name.size()));
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u16(buf, 0);
    append_u32(buf, 0);
    append_u32(buf, w.offset);
    buf.insert(buf.end(), w.name.begin(), w.name.end());
  }
  const uint32_t cd_size = static_cast<uint32_t>(buf.size()) - cd_offset;
  append_u32(buf, kSigEocd);
  append_u16(buf, 0);
  append_u16(buf, 0);
  append_u16(buf, static_cast<uint16_t>(written.size()));
  append_u16(buf, static_cast<uint16_t>(written.size()));
  append_u32(buf, cd_size);
  append_u32(buf, cd_offset);
  append_u16(buf, 0);
  *out = std::move(buf);
  return true;
}

bool update_project_page_xml(const std::string &xml, const cJSON *updates, std::string *out) {
  if (updates == nullptr || !cJSON_IsObject(updates) || out == nullptr) return false;
  struct UpdateMap {
    const char *key;
    const char *xml_name;
  };
  static const UpdateMap kUpdates[] = {
      {"title", "Title"},
      {"description", "Description"},
      {"designer", "Designer"},
      {"license", "License"},
      {"copyright", "Copyright"},
      {"profile_title", "ProfileTitle"},
      {"profile_description", "ProfileDescription"},
  };
  std::string current = xml;
  for (const auto &u : kUpdates) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(updates, u.key);
    if (item == nullptr || cJSON_IsNull(item)) continue;
    if (!cJSON_IsString(item) || item->valuestring == nullptr) return false;
    const std::string escaped = html_escape_quoted(item->valuestring);
    const std::string xml_name = u.xml_name;
    std::string next;
    next.reserve(current.size());
    size_t pos = 0;
    while (pos < current.size()) {
      const size_t p = current.find("<metadata", pos);
      if (p == std::string::npos) {
        next.append(current, pos, std::string::npos);
        break;
      }
      size_t q = p + 9;
      bool name_ok = q < current.size() && std::isspace(static_cast<unsigned char>(current[q]));
      while (name_ok && q < current.size() && std::isspace(static_cast<unsigned char>(current[q]))) q++;
      if (!name_ok || current.compare(q, 6, "name=\"") != 0) {
        next.append(current, pos, p + 9 - pos);
        pos = p + 9;
        continue;
      }
      const size_t name_start = q + 6;
      const size_t name_end = current.find('"', name_start);
      if (name_end == std::string::npos) {
        next.append(current, pos, std::string::npos);
        break;
      }
      if (current.compare(name_start, name_end - name_start, xml_name) != 0) {
        next.append(current, pos, p + 9 - pos);
        pos = p + 9;
        continue;
      }
      const size_t tag_end = current.find('>', name_end);
      if (tag_end == std::string::npos) {
        next.append(current, pos, std::string::npos);
        break;
      }
      const size_t value_start = tag_end + 1;
      const size_t lt = current.find('<', value_start);
      if (lt == std::string::npos) {
        next.append(current, pos, std::string::npos);
        break;
      }
      if (current.compare(lt, 11, "</metadata>") != 0) {
        next.append(current, pos, p + 9 - pos);
        pos = p + 9;
        continue;
      }
      next.append(current, pos, value_start - pos);
      next += escaped;
      pos = lt;
    }
    current.swap(next);
  }
  *out = std::move(current);
  return true;
}

}  // namespace bamthreemf
