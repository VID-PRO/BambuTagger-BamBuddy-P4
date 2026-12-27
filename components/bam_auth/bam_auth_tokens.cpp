// Phase 1e: opaque websocket/media tokens (mirrors upstream core/auth.py
// create_websocket_token / verify_websocket_token_principal /
// create_media_token / verify_media_token / principal_may_connect and the
// routes POST /api/v1/auth/ws-token and /api/v1/auth/media-token).
//
// Tokens are 32-char url-safe random strings stored in auth_ephemeral_tokens
// (token_type 'websocket' / 'media') for 60 minutes, reusable across requests
// until expiry. JWT-minted tokens record created_at = JWT iat second so a
// later password change invalidates them (token_outlived_its_session);
// websocket API-key tokens carry api_key_id + nonce = key prefix so a deleted
// and recreated key cannot keep an old token alive.

#include "bam_auth.h"

#include <cstring>
#include <string>

#include "bam_auth_internal.h"

namespace {

using namespace bamauth;

constexpr int kTokenTtlSeconds = 60 * 60;  // WEBSOCKET_TOKEN_EXPIRE_MINUTES / MEDIA_TOKEN_EXPIRE_MINUTES
constexpr const char *kWsPermission = "websocket:connect";

std::string col_text(sqlite3_stmt *st, int idx) {
  const unsigned char *text = sqlite3_column_text(st, idx);
  return text != nullptr ? std::string(reinterpret_cast<const char *>(text), static_cast<size_t>(sqlite3_column_bytes(st, idx)))
                         : std::string();
}

bool mint_ephemeral_token_locked(const char *token_type, const std::string &username, int64_t api_key_id,
                                 const std::string &nonce, int64_t created_epoch, int64_t expires_epoch,
                                 std::string &token_out) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  // Prune expired tokens of this type opportunistically (like upstream).
  const char *prune =
      "DELETE FROM auth_ephemeral_tokens WHERE token_type = ?1 AND expires_at < datetime('now');";
  if (sqlite3_prepare_v2(db, prune, -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, token_type, -1, SQLITE_STATIC);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  token_out = random_token_urlsafe(24);
  const char *insert =
      "INSERT INTO auth_ephemeral_tokens (token, token_type, username, api_key_id, nonce, expires_at, created_at) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);";
  if (sqlite3_prepare_v2(db, insert, -1, &st, nullptr) != SQLITE_OK) return false;
  const std::string expires_s = format_sqlite_datetime_utc(expires_epoch);
  const std::string created_s = format_sqlite_datetime_utc(created_epoch);
  sqlite3_bind_text(st, 1, token_out.c_str(), static_cast<int>(token_out.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, token_type, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 3, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
  if (api_key_id > 0) {
    sqlite3_bind_int64(st, 4, api_key_id);
  } else {
    sqlite3_bind_null(st, 4);
  }
  if (!nonce.empty()) {
    sqlite3_bind_text(st, 5, nonce.c_str(), static_cast<int>(nonce.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_bind_null(st, 5);
  }
  sqlite3_bind_text(st, 6, expires_s.c_str(), static_cast<int>(expires_s.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 7, created_s.c_str(), static_cast<int>(created_s.size()), SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok;
}

// Whether a token naming a user was minted before that user's current session
// began (password_changed_at marks the session start). Tokens without a
// username (API-key / auth-off minters) are never outlived; a missing user
// counts as outlived (upstream token_outlived_its_session).
bool token_outlived_its_session_locked(const std::string &username, const std::string &created_at) {
  if (username.empty()) return false;
  int64_t minted = 0;
  if (!parse_sqlite_datetime_utc(created_at.c_str(), &minted)) return true;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return true;
  sqlite3_stmt *st = nullptr;
  const char *sql = "SELECT password_changed_at FROM users WHERE lower(username) = lower(?1) LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return true;
  sqlite3_bind_text(st, 1, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
  bool outlived = true;
  if (sqlite3_step(st) == SQLITE_ROW) {
    if (sqlite3_column_type(st, 0) == SQLITE_NULL) {
      outlived = false;  // no session start recorded
    } else {
      int64_t changed = 0;
      outlived = !parse_sqlite_datetime_utc(col_text(st, 0).c_str(), &changed) || minted < changed;
    }
  }
  sqlite3_finalize(st);
  return outlived;
}

bool verify_token(const char *token_type, const char *token, char *username_out, size_t username_len,
                  int64_t *api_key_id_out, bool bind_api_key) {
  if (username_out != nullptr && username_len > 0) username_out[0] = '\0';
  if (api_key_id_out != nullptr) *api_key_id_out = 0;
  if (!s_initialized || token == nullptr || token[0] == '\0') return false;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT username, api_key_id, nonce, created_at, expires_at FROM auth_ephemeral_tokens "
      "WHERE token = ?1 AND token_type = ?2 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, token, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, token_type, -1, SQLITE_STATIC);
  if (sqlite3_step(st) != SQLITE_ROW) {
    sqlite3_finalize(st);
    return false;
  }
  const std::string username = col_text(st, 0);
  const bool has_key_id = sqlite3_column_type(st, 1) != SQLITE_NULL;
  const int64_t key_id = has_key_id ? sqlite3_column_int64(st, 1) : 0;
  const bool has_nonce = sqlite3_column_type(st, 2) != SQLITE_NULL;
  const std::string nonce = col_text(st, 2);
  const std::string created_at = col_text(st, 3);
  const std::string expires_at = col_text(st, 4);
  sqlite3_finalize(st);

  int64_t expires_epoch = 0;
  if (!parse_sqlite_datetime_utc(expires_at.c_str(), &expires_epoch) || now_utc() >= expires_epoch) return false;
  if (token_outlived_its_session_locked(username, created_at)) return false;
  if (bind_api_key && has_key_id) {
    // A token whose key was deleted/disabled/expired (or whose id was reused by
    // another key) is dead: the prefix recorded at mint must still be usable.
    const std::string current_prefix = api_key_usable_prefix_locked(key_id);
    if (has_nonce && (current_prefix.empty() || current_prefix != nonce)) return false;
  }
  if (username_out != nullptr && username_len > 0) snprintf(username_out, username_len, "%s", username.c_str());
  if (api_key_id_out != nullptr) *api_key_id_out = has_key_id ? key_id : 0;
  return true;
}

cJSON *mint_token_response(bool websocket, const char *authorization, const char *x_api_key, int *status,
                           bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);

  const char *perms[] = {kWsPermission};
  bam_auth_caller_t caller = {};
  int auth_status = 500;
  bool auth_www = false;
  char detail[256] = "";
  const bool allowed = websocket
                           ? bam_auth_authorize(authorization, x_api_key, perms, 1, false, false, &caller,
                                                &auth_status, &auth_www, detail, sizeof(detail))
                           : bam_auth_authorize(authorization, x_api_key, nullptr, 0, false, false, &caller,
                                                &auth_status, &auth_www, detail, sizeof(detail));
  if (!allowed) return error_body(auth_status, detail[0] != '\0' ? detail : "Forbidden", status, www_auth, auth_www);

  std::string username, nonce;
  int64_t api_key_id = 0;
  int64_t created_epoch = now_utc();
  if (caller.via_api_key) {
    // Websocket tokens carry the minting API key so later connects can re-check
    // that key's scope; media tokens minted by an API key are anonymous ("").
    if (websocket) {
      std::string key_value;
      if (x_api_key != nullptr && x_api_key[0] != '\0') {
        key_value = x_api_key;
      } else {
        std::string bearer;
        if (extract_bearer(authorization, bearer)) key_value = bearer;
      }
      ApiKeyRow key;
      if (api_key_authenticate(key_value, key, nullptr, nullptr) != ApiKeyStatus::Ok) {
        return error_body(401, "Could not validate credentials", status, www_auth, true);
      }
      api_key_id = key.id;
      nonce = key.key_prefix;
    }
  } else if (caller.via_jwt) {
    std::string bearer;
    JwtClaims claims;
    if (!extract_bearer(authorization, bearer) || !jwt_decode_verify(bearer, claims)) {
      return error_body(401, "Could not validate credentials", status, www_auth, true);
    }
    username = caller.username;
    // session_dated: the token's created_at counts from the JWT issue second.
    created_epoch = claims.iat;
  }

  std::string token;
  {
    DbLock lock;
    if (!mint_ephemeral_token_locked(websocket ? "websocket" : "media", username, api_key_id, nonce, created_epoch,
                                     now_utc() + kTokenTtlSeconds, token)) {
      return error_body(500, "Could not create token", status, www_auth, false);
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "token", token.c_str());
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

}  // namespace

extern "C" {

cJSON *bam_auth_ws_token_json(const char *authorization, const char *x_api_key, int *status, bool *www_auth) {
  return mint_token_response(true, authorization, x_api_key, status, www_auth);
}

cJSON *bam_auth_media_token_json(const char *authorization, const char *x_api_key, int *status, bool *www_auth) {
  return mint_token_response(false, authorization, x_api_key, status, www_auth);
}

bool bam_auth_verify_ws_token(const char *token, char *username_out, size_t username_len, int64_t *api_key_id_out) {
  return verify_token("websocket", token, username_out, username_len, api_key_id_out, true);
}

bool bam_auth_verify_media_token(const char *token, char *username_out, size_t username_len) {
  return verify_token("media", token, username_out, username_len, nullptr, false);
}

bool bam_auth_ws_principal_may_connect(const char *username, int64_t api_key_id) {
  if (!s_initialized) return false;
  DbLock lock;
  if (api_key_id > 0) return api_key_token_permission_ok_locked(api_key_id, kWsPermission);
  if (username == nullptr || username[0] == '\0') return false;
  UserRow user;
  return load_user_by_username_locked(username, user) && user.is_active && user.has_permission(kWsPermission);
}

bool bam_auth_auth_enabled(void) {
  if (!s_initialized) return true;  // fail closed
  DbLock lock;
  return is_auth_enabled_locked();
}

int bam_auth_media_token_access(const char *token, const char *all_perm, const char *own_perm,
                                int64_t *user_id_out, bool *read_all_out) {
  if (user_id_out != nullptr) *user_id_out = 0;
  if (read_all_out != nullptr) *read_all_out = false;
  if (!s_initialized || token == nullptr || token[0] == '\0' || all_perm == nullptr || own_perm == nullptr) return 401;
  char username[128] = "";
  if (!bam_auth_verify_media_token(token, username, sizeof(username)) || username[0] == '\0') return 401;
  DbLock lock;
  UserRow user;
  if (!load_user_by_username_locked(username, user) || !user.is_active) return 401;
  if (user.has_permission(all_perm)) {
    if (user_id_out != nullptr) *user_id_out = user.id;
    if (read_all_out != nullptr) *read_all_out = true;
    return 0;
  }
  if (user.has_permission(own_perm)) {
    if (user_id_out != nullptr) *user_id_out = user.id;
    if (read_all_out != nullptr) *read_all_out = false;
    return 0;
  }
  return 403;
}


bool bam_auth_create_camera_stream_token(char *token_out, size_t token_len) {
  if (token_out != nullptr && token_len > 0) token_out[0] = '\0';
  if (!s_initialized || token_out == nullptr || token_len == 0) return false;
  std::string token;
  {
    DbLock lock;
    const int64_t now = now_utc();
    if (!mint_ephemeral_token_locked("camera_stream", "", 0, "", now, now + kTokenTtlSeconds, token)) {
      return false;
    }
  }
  if (token.size() + 1 > token_len) return false;
  memcpy(token_out, token.c_str(), token.size() + 1);
  return true;
}

bool bam_auth_create_slicer_token(const char *resource_type, int64_t resource_id, char *token_out,
                                  size_t token_len) {
  if (token_out != nullptr && token_len > 0) token_out[0] = '\0';
  if (!s_initialized || resource_type == nullptr || resource_type[0] == '\0' || token_out == nullptr ||
      token_len == 0) {
    return false;
  }
  const std::string resource_key = std::string(resource_type) + ":" + std::to_string(resource_id);
  std::string token;
  {
    DbLock lock;
    const int64_t now = now_utc();
    // mint_ephemeral_token_locked also prunes expired slicer tokens.
    if (!mint_ephemeral_token_locked("slicer_download", "", 0, resource_key, now, now + 5 * 60, token)) {
      return false;
    }
  }
  if (token.size() + 1 > token_len) return false;
  memcpy(token_out, token.c_str(), token.size() + 1);
  return true;
}

bool bam_auth_verify_slicer_token(const char *token, const char *resource_type, int64_t resource_id,
                                  bool single_use) {
  if (!s_initialized || token == nullptr || token[0] == '\0' || resource_type == nullptr ||
      resource_type[0] == '\0') {
    return false;
  }
  const std::string resource_key = std::string(resource_type) + ":" + std::to_string(resource_id);
  const std::string now_s = format_sqlite_datetime_utc(now_utc());
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  if (single_use) {
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "DELETE FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'slicer_download' "
        "AND nonce = ?2 AND expires_at > ?3;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, token, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, resource_key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, now_s.c_str(), -1, SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok && sqlite3_changes(db) > 0;
  }
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT expires_at FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'slicer_download' "
      "AND nonce = ?2 LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, token, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, resource_key.c_str(), -1, SQLITE_TRANSIENT);
  bool valid = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    int64_t expires_epoch = 0;
    if (parse_sqlite_datetime_utc(col_text(st, 0).c_str(), &expires_epoch)) valid = now_utc() < expires_epoch;
  }
  sqlite3_finalize(st);
  return valid;
}


}  // extern "C"
