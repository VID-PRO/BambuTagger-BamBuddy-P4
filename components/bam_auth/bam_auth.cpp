// Phase-1 auth core: upstream-compatible auth tables, passlib-format
// pbkdf2_sha256 password hashes, HS256 JWT access tokens with jti revocation,
// login rate limiting and a persisted clock floor (no battery RTC on the P4).
// Admin routes (API keys, users, groups) live in bam_auth_admin.cpp.
//
// Upstream references (pinned revision, see upstream.lock.json):
//   backend/app/api/routes/auth.py      setup/status/disable/login/me/logout
//   backend/app/core/auth.py            hash/JWT/revocation helpers
//   backend/app/models/{user,group,auth_ephemeral}.py, core/permissions.py

#include "bam_auth.h"

#include "bam_auth_internal.h"

extern "C" {
extern const char default_groups_json_start[] asm("_binary_default_groups_json_start");
extern const char default_groups_json_end[] asm("_binary_default_groups_json_end");
}

namespace bamauth {
bool s_initialized = false;
std::string s_jwt_secret;
int64_t s_clock_floor = 0;
}  // namespace bamauth

namespace {

using namespace bamauth;

// ---- default groups (embedded upstream JSON) ------------------------------

const char *embedded_default_groups(size_t *len_out) {
  const char *start = default_groups_json_start;
  const char *end = default_groups_json_end;
  if (len_out != nullptr) *len_out = static_cast<size_t>(end - start);
  return start;
}

std::string default_admin_permissions_json() {
  size_t len = 0;
  const char *json = embedded_default_groups(&len);
  cJSON *root = cJSON_ParseWithLength(json, len);
  if (root == nullptr) return "[\"*\"]";
  cJSON *admins = cJSON_GetObjectItemCaseSensitive(root, "Administrators");
  cJSON *perms = admins != nullptr ? cJSON_GetObjectItemCaseSensitive(admins, "permissions") : nullptr;
  std::string out = "[\"*\"]";
  if (cJSON_IsArray(perms)) {
    char *text = cJSON_PrintUnformatted(perms);
    if (text != nullptr) {
      out = text;
      cJSON_free(text);
    }
  }
  cJSON_Delete(root);
  return out;
}

bool seed_default_groups_locked() {
  size_t len = 0;
  const char *json = embedded_default_groups(&len);
  cJSON *root = cJSON_ParseWithLength(json, len);
  if (root == nullptr || !cJSON_IsObject(root)) {
    if (root != nullptr) cJSON_Delete(root);
    ESP_LOGE(kTag, "embedded default_groups.json is invalid");
    return false;
  }
  sqlite3 *db = bam_storage_db();
  bool ok = db != nullptr;
  cJSON *group = nullptr;
  cJSON_ArrayForEach(group, root) {
    if (!ok) break;
    if (!cJSON_IsObject(group) || group->string == nullptr) continue;
    const std::string name = group->string;

    sqlite3_stmt *exists = nullptr;
    bool present = false;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM groups WHERE name = ?1 LIMIT 1;", -1, &exists, nullptr) != SQLITE_OK) {
      ok = false;
      break;
    }
    sqlite3_bind_text(exists, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    present = sqlite3_step(exists) == SQLITE_ROW;
    sqlite3_finalize(exists);
    if (present) continue;

    cJSON *desc = cJSON_GetObjectItemCaseSensitive(group, "description");
    cJSON *perms = cJSON_GetObjectItemCaseSensitive(group, "permissions");
    cJSON *is_system = cJSON_GetObjectItemCaseSensitive(group, "is_system");
    const std::string description = cJSON_IsString(desc) ? desc->valuestring : "";
    std::string perms_json = "[]";
    if (cJSON_IsArray(perms)) {
      char *text = cJSON_PrintUnformatted(perms);
      if (text != nullptr) {
        perms_json = text;
        cJSON_free(text);
      }
    }

    sqlite3_stmt *ins = nullptr;
    const char *sql =
        "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, restrict_filaments, "
        "filament_rule_mode, created_at, updated_at) VALUES (?1, ?2, ?3, ?4, 0, 0, 'block', CURRENT_TIMESTAMP, "
        "CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &ins, nullptr) != SQLITE_OK) {
      ok = false;
      break;
    }
    sqlite3_bind_text(ins, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 2, description.c_str(), static_cast<int>(description.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 3, perms_json.c_str(), static_cast<int>(perms_json.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(ins, 4, (cJSON_IsBool(is_system) && cJSON_IsTrue(is_system)) ? 1 : 0);
    ok = sqlite3_step(ins) == SQLITE_DONE;
    sqlite3_finalize(ins);
    if (ok) ESP_LOGI(kTag, "Seeded system group '%s'", name.c_str());
  }
  cJSON_Delete(root);
  return ok;
}

// ---- JWT secret -----------------------------------------------------------

std::string read_secret_file(const std::string &path) {
  FILE *f = fopen(path.c_str(), "rb");
  if (f == nullptr) return "";
  std::string content;
  char buf[256];
  size_t n = 0;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    content.append(buf, n);
    if (content.size() > 1024) break;
  }
  fclose(f);
  while (!content.empty() && (content.back() == '\n' || content.back() == '\r' || content.back() == ' ' ||
                              content.back() == '\t')) {
    content.pop_back();
  }
  return content;
}

void load_or_create_jwt_secret(const char *data_dir) {
  s_jwt_secret.clear();
  std::string path;
  if (data_dir != nullptr && data_dir[0] != '\0') {
    path = std::string(data_dir) + "/.jwt_secret";
    const std::string existing = read_secret_file(path);
    if (existing.size() >= 32) {
      s_jwt_secret = existing;
      ESP_LOGI(kTag, "Loaded JWT secret from %s", path.c_str());
      return;
    }
  }
  // 48 random bytes -> 96 hex chars; matches upstream "random secret persisted
  // in the data directory" behavior (file name .jwt_secret).
  s_jwt_secret = random_hex(48);
  if (!path.empty()) {
    FILE *f = fopen(path.c_str(), "wb");
    if (f != nullptr) {
      const bool ok = fwrite(s_jwt_secret.data(), 1, s_jwt_secret.size(), f) == s_jwt_secret.size();
      fclose(f);
      if (ok) {
        ESP_LOGI(kTag, "Generated JWT secret and saved it to %s", path.c_str());
      } else {
        ESP_LOGW(kTag, "Could not write JWT secret to %s (tokens will not survive reboot)", path.c_str());
      }
    } else {
      ESP_LOGW(kTag, "Could not create %s (tokens will not survive reboot)", path.c_str());
    }
  }
}

// ---- schema ---------------------------------------------------------------

bool create_auth_schema_locked() {
  const char *stmts[] = {
      // Phase-1 subset of upstream users (cloud/threedfp/totp columns come with
      // the features that use them).
      "CREATE TABLE IF NOT EXISTS users ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "username VARCHAR(100) NOT NULL UNIQUE, "
      "email VARCHAR(255) UNIQUE, "
      "password_hash VARCHAR(255), "
      "role VARCHAR(20) DEFAULT 'user', "
      "auth_source VARCHAR(20) DEFAULT 'local', "
      "is_active BOOLEAN DEFAULT 1, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "password_changed_at DATETIME);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_users_username ON users (username);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_users_email ON users (email);",

      "CREATE TABLE IF NOT EXISTS groups ("
      "id INTEGER PRIMARY KEY, "
      "name VARCHAR(100) NOT NULL UNIQUE, "
      "description VARCHAR(500), "
      "permissions JSON, "
      "is_system BOOLEAN DEFAULT 0, "
      "restrict_printers BOOLEAN DEFAULT 0, "
      "restrict_filaments BOOLEAN DEFAULT 0, "
      "filament_rule_mode VARCHAR(10) DEFAULT 'block', "
      "filament_rules JSON, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_groups_name ON groups (name);",

      "CREATE TABLE IF NOT EXISTS user_groups ("
      "user_id INTEGER NOT NULL, "
      "group_id INTEGER NOT NULL, "
      "PRIMARY KEY (user_id, group_id), "
      "FOREIGN KEY(user_id) REFERENCES users (id) ON DELETE CASCADE, "
      "FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE);",

      "CREATE TABLE IF NOT EXISTS group_printers ("
      "group_id INTEGER NOT NULL, "
      "printer_id INTEGER NOT NULL, "
      "PRIMARY KEY (group_id, printer_id), "
      "FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE);",

      "CREATE TABLE IF NOT EXISTS group_locations ("
      "group_id INTEGER NOT NULL, "
      "location VARCHAR(100) NOT NULL, "
      "PRIMARY KEY (group_id, location), "
      "FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE);",

      "CREATE TABLE IF NOT EXISTS auth_ephemeral_tokens ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "token VARCHAR(128) NOT NULL UNIQUE, "
      "token_type VARCHAR(20) NOT NULL, "
      "username VARCHAR(150), "
      "provider_id INTEGER, "
      "api_key_id INTEGER, "
      "nonce VARCHAR(128), "
      "code_verifier VARCHAR(128), "
      "challenge_id VARCHAR(128), "
      "expires_at DATETIME NOT NULL, "
      "created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_auth_ephemeral_tokens_token ON auth_ephemeral_tokens (token);",

      "CREATE TABLE IF NOT EXISTS auth_rate_limit_events ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "username VARCHAR(150) NOT NULL, "
      "event_type VARCHAR(20) NOT NULL, "
      "occurred_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_auth_rate_limit_events_username ON auth_rate_limit_events (username);",

      // Phase-1c: API keys (upstream models/api_key.py, keys hashed with
      // passlib pbkdf2_sha256, prefix = first 8 chars + "...").
      "CREATE TABLE IF NOT EXISTS api_keys ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(100) NOT NULL, "
      "key_hash VARCHAR(255) NOT NULL, "
      "key_prefix VARCHAR(20) NOT NULL, "
      "user_id INTEGER REFERENCES users (id) ON DELETE CASCADE, "
      "can_queue BOOLEAN DEFAULT 1, "
      "can_control_printer BOOLEAN DEFAULT 0, "
      "can_read_status BOOLEAN DEFAULT 1, "
      "can_manage_library BOOLEAN DEFAULT 1, "
      "can_manage_inventory BOOLEAN DEFAULT 1, "
      "can_manage_maintenance BOOLEAN DEFAULT 1, "
      "can_manage_archives BOOLEAN DEFAULT 1, "
      "can_manage_projects BOOLEAN DEFAULT 1, "
      "can_access_cloud BOOLEAN DEFAULT 0, "
      "can_update_energy_cost BOOLEAN DEFAULT 0, "
      "can_send_notifications BOOLEAN DEFAULT 0, "
      "printer_ids JSON, "
      "enabled BOOLEAN DEFAULT 1, "
      "last_used DATETIME, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "expires_at DATETIME);",
      "CREATE INDEX IF NOT EXISTS ix_api_keys_user_id ON api_keys (user_id);",

      "CREATE TABLE IF NOT EXISTS user_totp ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE, "
      "secret VARCHAR(64) NOT NULL, "
      "is_enabled BOOLEAN DEFAULT 0, "
      "backup_codes_json TEXT, "
      "last_totp_counter INTEGER, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE UNIQUE INDEX IF NOT EXISTS ix_user_totp_user_id ON user_totp (user_id);",

      // Phase-1e rest: email OTP login codes (upstream models/user_otp_code.py).
      "CREATE TABLE IF NOT EXISTS user_otp_codes ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE, "
      "code_hash VARCHAR(255) NOT NULL, "
      "attempts INTEGER NOT NULL DEFAULT 0, "
      "used BOOLEAN NOT NULL DEFAULT 0, "
      "expires_at DATETIME NOT NULL, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_user_otp_codes_user_id ON user_otp_codes (user_id);",

      // Phase-1e rest: OIDC providers/links + long-lived camera tokens.
      "CREATE TABLE IF NOT EXISTS oidc_providers ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "name VARCHAR(100) NOT NULL UNIQUE, "
      "issuer_url VARCHAR(500) NOT NULL, "
      "client_id VARCHAR(255) NOT NULL, "
      "client_secret VARCHAR(512) NOT NULL, "
      "scopes VARCHAR(500) NOT NULL DEFAULT 'openid email profile', "
      "is_enabled BOOLEAN DEFAULT 1, "
      "auto_create_users BOOLEAN DEFAULT 0, "
      "auto_link_existing_accounts BOOLEAN DEFAULT 0, "
      "email_claim VARCHAR(64) DEFAULT 'email', "
      "require_email_verified BOOLEAN DEFAULT 1, "
      "group_claim VARCHAR(64) DEFAULT 'groups', "
      "group_mapping JSON DEFAULT '{}', "
      "icon_url TEXT, "
      "icon_data BLOB, "
      "icon_content_type VARCHAR(20), "
      "icon_etag VARCHAR(64), "
      "default_group_id INTEGER, "
      "is_autologin BOOLEAN DEFAULT 0, "
      "autologin_remember BOOLEAN DEFAULT 0, "
      "is_env_managed BOOLEAN DEFAULT 0, "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "updated_at DATETIME DEFAULT CURRENT_TIMESTAMP);",
      "CREATE TABLE IF NOT EXISTS user_oidc_links ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE, "
      "provider_id INTEGER NOT NULL REFERENCES oidc_providers (id) ON DELETE CASCADE, "
      "provider_user_id VARCHAR(255), "
      "provider_email VARCHAR(255), "
      "created_at DATETIME DEFAULT CURRENT_TIMESTAMP, "
      "UNIQUE (provider_id, provider_user_id), "
      "UNIQUE (user_id, provider_id));",
      "CREATE TABLE IF NOT EXISTS long_lived_tokens ("
      "id INTEGER PRIMARY KEY AUTOINCREMENT, "
      "user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE, "
      "name VARCHAR(100) NOT NULL, "
      "lookup_prefix VARCHAR(8) NOT NULL, "
      "secret_hash VARCHAR(255) NOT NULL, "
      "scope VARCHAR(32) NOT NULL DEFAULT 'camera_stream', "
      "expires_at DATETIME NOT NULL, "
      "last_used_at DATETIME, "
      "revoked_at DATETIME, "
      "created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP);",
      "CREATE INDEX IF NOT EXISTS ix_long_lived_tokens_user_id ON long_lived_tokens (user_id);",
      "CREATE INDEX IF NOT EXISTS ix_long_lived_tokens_lookup_prefix ON long_lived_tokens (lookup_prefix);",

      "INSERT INTO bam_meta (key, value) VALUES ('schema_version', '28') "
      "ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 28 THEN '28' ELSE value END;",
  };
  for (const char *sql : stmts) {
    if (!exec_sql_locked(sql)) return false;
  }
  return true;
}

// "/me" for a validated API key: owner identity with the key's effective
// permissions (mirrors upstream _api_key_to_user_response).
cJSON *me_from_api_key(const char *key_value, int *status, bool *www_auth) {
  ApiKeyRow key;
  UserRow owner;
  bool has_owner = false;
  const ApiKeyStatus ks = api_key_authenticate(key_value, key, &owner, &has_owner);
  if (ks == ApiKeyStatus::Ok) {
    cJSON *obj = api_key_me_json(key, has_owner ? &owner : nullptr);
    if (obj != nullptr && status != nullptr) *status = 200;
    return obj;
  }
  if (ks == ApiKeyStatus::OwnerInactive) {
    return error_body(403, "API key owner is deactivated or no longer exists", status, www_auth, false);
  }
  return nullptr;  // Invalid
}

}  // namespace

extern "C" {

esp_err_t bam_auth_init(const char *data_dir) {
  s_initialized = false;
  s_clock_floor = 0;
  if (bam_storage_db() == nullptr) {
    ESP_LOGW(kTag, "Auth init skipped: database not ready");
    return ESP_ERR_INVALID_STATE;
  }

  // 1. Clock: resume at the persisted floor (power loss) or persist now as
  //    the new floor when time is already sane (e.g. RTC kept across reset).
  int64_t floor = 0;
  {
    DbLock lock;
    std::string floor_s;
    if (meta_get_locked(kClockFloorKey, floor_s)) floor = strtoll(floor_s.c_str(), nullptr, 10);
  }
  int64_t now = now_utc();
  if (now < floor) {
    struct timeval tv = {};
    tv.tv_sec = static_cast<time_t>(floor);
    tv.tv_usec = 0;
    if (settimeofday(&tv, nullptr) == 0) {
      ESP_LOGI(kTag, "Restored clock floor %lld (system clock was behind)", static_cast<long long>(floor));
    } else {
      ESP_LOGW(kTag, "settimeofday(clock floor) failed");
    }
  }
  s_clock_floor = std::max(floor, now_utc());

  // 2. Secret files load/generate (file I/O outside the DB lock).
  load_or_create_jwt_secret(data_dir);
  mfa_init(data_dir);

  // 3. Schema + default groups + permission catalog + clock floor + prune.
  bool ok = false;
  {
    DbLock lock;
    ok = create_auth_schema_locked();
    if (ok) ok = seed_default_groups_locked();
    if (ok) ok = permissions_catalog_init();
    if (ok) mfa_migrate_legacy_locked();
    if (ok) {
      const int64_t cur = now_utc();
      if (cur > floor) ok = meta_set_locked(kClockFloorKey, std::to_string(cur)) && ok;
      if (ok) s_clock_floor = std::max(floor, cur);
    }
    if (ok) {
      exec_sql_locked("DELETE FROM auth_ephemeral_tokens WHERE expires_at < datetime('now', '-1 day');");
    }
  }
  if (!ok) {
    ESP_LOGE(kTag, "Auth schema init failed");
    return ESP_FAIL;
  }
  s_initialized = true;
  ESP_LOGI(kTag, "Auth core ready (passlib pbkdf2_sha256, %d rounds, HS256 JWT, clock floor %lld)",
           kPbkdf2Rounds, static_cast<long long>(s_clock_floor));
  return ESP_OK;
}

bool bam_auth_initialized(void) { return s_initialized; }

void bam_auth_persist_clock(void) {
  if (bam_storage_db() == nullptr) return;
  const int64_t now = now_utc();
  DbLock lock;
  if (now > s_clock_floor && meta_set_locked(kClockFloorKey, std::to_string(now))) {
    s_clock_floor = now;
    ESP_LOGI(kTag, "Persisted clock floor %lld", static_cast<long long>(now));
  }
}

cJSON *bam_auth_status_json(void) {
  if (!s_initialized) {
    cJSON *obj = cJSON_CreateObject();
    if (obj == nullptr) return nullptr;
    cJSON_AddBoolToObject(obj, "auth_enabled", false);
    cJSON_AddBoolToObject(obj, "requires_setup", true);
    return obj;
  }
  bool auth_enabled = false;
  bool setup_completed = false;
  {
    DbLock lock;
    auth_enabled = is_auth_enabled_locked();
    setup_completed = is_setup_completed_locked();
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "auth_enabled", auth_enabled);
  cJSON_AddBoolToObject(obj, "requires_setup", !setup_completed);
  return obj;
}

cJSON *bam_auth_advanced_status_json(void) {
  bool advanced = false;
  bool smtp_configured = false;
  bool local_login_enabled = true;
  bool has_autologin = false;
  int64_t autologin_id = 0;
  bool autologin_remember = false;
  if (s_initialized) {
    DbLock lock;
    advanced = advanced_auth_enabled_locked();
    std::string host;
    if (setting_get_locked("smtp_host", host)) smtp_configured = !trim_copy(host).empty();
    local_login_enabled = setting_bool_locked("local_login_enabled", true);
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (db != nullptr &&
        sqlite3_prepare_v2(db,
                           "SELECT id, autologin_remember FROM oidc_providers WHERE is_autologin = 1 AND "
                           "is_enabled = 1 ORDER BY id LIMIT 1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) {
        has_autologin = true;
        autologin_id = sqlite3_column_int64(st, 0);
        autologin_remember = sqlite3_column_int(st, 1) != 0;
      }
      sqlite3_finalize(st);
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "advanced_auth_enabled", advanced);
  cJSON_AddBoolToObject(obj, "smtp_configured", smtp_configured);
  cJSON_AddBoolToObject(obj, "local_login_enabled", local_login_enabled);
  if (has_autologin) cJSON_AddNumberToObject(obj, "autologin_provider_id", static_cast<double>(autologin_id));
  else cJSON_AddNullToObject(obj, "autologin_provider_id");
  cJSON_AddBoolToObject(obj, "autologin_remember", autologin_remember);
  return obj;
}

cJSON *bam_auth_ldap_status_json(void) {
  bool enabled = false;
  bool configured = false;
  if (s_initialized) {
    DbLock lock;
    enabled = setting_bool_locked("ldap_enabled", false);
    std::string url;
    if (setting_get_locked("ldap_server_url", url)) configured = !trim_copy(url).empty();
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "ldap_enabled", enabled);
  cJSON_AddBoolToObject(obj, "ldap_configured", configured);
  return obj;
}

cJSON *bam_auth_setup_json(const cJSON *request, int *status) {
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (request == nullptr || !cJSON_IsObject(request)) return error_body(422, "Invalid request", status, nullptr, false);

  const cJSON *enabled_j = cJSON_GetObjectItemCaseSensitive(request, "auth_enabled");
  if (!cJSON_IsBool(enabled_j)) return error_body(422, "Invalid request", status, nullptr, false);
  const bool want_auth = cJSON_IsTrue(enabled_j);

  bool has_username = false;
  bool has_password = false;
  std::string username;
  std::string password;
  const cJSON *username_j = cJSON_GetObjectItemCaseSensitive(request, "admin_username");
  const cJSON *password_j = cJSON_GetObjectItemCaseSensitive(request, "admin_password");
  if (cJSON_IsString(username_j)) {
    has_username = true;
    username = username_j->valuestring;
    if (username.size() > 150) return error_body(422, "Invalid request", status, nullptr, false);
  } else if (username_j != nullptr && !cJSON_IsNull(username_j)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (cJSON_IsString(password_j)) {
    has_password = true;
    password = password_j->valuestring;
    if (password.size() > 256) return error_body(422, "Invalid request", status, nullptr, false);
  } else if (password_j != nullptr && !cJSON_IsNull(password_j)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }

  // Mirrors upstream: setup can only be changed while auth is disabled.
  {
    DbLock lock;
    if (is_auth_enabled_locked()) {
      return error_body(403, "Authentication is already configured. Use the admin panel to modify auth settings.",
                        status, nullptr, false);
    }
  }

  bool need_create_admin = false;
  if (want_auth) {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (db == nullptr ||
        sqlite3_prepare_v2(db, "SELECT count(*) FROM users WHERE role = 'admin';", -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Setup failed", status, nullptr, false);
    }
    int admin_count = 0;
    if (sqlite3_step(st) == SQLITE_ROW) admin_count = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    need_create_admin = admin_count == 0;
  }

  std::string password_hash;
  if (want_auth && need_create_admin) {
    if (!has_username || username.empty() || !has_password || password.empty()) {
      return error_body(400,
                        "Admin username and password are required when enabling authentication (no admin users exist)",
                        status, nullptr, false);
    }
    // Same checks/messages as upstream _validate_password_complexity.
    if (password.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos) {
      return error_body(400, "Password must contain at least one uppercase letter", status, nullptr, false);
    }
    if (password.find_first_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos) {
      return error_body(400, "Password must contain at least one lowercase letter", status, nullptr, false);
    }
    if (password.find_first_of("0123456789") == std::string::npos) {
      return error_body(400, "Password must contain at least one digit", status, nullptr, false);
    }
    bool has_special = false;
    for (char c : password) {
      const unsigned char uc = static_cast<unsigned char>(c);
      if (!((uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9'))) {
        has_special = true;
        break;
      }
    }
    if (!has_special) {
      return error_body(400, "Password must contain at least one special character", status, nullptr, false);
    }
    {
      DbLock lock;
      UserRow existing;
      if (load_user_by_username_locked(username, existing)) {
        return error_body(400, "User with this username already exists", status, nullptr, false);
      }
    }
    const int64_t t0 = esp_timer_get_time();
    password_hash = password_hash_create(password);
    ESP_LOGI(kTag, "Admin password hashed in %lld ms", static_cast<long long>((esp_timer_get_time() - t0) / 1000));
    if (password_hash.empty()) return error_body(500, "Setup failed", status, nullptr, false);
  }

  bool admin_created = false;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(500, "Setup failed", status, nullptr, false);
    if (!exec_sql_locked("BEGIN IMMEDIATE;")) return error_body(500, "Setup failed", status, nullptr, false);

    bool ok = true;
    if (want_auth && need_create_admin) {
      sqlite3_stmt *st = nullptr;
      const char *sql =
          "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, updated_at, "
          "password_changed_at) VALUES (?1, NULL, ?2, 'admin', 'local', 1, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP, "
          "CURRENT_TIMESTAMP);";
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        ok = false;
      } else {
        sqlite3_bind_text(st, 1, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, password_hash.c_str(), static_cast<int>(password_hash.size()), SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
      }
      if (ok) {
        const int64_t user_id = sqlite3_last_insert_rowid(db);
        int64_t group_id = 0;
        if (sqlite3_prepare_v2(db, "SELECT id FROM groups WHERE name = 'Administrators' LIMIT 1;", -1, &st, nullptr) !=
            SQLITE_OK) {
          ok = false;
        } else {
          if (sqlite3_step(st) == SQLITE_ROW) group_id = sqlite3_column_int64(st, 0);
          sqlite3_finalize(st);
        }
        if (ok && group_id == 0) {
          const std::string perms_json = default_admin_permissions_json();
          const char *gsql =
              "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, restrict_filaments, "
              "filament_rule_mode, created_at, updated_at) VALUES ('Administrators', 'Full access to all features and "
              "settings', ?1, 1, 0, 0, 'block', CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
          if (sqlite3_prepare_v2(db, gsql, -1, &st, nullptr) != SQLITE_OK) {
            ok = false;
          } else {
            sqlite3_bind_text(st, 1, perms_json.c_str(), static_cast<int>(perms_json.size()), SQLITE_TRANSIENT);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
          }
          if (ok) group_id = sqlite3_last_insert_rowid(db);
        }
        if (ok) {
          if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?1, ?2);", -1, &st,
                                 nullptr) != SQLITE_OK) {
            ok = false;
          } else {
            sqlite3_bind_int64(st, 1, user_id);
            sqlite3_bind_int64(st, 2, group_id);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
          }
        }
      }
      admin_created = ok;
    }
    if (ok) ok = setting_set_locked("auth_enabled", bool_text(want_auth));
    if (ok) ok = setting_set_locked("setup_completed", "true");
    if (ok) {
      ok = exec_sql_locked("COMMIT;");
      if (!ok) exec_sql_locked("ROLLBACK;");
    } else {
      exec_sql_locked("ROLLBACK;");
    }
    if (!ok) {
      ESP_LOGE(kTag, "Setup transaction failed: %s", sqlite3_errmsg(db));
      return error_body(500, "Setup failed", status, nullptr, false);
    }
    touch_clock_locked();
  }

  ESP_LOGI(kTag, "Setup completed: auth_enabled=%s admin_created=%s", want_auth ? "true" : "false",
           admin_created ? "true" : "false");
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "auth_enabled", want_auth);
  cJSON_AddBoolToObject(obj, "admin_created", admin_created);
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_login_json(const cJSON *request, const char *client_ip, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  if (request == nullptr || !cJSON_IsObject(request)) return error_body(422, "Invalid request", status, www_auth, false);

  const cJSON *username_j = cJSON_GetObjectItemCaseSensitive(request, "username");
  const cJSON *password_j = cJSON_GetObjectItemCaseSensitive(request, "password");
  if (!cJSON_IsString(username_j) || !cJSON_IsString(password_j)) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string username_input = username_j->valuestring != nullptr ? username_j->valuestring : "";
  const std::string password = password_j->valuestring != nullptr ? password_j->valuestring : "";
  if (username_input.size() > 150 || password.size() > 256) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string user_bucket = to_lower_ascii(username_input);
  const std::string ip_bucket = to_lower_ascii((client_ip != nullptr && client_ip[0] != '\0') ? client_ip : "unknown");

  bool auth_on = false;
  bool limited = false;
  {
    DbLock lock;
    auth_on = is_auth_enabled_locked();
    if (auth_on) {
      limited = rate_limited_locked(user_bucket, "login_attempt", kMaxLoginAttempts) ||
                rate_limited_locked(ip_bucket, "login_ip", kMaxLoginIpAttempts);
    }
  }
  if (!auth_on) {
    return error_body(400, "Authentication is not enabled", status, www_auth, false);
  }
  if (limited) {
    return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
  }

  UserRow user;
  bool found = false;
  bool local_login_allowed = true;
  {
    DbLock lock;
    std::string local_setting;
    if (setting_get_locked("local_login_enabled", local_setting)) {
      local_login_allowed = to_lower_ascii(local_setting) != "false";
    }
    if (local_login_allowed) {
      found = load_user_by_username_locked(username_input, user);
      // Email-based login only when advanced auth is enabled and the username
      // lookup failed (mirrors upstream /auth/login).
      if (!found && advanced_auth_enabled_locked()) {
        found = load_user_by_email_locked(username_input, user);
      }
    }
  }

  bool verified = false;
  int64_t verify_ms = 0;
  if (found && local_login_allowed && user.auth_source == "local" && user.is_active && user.has_password_hash) {
    const int64_t t0 = esp_timer_get_time();
    verified = password_hash_verify(password, user.password_hash);
    verify_ms = (esp_timer_get_time() - t0) / 1000;
  }

  if (!verified) {
    {
      DbLock lock;
      record_rate_limit_locked(user_bucket, "login_attempt");
      record_rate_limit_locked(ip_bucket, "login_ip");
    }
    ESP_LOGW(kTag, "Failed login for '%s' from %s", username_input.c_str(), ip_bucket.c_str());
    return error_body(401, "Incorrect username or password", status, www_auth, true);
  }

  // TOTP / email OTP 2FA check (mirrors upstream /auth/login: rate-limit
  // buckets for the password step are cleared first, then a pre-auth token is
  // issued instead of an access token when the user has a confirmed factor).
  bool totp_required = false;
  bool email_required = false;
  int expire_minutes = kAccessTokenMinutes;
  {
    DbLock lock;
    clear_rate_limit_events_locked(user_bucket, "login_attempt");
    clear_rate_limit_events_locked(ip_bucket, "login_ip");
    totp_required = totp_enabled_for_user_locked(user.id);
    email_required = email_2fa_enabled_locked(user.id) && user.has_email && !user.email.empty();
    if (!totp_required && !email_required) expire_minutes = session_max_minutes_locked();
    touch_clock_locked();
  }
  if (totp_required || email_required) {
    std::string pre_token;
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
      exec_sql_locked(
          "DELETE FROM auth_ephemeral_tokens WHERE token_type='pre_auth' AND expires_at < datetime('now');");
      pre_token = random_token_urlsafe(32);
      const std::string expires = format_sqlite_datetime_utc(now_utc() + 300);
      sqlite3_stmt *st = nullptr;
      const char *sql =
          "INSERT INTO auth_ephemeral_tokens (token, token_type, username, challenge_id, expires_at, created_at) "
          "VALUES (?1, 'pre_auth', ?2, NULL, ?3, CURRENT_TIMESTAMP);";
      bool ok = false;
      if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, pre_token.c_str(), static_cast<int>(pre_token.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, user.username.c_str(), static_cast<int>(user.username.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
      }
      if (!ok) return error_body(500, "Could not create access token", status, www_auth, false);
    }
    ESP_LOGI(kTag, "Login for '%s' requires 2FA (pre-auth token issued)", user.username.c_str());
    cJSON *obj = cJSON_CreateObject();
    if (obj == nullptr) return nullptr;
    cJSON_AddNullToObject(obj, "access_token");
    cJSON_AddStringToObject(obj, "token_type", "bearer");
    cJSON_AddNullToObject(obj, "user");
    cJSON_AddBoolToObject(obj, "requires_2fa", true);
    cJSON_AddStringToObject(obj, "pre_auth_token", pre_token.c_str());
    cJSON *methods = cJSON_AddArrayToObject(obj, "two_fa_methods");
    if (totp_required) cJSON_AddItemToArray(methods, cJSON_CreateString("totp"));
    if (email_required) cJSON_AddItemToArray(methods, cJSON_CreateString("email"));
    if (totp_required) cJSON_AddItemToArray(methods, cJSON_CreateString("backup"));
    if (status != nullptr) *status = 200;
    return obj;
  }
  const int64_t now = now_utc();
  const std::string token = jwt_create(user.username, now, expire_minutes, random_hex(16));
  if (token.empty()) {
    return error_body(500, "Could not create access token", status, www_auth, false);
  }
  ESP_LOGI(kTag, "Login ok for '%s' from %s (pw verify %lld ms, token %d min)", user.username.c_str(),
           ip_bucket.c_str(), static_cast<long long>(verify_ms), expire_minutes);

  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "access_token", token.c_str());
  cJSON_AddStringToObject(obj, "token_type", "bearer");
  cJSON_AddItemToObject(obj, "user", user_to_json(user));
  cJSON_AddBoolToObject(obj, "requires_2fa", false);
  cJSON_AddNullToObject(obj, "pre_auth_token");
  cJSON_AddArrayToObject(obj, "two_fa_methods");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_me_json(const char *authorization, const char *x_api_key, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);

  // X-API-Key first; an invalid key falls through to the Bearer header
  // (mirrors upstream /auth/me).
  if (x_api_key != nullptr && x_api_key[0] != '\0') {
    cJSON *obj = me_from_api_key(x_api_key, status, www_auth);
    if (obj != nullptr) return obj;
  }

  std::string token;
  if (!extract_bearer(authorization, token)) {
    return error_body(401, "Authentication required", status, www_auth, true);
  }
  if (token.rfind("bb_", 0) == 0) {
    cJSON *obj = me_from_api_key(token.c_str(), status, www_auth);
    if (obj != nullptr) return obj;
    return error_body(401, "Invalid API key", status, www_auth, true);
  }

  JwtClaims claims;
  if (!jwt_decode_verify(token, claims)) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }
  const int64_t now = now_utc();
  if (now >= claims.exp) return error_body(401, "Could not validate credentials", status, www_auth, true);

  UserRow user;
  {
    DbLock lock;
    if (is_jti_revoked_locked(claims.jti)) {
      return error_body(401, "Could not validate credentials", status, www_auth, true);
    }
    if (!load_user_by_username_locked(claims.sub, user) || !user.is_active) {
      return error_body(401, "Could not validate credentials", status, www_auth, true);
    }
    if (!token_is_fresh(claims.iat, user)) {
      return error_body(401, "Could not validate credentials", status, www_auth, true);
    }
  }
  cJSON *obj = user_to_json(user);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_logout_json(const char *authorization, int *status) {
  if (status != nullptr) *status = 200;
  std::string token;
  if (s_initialized && extract_bearer(authorization, token)) {
    JwtClaims claims;
    if (jwt_decode_verify(token, claims) && claims.exp > 0) {
      // Logout accepts expired but correctly signed tokens (mirrors upstream).
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      if (db != nullptr) {
        sqlite3_stmt *st = nullptr;
        const char *sql =
            "INSERT OR IGNORE INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
            "VALUES (?1, 'revoked_jti', ?2, ?3, CURRENT_TIMESTAMP);";
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
          const std::string expires = format_sqlite_datetime_utc(claims.exp);
          sqlite3_bind_text(st, 1, claims.jti.c_str(), static_cast<int>(claims.jti.size()), SQLITE_TRANSIENT);
          sqlite3_bind_text(st, 2, claims.sub.c_str(), static_cast<int>(claims.sub.size()), SQLITE_TRANSIENT);
          sqlite3_bind_text(st, 3, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
          sqlite3_step(st);
          sqlite3_finalize(st);
          ESP_LOGI(kTag, "Revoked token for '%s'", claims.sub.c_str());
        }
      }
    } else {
      ESP_LOGW(kTag, "Logout received a token that failed verification (skipping revocation)");
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Logged out successfully");
  return obj;
}

cJSON *bam_auth_disable_json(const char *authorization, int *status, bool *www_auth) {
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);

  std::string token;
  if (!extract_bearer(authorization, token)) {
    return error_body(401, "Authentication required", status, www_auth, true);
  }
  JwtClaims claims;
  if (!jwt_decode_verify(token, claims) || now_utc() >= claims.exp) {
    return error_body(401, "Could not validate credentials", status, www_auth, true);
  }
  UserRow user;
  {
    DbLock lock;
    if (is_jti_revoked_locked(claims.jti) || !load_user_by_username_locked(claims.sub, user) || !user.is_active ||
        !token_is_fresh(claims.iat, user)) {
      return error_body(401, "Could not validate credentials", status, www_auth, true);
    }
  }
  if (!user.is_admin()) {
    return error_body(403, "Only admins can disable authentication", status, www_auth, false);
  }

  bool ok = false;
  {
    DbLock lock;
    ok = setting_set_locked("auth_enabled", "false");
    if (ok) touch_clock_locked();
  }
  if (!ok) return error_body(500, "Failed to disable authentication", status, www_auth, false);
  ESP_LOGI(kTag, "Authentication disabled by admin '%s'", user.username.c_str());

  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Authentication disabled successfully");
  cJSON_AddBoolToObject(obj, "auth_enabled", false);
  if (status != nullptr) *status = 200;
  return obj;
}

}  // extern "C"
