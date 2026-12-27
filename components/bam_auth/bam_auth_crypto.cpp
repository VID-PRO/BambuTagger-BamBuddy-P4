// At-rest encryption for high-value auth secrets (TOTP secrets and, later,
// OIDC client secrets). Mirrors upstream backend/app/core/encryption.py:
// a Fernet-compatible token (AES-128-CBC + HMAC-SHA256, URL-safe base64,
// version byte 0x80, 8-byte timestamp, 16-byte IV, PKCS#7 padding) stored
// with the "fernet:" prefix in the existing columns.
//
// The 32-byte key lives in <data_dir>/.mfa_encryption_key as URL-safe base64
// (same file name upstream uses). A missing file is generated; an unreadable
// or invalid file is never overwritten (rows encrypted with it stay
// recoverable by fixing the file), matching the upstream priority without an
// environment-variable override on the device.

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "esp_random.h"
#include "mbedtls/aes.h"
#include "mbedtls/md.h"

namespace bamauth {
namespace {

constexpr const char *kFernetPrefix = "fernet:";
constexpr const char *kKeyFileName = ".mfa_encryption_key";

std::string g_mfa_key;        // raw 32 bytes (16 signing + 16 encryption)
std::string g_mfa_key_source = "none";
bool g_mfa_loaded = false;
int g_migration_error_count = 0;

bool has_fernet_prefix(const std::string &value) {
  return value.size() > std::strlen(kFernetPrefix) &&
         value.compare(0, std::strlen(kFernetPrefix), kFernetPrefix) == 0;
}

bool decode_fernet_key(const std::string &text, std::string &out) {
  out.clear();
  std::string trimmed = trim_copy(text);
  if (trimmed.empty()) return false;
  if (!b64_decode(trimmed, out, false) || out.size() != 32) return false;
  return true;
}

std::string read_small_file(const std::string &path) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return "";
  std::string content;
  char buf[256];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
    content.append(buf, n);
    if (content.size() > 1024) break;
  }
  std::fclose(f);
  return content;
}

void load_or_create_mfa_key(const char *data_dir) {
  g_mfa_key.clear();
  g_mfa_key_source = "none";
  g_mfa_loaded = true;
  if (data_dir == nullptr || data_dir[0] == '\0') return;
  const std::string path = std::string(data_dir) + "/" + kKeyFileName;

  const std::string existing = read_small_file(path);
  if (!existing.empty()) {
    std::string key;
    if (decode_fernet_key(existing, key)) {
      g_mfa_key = key;
      g_mfa_key_source = "file";
      ESP_LOGI(kTag, "Loaded MFA encryption key from %s", path.c_str());
    } else {
      // Refuse to overwrite: that would destroy access to encrypted rows.
      ESP_LOGE(kTag, "%s is not a valid Fernet key; falling back to plaintext storage", path.c_str());
    }
    return;
  }

  unsigned char raw[32];
  esp_fill_random(raw, sizeof(raw));
  const std::string key_text = b64_encode(raw, sizeof(raw), true, true);
  FILE *f = std::fopen(path.c_str(), "wb");
  if (f != nullptr) {
    const bool ok = std::fwrite(key_text.data(), 1, key_text.size(), f) == key_text.size();
    std::fclose(f);
    if (ok) {
      g_mfa_key.assign(reinterpret_cast<const char *>(raw), sizeof(raw));
      g_mfa_key_source = "generated";
      ESP_LOGI(kTag, "Generated MFA encryption key and saved it to %s", path.c_str());
      return;
    }
  }
  ESP_LOGW(kTag, "Could not persist MFA encryption key to %s; secrets stay plaintext", path.c_str());
}

}  // namespace

void mfa_init(const char *data_dir) { load_or_create_mfa_key(data_dir); }

bool mfa_available() { return !g_mfa_key.empty(); }

std::string mfa_key_source() { return g_mfa_key_source; }

int mfa_migration_error_count() { return g_migration_error_count; }

std::string mfa_encrypt(const std::string &plaintext) {
  if (plaintext.empty() || has_fernet_prefix(plaintext)) return plaintext;
  if (g_mfa_key.size() != 32) return plaintext;

  std::string raw;
  raw.reserve(plaintext.size() + 64);
  raw.push_back(static_cast<char>(0x80));
  const int64_t ts = now_utc();
  for (int i = 7; i >= 0; --i) {
    raw.push_back(static_cast<char>((static_cast<uint64_t>(ts) >> (i * 8)) & 0xFF));
  }
  unsigned char iv[16];
  esp_fill_random(iv, sizeof(iv));
  raw.append(reinterpret_cast<const char *>(iv), sizeof(iv));

  std::string padded = plaintext;
  const size_t pad = 16 - (padded.size() % 16);
  padded.append(pad, static_cast<char>(pad));
  std::vector<unsigned char> cipher(padded.size());
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  unsigned char iv_work[16];
  std::memcpy(iv_work, iv, sizeof(iv_work));
  int rc = mbedtls_aes_setkey_enc(&aes, reinterpret_cast<const unsigned char *>(g_mfa_key.data() + 16), 128);
  if (rc == 0) {
    rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, padded.size(), iv_work,
                               reinterpret_cast<const unsigned char *>(padded.data()), cipher.data());
  }
  mbedtls_aes_free(&aes);
  if (rc != 0) return plaintext;
  raw.append(reinterpret_cast<const char *>(cipher.data()), cipher.size());

  unsigned char mac[32];
  if (!hmac_sha256(g_mfa_key.substr(0, 16), raw, mac)) return plaintext;
  raw.append(reinterpret_cast<const char *>(mac), sizeof(mac));
  return std::string(kFernetPrefix) +
         b64_encode(reinterpret_cast<const unsigned char *>(raw.data()), raw.size(), true, true);
}

bool mfa_decrypt(const std::string &value, std::string &out) {
  out.clear();
  if (!has_fernet_prefix(value)) {
    out = value;  // legacy plaintext
    return true;
  }
  if (g_mfa_key.size() != 32) return false;

  std::string raw;
  if (!b64_decode(value.substr(std::strlen(kFernetPrefix)), raw, false)) return false;
  constexpr size_t kMinLen = 1 + 8 + 16 + 16 + 32;
  if (raw.size() < kMinLen) return false;
  if (static_cast<unsigned char>(raw[0]) != 0x80) return false;
  const size_t body_len = raw.size() - 32;
  unsigned char mac[32];
  if (!hmac_sha256(g_mfa_key.substr(0, 16), raw.substr(0, body_len), mac)) return false;
  if (!ct_equal(mac, reinterpret_cast<const unsigned char *>(raw.data() + body_len), 32)) return false;

  const unsigned char *iv = reinterpret_cast<const unsigned char *>(raw.data() + 9);
  const unsigned char *cipher = reinterpret_cast<const unsigned char *>(raw.data() + 25);
  const size_t cipher_len = body_len - 25;
  if (cipher_len == 0 || cipher_len % 16 != 0) return false;
  std::vector<unsigned char> plain(cipher_len);
  mbedtls_aes_context aes;
  mbedtls_aes_init(&aes);
  unsigned char iv_work[16];
  std::memcpy(iv_work, iv, sizeof(iv_work));
  int rc = mbedtls_aes_setkey_dec(&aes, reinterpret_cast<const unsigned char *>(g_mfa_key.data() + 16), 128);
  if (rc == 0) {
    rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, cipher_len, iv_work, cipher, plain.data());
  }
  mbedtls_aes_free(&aes);
  if (rc != 0) return false;
  const unsigned char pad = plain.back();
  if (pad == 0 || pad > 16 || pad > plain.size()) return false;
  for (size_t i = plain.size() - pad; i < plain.size(); ++i) {
    if (plain[i] != pad) return false;
  }
  out.assign(reinterpret_cast<const char *>(plain.data()), plain.size() - pad);
  return true;
}

void mfa_migrate_legacy_locked() {
  g_migration_error_count = 0;
  if (g_mfa_key.size() != 32) return;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;

  // Legacy plaintext TOTP secrets.
  struct Row {
    int64_t id;
    std::string secret;
  };
  std::vector<Row> rows;
  {
    sqlite3_stmt *st = nullptr;
    const char *sql = "SELECT id, secret FROM user_totp WHERE secret NOT LIKE 'fernet:%';";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *s = sqlite3_column_text(st, 1);
        rows.push_back({sqlite3_column_int64(st, 0),
                        s != nullptr ? std::string(reinterpret_cast<const char *>(s),
                                                   static_cast<size_t>(sqlite3_column_bytes(st, 1)))
                                     : std::string()});
      }
      sqlite3_finalize(st);
    }
  }
  for (const auto &row : rows) {
    const std::string encrypted = mfa_encrypt(row.secret);
    if (!has_fernet_prefix(encrypted)) {
      g_migration_error_count++;
      continue;
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE user_totp SET secret = ?1 WHERE id = ?2;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, encrypted.c_str(), static_cast<int>(encrypted.size()), SQLITE_TRANSIENT);
      sqlite3_bind_int64(st, 2, row.id);
      if (sqlite3_step(st) != SQLITE_DONE) g_migration_error_count++;
      sqlite3_finalize(st);
    } else {
      g_migration_error_count++;
    }
  }
  // OIDC client secrets (table arrives with the OIDC CRUD slice; check first).
  bool has_oidc = false;
  {
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='oidc_providers';", -1, &st,
                           nullptr) == SQLITE_OK) {
      has_oidc = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
  }
  if (has_oidc) {
    std::vector<Row> oidc_rows;
    sqlite3_stmt *st = nullptr;
    const char *sql = "SELECT id, client_secret FROM oidc_providers WHERE client_secret NOT LIKE 'fernet:%';";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char *s = sqlite3_column_text(st, 1);
        oidc_rows.push_back({sqlite3_column_int64(st, 0),
                             s != nullptr ? std::string(reinterpret_cast<const char *>(s),
                                                        static_cast<size_t>(sqlite3_column_bytes(st, 1)))
                                          : std::string()});
      }
      sqlite3_finalize(st);
    }
    for (const auto &row : oidc_rows) {
      const std::string encrypted = mfa_encrypt(row.secret);
      if (!has_fernet_prefix(encrypted)) {
        g_migration_error_count++;
        continue;
      }
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE oidc_providers SET client_secret = ?1 WHERE id = ?2;", -1, &up, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_text(up, 1, encrypted.c_str(), static_cast<int>(encrypted.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(up, 2, row.id);
        if (sqlite3_step(up) != SQLITE_DONE) g_migration_error_count++;
        sqlite3_finalize(up);
      } else {
        g_migration_error_count++;
      }
    }
  }
}

}  // namespace bamauth

extern "C" {

cJSON *bam_auth_encryption_status_json(int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) {
    return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  }
  int legacy_totp = 0, encrypted_totp = 0;
  int legacy_oidc = 0, encrypted_oidc = 0;
  bool sample_available = false;
  std::string sample_value;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT COALESCE(SUM(CASE WHEN secret NOT LIKE 'fernet:%' THEN 1 ELSE 0 END), 0), "
        "COALESCE(SUM(CASE WHEN secret LIKE 'fernet:%' THEN 1 ELSE 0 END), 0) FROM user_totp;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) {
        legacy_totp = sqlite3_column_int(st, 0);
        encrypted_totp = sqlite3_column_int(st, 1);
      }
      sqlite3_finalize(st);
    }
    bool has_oidc = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='oidc_providers';", -1, &st,
                           nullptr) == SQLITE_OK) {
      has_oidc = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
    if (has_oidc) {
      const char *osql =
          "SELECT COALESCE(SUM(CASE WHEN client_secret NOT LIKE 'fernet:%' THEN 1 ELSE 0 END), 0), "
          "COALESCE(SUM(CASE WHEN client_secret LIKE 'fernet:%' THEN 1 ELSE 0 END), 0) FROM oidc_providers;";
      if (sqlite3_prepare_v2(db, osql, -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) {
          legacy_oidc = sqlite3_column_int(st, 0);
          encrypted_oidc = sqlite3_column_int(st, 1);
        }
        sqlite3_finalize(st);
      }
    }
    if (encrypted_totp > 0) {
      sqlite3_stmt *sample = nullptr;
      if (sqlite3_prepare_v2(db, "SELECT secret FROM user_totp WHERE secret LIKE 'fernet:%' LIMIT 1;", -1, &sample,
                             nullptr) == SQLITE_OK) {
        if (sqlite3_step(sample) == SQLITE_ROW) {
          const unsigned char *s = sqlite3_column_text(sample, 0);
          if (s != nullptr) {
            sample_value.assign(reinterpret_cast<const char *>(s), static_cast<size_t>(sqlite3_column_bytes(sample, 0)));
            sample_available = true;
          }
        }
        sqlite3_finalize(sample);
      }
    }
  }
  const bool key_configured = mfa_available();
  bool decryption_broken = false;
  const int total_encrypted = encrypted_totp + encrypted_oidc;
  if (!key_configured && total_encrypted > 0) {
    decryption_broken = true;
  } else if (key_configured && sample_available) {
    std::string plain;
    if (!mfa_decrypt(sample_value, plain)) decryption_broken = true;
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "key_configured", key_configured);
  cJSON_AddStringToObject(obj, "key_source", mfa_key_source().c_str());
  cJSON *legacy = cJSON_AddObjectToObject(obj, "legacy_plaintext_rows");
  cJSON_AddNumberToObject(legacy, "oidc_providers", legacy_oidc);
  cJSON_AddNumberToObject(legacy, "user_totp", legacy_totp);
  cJSON *encrypted = cJSON_AddObjectToObject(obj, "encrypted_rows");
  cJSON_AddNumberToObject(encrypted, "oidc_providers", encrypted_oidc);
  cJSON_AddNumberToObject(encrypted, "user_totp", encrypted_totp);
  cJSON_AddBoolToObject(obj, "decryption_broken", decryption_broken);
  cJSON_AddNumberToObject(obj, "migration_error_count", mfa_migration_error_count());
  if (status != nullptr) *status = 200;
  return obj;
}

}  // extern "C"
