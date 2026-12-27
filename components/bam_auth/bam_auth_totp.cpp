// Phase-1d TOTP two-factor authentication (mirrors upstream api/routes/mfa.py
// TOTP subset): TOTP setup/enable/disable/regenerate backup codes, login
// pre-auth challenge, /auth/2fa/verify. Email OTP, OIDC and WebAuthn are not
// part of this file (see docs/AUTH.md).

#include "bam_auth.h"

#include <algorithm>
#include <vector>

#include "bam_auth_internal.h"
#include "bam_qr.h"
#include "miniz.h"

namespace {

using namespace bamauth;

constexpr const char *kTwoFaEvent = "2fa_attempt";
constexpr size_t kBackupCodeCount = 10;
constexpr int kPreAuthTtlSeconds = 300;
constexpr const char *kBackupAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

bool is_null_or_missing_j(const cJSON *item) { return item == nullptr || cJSON_IsNull(item); }

// JWT-only user lookup for the 2FA management routes (upstream
// get_current_active_user; API keys are not user sessions).
cJSON *require_jwt_user_json(const char *authorization, UserRow &user, int *status, bool *www_auth) {
  std::string token;
  if (!extract_bearer(authorization, token)) {
    return error_body(401, "Authentication required", status, www_auth, true);
  }
  if (token.rfind("bb_", 0) == 0) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }
  JwtClaims claims;
  if (!jwt_decode_verify(token, claims) || now_utc() >= claims.exp) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }
  DbLock lock;
  if (is_jti_revoked_locked(claims.jti) || !load_user_by_username_locked(claims.sub, user) || !user.is_active ||
      !token_is_fresh(claims.iat, user)) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }
  return nullptr;
}

struct TotpRow {
  bool exists = false;
  bool enabled = false;
  std::string secret;
  std::vector<std::string> backup_hashes;
  bool has_counter = false;
  int64_t last_counter = 0;
};

bool load_totp_locked(int64_t user_id, TotpRow &out) {
  out = TotpRow{};
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT secret, is_enabled, backup_codes_json, last_totp_counter FROM user_totp WHERE user_id = ?1 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, user_id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    found = true;
    out.exists = true;
    out.enabled = sqlite3_column_int(st, 1) != 0;
    const unsigned char *s = sqlite3_column_text(st, 0);
    if (s != nullptr) {
      const std::string stored(reinterpret_cast<const char *>(s), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
      std::string plain;
      if (mfa_decrypt(stored, plain)) out.secret = plain;
    }
    if (sqlite3_column_type(st, 2) != SQLITE_NULL) {
      const unsigned char *j = sqlite3_column_text(st, 2);
      const int n = sqlite3_column_bytes(st, 2);
      cJSON *arr = j != nullptr ? cJSON_ParseWithLength(reinterpret_cast<const char *>(j), n) : nullptr;
      if (arr != nullptr) {
        if (cJSON_IsArray(arr)) {
          const cJSON *it = nullptr;
          cJSON_ArrayForEach(it, arr) {
            if (cJSON_IsString(it) && it->valuestring != nullptr) out.backup_hashes.emplace_back(it->valuestring);
          }
        }
        cJSON_Delete(arr);
      }
    }
    if (sqlite3_column_type(st, 3) != SQLITE_NULL) {
      out.has_counter = true;
      out.last_counter = sqlite3_column_int64(st, 3);
    }
  }
  sqlite3_finalize(st);
  return found;
}

std::string hashes_to_json(const std::vector<std::string> &hashes) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return "[]";
  for (const auto &h : hashes) cJSON_AddItemToArray(arr, cJSON_CreateString(h.c_str()));
  char *text = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  if (text == nullptr) return "[]";
  std::string out = text;
  cJSON_free(text);
  return out;
}

bool totp_store_locked(int64_t user_id, const TotpRow &row) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  const char *sql =
      "INSERT INTO user_totp (user_id, secret, is_enabled, backup_codes_json, last_totp_counter, created_at, "
      "updated_at) VALUES (?1, ?2, ?3, ?4, ?5, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
      "ON CONFLICT(user_id) DO UPDATE SET secret=excluded.secret, is_enabled=excluded.is_enabled, "
      "backup_codes_json=excluded.backup_codes_json, last_totp_counter=excluded.last_totp_counter, "
      "updated_at=CURRENT_TIMESTAMP;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  const std::string hashes_json = hashes_to_json(row.backup_hashes);
  const std::string stored_secret = mfa_encrypt(row.secret);
  sqlite3_bind_int64(st, 1, user_id);
  sqlite3_bind_text(st, 2, stored_secret.c_str(), static_cast<int>(stored_secret.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int(st, 3, row.enabled ? 1 : 0);
  sqlite3_bind_text(st, 4, hashes_json.c_str(), static_cast<int>(hashes_json.size()), SQLITE_TRANSIENT);
  if (row.has_counter) {
    sqlite3_bind_int64(st, 5, row.last_counter);
  } else {
    sqlite3_bind_null(st, 5);
  }
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

bool totp_delete_locked(int64_t user_id) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM user_totp WHERE user_id = ?1;", -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, user_id);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

void generate_backup_codes(std::vector<std::string> &plain, std::vector<std::string> &hashes) {
  plain.clear();
  hashes.clear();
  for (size_t i = 0; i < kBackupCodeCount; i++) {
    std::string code;
    while (code.size() < 8) {
      unsigned char b = 0;
      esp_fill_random(&b, 1);
      if (b >= 252) continue;  // 252 = 7 * 36: rejection sampling keeps the distribution uniform
      code += kBackupAlphabet[b % 36];
    }
    plain.push_back(code);
    hashes.push_back(password_hash_create(code));
  }
}

bool match_backup_code(const std::vector<std::string> &hashes, const std::string &code, size_t *matched_index) {
  // Always iterate every hash (no early break, mirrors upstream L-R9-A).
  bool matched = false;
  size_t index = 0;
  for (size_t i = 0; i < hashes.size(); i++) {
    const bool ok = password_hash_verify(code, hashes[i]);
    if (ok && !matched) {
      matched = true;
      index = i;
    }
  }
  if (matched && matched_index != nullptr) *matched_index = index;
  return matched;
}

std::string upper_ascii(std::string s) {
  for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return s;
}

bool valid_code_alnum(const std::string &code) {
  if (code.size() < 6 || code.size() > 8) return false;
  for (char c : code) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc)) return false;
  }
  return true;
}

bool valid_six_digits(const std::string &code) {
  if (code.size() != 6) return false;
  for (char c : code) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

std::string uri_encode(const std::string &s) {
  static const char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0x0F];
    }
  }
  return out;
}

// ---- pre-auth tokens (auth_ephemeral_tokens, token_type='pre_auth') --------

std::string peek_pre_auth_username(const std::string &token, const std::string &challenge_id) {
  if (token.empty()) return "";
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return "";
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT username, challenge_id FROM auth_ephemeral_tokens "
      "WHERE token = ?1 AND token_type = 'pre_auth' AND expires_at > datetime('now') LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return "";
  sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
  std::string username;
  bool challenge_ok = true;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *u = sqlite3_column_text(st, 0);
    if (u != nullptr) username.assign(reinterpret_cast<const char *>(u), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
    if (sqlite3_column_type(st, 1) != SQLITE_NULL) {
      const unsigned char *ch = sqlite3_column_text(st, 1);
      const std::string stored = ch != nullptr ? reinterpret_cast<const char *>(ch) : "";
      challenge_ok = !stored.empty() && stored == challenge_id;
    }
  }
  sqlite3_finalize(st);
  return challenge_ok ? username : "";
}

bool consume_pre_auth_token(const std::string &token, const std::string &challenge_id) {
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "DELETE FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'pre_auth' AND expires_at > datetime('now') "
      "AND (challenge_id IS NULL OR challenge_id = ?2);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, challenge_id.c_str(), static_cast<int>(challenge_id.size()), SQLITE_TRANSIENT);
  sqlite3_step(st);
  sqlite3_finalize(st);
  return sqlite3_changes(db) == 1;
}

}  // namespace

extern "C" {

// Extra login output: when 2FA is required, *challenge_out receives the
// 2fa_challenge cookie value (caller sets Set-Cookie: 2fa_challenge=...).
cJSON *bam_auth_login_2fa_json(const cJSON *request, const char *client_ip, int *status, bool *www_auth,
                               char *challenge_out, size_t challenge_len) {
  if (challenge_out != nullptr && challenge_len > 0) challenge_out[0] = '\0';
  if (challenge_out == nullptr || challenge_len == 0) {
    return bam_auth_login_json(request, client_ip, status, www_auth);
  }
  // Duplicated tail of the login flow is avoided by calling the core login and
  // then upgrading it when the response has no access_token: the core login
  // reports `requires_2fa: true` with `pre_auth_token` when TOTP is enabled.
  cJSON *resp = bam_auth_login_json(request, client_ip, status, www_auth);
  if (resp == nullptr) return nullptr;
  const cJSON *req2 = cJSON_GetObjectItemCaseSensitive(resp, "requires_2fa");
  const cJSON *pre = cJSON_GetObjectItemCaseSensitive(resp, "pre_auth_token");
  if (cJSON_IsTrue(req2) && cJSON_IsString(pre) && pre->valuestring != nullptr) {
    // Core login generated the pre-auth token without a cookie challenge; bind
    // it to a fresh challenge id so the verify step can enforce the cookie.
    const std::string token = pre->valuestring;
    const std::string challenge = random_token_urlsafe(32);
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      sqlite3_stmt *st = nullptr;
      const char *sql = "UPDATE auth_ephemeral_tokens SET challenge_id = ?1 WHERE token = ?2 AND token_type = 'pre_auth';";
      if (db != nullptr && sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, challenge.c_str(), static_cast<int>(challenge.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
    }
    snprintf(challenge_out, challenge_len, "%s", challenge.c_str());
  }
  return resp;
}

cJSON *bam_auth_2fa_status_json(const char *authorization, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;

  bool totp_enabled = false;
  size_t backup_count = 0;
  {
    DbLock lock;
    TotpRow row;
    if (load_totp_locked(user.id, row)) {
      totp_enabled = row.enabled;
      backup_count = row.backup_hashes.size();
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  bool email_enabled = false;
  {
    DbLock lock;
    email_enabled = email_2fa_enabled_locked(user.id);
  }
  cJSON_AddBoolToObject(obj, "totp_enabled", totp_enabled);
  cJSON_AddBoolToObject(obj, "email_otp_enabled", email_enabled);
  cJSON_AddNumberToObject(obj, "backup_codes_remaining", static_cast<double>(backup_count));
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_admin_disable_json(const char *authorization, int64_t user_id, const cJSON *body, int *status,
                                       bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  static const char *const perms[] = {"users:update"};
  bam_auth_caller_t caller = {};
  int auth_status = 500;
  bool auth_www = false;
  char detail[256] = "";
  if (!bam_auth_authorize(authorization, nullptr, perms, 1, false, true, &caller, &auth_status, &auth_www, detail,
                          sizeof(detail))) {
    return error_body(auth_status, detail[0] != '\0' ? detail : "Forbidden", status, www_auth, auth_www);
  }
  if (body != nullptr && !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  std::string admin_password;
  const cJSON *pw_j = body != nullptr ? cJSON_GetObjectItemCaseSensitive(body, "admin_password") : nullptr;
  if (pw_j != nullptr && !cJSON_IsNull(pw_j)) {
    if (!cJSON_IsString(pw_j) || pw_j->valuestring == nullptr) {
      return error_body(422, "Invalid request", status, www_auth, false);
    }
    admin_password = pw_j->valuestring;
  }
  bool had_2fa = false;
  {
    DbLock lock;
    if (caller.auth_enabled) {
      UserRow admin;
      if (load_user_by_id_locked(caller.user_id, admin) && admin.has_password_hash && !admin.password_hash.empty()) {
        if (admin_password.empty() || !password_hash_verify(admin_password, admin.password_hash)) {
          return error_body(401, "Admin password required", status, www_auth, false);
        }
      }
    }
    UserRow target;
    if (!load_user_by_id_locked(user_id, target)) {
      return error_body(404, "User not found", status, www_auth, false);
    }
    TotpRow totp;
    load_totp_locked(user_id, totp);
    const bool had_email = email_2fa_enabled_locked(user_id);
    had_2fa = (totp.exists && totp.enabled) || had_email;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM user_totp WHERE user_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM user_otp_codes WHERE user_id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    set_email_2fa_enabled_locked(user_id, false);
    if (sqlite3_prepare_v2(db,
                           "UPDATE users SET password_changed_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP "
                           "WHERE id = ?1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    drop_pending_tokens_locked(target.username);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) {
    cJSON_AddStringToObject(obj, "message", "2FA disabled for user");
    cJSON_AddBoolToObject(obj, "had_2fa", had_2fa);
  }
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_totp_setup_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (body != nullptr && !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);

  std::string supplied_code;
  const cJSON *code_j = body != nullptr ? cJSON_GetObjectItemCaseSensitive(body, "code") : nullptr;
  if (!is_null_or_missing_j(code_j)) {
    if (!cJSON_IsString(code_j) || code_j->valuestring == nullptr || strlen(code_j->valuestring) > 8) {
      return error_body(422, "Invalid request", status, www_auth, false);
    }
    supplied_code = trim_copy(code_j->valuestring);
  }

  const std::string bucket = to_lower_ascii(user.username);
  bool keep_counter = false;
  int64_t kept_counter = 0;
  {
    DbLock lock;
    if (!is_auth_enabled_locked()) {
      return error_body(400, "Authentication is not enabled", status, www_auth, false);
    }
    TotpRow existing;
    load_totp_locked(user.id, existing);
    if (existing.exists && existing.enabled) {
      if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
        return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
      }
      const int64_t counter = totp_match_counter(existing.secret, supplied_code, now_utc());
      if (counter < 0) {
        record_rate_limit_locked(bucket, kTwoFaEvent);
        return error_body(400, "Current TOTP code required to replace an active authenticator", status, www_auth,
                          false);
      }
      if (existing.has_counter && counter <= existing.last_counter) {
        return error_body(400, "TOTP code already used", status, www_auth, false);
      }
      clear_rate_limit_events_locked(bucket, kTwoFaEvent);
      keep_counter = true;
      kept_counter = counter;
    }
  }

  TotpRow row;
  row.exists = true;
  row.secret = totp_generate_secret();
  row.enabled = false;
  row.has_counter = keep_counter;
  row.last_counter = kept_counter;
  {
    DbLock lock;
    if (!totp_store_locked(user.id, row)) {
      return error_body(500, "TOTP setup failed", status, www_auth, false);
    }
  }
  const std::string label = "Bambuddy:" + user.username;
  const std::string uri = "otpauth://totp/" + uri_encode(label) + "?secret=" + row.secret + "&issuer=Bambuddy";
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "secret", row.secret.c_str());
  // qr_code_b64: base64 PNG of the otpauth URI, rendered like upstream
  // qrcode.QRCode(box_size=6, border=2) (ECC M, byte mode, natural size). The
  // ROM miniz PNG writer keeps it compact (a few KB); qr_code_b64 stays empty
  // only when the URI exceeds QR version 12 (287 bytes) and clients fall back
  // to otpauth_uri.
  std::string qr_b64;
  {
    int qr_version = 0, qr_size = 0;
    std::vector<uint8_t> modules;
    if (bamqr::encode(uri, &qr_version, &qr_size, &modules)) {
      int dim = 0;
      std::vector<uint8_t> pixels;
      bamqr::render_gray(modules, qr_size, &dim, &pixels);
      size_t png_len = 0;
      void *png = tdefl_write_image_to_png_file_in_memory_ex(pixels.data(), dim, dim, 1, &png_len,
                                                             6 /* MZ_DEFAULT_LEVEL */, 0);
      if (png != nullptr) {
        qr_b64 = b64_encode(static_cast<const unsigned char *>(png), png_len, false, true);
        mz_free(png);
      }
    }
  }
  cJSON_AddStringToObject(obj, "qr_code_b64", qr_b64.c_str());
  cJSON_AddStringToObject(obj, "issuer", "Bambuddy");
  cJSON_AddStringToObject(obj, "otpauth_uri", uri.c_str());
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_totp_enable_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *code_j = cJSON_GetObjectItemCaseSensitive(body, "code");
  if (!cJSON_IsString(code_j) || code_j->valuestring == nullptr) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string code = trim_copy(code_j->valuestring);
  if (!valid_six_digits(code)) {
    return error_body(422, "TOTP code must be exactly 6 digits", status, www_auth, false);
  }
  const std::string bucket = to_lower_ascii(user.username);

  int64_t matched_counter = 0;
  {
    DbLock lock;
    if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
      return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
    }
    TotpRow rec;
    if (!load_totp_locked(user.id, rec) || !rec.exists) {
      return error_body(400, "TOTP setup not initiated. Call /auth/2fa/totp/setup first.", status, www_auth, false);
    }
    const int64_t counter = totp_match_counter(rec.secret, code, now_utc());
    if (counter < 0) {
      record_rate_limit_locked(bucket, kTwoFaEvent);
      return error_body(400, "Invalid TOTP code", status, www_auth, false);
    }
    if (rec.has_counter && counter <= rec.last_counter) {
      record_rate_limit_locked(bucket, kTwoFaEvent);
      return error_body(400, "TOTP code already used", status, www_auth, false);
    }
    matched_counter = counter;
  }

  const int64_t t0 = esp_timer_get_time();
  std::vector<std::string> plain;
  std::vector<std::string> hashes;
  generate_backup_codes(plain, hashes);
  ESP_LOGI(kTag, "Generated %u backup codes in %lld ms", static_cast<unsigned>(plain.size()),
           static_cast<long long>((esp_timer_get_time() - t0) / 1000));

  {
    DbLock lock;
    TotpRow rec;
    if (!load_totp_locked(user.id, rec)) {
      return error_body(400, "TOTP setup not initiated. Call /auth/2fa/totp/setup first.", status, www_auth, false);
    }
    rec.enabled = true;
    rec.backup_hashes = hashes;
    rec.has_counter = true;
    rec.last_counter = matched_counter;
    if (!totp_store_locked(user.id, rec)) {
      return error_body(500, "TOTP enable failed", status, www_auth, false);
    }
    clear_rate_limit_events_locked(bucket, kTwoFaEvent);
  }

  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "TOTP enabled successfully. Store your backup codes in a safe place.");
  cJSON *codes = cJSON_AddArrayToObject(obj, "backup_codes");
  for (const auto &c : plain) cJSON_AddItemToArray(codes, cJSON_CreateString(c.c_str()));
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_totp_disable_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *code_j = cJSON_GetObjectItemCaseSensitive(body, "code");
  if (!cJSON_IsString(code_j) || code_j->valuestring == nullptr || strlen(code_j->valuestring) > 128) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string code = trim_copy(code_j->valuestring);
  const std::string bucket = to_lower_ascii(user.username);

  DbLock lock;
  if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
    return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
  }
  TotpRow rec;
  if (!load_totp_locked(user.id, rec) || !rec.enabled) {
    return error_body(400, "TOTP is not enabled", status, www_auth, false);
  }
  const int64_t counter = totp_match_counter(rec.secret, code, now_utc());
  if (counter >= 0) {
    if (rec.has_counter && counter <= rec.last_counter) {
      return error_body(400, "TOTP code already used", status, www_auth, false);
    }
    if (!totp_delete_locked(user.id)) return error_body(500, "TOTP disable failed", status, www_auth, false);
    clear_rate_limit_events_locked(bucket, kTwoFaEvent);
  } else {
    if (!match_backup_code(rec.backup_hashes, code, nullptr)) {
      record_rate_limit_locked(bucket, kTwoFaEvent);
      return error_body(400, "Invalid code", status, www_auth, false);
    }
    if (!totp_delete_locked(user.id)) return error_body(500, "TOTP disable failed", status, www_auth, false);
    clear_rate_limit_events_locked(bucket, kTwoFaEvent);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "TOTP disabled");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_totp_regenerate_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *code_j = cJSON_GetObjectItemCaseSensitive(body, "code");
  if (!cJSON_IsString(code_j) || code_j->valuestring == nullptr || strlen(code_j->valuestring) > 128) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string code = trim_copy(code_j->valuestring);
  const std::string bucket = to_lower_ascii(user.username);

  bool totp_used = false;
  int64_t matched_counter = 0;
  {
    DbLock lock;
    if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
      return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
    }
    TotpRow rec;
    if (!load_totp_locked(user.id, rec) || !rec.enabled) {
      return error_body(400, "TOTP is not enabled", status, www_auth, false);
    }
    const int64_t counter = totp_match_counter(rec.secret, code, now_utc());
    if (counter >= 0) {
      if (rec.has_counter && counter <= rec.last_counter) {
        return error_body(400, "TOTP code already used", status, www_auth, false);
      }
      totp_used = true;
      matched_counter = counter;
    } else if (!match_backup_code(rec.backup_hashes, code, nullptr)) {
      record_rate_limit_locked(bucket, kTwoFaEvent);
      return error_body(400, "Invalid TOTP or backup code", status, www_auth, false);
    }
  }

  std::vector<std::string> plain;
  std::vector<std::string> hashes;
  generate_backup_codes(plain, hashes);

  {
    DbLock lock;
    TotpRow rec;
    if (!load_totp_locked(user.id, rec) || !rec.enabled) {
      return error_body(400, "TOTP is not enabled", status, www_auth, false);
    }
    rec.backup_hashes = hashes;
    if (totp_used) {
      rec.has_counter = true;
      rec.last_counter = matched_counter;
    }
    if (!totp_store_locked(user.id, rec)) {
      return error_body(500, "Backup code regeneration failed", status, www_auth, false);
    }
    clear_rate_limit_events_locked(bucket, kTwoFaEvent);
  }

  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON *codes = cJSON_AddArrayToObject(obj, "backup_codes");
  for (const auto &c : plain) cJSON_AddItemToArray(codes, cJSON_CreateString(c.c_str()));
  cJSON_AddStringToObject(obj, "message",
                          "Backup codes regenerated. Store them safely \xE2\x80\x94 they will not be shown again.");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_verify_json(const cJSON *body, const char *challenge_cookie, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);

  const cJSON *token_j = cJSON_GetObjectItemCaseSensitive(body, "pre_auth_token");
  const cJSON *code_j = cJSON_GetObjectItemCaseSensitive(body, "code");
  if (!cJSON_IsString(token_j) || token_j->valuestring == nullptr || !cJSON_IsString(code_j) ||
      code_j->valuestring == nullptr) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string pre_token = token_j->valuestring;
  if (pre_token.empty() || pre_token.size() > 128) return error_body(422, "Invalid request", status, www_auth, false);
  std::string code = upper_ascii(trim_copy(code_j->valuestring));
  if (!valid_code_alnum(code)) {
    return error_body(422, "Code must be 6-8 alphanumeric characters", status, www_auth, false);
  }
  std::string method = "totp";
  const cJSON *method_j = cJSON_GetObjectItemCaseSensitive(body, "method");
  if (!is_null_or_missing_j(method_j)) {
    if (!cJSON_IsString(method_j) || method_j->valuestring == nullptr) {
      return error_body(422, "Invalid request", status, www_auth, false);
    }
    method = method_j->valuestring;
    if (method != "totp" && method != "email" && method != "backup") {
      return error_body(422, "Invalid request", status, www_auth, false);
    }
  }
  const std::string challenge = challenge_cookie != nullptr ? challenge_cookie : "";

  const std::string username = peek_pre_auth_username(pre_token, challenge);
  if (username.empty()) {
    return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
  }
  const std::string bucket = to_lower_ascii(username);
  {
    DbLock lock;
    if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
      return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
    }
  }
  UserRow user;
  {
    DbLock lock;
    if (!load_user_by_username_locked(username, user) || !user.is_active) {
      return error_body(401, "User not found or inactive", status, www_auth, false);
    }
  }

  if (method == "email") {
    int otp_result = 0;
    {
      DbLock lock;
      otp_result = verify_email_otp_locked(user.id, code);
      if (otp_result == 1) record_rate_limit_locked(bucket, kTwoFaEvent);
      if (otp_result == 2 || otp_result == 3) record_rate_limit_locked(bucket, kTwoFaEvent);
    }
    if (otp_result == 1) {
      return error_body(401, "No valid OTP code found. Request a new one.", status, www_auth, false);
    }
    if (otp_result == 2) {
      return error_body(401, "OTP code has been invalidated after too many attempts", status, www_auth, false);
    }
    if (otp_result == 3) return error_body(401, "Invalid OTP code", status, www_auth, false);
    if (otp_result != 0) return error_body(500, "OTP verification failed", status, www_auth, false);
    if (!consume_pre_auth_token(pre_token, challenge)) {
      return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    }
  } else if (method == "totp") {
    {
      DbLock lock;
      TotpRow rec;
      if (!load_totp_locked(user.id, rec) || !rec.enabled) {
        record_rate_limit_locked(bucket, kTwoFaEvent);
        return error_body(400, "TOTP is not enabled for this user", status, www_auth, false);
      }
      const int64_t counter = totp_match_counter(rec.secret, code, now_utc());
      if (counter < 0) {
        record_rate_limit_locked(bucket, kTwoFaEvent);
        return error_body(401, "Invalid TOTP code", status, www_auth, false);
      }
      if (rec.has_counter && counter <= rec.last_counter) {
        return error_body(400, "TOTP code already used", status, www_auth, false);
      }
      rec.has_counter = true;
      rec.last_counter = counter;
      totp_store_locked(user.id, rec);  // persisted before consuming, like upstream L-3
    }
    if (!consume_pre_auth_token(pre_token, challenge)) {
      return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    }
  } else {  // backup
    size_t matched_index = 0;
    {
      DbLock lock;
      TotpRow rec;
      if (!load_totp_locked(user.id, rec) || !rec.enabled) {
        record_rate_limit_locked(bucket, kTwoFaEvent);
        return error_body(400, "TOTP is not enabled for this user", status, www_auth, false);
      }
      if (!match_backup_code(rec.backup_hashes, code, &matched_index)) {
        record_rate_limit_locked(bucket, kTwoFaEvent);
        return error_body(401, "Invalid backup code", status, www_auth, false);
      }
    }
    if (!consume_pre_auth_token(pre_token, challenge)) {
      return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    }
    {
      DbLock lock;
      TotpRow rec;
      if (load_totp_locked(user.id, rec) && matched_index < rec.backup_hashes.size()) {
        rec.backup_hashes.erase(rec.backup_hashes.begin() + static_cast<long>(matched_index));
        totp_store_locked(user.id, rec);
      }
    }
  }

  int minutes = kAccessTokenMinutes;
  {
    DbLock lock;
    clear_rate_limit_events_locked(bucket, kTwoFaEvent);
    minutes = session_max_minutes_locked();
    touch_clock_locked();
  }
  const std::string access_token = jwt_create(user.username, now_utc(), minutes, random_hex(16));
  if (access_token.empty()) return error_body(500, "Could not create access token", status, www_auth, false);
  ESP_LOGI(kTag, "2FA verified for '%s' (method=%s)", user.username.c_str(), method.c_str());

  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "access_token", access_token.c_str());
  cJSON_AddStringToObject(obj, "token_type", "bearer");
  cJSON_AddItemToObject(obj, "user", user_to_json(user));
  if (status != nullptr) *status = 200;
  return obj;
}

}  // extern "C"
