// QR Code encoder (byte mode, ECC level M, versions 1..12). Pure standard C++
// with no ESP-IDF dependencies; bam_auth_totp.cpp wraps the matrix into a PNG
// with the ROM miniz writer and base64-encodes it. The algorithm is verified
// against python-qrcode 8.3.1 (same tables, coefficients and penalty rules).

#include "bam_qr.h"

#include <cstdlib>
#include <cstring>

namespace bamqr {
namespace {

// Reed-Solomon block layout per version for ECC level M.
// total = data + EC codewords; groups list (block count, data codewords/block).
struct VersionParam {
  int total_codewords;
  int ec_per_block;
  int group_count;
  int group_blocks[2];
  int group_data[2];
};

constexpr VersionParam kVersions[kMaxVersion] = {
    {26, 10, 1, {1, 0}, {16, 0}},   // 1: 16 data + 10 EC
    {44, 16, 1, {1, 0}, {28, 0}},   // 2
    {70, 26, 1, {1, 0}, {44, 0}},   // 3
    {100, 18, 1, {2, 0}, {32, 0}},  // 4
    {134, 24, 1, {2, 0}, {43, 0}},  // 5
    {172, 16, 1, {4, 0}, {27, 0}},  // 6
    {196, 18, 1, {4, 0}, {31, 0}},  // 7
    {242, 22, 2, {2, 2}, {38, 39}}, // 8
    {292, 22, 2, {3, 2}, {36, 37}}, // 9
    {346, 26, 2, {4, 1}, {43, 44}}, // 10
    {404, 30, 2, {1, 4}, {50, 51}}, // 11
    {466, 22, 2, {6, 2}, {36, 37}}, // 12
};

int total_data_codewords(int version) {
  const VersionParam &p = kVersions[version - 1];
  int total = 0;
  for (int g = 0; g < p.group_count; g++) total += p.group_blocks[g] * p.group_data[g];
  return total;
}

uint8_t gf_mul(uint8_t x, uint8_t y) {
  int z = 0;
  for (int i = 7; i >= 0; i--) {
    z = (z << 1) ^ ((z >> 7) * 0x11D);
    z ^= ((y >> i) & 1) * x;
  }
  return static_cast<uint8_t>(z);
}

std::vector<uint8_t> rs_divisor(int degree) {
  std::vector<uint8_t> result(static_cast<size_t>(degree), 0);
  result[static_cast<size_t>(degree - 1)] = 1;
  uint8_t root = 1;
  for (int i = 0; i < degree; i++) {
    for (size_t j = 0; j < result.size(); j++) {
      result[j] = gf_mul(result[j], root);
      if (j + 1 < result.size()) result[j] ^= result[j + 1];
    }
    root = gf_mul(root, 0x02);
  }
  return result;
}

std::vector<uint8_t> rs_remainder(const std::vector<uint8_t> &data, const std::vector<uint8_t> &divisor) {
  std::vector<uint8_t> result(divisor.size(), 0);
  for (uint8_t b : data) {
    const uint8_t factor = static_cast<uint8_t>(b ^ result[0]);
    std::memmove(result.data(), result.data() + 1, result.size() - 1);
    result.back() = 0;
    for (size_t i = 0; i < divisor.size(); i++) result[i] ^= gf_mul(divisor[i], factor);
  }
  return result;
}

bool choose_version(size_t byte_len, int *version_out) {
  for (int v = 1; v <= kMaxVersion; v++) {
    const int capacity_bits = total_data_codewords(v) * 8;
    const int overhead_bits = 4 + (v <= 9 ? 8 : 16);
    if (overhead_bits + static_cast<int>(byte_len) * 8 <= capacity_bits) {
      *version_out = v;
      return true;
    }
  }
  return false;
}

std::vector<uint8_t> encode_data(const std::string &payload, int version) {
  const VersionParam &p = kVersions[version - 1];
  const int total_data = total_data_codewords(version);
  const int capacity_bits = total_data * 8;
  std::vector<uint8_t> bits;
  bits.reserve(static_cast<size_t>(capacity_bits));
  const auto append_bits = [&bits](uint32_t value, int count) {
    for (int i = count - 1; i >= 0; i--) bits.push_back(static_cast<uint8_t>((value >> i) & 1U));
  };
  append_bits(0b0100, 4);  // byte mode
  append_bits(static_cast<uint32_t>(payload.size()), version <= 9 ? 8 : 16);
  for (unsigned char c : payload) append_bits(c, 8);
  const int remaining = capacity_bits - static_cast<int>(bits.size());
  append_bits(0, remaining < 4 ? remaining : 4);  // terminator
  while (bits.size() % 8 != 0) bits.push_back(0);

  std::vector<uint8_t> codewords;
  codewords.reserve(static_cast<size_t>(total_data));
  for (size_t i = 0; i < bits.size(); i += 8) {
    uint8_t value = 0;
    for (size_t j = 0; j < 8; j++) value = static_cast<uint8_t>((value << 1) | bits[i + j]);
    codewords.push_back(value);
  }
  uint8_t pad = 0xEC;
  while (static_cast<int>(codewords.size()) < total_data) {
    codewords.push_back(pad);
    pad ^= 0xEC ^ 0x11;
  }

  const std::vector<uint8_t> divisor = rs_divisor(p.ec_per_block);
  std::vector<std::vector<uint8_t>> data_blocks;
  std::vector<std::vector<uint8_t>> ecc_blocks;
  size_t offset = 0;
  for (int g = 0; g < p.group_count; g++) {
    for (int b = 0; b < p.group_blocks[g]; b++) {
      const size_t len = static_cast<size_t>(p.group_data[g]);
      std::vector<uint8_t> block(codewords.begin() + static_cast<long>(offset),
                                 codewords.begin() + static_cast<long>(offset + len));
      offset += len;
      ecc_blocks.push_back(rs_remainder(block, divisor));
      data_blocks.push_back(std::move(block));
    }
  }
  size_t max_data = 0;
  for (const auto &block : data_blocks) max_data = block.size() > max_data ? block.size() : max_data;
  std::vector<uint8_t> result;
  result.reserve(static_cast<size_t>(p.total_codewords));
  for (size_t i = 0; i < max_data; i++) {
    for (const auto &block : data_blocks) {
      if (i < block.size()) result.push_back(block[i]);
    }
  }
  for (int i = 0; i < p.ec_per_block; i++) {
    for (const auto &ecc : ecc_blocks) result.push_back(ecc[static_cast<size_t>(i)]);
  }
  return result;
}

struct Matrix {
  int version;
  int size;
  std::vector<uint8_t> mod;   // 0/1 per module
  std::vector<uint8_t> func;  // 1 = function pattern

  explicit Matrix(int v) : version(v), size(17 + 4 * v), mod(static_cast<size_t>(size * size), 0),
                           func(static_cast<size_t>(size * size), 0) {}

  bool at(int x, int y) const { return mod[static_cast<size_t>(y * size + x)] != 0; }
  bool is_func(int x, int y) const { return func[static_cast<size_t>(y * size + x)] != 0; }
  void toggle(int x, int y) {
    mod[static_cast<size_t>(y * size + x)] ^= 1;
  }
  void set_function(int x, int y, bool dark) {
    if (x < 0 || x >= size || y < 0 || y >= size) return;
    mod[static_cast<size_t>(y * size + x)] = dark ? 1 : 0;
    func[static_cast<size_t>(y * size + x)] = 1;
  }

  void draw_finder(int cx, int cy) {
    for (int dy = -4; dy <= 4; dy++) {
      for (int dx = -4; dx <= 4; dx++) {
        const int dist = std::abs(dx) > std::abs(dy) ? std::abs(dx) : std::abs(dy);
        set_function(cx + dx, cy + dy, dist != 2 && dist != 4);
      }
    }
  }

  void draw_alignment(int cx, int cy) {
    for (int dy = -2; dy <= 2; dy++) {
      for (int dx = -2; dx <= 2; dx++) {
        const int dist = std::abs(dx) > std::abs(dy) ? std::abs(dx) : std::abs(dy);
        set_function(cx + dx, cy + dy, dist != 1);
      }
    }
  }

  void alignment_positions(std::vector<int> &out) const {
    out.clear();
    if (version == 1) return;
    const int num = version / 7 + 2;
    const int step = version == 32 ? 26 : ((version * 4 + num * 2 + 1) / (num * 2 - 2)) * 2;
    out.push_back(6);
    int pos = size - 7;
    for (int i = 0; i < num - 1; i++) {
      out.insert(out.begin() + 1, pos);
      pos -= step;
    }
  }

  void draw_format_bits(int mask) {
    // ECC level M has format indicator bits 00, so data = mask.
    int rem = mask;
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    const int bits = ((mask << 10) | rem) ^ 0x5412;
    const auto bit = [bits](int i) { return ((bits >> i) & 1) != 0; };
    for (int i = 0; i < 6; i++) set_function(8, i, bit(i));
    set_function(8, 7, bit(6));
    set_function(8, 8, bit(7));
    set_function(7, 8, bit(8));
    for (int i = 9; i < 15; i++) set_function(14 - i, 8, bit(i));
    for (int i = 0; i < 8; i++) set_function(size - 1 - i, 8, bit(i));
    for (int i = 8; i < 15; i++) set_function(8, size - 15 + i, bit(i));
    set_function(8, size - 8, true);  // dark module
  }

  void draw_version_info() {
    if (version < 7) return;
    int rem = version;
    for (int i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    const int bits = (version << 12) | rem;
    for (int i = 0; i < 18; i++) {
      const bool dark = ((bits >> i) & 1) != 0;
      const int a = size - 11 + i % 3;
      const int b = i / 3;
      set_function(a, b, dark);
      set_function(b, a, dark);
    }
  }

  void draw_function_patterns() {
    // Timing patterns first; finder patterns overwrite their corners.
    for (int i = 0; i < size; i++) {
      set_function(6, i, i % 2 == 0);
      set_function(i, 6, i % 2 == 0);
    }
    draw_finder(3, 3);
    draw_finder(size - 4, 3);
    draw_finder(3, size - 4);
    std::vector<int> positions;
    alignment_positions(positions);
    const int n = static_cast<int>(positions.size());
    for (int i = 0; i < n; i++) {
      for (int j = 0; j < n; j++) {
        if ((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0)) continue;
        draw_alignment(positions[j], positions[i]);
      }
    }
    draw_version_info();
    draw_format_bits(0);  // reserve format areas; overwritten with the chosen mask
  }

  void draw_codewords(const std::vector<uint8_t> &data) {
    const size_t total_bits = data.size() * 8;
    size_t bit_index = 0;
    int right = size - 1;
    while (right >= 1) {
      if (right == 6) right = 5;
      for (int vert = 0; vert < size; vert++) {
        for (int j = 0; j < 2; j++) {
          const int x = right - j;
          const bool upward = ((right + 1) & 2) == 0;
          const int y = upward ? size - 1 - vert : vert;
          if (is_func(x, y)) continue;
          bool dark = false;
          if (bit_index < total_bits) {
            dark = ((data[bit_index >> 3] >> (7 - (bit_index & 7))) & 1) != 0;
            bit_index++;
          }
          mod[static_cast<size_t>(y * size + x)] = dark ? 1 : 0;
        }
      }
      right -= 2;
    }
  }

  void apply_mask(int mask) {
    for (int y = 0; y < size; y++) {
      for (int x = 0; x < size; x++) {
        if (is_func(x, y)) continue;
        bool invert = false;
        switch (mask) {
          case 0: invert = ((x + y) % 2) == 0; break;
          case 1: invert = (y % 2) == 0; break;
          case 2: invert = (x % 3) == 0; break;
          case 3: invert = ((x + y) % 3) == 0; break;
          case 4: invert = ((x / 3 + y / 2) % 2) == 0; break;
          case 5: invert = ((x * y) % 2 + (x * y) % 3) == 0; break;
          case 6: invert = (((x * y) % 2 + (x * y) % 3) % 2) == 0; break;
          default: invert = (((x + y) % 2 + (x * y) % 3) % 2) == 0; break;
        }
        if (invert) toggle(x, y);
      }
    }
  }

  int penalty() const {
    int result = 0;
    // Rule 1: runs of 5+ same-colour modules in rows/columns.
    for (int y = 0; y < size; y++) {
      bool run_color = false;
      int run_len = 0;
      for (int x = 0; x < size; x++) {
        const bool c = at(x, y);
        if (x == 0 || c != run_color) {
          run_color = c;
          run_len = 1;
        } else {
          run_len++;
        }
        if (run_len == 5) {
          result += 3;
        } else if (run_len > 5) {
          result += 1;
        }
      }
    }
    for (int x = 0; x < size; x++) {
      bool run_color = false;
      int run_len = 0;
      for (int y = 0; y < size; y++) {
        const bool c = at(x, y);
        if (y == 0 || c != run_color) {
          run_color = c;
          run_len = 1;
        } else {
          run_len++;
        }
        if (run_len == 5) {
          result += 3;
        } else if (run_len > 5) {
          result += 1;
        }
      }
    }
    // Rule 2: 2x2 blocks of the same colour.
    for (int y = 0; y < size - 1; y++) {
      for (int x = 0; x < size - 1; x++) {
        const bool c = at(x, y);
        if (c == at(x + 1, y) && c == at(x, y + 1) && c == at(x + 1, y + 1)) result += 3;
      }
    }
    // Rule 3: 1:1:3:1:1 finder-like pattern with 4 light modules on either side.
    static const uint8_t kPatA[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
    static const uint8_t kPatB[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
    for (int y = 0; y < size; y++) {
      for (int x = 0; x <= size - 11; x++) {
        bool is_a = true, is_b = true;
        for (int i = 0; i < 11; i++) {
          const uint8_t v = at(x + i, y) ? 1 : 0;
          if (v != kPatA[i]) is_a = false;
          if (v != kPatB[i]) is_b = false;
        }
        if (is_a || is_b) result += 40;
      }
    }
    for (int x = 0; x < size; x++) {
      for (int y = 0; y <= size - 11; y++) {
        bool is_a = true, is_b = true;
        for (int i = 0; i < 11; i++) {
          const uint8_t v = at(x, y + i) ? 1 : 0;
          if (v != kPatA[i]) is_a = false;
          if (v != kPatB[i]) is_b = false;
        }
        if (is_a || is_b) result += 40;
      }
    }
    // Rule 4: dark/light balance.
    int dark = 0;
    for (uint8_t v : mod) dark += v != 0 ? 1 : 0;
    const int total = size * size;
    const int k = (std::abs(dark * 20 - total * 10) + total - 1) / total;
    result += k * 10;
    return result;
  }
};

}  // namespace

bool encode(const std::string &text, int *version_out, int *size_out, std::vector<uint8_t> *modules_out) {
  if (version_out == nullptr || size_out == nullptr || modules_out == nullptr) return false;
  int version = 0;
  if (!choose_version(text.size(), &version)) return false;
  const std::vector<uint8_t> codewords = encode_data(text, version);
  int best_mask = 0;
  int best_penalty = 0;
  Matrix best(version);
  bool have_best = false;
  for (int mask = 0; mask < 8; mask++) {
    Matrix m(version);
    m.draw_function_patterns();
    m.draw_codewords(codewords);
    m.apply_mask(mask);
    m.draw_format_bits(mask);
    const int p = m.penalty();
    if (!have_best || p < best_penalty) {
      have_best = true;
      best_penalty = p;
      best_mask = mask;
      best = std::move(m);
    }
  }
  (void)best_mask;
  *version_out = version;
  *size_out = best.size;
  *modules_out = std::move(best.mod);
  return true;
}

void render_gray(const std::vector<uint8_t> &modules, int size, int *dim_out, std::vector<uint8_t> *pixels_out) {
  if (dim_out == nullptr || pixels_out == nullptr || size <= 0) return;
  const int dim = (size + 2 * kBorder) * kBoxSize;
  pixels_out->assign(static_cast<size_t>(dim * dim), 255);
  for (int my = 0; my < size; my++) {
    for (int mx = 0; mx < size; mx++) {
      if (modules[static_cast<size_t>(my * size + mx)] == 0) continue;
      for (int py = 0; py < kBoxSize; py++) {
        const size_t row = static_cast<size_t>((kBorder + my) * kBoxSize + py);
        uint8_t *dst = pixels_out->data() + row * static_cast<size_t>(dim) + static_cast<size_t>((kBorder + mx) * kBoxSize);
        std::memset(dst, 0, kBoxSize);
      }
    }
  }
  *dim_out = dim;
}

}  // namespace bamqr
