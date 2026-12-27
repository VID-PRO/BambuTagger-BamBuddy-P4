#pragma once

// Shared internals for the bam_auth component (core in bam_auth.cpp, admin
// routes/users/groups/API keys in bam_auth_admin.cpp). Everything here is
// header-only and used with the storage mutex held unless noted otherwise.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <sys/time.h>
#include <vector>

#include "bam_auth.h"
#include "bam_storage.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"
#include "sqlite3.h"

namespace bamauth {

constexpr const char *kTag = "bam_auth";

// passlib pbkdf2_sha256 defaults (mirrors upstream).
constexpr int kPbkdf2Rounds = 29000;
constexpr size_t kSaltBytes = 16;
constexpr size_t kDigestBytes = 32;

// Login rate limits (mirrors upstream mfa.py).
constexpr int kMaxLoginAttempts = 10;
constexpr int kMaxLoginIpAttempts = 20;
constexpr int kMaxPasswordChangeAttempts = 5;  // MAX_2FA_ATTEMPTS re-used upstream
constexpr int kLockoutWindowSeconds = 15 * 60;

// Token lifetimes (mirrors upstream core/auth.py).
constexpr int kAccessTokenMinutes = 24 * 60;
constexpr int kSessionMaxHoursCeiling = 720;

constexpr const char *kClockFloorKey = "clock_floor";
constexpr int64_t kClockFloorMinWriteDelta = 30;

// State owned by bam_auth.cpp.
extern bool s_initialized;
extern std::string s_jwt_secret;
extern int64_t s_clock_floor;

// At-rest encryption (bam_auth_crypto.cpp; upstream core/encryption.py).
void mfa_init(const char *data_dir);
bool mfa_available();
std::string mfa_key_source();
int mfa_migration_error_count();
std::string mfa_encrypt(const std::string &plaintext);
bool mfa_decrypt(const std::string &value, std::string &out);
void mfa_migrate_legacy_locked();

// Email OTP helpers shared with bam_auth_totp.cpp (bam_auth_email.cpp).
bool email_2fa_enabled_locked(int64_t user_id);
bool set_email_2fa_enabled_locked(int64_t user_id, bool enabled);
// 0 = ok, 1 = no valid code, 2 = invalidated after too many attempts, 3 = wrong code.
int verify_email_otp_locked(int64_t user_id, const std::string &code);

struct DbLock {
  DbLock() { bam_storage_lock(); }
  ~DbLock() { bam_storage_unlock(); }
  DbLock(const DbLock &) = delete;
  DbLock &operator=(const DbLock &) = delete;
};

// ---- time ------------------------------------------------------------------

inline int64_t now_utc() { return static_cast<int64_t>(time(nullptr)); }

// Days-from-civil (Howard Hinnant); avoids relying on timegm/timezone.
inline int64_t days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

// Parses SQLite "YYYY-MM-DD HH:MM:SS" (UTC) or ISO "YYYY-MM-DDTHH:MM:SS[...]".
inline bool parse_sqlite_datetime_utc(const char *text, int64_t *epoch_out) {
  if (text == nullptr || text[0] == '\0') return false;
  int Y = 0, M = 0, D = 0, h = 0, m = 0, s = 0;
  if (sscanf(text, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6 &&
      sscanf(text, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6) {
    return false;
  }
  if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31 || h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 60) {
    return false;
  }
  *epoch_out = days_from_civil(Y, static_cast<unsigned>(M), static_cast<unsigned>(D)) * 86400LL + h * 3600LL +
               m * 60LL + s;
  return true;
}

inline bool parse_sqlite_datetime_epoch(const std::string &text, int64_t *epoch_out) {
  return parse_sqlite_datetime_utc(text.c_str(), epoch_out);
}

inline std::string format_sqlite_datetime_utc(int64_t epoch) {
  time_t t = static_cast<time_t>(epoch);
  struct tm tmv = {};
  gmtime_r(&t, &tmv);
  char buf[24];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  return std::string(buf);
}

// "2026-12-26 20:00:00" -> "2026-12-26T20:00:00" (upstream isoformat style).
inline std::string to_iso_datetime(std::string s) {
  const size_t space = s.find(' ');
  if (space != std::string::npos && s.find('T') == std::string::npos) s[space] = 'T';
  return s;
}

// ---- strings ---------------------------------------------------------------

inline std::string to_lower_ascii(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

inline std::string to_upper_ascii(std::string s) {
  for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

inline std::string bool_text(bool v) { return v ? "true" : "false"; }

inline std::string trim_copy(const std::string &s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) b++;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
  return s.substr(b, e - b);
}

// ---- base64 ----------------------------------------------------------------

constexpr char kB64Std[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr char kB64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

inline std::string b64_encode(const unsigned char *data, size_t len, bool url, bool pad) {
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  const char *alpha = url ? kB64Url : kB64Std;
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
    const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
    const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
    out += alpha[(v >> 18) & 0x3F];
    out += alpha[(v >> 12) & 0x3F];
    if (i + 1 < len) {
      out += alpha[(v >> 6) & 0x3F];
    } else if (pad) {
      out += '=';
    }
    if (i + 2 < len) {
      out += alpha[v & 0x3F];
    } else if (pad) {
      out += '=';
    }
  }
  return out;
}

inline int b64_value(char c, bool allow_dot) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;
  if (c == '.' && allow_dot) return 62;
  if (c == '/' || c == '_') return 63;
  return -1;
}

// Decodes standard/url-safe/ab64 (unpadded). `allow_dot` enables passlib ab64.
inline bool b64_decode(const std::string &in, std::string &out, bool allow_dot) {
  out.clear();
  out.reserve(in.size() * 3 / 4 + 3);
  if (in.size() % 4 == 1) return false;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : in) {
    if (c == '=') continue;
    const int v = b64_value(c, allow_dot);
    if (v < 0) return false;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((acc >> bits) & 0xFF);
    }
  }
  return true;
}

inline bool ct_equal(const unsigned char *a, const unsigned char *b, size_t len) {
  unsigned char diff = 0;
  for (size_t i = 0; i < len; i++) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

// ---- crypto ----------------------------------------------------------------

inline bool hmac_sha256(const std::string &key, const std::string &msg, unsigned char out[32]) {
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (info == nullptr) return false;
  return mbedtls_md_hmac(info, reinterpret_cast<const unsigned char *>(key.data()), key.size(),
                         reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), out) == 0;
}

inline bool pbkdf2_sha256(const std::string &password, const std::string &salt, int rounds, std::string &dk) {
  dk.assign(kDigestBytes, '\0');
  const int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(
      MBEDTLS_MD_SHA256, reinterpret_cast<const unsigned char *>(password.data()), password.size(),
      reinterpret_cast<const unsigned char *>(salt.data()), salt.size(), static_cast<unsigned int>(rounds),
      static_cast<uint32_t>(kDigestBytes), reinterpret_cast<unsigned char *>(&dk[0]));
  return rc == 0;
}

inline std::string ab64_encode(const unsigned char *data, size_t len) {
  std::string s = b64_encode(data, len, false, false);
  for (char &c : s) {
    if (c == '+') c = '.';
  }
  return s;
}

// passlib pbkdf2_sha256 format: $pbkdf2-sha256$<rounds>$<ab64 salt>$<ab64 digest>
inline std::string password_hash_create(const std::string &password) {
  unsigned char salt[kSaltBytes];
  esp_fill_random(salt, sizeof(salt));
  const std::string salt_raw(reinterpret_cast<const char *>(salt), sizeof(salt));
  std::string dk;
  if (!pbkdf2_sha256(password, salt_raw, kPbkdf2Rounds, dk)) return "";
  return "$pbkdf2-sha256$" + std::to_string(kPbkdf2Rounds) + "$" + ab64_encode(salt, sizeof(salt)) + "$" +
         ab64_encode(reinterpret_cast<const unsigned char *>(dk.data()), dk.size());
}

inline bool password_hash_verify(const std::string &password, const std::string &encoded) {
  if (encoded.size() < 8 || encoded[0] != '$') return false;
  const size_t p1 = encoded.find('$', 1);
  if (p1 == std::string::npos) return false;
  const size_t p2 = encoded.find('$', p1 + 1);
  if (p2 == std::string::npos) return false;
  const size_t p3 = encoded.find('$', p2 + 1);
  if (p3 == std::string::npos) return false;
  if (encoded.find('$', p3 + 1) != std::string::npos) return false;

  const std::string scheme = encoded.substr(1, p1 - 1);
  const std::string rounds_s = encoded.substr(p1 + 1, p2 - p1 - 1);
  const std::string salt_s = encoded.substr(p2 + 1, p3 - p2 - 1);
  const std::string hash_s = encoded.substr(p3 + 1);
  if (scheme != "pbkdf2-sha256") return false;

  char *end = nullptr;
  const long rounds = strtol(rounds_s.c_str(), &end, 10);
  if (end == rounds_s.c_str() || *end != '\0' || rounds < 1 || rounds > 1000000) return false;

  std::string salt;
  std::string expected;
  if (!b64_decode(salt_s, salt, true) || !b64_decode(hash_s, expected, true)) return false;
  if (expected.size() != kDigestBytes) return false;

  std::string dk;
  if (!pbkdf2_sha256(password, salt, static_cast<int>(rounds), dk)) return false;
  return ct_equal(reinterpret_cast<const unsigned char *>(dk.data()),
                  reinterpret_cast<const unsigned char *>(expected.data()), expected.size());
}

inline void append_hex(std::string &out, const unsigned char *data, size_t len) {
  static const char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out += kHex[data[i] >> 4];
    out += kHex[data[i] & 0x0F];
  }
}

inline std::string random_hex(size_t bytes) {
  std::vector<unsigned char> buf(bytes);
  if (bytes > 0) esp_fill_random(buf.data(), buf.size());
  std::string out;
  out.reserve(bytes * 2);
  append_hex(out, buf.data(), buf.size());
  return out;
}

// Equivalent of Python secrets.token_urlsafe(bytes) (base64url, no padding).
inline std::string random_token_urlsafe(size_t bytes) {
  std::vector<unsigned char> buf(bytes);
  if (bytes > 0) esp_fill_random(buf.data(), buf.size());
  return b64_encode(buf.data(), buf.size(), true, false);
}

// ---- TOTP helpers (RFC 6238, mirrors pyotp.TOTP defaults: SHA-1, 30 s, 6 digits) ----

inline constexpr char kBase32Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

inline std::string base32_encode(const unsigned char *data, size_t len) {
  std::string out;
  out.reserve((len * 8 + 4) / 5);
  uint32_t acc = 0;
  int bits = 0;
  for (size_t i = 0; i < len; i++) {
    acc = (acc << 8) | data[i];
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      out += kBase32Alphabet[(acc >> bits) & 0x1F];
    }
  }
  if (bits > 0) out += kBase32Alphabet[(acc << (5 - bits)) & 0x1F];
  return out;
}

inline int base32_value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= '2' && c <= '7') return c - '2' + 26;
  return -1;
}

inline bool base32_decode(const std::string &in, std::string &out) {
  out.clear();
  uint32_t acc = 0;
  int bits = 0;
  for (char c : in) {
    if (c == '=' || c == ' ' || c == '-') continue;
    const int v = base32_value(c);
    if (v < 0) return false;
    acc = (acc << 5) | static_cast<uint32_t>(v);
    bits += 5;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((acc >> bits) & 0xFF);
    }
  }
  return !out.empty();
}

inline bool hmac_sha1(const std::string &key, const std::string &msg, unsigned char out[20]) {
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
  if (info == nullptr) return false;
  return mbedtls_md_hmac(info, reinterpret_cast<const unsigned char *>(key.data()), key.size(),
                         reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), out) == 0;
}

inline int totp_code_for_counter(const std::string &secret_b32, int64_t counter) {
  std::string key;
  if (counter < 0 || !base32_decode(secret_b32, key) || key.empty()) return -1;
  std::string msg;
  msg.resize(8);
  const uint64_t c = static_cast<uint64_t>(counter);
  for (int i = 7; i >= 0; i--) msg[7 - i] = static_cast<char>((c >> (i * 8)) & 0xFF);
  unsigned char mac[20];
  if (!hmac_sha1(key, msg, mac)) return -1;
  const int offset = mac[19] & 0x0F;
  const uint32_t bin = (static_cast<uint32_t>(mac[offset] & 0x7F) << 24) |
                       (static_cast<uint32_t>(mac[offset + 1]) << 16) |
                       (static_cast<uint32_t>(mac[offset + 2]) << 8) | static_cast<uint32_t>(mac[offset + 3]);
  return static_cast<int>(bin % 1000000u);
}

// Returns the matched 30 s time-step counter within +-1 step of `now`, or -1.
inline int64_t totp_match_counter(const std::string &secret_b32, const std::string &code, int64_t now) {
  if (code.size() != 6) return -1;
  for (char c : code) {
    if (c < '0' || c > '9') return -1;
  }
  const int64_t step = now / 30;
  const int deltas[] = {0, -1, 1};
  for (int d : deltas) {
    const int64_t counter = step + d;
    if (counter < 0) continue;
    const int value = totp_code_for_counter(secret_b32, counter);
    if (value < 0) continue;
    char buf[8];
    snprintf(buf, sizeof(buf), "%06d", value);
    if (code == buf) return counter;
  }
  return -1;
}

inline std::string totp_generate_secret() {
  unsigned char buf[20];
  esp_fill_random(buf, sizeof(buf));
  return base32_encode(buf, sizeof(buf));
}

// Parses the "2fa_challenge" cookie value from a raw Cookie header.
inline std::string cookie_value(const char *cookie_header, const char *name) {
  if (cookie_header == nullptr || name == nullptr) return "";
  const std::string header(cookie_header);
  const std::string needle = std::string(name) + "=";
  size_t pos = 0;
  while (pos < header.size()) {
    size_t end = header.find(';', pos);
    if (end == std::string::npos) end = header.size();
    size_t start = pos;
    while (start < end && (header[start] == ' ' || header[start] == '\t')) start++;
    if (end - start >= needle.size() && header.compare(start, needle.size(), needle) == 0) {
      std::string value = header.substr(start + needle.size(), end - start - needle.size());
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
      return value;
    }
    pos = end + 1;
  }
  return "";
}

// ---- JWT (HS256, PyJWT-compatible claims: sub, exp, jti, iat) ----------------

struct JwtClaims {
  std::string sub;
  std::string jti;
  int64_t iat = 0;
  int64_t exp = 0;
};

inline std::string jwt_create(const std::string &username, int64_t now, int expire_minutes, const std::string &jti) {
  if (s_jwt_secret.empty()) return "";
  cJSON *header = cJSON_CreateObject();
  if (header == nullptr) return "";
  cJSON_AddStringToObject(header, "alg", "HS256");
  cJSON_AddStringToObject(header, "typ", "JWT");
  char *header_text = cJSON_PrintUnformatted(header);
  cJSON_Delete(header);
  if (header_text == nullptr) return "";

  cJSON *payload = cJSON_CreateObject();
  if (payload == nullptr) {
    cJSON_free(header_text);
    return "";
  }
  cJSON_AddStringToObject(payload, "sub", username.c_str());
  cJSON_AddNumberToObject(payload, "exp", static_cast<double>(now + static_cast<int64_t>(expire_minutes) * 60));
  cJSON_AddStringToObject(payload, "jti", jti.c_str());
  cJSON_AddNumberToObject(payload, "iat", static_cast<double>(now));
  char *payload_text = cJSON_PrintUnformatted(payload);
  cJSON_Delete(payload);
  if (payload_text == nullptr) {
    cJSON_free(header_text);
    return "";
  }

  const std::string h64 = b64_encode(reinterpret_cast<const unsigned char *>(header_text), strlen(header_text), true,
                                     false);
  const std::string p64 = b64_encode(reinterpret_cast<const unsigned char *>(payload_text), strlen(payload_text), true,
                                     false);
  cJSON_free(header_text);
  cJSON_free(payload_text);

  const std::string signing_input = h64 + "." + p64;
  unsigned char mac[32];
  if (!hmac_sha256(s_jwt_secret, signing_input, mac)) return "";
  return signing_input + "." + b64_encode(mac, sizeof(mac), true, false);
}

// Verifies signature + header + required claims. Expiry is checked by the
// caller so logout can still revoke an expired but correctly signed token.
inline bool jwt_decode_verify(const std::string &token, JwtClaims &out) {
  if (s_jwt_secret.empty() || token.size() > 2048) return false;
  const size_t d1 = token.find('.');
  if (d1 == std::string::npos) return false;
  const size_t d2 = token.find('.', d1 + 1);
  if (d2 == std::string::npos) return false;
  if (token.find('.', d2 + 1) != std::string::npos) return false;

  const std::string h64 = token.substr(0, d1);
  const std::string p64 = token.substr(d1 + 1, d2 - d1 - 1);
  const std::string s64 = token.substr(d2 + 1);
  if (h64.empty() || p64.empty() || s64.empty()) return false;

  std::string header_json;
  std::string payload_json;
  std::string sig;
  if (!b64_decode(h64, header_json, false) || !b64_decode(p64, payload_json, false) ||
      !b64_decode(s64, sig, false)) {
    return false;
  }
  if (sig.size() != 32) return false;

  unsigned char mac[32];
  if (!hmac_sha256(s_jwt_secret, token.substr(0, d2), mac)) return false;
  if (!ct_equal(mac, reinterpret_cast<const unsigned char *>(sig.data()), sizeof(mac))) return false;

  bool ok = false;
  cJSON *header = cJSON_ParseWithLength(header_json.data(), header_json.size());
  if (header != nullptr) {
    const cJSON *alg = cJSON_GetObjectItemCaseSensitive(header, "alg");
    ok = cJSON_IsString(alg) && strcmp(alg->valuestring, "HS256") == 0;
    cJSON_Delete(header);
  }
  if (!ok) return false;

  cJSON *payload = cJSON_ParseWithLength(payload_json.data(), payload_json.size());
  if (payload == nullptr || !cJSON_IsObject(payload)) {
    if (payload != nullptr) cJSON_Delete(payload);
    return false;
  }
  const cJSON *sub = cJSON_GetObjectItemCaseSensitive(payload, "sub");
  const cJSON *jti = cJSON_GetObjectItemCaseSensitive(payload, "jti");
  const cJSON *iat = cJSON_GetObjectItemCaseSensitive(payload, "iat");
  const cJSON *exp = cJSON_GetObjectItemCaseSensitive(payload, "exp");
  if (!cJSON_IsString(sub) || !cJSON_IsString(jti) || !cJSON_IsNumber(iat) || !cJSON_IsNumber(exp)) {
    cJSON_Delete(payload);
    return false;
  }
  if (!std::isfinite(iat->valuedouble) || !std::isfinite(exp->valuedouble) || exp->valuedouble <= 0) {
    cJSON_Delete(payload);
    return false;
  }
  out.sub = sub->valuestring;
  out.jti = jti->valuestring;
  out.iat = static_cast<int64_t>(iat->valuedouble);
  out.exp = static_cast<int64_t>(exp->valuedouble);
  cJSON_Delete(payload);
  return !out.sub.empty() && !out.jti.empty();
}

// ---- DB helpers (caller holds DbLock) --------------------------------------

inline bool exec_sql_locked(const char *sql) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  char *errmsg = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
  if (rc != SQLITE_OK) {
    ESP_LOGE(kTag, "SQL failed (%s): %s", sql, errmsg != nullptr ? errmsg : sqlite3_errmsg(db));
    if (errmsg != nullptr) sqlite3_free(errmsg);
    return false;
  }
  return true;
}

inline bool setting_get_locked(const char *key, std::string &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *text = sqlite3_column_text(st, 0);
    if (text != nullptr) {
      out.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
      found = true;
    }
  }
  sqlite3_finalize(st);
  return found;
}

inline bool setting_bool_locked(const char *key, bool fallback) {
  std::string v;
  if (!setting_get_locked(key, v)) return fallback;
  v = to_lower_ascii(v);
  if (v == "true") return true;
  if (v == "false") return false;
  return fallback;
}

inline bool setting_set_locked(const char *key, const std::string &value) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO settings (key, value, created_at, updated_at) "
      "VALUES (?1, ?2, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
      "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

inline bool is_auth_enabled_locked() { return setting_bool_locked("auth_enabled", false); }
inline bool is_setup_completed_locked() { return setting_bool_locked("setup_completed", false); }
inline bool advanced_auth_enabled_locked() { return setting_bool_locked("advanced_auth_enabled", false); }

// Whether the user has confirmed (enabled) TOTP 2FA.
inline bool totp_enabled_for_user_locked(int64_t user_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT 1 FROM user_totp WHERE user_id = ?1 AND is_enabled = 1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, user_id);
  const bool enabled = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return enabled;
}

inline bool meta_get_locked(const char *key, std::string &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT value FROM bam_meta WHERE key = ?1;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *text = sqlite3_column_text(st, 0);
    if (text != nullptr) {
      out.assign(reinterpret_cast<const char *>(text), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
      found = true;
    }
  }
  sqlite3_finalize(st);
  return found;
}

inline bool meta_set_locked(const char *key, const std::string &value) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO bam_meta (key, value) VALUES (?1, ?2) "
      "ON CONFLICT(key) DO UPDATE SET value=excluded.value;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

inline void touch_clock_locked() {
  const int64_t now = now_utc();
  if (now < s_clock_floor + kClockFloorMinWriteDelta) return;
  if (meta_set_locked(kClockFloorKey, std::to_string(now))) s_clock_floor = now;
}

inline bool is_jti_revoked_locked(const std::string &jti) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return true;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT 1 FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'revoked_jti' LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return true;
  sqlite3_bind_text(st, 1, jti.c_str(), static_cast<int>(jti.size()), SQLITE_TRANSIENT);
  const bool revoked = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return revoked;
}

inline bool rate_limited_locked(const std::string &bucket, const char *event_type, int max_attempts) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return true;  // fail closed
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT count(*) FROM auth_rate_limit_events "
      "WHERE username = ?1 AND event_type = ?2 AND occurred_at > datetime('now', ?3);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return true;
  const std::string window = "-" + std::to_string(kLockoutWindowSeconds) + " seconds";
  sqlite3_bind_text(st, 1, bucket.c_str(), static_cast<int>(bucket.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, event_type, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, window.c_str(), -1, SQLITE_TRANSIENT);
  const bool limited = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) >= max_attempts;
  sqlite3_finalize(st);
  return limited;
}

inline void record_rate_limit_locked(const std::string &bucket, const char *event_type) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db,
                         "INSERT INTO auth_rate_limit_events (username, event_type, occurred_at) "
                         "VALUES (?1, ?2, CURRENT_TIMESTAMP);",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, bucket.c_str(), static_cast<int>(bucket.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, event_type, -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  // Opportunistic pruning keeps the table bounded (far beyond the window).
  exec_sql_locked("DELETE FROM auth_rate_limit_events WHERE occurred_at < datetime('now', '-1 day');");
}

inline void clear_rate_limit_events_locked(const std::string &bucket, const char *event_type) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM auth_rate_limit_events WHERE username = ?1 AND event_type = ?2;", -1, &st,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, bucket.c_str(), static_cast<int>(bucket.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, event_type, -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
}

inline int session_max_minutes_locked() {
  std::string v;
  if (!setting_get_locked("session_max_hours", v) || v.empty()) return kAccessTokenMinutes;
  char *end = nullptr;
  const long hours = strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || *end != '\0' || hours < 1) return kAccessTokenMinutes;
  const long clamped = hours > kSessionMaxHoursCeiling ? kSessionMaxHoursCeiling : hours;
  return static_cast<int>(clamped * 60);
}

// ---- users (loaders expect DbLock held) ------------------------------------

struct GroupInfo {
  int64_t id = 0;
  std::string name;
  bool restrict_filaments = false;
  std::string filament_rule_mode;
  std::string filament_rules_json;
};

struct UserRow {
  int64_t id = 0;
  std::string username;
  std::string email;
  std::string password_hash;
  std::string role = "user";
  std::string auth_source = "local";
  std::string created_at;
  std::string password_changed_at;
  bool has_email = false;
  bool has_password_hash = false;
  bool is_active = false;
  bool has_password_changed_at = false;
  std::vector<GroupInfo> groups;
  std::vector<std::string> permissions;  // sorted, unique

  bool is_admin() const {
    if (role == "admin") return true;
    for (const auto &g : groups) {
      if (g.name == "Administrators") return true;
    }
    return false;
  }

  bool has_permission(const std::string &perm) const {
    if (is_admin()) return true;
    return std::find(permissions.begin(), permissions.end(), perm) != permissions.end();
  }
};

// ---- filament scope (#3522) ------------------------------------------------

struct FilamentRuleInfo {
  std::string match;
  std::string value;
};

struct FilamentPolicyInfo {
  std::string group;
  std::string mode;
  std::vector<FilamentRuleInfo> rules;
};

inline std::string canonical_filament_type(const std::string &raw) {
  const std::string upper = to_upper_ascii(raw);
  if (upper == "PA-CF" || upper == "PA12-CF" || upper == "PAHT-CF") return "PA-CF";
  return upper;
}

inline std::string normalized_filament_rule_mode(const std::string &mode) {
  return (mode == "allow" || mode == "block") ? mode : "block";
}

// Stored rules filtered to valid cleaned entries (match kind + non-empty value).
inline std::vector<FilamentRuleInfo> parse_filament_rules_json(const std::string &raw) {
  std::vector<FilamentRuleInfo> rules;
  if (raw.empty()) return rules;
  cJSON *arr = cJSON_ParseWithLength(raw.data(), raw.size());
  if (arr == nullptr) return rules;
  if (cJSON_IsArray(arr)) {
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, arr) {
      if (item == nullptr || !cJSON_IsObject(item)) continue;
      const cJSON *match_j = cJSON_GetObjectItemCaseSensitive(item, "match");
      const cJSON *value_j = cJSON_GetObjectItemCaseSensitive(item, "value");
      if (!cJSON_IsString(match_j) || match_j->valuestring == nullptr) continue;
      if (!cJSON_IsString(value_j) || value_j->valuestring == nullptr) continue;
      const std::string match = match_j->valuestring;
      if (match != "material" && match != "filament_id") continue;
      if (trim_copy(value_j->valuestring).empty()) continue;
      FilamentRuleInfo rule;
      rule.match = match;
      rule.value = value_j->valuestring;
      rules.push_back(rule);
    }
  }
  cJSON_Delete(arr);
  return rules;
}

inline bool user_has_filament_restrictions(const UserRow &u) {
  if (u.is_admin()) return false;
  for (const auto &g : u.groups) {
    if (g.restrict_filaments) return true;
  }
  return false;
}

inline std::vector<FilamentPolicyInfo> user_filament_policies(const UserRow &u) {
  std::vector<FilamentPolicyInfo> policies;
  if (u.is_admin()) return policies;
  for (const auto &g : u.groups) {
    if (!g.restrict_filaments) continue;
    FilamentPolicyInfo policy;
    policy.group = g.name;
    policy.mode = normalized_filament_rule_mode(g.filament_rule_mode);
    policy.rules = parse_filament_rules_json(g.filament_rules_json);
    policies.push_back(policy);
  }
  return policies;
}

inline bool filament_policy_allows(const FilamentPolicyInfo &policy, const std::string &ftype,
                                   const std::string &fid) {
  const std::string wanted_type = canonical_filament_type(to_upper_ascii(trim_copy(ftype)));
  const std::string wanted_id = to_upper_ascii(trim_copy(fid));
  bool hit = false;
  for (const auto &rule : policy.rules) {
    const std::string value = trim_copy(rule.value);
    if (value.empty()) continue;
    if (rule.match == "material") {
      if (!wanted_type.empty() && wanted_type == canonical_filament_type(to_upper_ascii(value))) {
        hit = true;
        break;
      }
    } else if (!wanted_id.empty() && wanted_id == to_upper_ascii(value)) {
      hit = true;
      break;
    }
  }
  return policy.mode == "allow" ? hit : !hit;
}

inline void load_user_row_locked(sqlite3_stmt *st, UserRow &out) {
  out = UserRow{};
  out.id = sqlite3_column_int64(st, 0);
  const auto col_text = [&](int idx, std::string &dst, bool &present) {
    if (sqlite3_column_type(st, idx) == SQLITE_NULL) {
      present = false;
      dst.clear();
    } else {
      const unsigned char *text = sqlite3_column_text(st, idx);
      dst.assign(text != nullptr ? reinterpret_cast<const char *>(text) : "",
                 static_cast<size_t>(sqlite3_column_bytes(st, idx)));
      present = true;
    }
  };
  bool dummy = false;
  col_text(1, out.username, dummy);
  col_text(2, out.email, out.has_email);
  col_text(3, out.password_hash, out.has_password_hash);
  col_text(4, out.role, dummy);
  col_text(5, out.auth_source, dummy);
  out.is_active = sqlite3_column_int(st, 6) != 0;
  col_text(7, out.created_at, dummy);
  col_text(8, out.password_changed_at, out.has_password_changed_at);
  if (out.role.empty()) out.role = "user";
  if (out.auth_source.empty()) out.auth_source = "local";

  // Groups + additive permissions from all groups.
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *gs = nullptr;
  const char *sql =
      "SELECT g.id, g.name, g.permissions, g.restrict_filaments, g.filament_rule_mode, g.filament_rules FROM groups g "
      "JOIN user_groups ug ON ug.group_id = g.id WHERE ug.user_id = ?1 ORDER BY g.name;";
  if (sqlite3_prepare_v2(db, sql, -1, &gs, nullptr) != SQLITE_OK) return;
  sqlite3_bind_int64(gs, 1, out.id);
  std::vector<std::string> perms;
  const auto group_text = [&](int idx) -> std::string {
    const unsigned char *t = sqlite3_column_text(gs, idx);
    return t != nullptr ? std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(gs, idx)))
                        : std::string();
  };
  while (sqlite3_step(gs) == SQLITE_ROW) {
    GroupInfo g;
    g.id = sqlite3_column_int64(gs, 0);
    g.name = group_text(1);
    g.restrict_filaments = sqlite3_column_int(gs, 3) != 0;
    g.filament_rule_mode = group_text(4);
    g.filament_rules_json = group_text(5);
    if (g.filament_rules_json.empty()) g.filament_rules_json = "[]";
    out.groups.push_back(g);
    if (sqlite3_column_type(gs, 2) != SQLITE_NULL) {
      const unsigned char *ptext = sqlite3_column_text(gs, 2);
      const int plen = sqlite3_column_bytes(gs, 2);
      cJSON *arr = ptext != nullptr ? cJSON_ParseWithLength(reinterpret_cast<const char *>(ptext), plen) : nullptr;
      if (arr != nullptr) {
        if (cJSON_IsArray(arr)) {
          const cJSON *item = nullptr;
          cJSON_ArrayForEach(item, arr) {
            if (cJSON_IsString(item) && item->valuestring != nullptr) perms.push_back(item->valuestring);
          }
        }
        cJSON_Delete(arr);
      }
    }
  }
  sqlite3_finalize(gs);
  std::sort(perms.begin(), perms.end());
  perms.erase(std::unique(perms.begin(), perms.end()), perms.end());
  out.permissions = perms;
}

inline bool load_user_locked(const char *select_sql, const std::string &needle, UserRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, select_sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, needle.c_str(), static_cast<int>(needle.size()), SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_user_row_locked(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

inline bool load_user_by_username_locked(const std::string &username, UserRow &out) {
  return load_user_locked(
      "SELECT id, username, email, password_hash, role, auth_source, is_active, created_at, password_changed_at "
      "FROM users WHERE lower(username) = lower(?1) LIMIT 1;",
      username, out);
}

inline bool load_user_by_email_locked(const std::string &email, UserRow &out) {
  return load_user_locked(
      "SELECT id, username, email, password_hash, role, auth_source, is_active, created_at, password_changed_at "
      "FROM users WHERE email IS NOT NULL AND lower(email) = lower(?1) LIMIT 1;",
      email, out);
}

inline bool load_user_by_id_locked(int64_t id, UserRow &out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, username, email, password_hash, role, auth_source, is_active, created_at, password_changed_at "
      "FROM users WHERE id = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_user_row_locked(st, out);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

// Adds UserResponse.filament_policies: null when unrestricted (null user,
// admin, or no group with restrict_filaments), otherwise one policy per
// restricted group in group order (mirrors upstream filament_policies_for).
inline void add_filament_policies_to_json(cJSON *obj, const UserRow *u) {
  cJSON *policies = nullptr;
  if (u != nullptr && !u->is_admin()) {
    for (const auto &g : u->groups) {
      if (!g.restrict_filaments) continue;
      if (policies == nullptr) policies = cJSON_CreateArray();
      if (policies == nullptr) break;
      cJSON *policy = cJSON_CreateObject();
      if (policy == nullptr) continue;
      cJSON_AddStringToObject(policy, "group", g.name.c_str());
      const std::string mode = normalized_filament_rule_mode(g.filament_rule_mode);
      cJSON_AddStringToObject(policy, "mode", mode.c_str());
      cJSON *rules = cJSON_AddArrayToObject(policy, "rules");
      for (const auto &r : parse_filament_rules_json(g.filament_rules_json)) {
        cJSON *rule = cJSON_CreateObject();
        if (rule == nullptr) continue;
        cJSON_AddStringToObject(rule, "match", r.match.c_str());
        cJSON_AddStringToObject(rule, "value", r.value.c_str());
        cJSON_AddItemToArray(rules, rule);
      }
      cJSON_AddItemToArray(policies, policy);
    }
  }
  if (policies != nullptr) {
    cJSON_AddItemToObject(obj, "filament_policies", policies);
  } else {
    cJSON_AddNullToObject(obj, "filament_policies");
  }
}

// Mirrors upstream _user_to_response / UserResponse field order.
inline cJSON *user_to_json(const UserRow &u) {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddNumberToObject(obj, "id", static_cast<double>(u.id));
  cJSON_AddStringToObject(obj, "username", u.username.c_str());
  if (u.has_email) {
    cJSON_AddStringToObject(obj, "email", u.email.c_str());
  } else {
    cJSON_AddNullToObject(obj, "email");
  }
  cJSON_AddStringToObject(obj, "role", u.role.c_str());
  cJSON_AddBoolToObject(obj, "is_active", u.is_active);
  cJSON_AddBoolToObject(obj, "is_admin", u.is_admin());
  cJSON_AddStringToObject(obj, "auth_source", u.auth_source.c_str());
  cJSON *groups = cJSON_AddArrayToObject(obj, "groups");
  for (const auto &g : u.groups) {
    cJSON *go = cJSON_CreateObject();
    if (go == nullptr) continue;
    cJSON_AddNumberToObject(go, "id", static_cast<double>(g.id));
    cJSON_AddStringToObject(go, "name", g.name.c_str());
    cJSON_AddItemToArray(groups, go);
  }
  cJSON *perms = cJSON_AddArrayToObject(obj, "permissions");
  for (const auto &p : u.permissions) cJSON_AddItemToArray(perms, cJSON_CreateString(p.c_str()));
  add_filament_policies_to_json(obj, &u);
  cJSON_AddStringToObject(obj, "created_at", to_iso_datetime(u.created_at).c_str());
  return obj;
}

// Mirrors upstream _is_token_fresh: token must be issued at/after the last
// password change (whole-second JWT iat, so truncate the stored timestamp).
inline bool token_is_fresh(int64_t iat, const UserRow &user) {
  if (!user.has_password_changed_at) return true;
  int64_t changed = 0;
  if (!parse_sqlite_datetime_utc(user.password_changed_at.c_str(), &changed)) return true;
  return iat >= changed;
}

// ---- responses -------------------------------------------------------------

inline cJSON *error_body(int code, const char *detail, int *status, bool *www_auth, bool challenge) {
  if (status != nullptr) *status = code;
  if (www_auth != nullptr) *www_auth = challenge;
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "detail", detail);
  return obj;
}

constexpr const char *kStorageNotReadyDetail =
    "Authentication storage not ready (microSD missing or database open failed)";

// Extracts the token from an "Authorization: Bearer <token>" header value.
inline bool extract_bearer(const char *authorization, std::string &token) {
  token.clear();
  if (authorization == nullptr) return false;
  const char *p = authorization;
  while (*p == ' ' || *p == '\t') p++;
  const std::string scheme = to_lower_ascii(std::string(p, std::min<size_t>(strlen(p), 6)));
  if (scheme != "bearer") return false;
  p += 6;
  if (*p != ' ' && *p != '\t') return false;
  while (*p == ' ' || *p == '\t') p++;
  const char *end = p + strlen(p);
  while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
  if (end == p) return false;
  token.assign(p, static_cast<size_t>(end - p));
  return true;
}

// ---- API-key / admin helpers implemented in bam_auth_admin.cpp -------------

struct ApiKeyRow {
  int64_t id = 0;
  std::string name;
  std::string key_prefix;
  std::string key_hash;
  bool has_owner = false;
  int64_t user_id = 0;
  bool can_queue = true;
  bool can_control_printer = false;
  bool can_read_status = true;
  bool can_manage_library = true;
  bool can_manage_inventory = true;
  bool can_manage_maintenance = true;
  bool can_manage_archives = true;
  bool can_manage_projects = true;
  bool can_access_cloud = false;
  bool can_update_energy_cost = false;
  bool can_send_notifications = false;
  bool has_printer_ids = false;
  std::string printer_ids_json;  // raw JSON array text, empty when NULL
  bool enabled = true;
  std::string last_used;
  bool has_last_used = false;
  std::string created_at;
  std::string expires_at;
  bool has_expires_at = false;
};

enum class ApiKeyStatus { Ok, Invalid, OwnerInactive };

// Implemented in bam_auth_admin.cpp:
bool permissions_catalog_init();
bool permission_is_valid(const std::string &perm);
cJSON *permissions_catalog_json();
ApiKeyStatus api_key_authenticate(const std::string &key_value, ApiKeyRow &out_key, UserRow *owner_out,
                                  bool *has_owner_out);
bool api_key_flag(const ApiKeyRow &key, const std::string &flag);
cJSON *api_key_me_json(const ApiKeyRow &key, const UserRow *owner);
cJSON *api_key_to_json(const ApiKeyRow &key, const char *full_key);
void drop_pending_tokens_locked(const std::string &username);
void drop_api_key_tokens_locked(int64_t api_key_id);
// Usable (enabled, unexpired) key prefix for an API key id, or "" when gone.
std::string api_key_usable_prefix_locked(int64_t api_key_id);
// Whether the API key with this id still passes `perm` (key flags + owner).
bool api_key_token_permission_ok_locked(int64_t api_key_id, const std::string &perm);

// Filament-scope helpers implemented in bam_auth_admin.cpp; the `_locked`
// variants expect the storage mutex to be held already.
bool filament_scope_allows_locked(int64_t user_id, const char *filament_type, const char *filament_id);
bool filament_scope_restricted_locked(int64_t user_id);

}  // namespace bamauth
