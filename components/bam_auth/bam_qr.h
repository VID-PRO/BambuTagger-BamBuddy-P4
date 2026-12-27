#pragma once

// Minimal QR Code encoder for the TOTP provisioning URI (mirrors upstream
// api/routes/mfa.py _generate_totp_qr_b64 -> qrcode.QRCode(box_size=6, border=2)
// with default ECC level M). Byte mode only, versions 1..12 (up to 287 bytes);
// longer payloads return false and the caller leaves qr_code_b64 empty while
// still returning otpauth_uri. Standard C++ only so it can be host-tested.

#include <cstdint>
#include <string>
#include <vector>

namespace bamqr {

constexpr int kBoxSize = 6;
constexpr int kBorder = 2;
constexpr int kMaxVersion = 12;

// Encodes `text` (UTF-8 bytes) into a size x size module grid (row-major,
// 1 = dark, 0 = light), choosing the lowest-penalty mask like qrcode does.
bool encode(const std::string &text, int *version_out, int *size_out, std::vector<uint8_t> *modules_out);

// Renders the module grid as 8-bit grayscale pixels (0 = dark, 255 = light)
// with kBoxSize pixels per module plus a kBorder-module quiet zone.
void render_gray(const std::vector<uint8_t> &modules, int size, int *dim_out, std::vector<uint8_t> *pixels_out);

// Generic renderer used by archive QR codes (upstream qrcode.QRCode(box_size=10,
// border=2) then PIL LANCZOS resize to `target_dim` when target_dim > 0 and
// differs from the natural size). Resampling here is an area/box filter for
// downscales and bilinear for upscales; the simulator mirrors this so PNG
// dimensions follow upstream (`size == 200` stays at natural QR size).
void render_gray_custom(const std::vector<uint8_t> &modules, int size, int box, int border, int target_dim,
                        int *dim_out, std::vector<uint8_t> *pixels_out);

// Encodes `text` and returns a complete grayscale PNG (uses the ROM miniz PNG
// writer). target_dim <= 0 keeps the natural (size + 2*border) * box width.
bool qr_png(const std::string &text, int box, int border, int target_dim, std::vector<uint8_t> *out_png);

}  // namespace bamqr
