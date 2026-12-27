#include "bam_threemf.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

}  // namespace bamthreemf
