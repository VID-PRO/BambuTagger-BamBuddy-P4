#pragma once

// Minimal 3MF (ZIP container) metadata reader for the print archive slice.
// Extracts slice_info.config (timing/weight/filaments/bed type),
// project_settings.config (printer model, layer height, nozzle diameter,
// title) and the plate thumbnail PNG. Pure C++ + ROM miniz inflate.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bamthreemf {

struct Metadata {
  std::string print_name;
  std::string sliced_for_model;
  std::string filament_type;
  std::string filament_color;
  std::string bed_type;
  int64_t print_time_seconds = 0;
  double filament_used_grams = 0.0;
  double layer_height = 0.0;
  double nozzle_diameter = 0.0;
  bool has_time = false;
  bool has_grams = false;
  bool has_layer = false;
  bool has_nozzle = false;
  bool has_slice_info = false;
  bool has_gcode = false;  // any *.gcode member in the zip -> file_type "gcode.3mf"
  std::vector<uint8_t> thumbnail_png;
};

// Parses a 3MF ZIP archive from memory. Returns false only when the buffer is
// not a readable ZIP; missing/corrupt metadata entries simply leave fields
// unset (a valid but unsliced 3MF yields has_slice_info=false).
bool parse(const uint8_t *data, size_t len, Metadata *out);

// Selection of a `*.gcode` plate member for the gcode download routes.
// `plate == 0`: no explicit plate (lowest numbered plate_N.gcode, else the
// first `.gcode` member); `plate > 0`: exact `plate_N.gcode` (zero-padded
// numbers match too). `metadata_only` restricts candidates to `Metadata/...`
// (archive route); the library route accepts every `*.gcode` member.
enum class GcodeResult {
  kOk,
  kZipError,
  kNoGcode,
  kPlateNotFound,
  kTooLarge,
};
constexpr size_t kMaxGcodeBytes = 16 * 1024 * 1024;
GcodeResult extract_gcode(const uint8_t *data, size_t len, int plate, bool metadata_only,
                          std::vector<uint8_t> *out);

// Multi-plate dispatch default: when the ZIP holds at least two numbered
// `Metadata/plate_<digits>.gcode` members, returns the lowest plate number;
// otherwise 0 (single-plate/unsliced/non-3MF).
int default_multi_plate_id(const uint8_t *data, size_t len);

// Sorted unique filament types used by `Metadata/slice_info.config`
// filaments: `plate_id > 0` restricts to the <plate> whose first `index`
// metadata equals it (no match -> empty); `plate_id <= 0` scans every plate.
// A filament counts when `used_g > 0` or a slicer-used flag (`directly_used`,
// `used_for_object`, `used_for_support`) is "true". Unreadable ZIP / missing
// slice_info -> empty.
std::vector<std::string> used_filament_types(const uint8_t *data, size_t len, int plate_id);

}  // namespace bamthreemf
