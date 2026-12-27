#pragma once

// Minimal 3MF (ZIP container) metadata reader for the print archive slice.
// Extracts slice_info.config (timing/weight/filaments/bed type),
// project_settings.config (printer model, layer height, nozzle diameter,
// title) and the plate thumbnail PNG. Pure C++ + ROM miniz inflate.

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "cJSON.h"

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

// Generic ZIP member listing (used by POST /library/files/extract-zip).
struct ZipMember {
  std::string name;
  std::vector<uint8_t> data;
  bool is_directory = false;
};
// False when the buffer is not a readable ZIP, an entry exceeds
// `max_entry_size`, or the total uncompressed bytes exceed `max_total_size`.
bool zip_read_all(const uint8_t *data, size_t len, size_t max_entry_size, size_t max_total_size,
                  std::vector<ZipMember> *out);
// Builds a fresh ZIP archive with uncompressed (STORE) entries; used by
// GET /projects/{id}/export (project.json + linked library files).
bool build_zip_store(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &entries,
                     std::vector<uint8_t> *out);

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

// Plate metadata for GET /{archives|library/files}/{id}/plates: plate indices
// come from `Metadata/plate_<n>.gcode` members, else from `Metadata/plate_<n>`
// `.json`/`.png` members; per-plate names/objects follow upstream
// (model_settings.config plater_name/object_id, slice_info objects, plate JSON
// bbox_objects, "Object <id>" fallback). Core fields only: mixed filaments,
// embedded presets, design overrides and build volume are not parsed.
// Mixed virtual filament slot (#3901): never mapped to a tray; prints as
// alternating sub-layers of physical slots (`components` are 1-based).
struct MixedFilament {
  int slot_id = 0;
  std::string type, color;
  std::vector<int> components;
  std::vector<double> ratios;
  bool has_gradient = false;
  double gradient_start = 0.0;
  double gradient_end = 0.0;
};
struct PlateFilament {
  int slot_id = 0;
  std::string type, color, tray_info_idx;
  double used_grams = 0.0;
  double used_meters = 0.0;
};
struct PlateInfo {
  int index = 0;
  bool has_name = false;
  std::string name;
  std::vector<std::string> objects;
  bool has_thumbnail = false;
  bool has_time = false;
  int64_t print_time_seconds = 0;
  bool has_weight = false;
  double filament_used_grams = 0.0;
  std::vector<PlateFilament> filaments;
  std::vector<MixedFilament> mixed_filaments;
  bool has_bed_type = false;
  std::string bed_type;
};
// One process setting the 3MF designer changed away from the system preset
// (`project_settings.config` `different_settings_to_system[0]`).
struct PlateDesignOverride {
  std::string key;
  std::string value_json;  // raw JSON of project_settings.config[key]
  bool printer_coupled = false;
  bool preset_defining = false;
};
struct PlatesResult {
  bool has_gcode = false;
  bool valid_zip = false;
  // True when the zip opened but holds no plate G-code/JSON/PNG metadata:
  // upstream returns only {id, filename, plates: [], is_multi_plate,
  // build_volume} in that case (invalid zips return the full shape).
  bool early_minimal = false;
  bool has_mixed_filaments = false;
  bool has_embedded_printer = false;
  std::string embedded_printer;  // project_settings.config printer_settings_id
  bool has_embedded_process = false;
  std::string embedded_process;  // project_settings.config print_settings_id
  bool has_build_volume = false;
  double build_volume_x = 0.0, build_volume_y = 0.0, build_volume_z = 0.0;
  std::vector<PlateDesignOverride> design_overrides;
  // Per filament slot: the carryable changed setting values (strings).
  std::vector<std::vector<std::pair<std::string, std::string>>> design_filament_setting_overrides;
  std::vector<PlateInfo> plates;
};
PlatesResult extract_plates(const uint8_t *data, size_t len);
// Reads `Metadata/plate_<plate_index>.png` verbatim (2 MiB cap).
bool extract_plate_thumbnail(const uint8_t *data, size_t len, int64_t plate_index, std::vector<uint8_t> *out);

// GET /archives/{id}/plate-preview: slicer plate image heuristic mirroring
// upstream: plate number from the first `<plate>`'s `<metadata key="index"
// value="N">` in Metadata/slice_info.config (invalid/missing -> 1); candidates
// Metadata/plate_<n>.png, Metadata/plate_1.png, Metadata/thumbnail.png, then
// any Metadata/plate_*.png without "_small" in ZIP order.
enum class PlatePreviewResult { kOk, kInvalidZip, kNotFound };
PlatePreviewResult extract_plate_preview(const uint8_t *data, size_t len, std::vector<uint8_t> *out);

// GET /archives/{id}/capabilities: mesh presence in any *.model member
// (contains <mesh or <vertex), any *.gcode member, project-settings build
// volume (default 256 each side) and filament colors (used slice_info
// filaments by tool id with #00AE42 gaps and mixed-slot defaults, else
// project_settings filament_colour list).
struct ArchiveCapabilities {
  bool valid_zip = false;
  bool has_model = false;
  bool has_gcode = false;
  double build_volume_x = 256.0, build_volume_y = 256.0, build_volume_z = 256.0;
  std::vector<std::string> filament_colors;
};
ArchiveCapabilities extract_capabilities(const uint8_t *data, size_t len);

// One filament-requirements row. Slice-info rows carry `tray_info_idx`
// (`has_tray_info_idx`); project_settings fallback rows omit that key and use
// zero usage. `used_in_plate` is true for consumed slots, false for unused
// project slots widened by full_slots.
struct FilamentReq {
  int slot_id = 0;
  std::string type, color, tray_info_idx;
  double used_grams = 0.0;
  double used_meters = 0.0;
  bool has_tray_info_idx = false;
  bool used_in_plate = true;
};
struct FilamentRequirementsResult {
  std::vector<FilamentReq> filaments;
  std::vector<MixedFilament> mixed_filaments;
  bool variable_layer_height = false;
};
// GET /{archives|library/files}/{id}/filament-requirements core. `has_plate` /
// `plate_id` select one `<plate>` by its first `index` metadata; without it
// every `<filament>` descendant is collected (duplicates kept). Mixed slots
// come from `<mixed_filament>` entries of the selected plates (all plates
// when no plate filter; project_settings mixes for unsliced files).
// `full_slots` widens consumed slots to one row per physical project slot.
// Unreadable ZIP/missing metadata -> empty defaults; malformed slice_info /
// non-numeric used filament id / bad non-empty used_m abort to the rows
// collected so far (mixed slots + layer-height flag already computed). The
// slicer sidecar preview and 3MF geometry-derived plate slot set are not
// available on the P4: project fallback treats every project slot as used and
// returns all project mixes.
FilamentRequirementsResult extract_filament_requirements(const uint8_t *data, size_t len, int plate_id,
                                                         bool has_plate, bool full_slots);

// GET /archives/{id}/project-page: metadata from `3D/3dmodel.model` with
// `<mesh ...>...</mesh>` bodies skipped, HTML entities decoded repeatedly
// (triple-encoded values), \xa0 normalized to spaces, last duplicate wins and
// empty values mean absent/null. Image lists follow ZIP entry order.
struct ProjectPage {
  bool valid_zip = false;
  // snake_case schema key -> decoded non-empty value; absent keys are null.
  std::map<std::string, std::string> fields;
  std::vector<std::string> model_pictures;
  std::vector<std::string> profile_pictures;
  std::vector<std::string> thumbnails;
};
ProjectPage extract_project_page(const uint8_t *data, size_t len);

// Reads a named ZIP member verbatim (up to max_size, default 16 MiB).
bool extract_zip_entry_bytes(const uint8_t *data, size_t len, const std::string &name, size_t max_size,
                             std::vector<uint8_t> *out);

// PATCH /archives/{id}/project-page: rewrites the ZIP replacing one member's
// bytes. Output uses uncompressed (STORE) entries with fresh CRC32/local/central
// headers (upstream Python zipfile would re-deflate; contents stay valid).
bool rewrite_zip_replace_entry(const uint8_t *data, size_t len, const std::string &entry_name,
                               const uint8_t *new_data, size_t new_len, std::vector<uint8_t> *out);

// Applies upstream ProjectPageParser.update_metadata to model XML bytes:
// updates mapped fields when present and non-null (escaped with quote=True),
// replacing `<metadata name="XmlName"...>value</metadata>` occurrences only
// (never adding tags or touching self-closing ones). Returns false on a
// non-string non-null value or allocation failure.
bool update_project_page_xml(const std::string &xml, const cJSON *updates, std::string *out);

}  // namespace bamthreemf
