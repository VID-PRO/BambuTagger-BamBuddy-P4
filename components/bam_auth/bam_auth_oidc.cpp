// Phase-1e rest: OIDC provider management, LDAP settings test/search stubs and
// long-lived camera tokens (mirrors upstream api/routes/mfa.py OIDC CRUD,
// api/routes/auth.py LDAP test/search/provision + long-lived tokens and
// services/long_lived_tokens.py). OIDC login flows themselves and LDAP
// directory operations still need live IdP/LDAP integration.

#include "bam_auth.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

namespace bamauth {
namespace {

constexpr const char *kOidcDefaultScopes = "openid email profile";
constexpr const char *kLltPrefix = "bblt_";
constexpr int kLltMaxDays = 365;
constexpr const char *kOidcSelect =
    "id, name, issuer_url, client_id, client_secret, scopes, is_enabled, auto_create_users, "
    "auto_link_existing_accounts, email_claim, require_email_verified, group_claim, group_mapping, "
    "icon_url, default_group_id, is_autologin, autologin_remember, icon_content_type, created_at, updated_at";

bool is_null_j(const cJSON *v) { return v == nullptr || cJSON_IsNull(v); }

cJSON *require_jwt(const char *authorization, UserRow &user, int *status, bool *www_auth) {
  std::string token;
  if (!extract_bearer(authorization, token)) {
    return error_body(401, "Authentication required", status, www_auth, true);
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

bool group_exists_locked(sqlite3 *db, const std::string &name) {
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM groups WHERE name = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return ok;
}

bool group_id_exists_locked(sqlite3 *db, int64_t id) {
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM groups WHERE id = ?1 LIMIT 1;", -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  const bool ok = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return ok;
}

bool valid_https_url(const std::string &url, std::string &err) {
  if (url.empty()) {
    err = "URL is required";
    return false;
  }
  if (url.rfind("https://", 0) != 0) {
    err = "must start with https://";
    return false;
  }
  const size_t start = 8;
  const size_t slash = url.find('/', start);
  std::string host = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
  const size_t colon = host.find(':');
  if (colon != std::string::npos) host = host.substr(0, colon);
  host = to_lower_ascii(host);
  if (host.empty()) {
    err = "must include a host";
    return false;
  }
  if (host == "localhost" || host.rfind("127.", 0) == 0 || host == "::1" || host == "[::1]" ||
      host.rfind("10.", 0) == 0 || host.rfind("192.168.", 0) == 0 || host.rfind("169.254.", 0) == 0 ||
      host == "0.0.0.0" || host.rfind("172.", 0) == 0) {
    err = "must not point to a private or local address";
    return false;
  }
  return true;
}

bool valid_claim(const std::string &value) {
  if (value.empty() || value.size() > 64) return false;
  for (char c : value) {
    const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == ':' || c == '/' ||
                    c == '-';
    if (!ok) return false;
  }
  return true;
}

bool scopes_valid(const std::string &scopes) {
  if (scopes.size() > 256) return false;
  size_t i = 0;
  while (i < scopes.size()) {
    while (i < scopes.size() && std::isspace(static_cast<unsigned char>(scopes[i]))) i++;
    const size_t start = i;
    while (i < scopes.size() && !std::isspace(static_cast<unsigned char>(scopes[i]))) i++;
    if (i - start == 6 && scopes.compare(start, 6, "openid") == 0) return true;
  }
  return false;
}

std::string json_text(const cJSON *obj) {
  if (obj == nullptr) return "";
  char *raw = cJSON_PrintUnformatted(obj);
  if (raw == nullptr) return "";
  std::string out(raw);
  cJSON_free(raw);
  return out;
}

struct OidcRow {
  int64_t id = 0;
  std::string name, issuer_url, client_id, client_secret, scopes, email_claim, group_claim, group_mapping_json,
      icon_url, icon_content_type, created_at, updated_at;
  bool is_enabled = true, auto_create_users = false, auto_link = false, require_verified = true, is_autologin = false,
       autologin_remember = false, has_default_group = false, has_icon_url = false;
  int64_t default_group_id = 0;
  bool has_icon = false;
};

std::string col_text(sqlite3_stmt *st, int idx) {
  if (st == nullptr || sqlite3_column_type(st, idx) == SQLITE_NULL) return "";
  const unsigned char *t = sqlite3_column_text(st, idx);
  if (t == nullptr) return "";
  return std::string(reinterpret_cast<const char *>(t), static_cast<size_t>(sqlite3_column_bytes(st, idx)));
}

void load_oidc_row(sqlite3_stmt *st, OidcRow &r) {
  r = OidcRow{};
  r.id = sqlite3_column_int64(st, 0);
  r.name = col_text(st, 1);
  r.issuer_url = col_text(st, 2);
  r.client_id = col_text(st, 3);
  r.client_secret = col_text(st, 4);
  r.scopes = col_text(st, 5);
  r.is_enabled = sqlite3_column_int(st, 6) != 0;
  r.auto_create_users = sqlite3_column_int(st, 7) != 0;
  r.auto_link = sqlite3_column_int(st, 8) != 0;
  r.email_claim = col_text(st, 9);
  r.require_verified = sqlite3_column_int(st, 10) != 0;
  r.group_claim = col_text(st, 11);
  r.group_mapping_json = col_text(st, 12);
  if (r.group_mapping_json.empty()) r.group_mapping_json = "{}";
  r.has_icon_url = sqlite3_column_type(st, 13) != SQLITE_NULL;
  r.icon_url = col_text(st, 13);
  r.has_default_group = sqlite3_column_type(st, 14) != SQLITE_NULL;
  r.default_group_id = r.has_default_group ? sqlite3_column_int64(st, 14) : 0;
  r.is_autologin = sqlite3_column_int(st, 15) != 0;
  r.autologin_remember = sqlite3_column_int(st, 16) != 0;
  r.has_icon = sqlite3_column_type(st, 17) != SQLITE_NULL;
  r.created_at = col_text(st, 18);
  r.updated_at = col_text(st, 19);
}

bool get_oidc_row_locked(sqlite3 *db, int64_t id, OidcRow &r) {
  if (db == nullptr) return false;
  const std::string sql = std::string("SELECT ") + kOidcSelect + " FROM oidc_providers WHERE id = ?1;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_int64(st, 1, id);
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    load_oidc_row(st, r);
    found = true;
  }
  sqlite3_finalize(st);
  return found;
}

cJSON *oidc_row_public_json(const OidcRow &r) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(r.id));
  cJSON_AddStringToObject(o, "name", r.name.c_str());
  cJSON_AddBoolToObject(o, "has_icon", r.has_icon);
  cJSON_AddBoolToObject(o, "is_autologin", r.is_autologin);
  return o;
}

cJSON *oidc_row_json(const OidcRow &r) {
  cJSON *o = oidc_row_public_json(r);
  if (o == nullptr) return nullptr;
  cJSON_AddStringToObject(o, "issuer_url", r.issuer_url.c_str());
  cJSON_AddStringToObject(o, "client_id", r.client_id.c_str());
  cJSON_AddStringToObject(o, "scopes", r.scopes.c_str());
  cJSON_AddBoolToObject(o, "is_enabled", r.is_enabled);
  cJSON_AddBoolToObject(o, "auto_create_users", r.auto_create_users);
  cJSON_AddBoolToObject(o, "auto_link_existing_accounts", r.auto_link);
  cJSON_AddStringToObject(o, "email_claim", r.email_claim.c_str());
  cJSON_AddBoolToObject(o, "require_email_verified", r.require_verified);
  cJSON_AddStringToObject(o, "group_claim", r.group_claim.c_str());
  cJSON *mapping = cJSON_ParseWithLength(r.group_mapping_json.c_str(), r.group_mapping_json.size());
  if (!cJSON_IsObject(mapping)) {
    if (mapping != nullptr) cJSON_Delete(mapping);
    mapping = cJSON_CreateObject();
  }
  cJSON_AddItemToObject(o, "group_mapping", mapping);
  if (r.has_icon_url) cJSON_AddStringToObject(o, "icon_url", r.icon_url.c_str());
  else cJSON_AddNullToObject(o, "icon_url");
  if (r.has_default_group) cJSON_AddNumberToObject(o, "default_group_id", static_cast<double>(r.default_group_id));
  else cJSON_AddNullToObject(o, "default_group_id");
  cJSON_AddBoolToObject(o, "is_autologin", r.is_autologin);
  cJSON_AddBoolToObject(o, "autologin_remember", r.autologin_remember);
  cJSON_AddBoolToObject(o, "is_env_managed", false);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(r.created_at).c_str());
  cJSON_AddStringToObject(o, "updated_at", to_iso_datetime(r.updated_at).c_str());
  return o;
}

// Applies body fields onto r (existing for updates, defaults for creates).
// Returns 0 or an HTTP error; err receives the detail.
int apply_oidc_patch(const cJSON *body, OidcRow &r, bool is_create, bool *autologin_set, std::string &err) {
  *autologin_set = false;
  if (body == nullptr || !cJSON_IsObject(body)) {
    err = "Invalid request";
    return 422;
  }
  if (is_create) {
    r = OidcRow{};
    r.scopes = kOidcDefaultScopes;
    r.email_claim = "email";
    r.require_verified = true;
    r.group_claim = "groups";
    r.group_mapping_json = "{}";
  }
  auto get = [&](const char *k) { return cJSON_GetObjectItemCaseSensitive(body, k); };
  const cJSON *v = get("name");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr || v->valuestring[0] == '\0' ||
        std::strlen(v->valuestring) > 100) {
      err = "Invalid request";
      return 422;
    }
    r.name = v->valuestring;
  } else if (is_create) {
    err = "Invalid request";
    return 422;
  }
  v = get("issuer_url");
  if ((v != nullptr && !cJSON_IsNull(v)) || is_create) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr) {
      err = "Invalid request";
      return 422;
    }
    std::string url_err;
    if (!valid_https_url(v->valuestring, url_err)) {
      err = "issuer_url " + url_err;
      return 422;
    }
    r.issuer_url = v->valuestring;
    while (!r.issuer_url.empty() && r.issuer_url.back() == '/') r.issuer_url.pop_back();
  }
  v = get("client_id");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr || v->valuestring[0] == '\0' ||
        std::strlen(v->valuestring) > 256) {
      err = "Invalid request";
      return 422;
    }
    r.client_id = v->valuestring;
  } else if (is_create) {
    err = "Invalid request";
    return 422;
  }
  v = get("client_secret");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr || v->valuestring[0] == '\0' ||
        std::strlen(v->valuestring) > 512) {
      err = "Invalid request";
      return 422;
    }
    r.client_secret = mfa_encrypt(v->valuestring);
  } else if (is_create) {
    err = "Invalid request";
    return 422;
  }
  v = get("scopes");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr || !scopes_valid(v->valuestring)) {
      err = "scopes must include 'openid'";
      return 422;
    }
    r.scopes = v->valuestring;
  }
  for (const char *key : {"is_enabled", "auto_create_users", "auto_link_existing_accounts",
                          "require_email_verified", "is_autologin", "autologin_remember"}) {
    const cJSON *it = get(key);
    if (it != nullptr && !cJSON_IsNull(it)) {
      if (!cJSON_IsBool(it)) {
        err = "Invalid request";
        return 422;
      }
      const bool b = cJSON_IsTrue(it);
      if (std::strcmp(key, "is_enabled") == 0) r.is_enabled = b;
      else if (std::strcmp(key, "auto_create_users") == 0) r.auto_create_users = b;
      else if (std::strcmp(key, "auto_link_existing_accounts") == 0) r.auto_link = b;
      else if (std::strcmp(key, "require_email_verified") == 0) r.require_verified = b;
      else if (std::strcmp(key, "is_autologin") == 0) {
        r.is_autologin = b;
        *autologin_set = true;
      } else r.autologin_remember = b;
    }
  }
  v = get("email_claim");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr || !valid_claim(v->valuestring)) {
      err = "Invalid request";
      return 422;
    }
    r.email_claim = v->valuestring;
  }
  v = get("group_claim");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsString(v) || v->valuestring == nullptr || !valid_claim(v->valuestring)) {
      err = "Invalid request";
      return 422;
    }
    r.group_claim = v->valuestring;
  }
  v = get("group_mapping");
  if (v != nullptr && !cJSON_IsNull(v)) {
    if (!cJSON_IsObject(v)) {
      err = "Invalid request";
      return 422;
    }
    r.group_mapping_json = json_text(v);
  }
  if (r.auto_link && r.email_claim == "email" && !r.require_verified) {
    err = "auto_link_existing_accounts with the email claim requires require_email_verified=true";
    return 422;
  }
  v = get("icon_url");
  if (v != nullptr) {
    if (cJSON_IsNull(v)) {
      r.has_icon_url = false;
      r.icon_url.clear();
    } else if (!cJSON_IsString(v) || v->valuestring == nullptr) {
      err = "Invalid request";
      return 422;
    } else {
      std::string icon_err;
      if (!valid_https_url(v->valuestring, icon_err)) {
        err = "icon URL " + icon_err;
        return 422;
      }
      r.has_icon_url = true;
      r.icon_url = v->valuestring;
    }
  }
  v = get("default_group_id");
  if (v != nullptr) {
    if (cJSON_IsNull(v)) {
      r.has_default_group = false;
      r.default_group_id = 0;
    } else if (!cJSON_IsNumber(v) || v->valuedouble != std::floor(v->valuedouble)) {
      err = "Invalid request";
      return 422;
    } else {
      r.has_default_group = true;
      r.default_group_id = static_cast<int64_t>(v->valuedouble);
    }
  }
  // Group existence checks.
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (r.has_default_group && !group_id_exists_locked(db, r.default_group_id)) {
      err = "default_group_id references a non-existent group";
      return 422;
    }
    cJSON *mapping = cJSON_ParseWithLength(r.group_mapping_json.c_str(), r.group_mapping_json.size());
    if (mapping != nullptr) {
      if (!cJSON_IsObject(mapping)) {
        cJSON_Delete(mapping);
        err = "Invalid request";
        return 422;
      }
      std::vector<std::string> missing;
      const cJSON *item = nullptr;
      cJSON_ArrayForEach(item, mapping) {
        if (!cJSON_IsString(item) || item->valuestring == nullptr) {
          cJSON_Delete(mapping);
          err = "Invalid request";
          return 422;
        }
        if (!group_exists_locked(db, item->valuestring)) missing.push_back(item->valuestring);
      }
      cJSON_Delete(mapping);
      if (!missing.empty()) {
        std::sort(missing.begin(), missing.end());
        missing.erase(std::unique(missing.begin(), missing.end()), missing.end());
        err = "group_mapping references non-existent groups: ";
        for (size_t i = 0; i < missing.size(); ++i) {
          if (i > 0) err += ", ";
          err += missing[i];
        }
        return 422;
      }
    }
  }
  return 0;
}

void bind_text_maybe_null(sqlite3_stmt *st, int idx, bool present, const std::string &value) {
  if (!present || value.empty()) sqlite3_bind_null(st, idx);
  else sqlite3_bind_text(st, idx, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

bool oidc_name_taken_locked(sqlite3 *db, const std::string &name, int64_t except_id) {
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM oidc_providers WHERE name = ?1 AND id != ?2 LIMIT 1;", -1, &st,
                         nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(st, 1, name.c_str(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int64(st, 2, except_id);
  const bool taken = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return taken;
}

// ---- LDAP helpers ----------------------------------------------------------

bool ldap_setting_get(const char *key, std::string &out) {
  DbLock lock;
  return setting_get_locked(key, out);
}

std::string url_host_port(const std::string &url, int default_port, int *port_out, bool *ok) {
  *ok = false;
  const size_t sep = url.find("://");
  if (sep == std::string::npos) return "";
  const std::string scheme = to_lower_ascii(url.substr(0, sep));
  if (scheme != "ldap" && scheme != "ldaps") return "";
  std::string rest = url.substr(sep + 3);
  const size_t slash = rest.find('/');
  if (slash != std::string::npos) rest = rest.substr(0, slash);
  if (rest.empty()) return "";
  int port = scheme == "ldaps" ? 636 : default_port;
  std::string host = rest;
  const size_t colon = rest.rfind(':');
  if (colon != std::string::npos && rest.find(':') == colon) {
    host = rest.substr(0, colon);
    const std::string port_s = rest.substr(colon + 1);
    if (port_s.empty()) return "";
    for (char c : port_s) if (!std::isdigit(static_cast<unsigned char>(c))) return "";
    const long p = std::strtol(port_s.c_str(), nullptr, 10);
    if (p <= 0 || p > 65535) return "";
    port = static_cast<int>(p);
  }
  if (host.empty()) return "";
  *port_out = port;
  *ok = true;
  return host;
}

bool tcp_probe(const std::string &host, int port) {
  struct addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  char port_s[16];
  std::snprintf(port_s, sizeof(port_s), "%d", port);
  struct addrinfo *res = nullptr;
  if (getaddrinfo(host.c_str(), port_s, &hints, &res) != 0 || res == nullptr) return false;
  bool ok = false;
  for (struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
    const int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    struct timeval tv = {};
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) ok = true;
    lwip_close(fd);
    if (ok) break;
  }
  freeaddrinfo(res);
  return ok;
}

// ---- long-lived tokens -----------------------------------------------------

std::string random_hex_prefix(size_t bytes) {
  std::string out;
  static const char *hex = "0123456789abcdef";
  std::vector<unsigned char> raw(bytes);
  esp_fill_random(raw.data(), raw.size());
  for (unsigned char b : raw) {
    out += hex[(b >> 4) & 0xF];
    out += hex[b & 0xF];
  }
  return out;
}

std::string random_alnum(size_t len) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  std::string out;
  out.reserve(len);
  while (out.size() < len) {
    unsigned char b = 0;
    esp_fill_random(&b, 1);
    if (b >= 248) continue;  // 248 = 62 * 4 rejection sampling
    out += alphabet[b % 62];
  }
  return out;
}

cJSON *llt_json_from_stmt(sqlite3_stmt *st, const char *plaintext) {
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
  cJSON_AddNumberToObject(o, "user_id", static_cast<double>(sqlite3_column_int64(st, 1)));
  cJSON_AddStringToObject(o, "name", col_text(st, 2).c_str());
  cJSON_AddStringToObject(o, "scope", col_text(st, 5).c_str());
  cJSON_AddStringToObject(o, "lookup_prefix", col_text(st, 3).c_str());
  const std::string created = col_text(st, 9);
  const std::string expires = col_text(st, 6);
  const std::string last = col_text(st, 7);
  cJSON_AddStringToObject(o, "created_at", to_iso_datetime(created).c_str());
  cJSON_AddStringToObject(o, "expires_at", to_iso_datetime(expires).c_str());
  if (last.empty()) cJSON_AddNullToObject(o, "last_used_at");
  else cJSON_AddStringToObject(o, "last_used_at", to_iso_datetime(last).c_str());
  if (plaintext != nullptr) cJSON_AddStringToObject(o, "token", plaintext);
  return o;
}

void bind_caller_scope(sqlite3_stmt *st, int idx, const std::string &scope) {
  sqlite3_bind_text(st, idx, scope.c_str(), static_cast<int>(scope.size()), SQLITE_TRANSIENT);
}

}  // namespace
}  // namespace bamauth

extern "C" {

cJSON *bam_auth_oidc_public_providers_json(int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    cJSON_Delete(arr);
    return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  }
  const std::string sql = std::string("SELECT ") + kOidcSelect + " FROM oidc_providers WHERE is_enabled = 1 ORDER BY id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    cJSON_Delete(arr);
    return error_body(500, "Failed to load providers", status, nullptr, false);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    OidcRow r;
    load_oidc_row(st, r);
    cJSON *item = oidc_row_public_json(r);
    if (item != nullptr) cJSON_AddItemToArray(arr, item);
  }
  sqlite3_finalize(st);
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_auth_oidc_all_providers_json(int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) {
    cJSON_Delete(arr);
    return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  }
  const std::string sql = std::string("SELECT ") + kOidcSelect + " FROM oidc_providers ORDER BY id;";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
    cJSON_Delete(arr);
    return error_body(500, "Failed to load providers", status, nullptr, false);
  }
  while (sqlite3_step(st) == SQLITE_ROW) {
    OidcRow r;
    load_oidc_row(st, r);
    cJSON *item = oidc_row_json(r);
    if (item != nullptr) cJSON_AddItemToArray(arr, item);
  }
  sqlite3_finalize(st);
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_auth_oidc_provider_create_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  OidcRow r;
  bool autologin_set = false;
  std::string err;
  const int code = apply_oidc_patch(body, r, true, &autologin_set, err);
  if (code != 0) return error_body(code, err.c_str(), status, nullptr, false);
  cJSON *out = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    if (oidc_name_taken_locked(db, r.name, 0)) return error_body(409, "An OIDC provider with this name already exists", status, nullptr, false);
    const char *sql =
        "INSERT INTO oidc_providers (name, issuer_url, client_id, client_secret, scopes, is_enabled, "
        "auto_create_users, auto_link_existing_accounts, email_claim, require_email_verified, group_claim, "
        "group_mapping, icon_url, default_group_id, is_autologin, autologin_remember, is_env_managed, created_at, "
        "updated_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, 0, "
        "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP);";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to create provider", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, r.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, r.issuer_url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, r.client_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, r.client_secret.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, r.scopes.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 6, r.is_enabled ? 1 : 0);
    sqlite3_bind_int(st, 7, r.auto_create_users ? 1 : 0);
    sqlite3_bind_int(st, 8, r.auto_link ? 1 : 0);
    sqlite3_bind_text(st, 9, r.email_claim.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 10, r.require_verified ? 1 : 0);
    sqlite3_bind_text(st, 11, r.group_claim.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 12, r.group_mapping_json.c_str(), -1, SQLITE_TRANSIENT);
    bind_text_maybe_null(st, 13, r.has_icon_url, r.icon_url);
    if (r.has_default_group) sqlite3_bind_int64(st, 14, r.default_group_id);
    else sqlite3_bind_null(st, 14);
    sqlite3_bind_int(st, 15, r.is_autologin ? 1 : 0);
    sqlite3_bind_int(st, 16, r.autologin_remember ? 1 : 0);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) {
      if (sqlite3_errcode(db) == SQLITE_CONSTRAINT) {
        return error_body(409, "An OIDC provider with this name already exists", status, nullptr, false);
      }
      return error_body(500, "Failed to create provider", status, nullptr, false);
    }
    const int64_t id = sqlite3_last_insert_rowid(db);
    if (r.is_autologin) {
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE oidc_providers SET is_autologin = 0 WHERE id != ?1;", -1, &up, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(up, 1, id);
        sqlite3_step(up);
        sqlite3_finalize(up);
      }
    }
    OidcRow fresh;
    if (get_oidc_row_locked(db, id, fresh)) out = oidc_row_json(fresh);
  }
  if (out != nullptr && status != nullptr) *status = 201;
  return out;
}

cJSON *bam_auth_oidc_provider_update_json(int64_t provider_id, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);
  cJSON *out = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    OidcRow existing;
    if (!get_oidc_row_locked(db, provider_id, existing)) {
      return error_body(404, "Provider not found", status, nullptr, false);
    }
    OidcRow r = existing;
    bool autologin_set = false;
    std::string err;
    const int code = apply_oidc_patch(body, r, false, &autologin_set, err);
    if (code != 0) return error_body(code, err.c_str(), status, nullptr, false);
    if (oidc_name_taken_locked(db, r.name, provider_id)) {
      return error_body(409, "An OIDC provider with this name already exists", status, nullptr, false);
    }
    const char *sql =
        "UPDATE oidc_providers SET name=?1, issuer_url=?2, client_id=?3, client_secret=?4, scopes=?5, "
        "is_enabled=?6, auto_create_users=?7, auto_link_existing_accounts=?8, email_claim=?9, "
        "require_email_verified=?10, group_claim=?11, group_mapping=?12, icon_url=?13, default_group_id=?14, "
        "is_autologin=?15, autologin_remember=?16, updated_at=CURRENT_TIMESTAMP WHERE id=?17;";
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to update provider", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, r.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, r.issuer_url.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, r.client_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, r.client_secret.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, r.scopes.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 6, r.is_enabled ? 1 : 0);
    sqlite3_bind_int(st, 7, r.auto_create_users ? 1 : 0);
    sqlite3_bind_int(st, 8, r.auto_link ? 1 : 0);
    sqlite3_bind_text(st, 9, r.email_claim.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 10, r.require_verified ? 1 : 0);
    sqlite3_bind_text(st, 11, r.group_claim.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 12, r.group_mapping_json.c_str(), -1, SQLITE_TRANSIENT);
    bind_text_maybe_null(st, 13, r.has_icon_url, r.icon_url);
    if (r.has_default_group) sqlite3_bind_int64(st, 14, r.default_group_id);
    else sqlite3_bind_null(st, 14);
    sqlite3_bind_int(st, 15, r.is_autologin ? 1 : 0);
    sqlite3_bind_int(st, 16, r.autologin_remember ? 1 : 0);
    sqlite3_bind_int64(st, 17, provider_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to update provider", status, nullptr, false);
    if (autologin_set && r.is_autologin) {
      sqlite3_stmt *up = nullptr;
      if (sqlite3_prepare_v2(db, "UPDATE oidc_providers SET is_autologin = 0 WHERE id != ?1;", -1, &up, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(up, 1, provider_id);
        sqlite3_step(up);
        sqlite3_finalize(up);
      }
    }
    OidcRow fresh;
    if (get_oidc_row_locked(db, provider_id, fresh)) out = oidc_row_json(fresh);
  }
  if (out != nullptr && status != nullptr) *status = 200;
  return out;
}

cJSON *bam_auth_oidc_provider_delete_json(int64_t provider_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    OidcRow existing;
    if (!get_oidc_row_locked(db, provider_id, existing)) {
      return error_body(404, "Provider not found", status, nullptr, false);
    }
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM user_oidc_links WHERE provider_id = ?1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_int64(st, 1, provider_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM oidc_providers WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, provider_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "message", "Provider deleted successfully");
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

cJSON *bam_auth_oidc_links_json(const char *authorization, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt(authorization, user, status, www_auth)) return err;
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
    }
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT l.id, l.provider_id, p.name, l.provider_email, l.created_at FROM user_oidc_links l "
        "LEFT JOIN oidc_providers p ON p.id = l.provider_id WHERE l.user_id = ?1 ORDER BY l.id;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(arr);
      return error_body(500, "Failed to load links", status, www_auth, false);
    }
    sqlite3_bind_int64(st, 1, user.id);
    while (sqlite3_step(st) == SQLITE_ROW) {
      cJSON *o = cJSON_CreateObject();
      if (o == nullptr) continue;
      cJSON_AddNumberToObject(o, "id", static_cast<double>(sqlite3_column_int64(st, 0)));
      cJSON_AddNumberToObject(o, "provider_id", static_cast<double>(sqlite3_column_int64(st, 1)));
      const std::string pname = col_text(st, 2);
      cJSON_AddStringToObject(o, "provider_name", pname.empty() ? "<deleted>" : pname.c_str());
      const std::string pemail = col_text(st, 3);
      if (sqlite3_column_type(st, 3) == SQLITE_NULL) cJSON_AddNullToObject(o, "provider_email");
      else cJSON_AddStringToObject(o, "provider_email", pemail.c_str());
      cJSON_AddStringToObject(o, "created_at", to_iso_datetime(col_text(st, 4)).c_str());
      cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_auth_oidc_link_remove_json(const char *authorization, int64_t provider_id, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt(authorization, user, status, www_auth)) return err;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
    sqlite3_stmt *st = nullptr;
    int64_t link_id = 0;
    if (sqlite3_prepare_v2(db, "SELECT id FROM user_oidc_links WHERE user_id = ?1 AND provider_id = ?2;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user.id);
      sqlite3_bind_int64(st, 2, provider_id);
      if (sqlite3_step(st) == SQLITE_ROW) link_id = sqlite3_column_int64(st, 0);
      sqlite3_finalize(st);
    }
    if (link_id == 0) return error_body(404, "OIDC link not found", status, www_auth, false);
    if (user.auth_source == "oidc" && (!user.has_password_hash || user.password_hash.empty())) {
      int64_t count = 0;
      if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM user_oidc_links WHERE user_id = ?1;", -1, &st, nullptr) ==
          SQLITE_OK) {
        sqlite3_bind_int64(st, 1, user.id);
        if (sqlite3_step(st) == SQLITE_ROW) count = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
      }
      if (count <= 1) {
        return error_body(400, "This is the only way this account can sign in; it can't be unlinked", status,
                          www_auth, false);
      }
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM user_oidc_links WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, link_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  cJSON *o = cJSON_CreateObject();
  if (o != nullptr) cJSON_AddStringToObject(o, "message", "OIDC link removed");
  if (o != nullptr && status != nullptr) *status = 200;
  return o;
}

// ---- LDAP ------------------------------------------------------------------

cJSON *bam_auth_ldap_test_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body != nullptr && !cJSON_IsObject(body) && !cJSON_IsNull(body)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  struct LdapFields {
    std::string server_url, bind_dn, bind_password, search_base, user_filter, security;
  };
  LdapFields form;
  auto read_field = [&](const char *key, std::string &out) -> bool {
    if (body == nullptr || !cJSON_IsObject(body)) return true;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, key);
    if (v == nullptr || cJSON_IsNull(v)) return true;
    if (!cJSON_IsString(v) || v->valuestring == nullptr) return false;
    out = v->valuestring;
    return true;
  };
  bool form_password_present = false;
  if (!read_field("ldap_server_url", form.server_url) || !read_field("ldap_bind_dn", form.bind_dn) ||
      !read_field("ldap_search_base", form.search_base) || !read_field("ldap_user_filter", form.user_filter) ||
      !read_field("ldap_security", form.security)) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (body != nullptr && cJSON_IsObject(body)) {
    const cJSON *pw = cJSON_GetObjectItemCaseSensitive(body, "ldap_bind_password");
    if (pw != nullptr && !cJSON_IsNull(pw)) {
      if (!cJSON_IsString(pw) || pw->valuestring == nullptr) {
        return error_body(422, "Invalid request", status, nullptr, false);
      }
      form.bind_password = pw->valuestring;
      form_password_present = form.bind_password.size() > 0;
    }
  }
  LdapFields stored;
  stored.security = "starttls";
  {
    DbLock lock;
    setting_get_locked("ldap_server_url", stored.server_url);
    setting_get_locked("ldap_bind_dn", stored.bind_dn);
    setting_get_locked("ldap_bind_password", stored.bind_password);
    setting_get_locked("ldap_search_base", stored.search_base);
    std::string uf;
    if (setting_get_locked("ldap_user_filter", uf) && !uf.empty()) stored.user_filter = uf;
    else stored.user_filter = "(sAMAccountName={username})";
    std::string sec;
    if (setting_get_locked("ldap_security", sec) && !sec.empty()) stored.security = sec;
  }
  LdapFields merged = stored;
  if (!form.server_url.empty()) merged.server_url = form.server_url;
  if (!form.bind_dn.empty()) merged.bind_dn = form.bind_dn;
  if (!form.search_base.empty()) merged.search_base = form.search_base;
  if (!form.user_filter.empty()) merged.user_filter = form.user_filter;
  if (!form.security.empty()) merged.security = form.security;
  if (form_password_present) merged.bind_password = form.bind_password;
  if (!form_password_present && !stored.bind_password.empty() &&
      (merged.server_url != stored.server_url || merged.security != stored.security)) {
    std::string moved;
    if (merged.server_url != stored.server_url) moved += "ldap_server_url";
    if (merged.security != stored.security) {
      if (!moved.empty()) moved += ", ";
      moved += "ldap_security";
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) return nullptr;
    cJSON_AddBoolToObject(o, "success", false);
    cJSON_AddStringToObject(o, "message", ("Enter the LDAP bind password again: " + moved + " changed").c_str());
    if (status != nullptr) *status = 200;
    return o;
  }
  cJSON *o = cJSON_CreateObject();
  if (o == nullptr) return nullptr;
  const std::string url = trim_copy(merged.server_url);
  const std::string message =
      url.empty() ? "LDAP server URL is not configured"
                  : ([&]() -> std::string {
                      int port = 389;
                      bool ok = false;
                      const std::string host = url_host_port(url, 389, &port, &ok);
                      if (!ok) return "Invalid LDAP server URL";
                      return tcp_probe(host, port) ? "LDAP connection successful" : "LDAP connection failed";
                    })();
  const bool success = message == "LDAP connection successful";
  cJSON_AddBoolToObject(o, "success", success);
  cJSON_AddStringToObject(o, "message", message.c_str());
  if (status != nullptr) *status = 200;
  return o;
}

cJSON *bam_auth_ldap_search_json(const char *q, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  const std::string query = trim_copy(q != nullptr ? q : "");
  if (query.size() < 2) return error_body(400, "Query must be at least 2 characters", status, nullptr, false);
  bool enabled = false;
  std::string url;
  {
    DbLock lock;
    enabled = setting_bool_locked("ldap_enabled", false);
    setting_get_locked("ldap_server_url", url);
  }
  if (!enabled) return error_body(400, "LDAP is not enabled", status, nullptr, false);
  if (trim_copy(url).empty()) return error_body(400, "LDAP server URL is not configured", status, nullptr, false);
  return error_body(503, "LDAP directory search is not implemented on this device yet", status, nullptr, false);
}

cJSON *bam_auth_ldap_provision_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  const cJSON *u = body != nullptr && cJSON_IsObject(body) ? cJSON_GetObjectItemCaseSensitive(body, "username")
                                                           : nullptr;
  if (!cJSON_IsString(u) || u->valuestring == nullptr || trim_copy(u->valuestring).empty() ||
      std::strlen(u->valuestring) > 150) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  bool enabled = false;
  std::string url;
  {
    DbLock lock;
    enabled = setting_bool_locked("ldap_enabled", false);
    setting_get_locked("ldap_server_url", url);
  }
  if (!enabled) return error_body(400, "LDAP is not enabled", status, nullptr, false);
  if (trim_copy(url).empty()) return error_body(400, "LDAP server URL is not configured", status, nullptr, false);
  return error_body(503, "LDAP directory provisioning is not implemented on this device yet", status, nullptr, false);
}

// ---- Long-lived camera tokens ---------------------------------------------

cJSON *bam_auth_tokens_create_json(const bam_auth_caller_t *caller, const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (caller == nullptr || !caller->auth_enabled || caller->user_id <= 0) {
    return error_body(403, "Long-lived tokens require authentication to be enabled", status, nullptr, false);
  }
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *name_j = cJSON_GetObjectItemCaseSensitive(body, "name");
  if (!cJSON_IsString(name_j) || name_j->valuestring == nullptr || trim_copy(name_j->valuestring).empty()) {
    return error_body(400, "name is required", status, nullptr, false);
  }
  const std::string name = name_j->valuestring;
  if (name.size() > 100) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *days_j = cJSON_GetObjectItemCaseSensitive(body, "expires_in_days");
  if (!cJSON_IsNumber(days_j) || days_j->valuedouble != std::floor(days_j->valuedouble) ||
      days_j->valuedouble <= 0) {
    return error_body(400, "expires_in_days must be a positive integer (max 365; #1108: no infinite tokens)", status,
                      nullptr, false);
  }
  if (days_j->valuedouble > kLltMaxDays) {
    return error_body(400, "expires_in_days exceeds policy maximum of 365", status, nullptr, false);
  }
  std::string scope = "camera_stream";
  const cJSON *scope_j = cJSON_GetObjectItemCaseSensitive(body, "scope");
  if (scope_j != nullptr && !cJSON_IsNull(scope_j)) {
    if (!cJSON_IsString(scope_j) || scope_j->valuestring == nullptr) {
      return error_body(400, "unsupported scope", status, nullptr, false);
    }
    scope = scope_j->valuestring;
  }
  if (scope != "camera_stream" && scope != "camwall" && scope != "overlay") {
    return error_body(400, "unsupported scope", status, nullptr, false);
  }
  const std::string prefix = random_hex_prefix(4);
  const std::string secret = random_alnum(32);
  const std::string plaintext = std::string(kLltPrefix) + prefix + "_" + secret;
  const std::string hash = password_hash_create(plaintext);
  const std::string expires =
      format_sqlite_datetime_utc(now_utc() + static_cast<int64_t>(days_j->valuedouble) * 86400LL);
  cJSON *out = nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "INSERT INTO long_lived_tokens (user_id, name, lookup_prefix, secret_hash, scope, expires_at, created_at) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to create token", status, nullptr, false);
    }
    sqlite3_bind_int64(st, 1, caller->user_id);
    sqlite3_bind_text(st, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, prefix.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, scope.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 6, expires.c_str(), -1, SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to create token", status, nullptr, false);
    const int64_t id = sqlite3_last_insert_rowid(db);
    sqlite3_stmt *sel = nullptr;
    const char *cols =
        "SELECT id, user_id, name, lookup_prefix, secret_hash, scope, expires_at, last_used_at, revoked_at, "
        "created_at FROM long_lived_tokens WHERE id = ?1;";
    if (sqlite3_prepare_v2(db, cols, -1, &sel, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(sel, 1, id);
      if (sqlite3_step(sel) == SQLITE_ROW) out = llt_json_from_stmt(sel, plaintext.c_str());
      sqlite3_finalize(sel);
    }
  }
  if (out != nullptr && status != nullptr) *status = 201;
  return out;
}

cJSON *bam_auth_tokens_list_json(const bam_auth_caller_t *caller, bool has_user_id, int64_t user_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (caller == nullptr || !caller->auth_enabled || caller->user_id <= 0) {
    return error_body(403, "Long-lived tokens require authentication to be enabled", status, nullptr, false);
  }
  int64_t target = caller->user_id;
  if (has_user_id && user_id != caller->user_id) {
    if (!caller->is_admin) return error_body(403, "Only admins can list other users' tokens", status, nullptr, false);
    target = user_id;
  }
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    }
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT id, user_id, name, lookup_prefix, secret_hash, scope, expires_at, last_used_at, revoked_at, "
        "created_at FROM long_lived_tokens WHERE user_id = ?1 AND revoked_at IS NULL "
        "ORDER BY created_at DESC, id DESC;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(arr);
      return error_body(500, "Failed to load tokens", status, nullptr, false);
    }
    sqlite3_bind_int64(st, 1, target);
    while (sqlite3_step(st) == SQLITE_ROW) {
      cJSON *o = llt_json_from_stmt(st, nullptr);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_auth_tokens_all_json(const bam_auth_caller_t *caller, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (caller == nullptr || !caller->auth_enabled || caller->user_id <= 0) {
    return error_body(403, "Auth required", status, nullptr, false);
  }
  if (!caller->is_admin) return error_body(403, "Admin only", status, nullptr, false);
  cJSON *arr = cJSON_CreateArray();
  if (arr == nullptr) return nullptr;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) {
      cJSON_Delete(arr);
      return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    }
    sqlite3_stmt *st = nullptr;
    const char *sql =
        "SELECT id, user_id, name, lookup_prefix, secret_hash, scope, expires_at, last_used_at, revoked_at, "
        "created_at FROM long_lived_tokens WHERE revoked_at IS NULL ORDER BY created_at DESC, id DESC;";
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
      cJSON_Delete(arr);
      return error_body(500, "Failed to load tokens", status, nullptr, false);
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      cJSON *o = llt_json_from_stmt(st, nullptr);
      if (o != nullptr) cJSON_AddItemToArray(arr, o);
    }
    sqlite3_finalize(st);
  }
  if (status != nullptr) *status = 200;
  return arr;
}

cJSON *bam_auth_token_revoke_json(const bam_auth_caller_t *caller, int64_t token_id, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (caller == nullptr || !caller->auth_enabled || caller->user_id <= 0) {
    return error_body(403, "Auth required", status, nullptr, false);
  }
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    sqlite3_stmt *st = nullptr;
    int64_t owner_id = 0;
    bool revoked = false;
    if (sqlite3_prepare_v2(db, "SELECT user_id, revoked_at FROM long_lived_tokens WHERE id = ?1;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, token_id);
      if (sqlite3_step(st) == SQLITE_ROW) {
        owner_id = sqlite3_column_int64(st, 0);
        revoked = sqlite3_column_type(st, 1) != SQLITE_NULL;
      }
      sqlite3_finalize(st);
    }
    if (owner_id == 0) return error_body(404, "Token not found", status, nullptr, false);
    if (owner_id != caller->user_id && !caller->is_admin) {
      return error_body(403, "You can only revoke your own tokens", status, nullptr, false);
    }
    if (revoked) return error_body(404, "Token not found or already revoked", status, nullptr, false);
    if (sqlite3_prepare_v2(db, "UPDATE long_lived_tokens SET revoked_at = CURRENT_TIMESTAMP WHERE id = ?1;", -1,
                           &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, token_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
  }
  if (status != nullptr) *status = 204;
  return nullptr;
}

bool bam_auth_verify_long_lived_token(const char *token, const char *const *scopes, size_t scope_count,
                                      int64_t *user_id_out) {
  using namespace bamauth;
  if (user_id_out != nullptr) *user_id_out = 0;
  if (!s_initialized || token == nullptr || std::strncmp(token, kLltPrefix, std::strlen(kLltPrefix)) != 0) {
    return false;
  }
  const std::string full(token);
  const std::string rest = full.substr(std::strlen(kLltPrefix));
  // lookup prefix is exactly 8 characters before the separator
  if (rest.size() <= 8 || rest[8] != '_') return false;
  const std::string prefix = rest.substr(0, 8);
  DbLock lock;
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return false;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, user_id, name, lookup_prefix, secret_hash, scope, expires_at, last_used_at, revoked_at, "
      "created_at FROM long_lived_tokens WHERE lookup_prefix = ?1 AND revoked_at IS NULL;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
  sqlite3_bind_text(st, 1, prefix.c_str(), static_cast<int>(prefix.size()), SQLITE_TRANSIENT);
  std::vector<std::string> scope_list;
  for (size_t i = 0; i < scope_count; ++i) {
    if (scopes != nullptr && scopes[i] != nullptr) scope_list.emplace_back(scopes[i]);
  }
  if (scope_list.empty()) {
    scope_list = {"camera_stream", "camwall", "overlay"};
  }
  bool ok = false;
  int64_t matched_id = 0;
  while (sqlite3_step(st) == SQLITE_ROW) {
    const std::string scope = col_text(st, 5);
    if (std::find(scope_list.begin(), scope_list.end(), scope) == scope_list.end()) continue;
    int64_t expires = 0;
    if (!parse_sqlite_datetime_utc(col_text(st, 6).c_str(), &expires) || expires <= now_utc()) continue;
    if (!password_hash_verify(full, col_text(st, 4))) continue;
    matched_id = sqlite3_column_int64(st, 0);
    if (user_id_out != nullptr) *user_id_out = sqlite3_column_int64(st, 1);
    ok = true;
    break;
  }
  sqlite3_finalize(st);
  if (ok && matched_id > 0) {
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE long_lived_tokens SET last_used_at = CURRENT_TIMESTAMP WHERE id = ?1;", -1,
                           &up, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(up, 1, matched_id);
      sqlite3_step(up);
      sqlite3_finalize(up);
    }
  }
  return ok;
}

}  // extern "C"
