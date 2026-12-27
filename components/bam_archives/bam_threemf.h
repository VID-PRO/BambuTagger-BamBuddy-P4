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

}  // namespace bamthreemf
