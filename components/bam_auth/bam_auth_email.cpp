// Phase-1e rest: SMTP settings + test mail, advanced-auth toggle, password
// reset links, email OTP 2FA (enable/confirm/disable/send) and the shared
// email-OTP verifier used by /auth/2fa/verify. Mirrors upstream
// api/routes/auth.py, api/routes/mfa.py and services/email_service.py.
//
// Outbound SMTP runs over lwIP sockets; STARTTLS/SSL upgrade the connection
// with mbedTLS and the ESP-IDF certificate bundle. Network and PBKDF2 work is
// kept outside the storage mutex where practical.

#include "bam_auth.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "bam_auth_internal.h"
#include "esp_crt_bundle.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ssl.h"

namespace bamauth {
namespace {

constexpr int kEmailOtpMaxSends = 3;
constexpr int kEmailOtpSendWindowSeconds = 10 * 60;
constexpr int kEmailOtpTtlSeconds = 10 * 60;
constexpr int kEmailOtpMaxAttempts = 5;
constexpr int kPwdResetMaxSends = 3;
constexpr int kPwdResetMaxIpSends = 10;
constexpr int kPwdResetWindowSeconds = 15 * 60;
constexpr int kPwdResetTtlSeconds = 3600;
constexpr const char *kTwoFaEvent = "2fa_attempt";
constexpr const char *kEmailSendEvent = "email_send";
constexpr const char *kPwdResetSendEvent = "password_reset_send";
constexpr const char *kPwdResetIpEvent = "password_reset_ip";

bool is_null_or_missing_j(const cJSON *item) { return item == nullptr || cJSON_IsNull(item); }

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

const char *password_complexity_error(const std::string &password) {
  if (password.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos) {
    return "Password must contain at least one uppercase letter";
  }
  if (password.find_first_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos) {
    return "Password must contain at least one lowercase letter";
  }
  if (password.find_first_of("0123456789") == std::string::npos) {
    return "Password must contain at least one digit";
  }
  bool has_special = false;
  for (char c : password) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!((uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9'))) {
      has_special = true;
      break;
    }
  }
  if (!has_special) return "Password must contain at least one special character";
  return nullptr;
}

int count_events_locked(const std::string &bucket, const char *event_type, int window_seconds) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return 0;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT count(*) FROM auth_rate_limit_events WHERE username = ?1 AND event_type = ?2 "
      "AND occurred_at > datetime('now', ?3);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return 0;
  const std::string window = "-" + std::to_string(window_seconds) + " seconds";
  sqlite3_bind_text(st, 1, bucket.c_str(), static_cast<int>(bucket.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, event_type, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, window.c_str(), static_cast<int>(window.size()), SQLITE_TRANSIENT);
  const int count = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : 0;
  sqlite3_finalize(st);
  return count;
}

void record_event_locked(const std::string &bucket, const char *event_type) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return;
  sqlite3_stmt *st = nullptr;
  const char *sql = "INSERT INTO auth_rate_limit_events (username, event_type, occurred_at) "
                    "VALUES (?1, ?2, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return;
  sqlite3_bind_text(st, 1, bucket.c_str(), static_cast<int>(bucket.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, event_type, -1, SQLITE_TRANSIENT);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

bool token_outlived_session_locked(const std::string &username, const std::string &created_at) {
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
      outlived = false;
    } else {
      const unsigned char *t = sqlite3_column_text(st, 0);
      int64_t changed = 0;
      outlived = t == nullptr || !parse_sqlite_datetime_utc(reinterpret_cast<const char *>(t), &changed) ||
                 minted < changed;
    }
  }
  sqlite3_finalize(st);
  return outlived;
}

std::string generate_otp_code() {
  uint32_t r = 0;
  esp_fill_random(&r, sizeof(r));
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%06u", static_cast<unsigned>(r % 1000000U));
  return std::string(buf);
}

std::string create_pre_auth_token_locked(const std::string &username, const std::string &challenge) {
  exec_sql_locked("DELETE FROM auth_ephemeral_tokens WHERE token_type='pre_auth' AND expires_at < datetime('now');");
  const std::string token = random_token_urlsafe(32);
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return "";
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "INSERT INTO auth_ephemeral_tokens (token, token_type, username, challenge_id, expires_at, created_at) "
      "VALUES (?1, 'pre_auth', ?2, ?3, ?4, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return "";
  const std::string expires = format_sqlite_datetime_utc(now_utc() + 300);
  sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
  if (challenge.empty()) {
    sqlite3_bind_null(st, 3);
  } else {
    sqlite3_bind_text(st, 3, challenge.c_str(), static_cast<int>(challenge.size()), SQLITE_TRANSIENT);
  }
  sqlite3_bind_text(st, 4, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok ? token : "";
}

std::string issue_password_reset_token_locked(const std::string &username) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return "";
  sqlite3_stmt *st = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM auth_ephemeral_tokens WHERE token_type='password_reset' AND username=?1;",
                         -1, &st, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(st, 1, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
  }
  const std::string token = random_token_urlsafe(32);
  const std::string expires = format_sqlite_datetime_utc(now_utc() + kPwdResetTtlSeconds);
  const char *sql =
      "INSERT INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
      "VALUES (?1, 'password_reset', ?2, ?3, CURRENT_TIMESTAMP);";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return "";
  sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 2, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(st, 3, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
  const bool ok = sqlite3_step(st) == SQLITE_DONE;
  sqlite3_finalize(st);
  return ok ? token : "";
}

std::string external_login_url_locked() {
  std::string base;
  if (!setting_get_locked("external_url", base) || trim_copy(base).empty()) {
    base = "http://localhost:5173";
  }
  while (!base.empty() && base.back() == '/') base.pop_back();
  return base + "/login";
}

// ---- SMTP settings ----------------------------------------------------------

struct SmtpSettings {
  bool configured = false;
  std::string host;
  int port = 0;
  std::string username;
  std::string password;
  std::string security = "starttls";
  bool auth_enabled = true;
  std::string from_email;
  std::string from_name = "BamBuddy";
};

bool load_smtp_settings_locked(SmtpSettings &out) {
  out = SmtpSettings{};
  std::string host, port_s, from_email;
  if (!setting_get_locked("smtp_host", host) || !setting_get_locked("smtp_port", port_s) ||
      !setting_get_locked("smtp_from_email", from_email)) {
    return false;
  }
  host = trim_copy(host);
  port_s = trim_copy(port_s);
  from_email = trim_copy(from_email);
  if (host.empty() || port_s.empty() || from_email.empty()) return false;
  char *end = nullptr;
  const long port = std::strtol(port_s.c_str(), &end, 10);
  if (end == port_s.c_str() || *end != '\0' || port <= 0 || port > 65535) return false;
  out.configured = true;
  out.host = host;
  out.port = static_cast<int>(port);
  out.from_email = from_email;
  std::string security, user, pass, from_name, use_tls;
  if (setting_get_locked("smtp_security", security)) {
    security = trim_copy(security);
  } else if (setting_get_locked("smtp_use_tls", use_tls)) {
    security = to_lower_ascii(trim_copy(use_tls)) == "true" ? "starttls" : "ssl";
  }
  if (security != "starttls" && security != "ssl" && security != "none") security = "starttls";
  out.security = security;
  if (setting_get_locked("smtp_username", user)) out.username = trim_copy(user);
  if (setting_get_locked("smtp_password", pass)) out.password = pass;
  out.auth_enabled = setting_bool_locked("smtp_auth_enabled", true);
  if (setting_get_locked("smtp_from_name", from_name) && !from_name.empty()) out.from_name = from_name;
  return true;
}

bool parse_smtp_payload(const cJSON *body, SmtpSettings &out) {
  out = SmtpSettings{};
  if (body == nullptr || !cJSON_IsObject(body)) return false;
  const cJSON *host = cJSON_GetObjectItemCaseSensitive(body, "smtp_host");
  const cJSON *port = cJSON_GetObjectItemCaseSensitive(body, "smtp_port");
  const cJSON *from_email = cJSON_GetObjectItemCaseSensitive(body, "smtp_from_email");
  if (!cJSON_IsString(host) || host->valuestring == nullptr || !cJSON_IsString(from_email) ||
      from_email->valuestring == nullptr || !cJSON_IsNumber(port)) {
    return false;
  }
  const double pd = port->valuedouble;
  if (!std::isfinite(pd) || pd != std::floor(pd) || pd < -2147483648.0 || pd > 2147483647.0) return false;
  const cJSON *username = cJSON_GetObjectItemCaseSensitive(body, "smtp_username");
  const cJSON *password = cJSON_GetObjectItemCaseSensitive(body, "smtp_password");
  if (!is_null_or_missing_j(username) && !cJSON_IsString(username)) return false;
  if (!is_null_or_missing_j(password) && !cJSON_IsString(password)) return false;
  const cJSON *security = cJSON_GetObjectItemCaseSensitive(body, "smtp_security");
  std::string sec = "starttls";
  if (!is_null_or_missing_j(security)) {
    if (!cJSON_IsString(security) || security->valuestring == nullptr) return false;
    sec = security->valuestring;
    if (sec != "starttls" && sec != "ssl" && sec != "none") return false;
  }
  const cJSON *auth_enabled = cJSON_GetObjectItemCaseSensitive(body, "smtp_auth_enabled");
  bool auth = true;
  if (!is_null_or_missing_j(auth_enabled)) {
    if (!cJSON_IsBool(auth_enabled)) return false;
    auth = cJSON_IsTrue(auth_enabled);
  }
  const cJSON *from_name = cJSON_GetObjectItemCaseSensitive(body, "smtp_from_name");
  std::string name = "BamBuddy";
  if (!is_null_or_missing_j(from_name)) {
    if (!cJSON_IsString(from_name) || from_name->valuestring == nullptr) return false;
    name = from_name->valuestring;
  }
  const cJSON *use_tls = cJSON_GetObjectItemCaseSensitive(body, "smtp_use_tls");
  if (!is_null_or_missing_j(use_tls) && !cJSON_IsBool(use_tls)) return false;
  out.configured = true;
  out.host = trim_copy(host->valuestring);
  out.port = static_cast<int>(pd);
  out.from_email = trim_copy(from_email->valuestring);
  if (cJSON_IsString(username) && username->valuestring != nullptr) out.username = trim_copy(username->valuestring);
  if (cJSON_IsString(password) && password->valuestring != nullptr && password->valuestring[0] != '\0') {
    out.password = password->valuestring;
  }
  out.security = sec;
  out.auth_enabled = auth;
  out.from_name = name;
  return true;
}

bool save_smtp_settings_locked(const SmtpSettings &s) {
  bool ok = true;
  ok = setting_set_locked("smtp_host", s.host) && ok;
  ok = setting_set_locked("smtp_port", std::to_string(s.port)) && ok;
  ok = setting_set_locked("smtp_security", s.security) && ok;
  ok = setting_set_locked("smtp_auth_enabled", s.auth_enabled ? "true" : "false") && ok;
  ok = setting_set_locked("smtp_from_email", s.from_email) && ok;
  ok = setting_set_locked("smtp_from_name", s.from_name) && ok;
  if (!s.username.empty()) ok = setting_set_locked("smtp_username", s.username) && ok;
  if (!s.password.empty()) ok = setting_set_locked("smtp_password", s.password) && ok;
  return ok;
}

std::string smtp_moved_fields(const SmtpSettings &incoming, const SmtpSettings &stored) {
  std::vector<std::string> moved;
  if (incoming.host != stored.host) moved.push_back("smtp_host");
  if (incoming.port != stored.port) moved.push_back("smtp_port");
  if (incoming.security != stored.security) moved.push_back("smtp_security");
  std::string out;
  for (size_t i = 0; i < moved.size(); ++i) {
    if (i > 0) out += ", ";
    out += moved[i];
  }
  return out;
}

cJSON *smtp_settings_json(const SmtpSettings &s) {
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "smtp_host", s.host.c_str());
  cJSON_AddNumberToObject(obj, "smtp_port", s.port);
  if (s.username.empty()) {
    cJSON_AddNullToObject(obj, "smtp_username");
  } else {
    cJSON_AddStringToObject(obj, "smtp_username", s.username.c_str());
  }
  cJSON_AddNullToObject(obj, "smtp_password");
  cJSON_AddStringToObject(obj, "smtp_security", s.security.c_str());
  cJSON_AddBoolToObject(obj, "smtp_auth_enabled", s.auth_enabled);
  cJSON_AddStringToObject(obj, "smtp_from_email", s.from_email.c_str());
  cJSON_AddStringToObject(obj, "smtp_from_name", s.from_name.c_str());
  cJSON_AddNullToObject(obj, "smtp_use_tls");
  return obj;
}

// ---- SMTP transport (lwIP + mbedTLS) ---------------------------------------

int tls_bio_send(void *ctx, const unsigned char *buf, size_t len) {
  const int fd = *reinterpret_cast<const int *>(ctx);
  const int n = lwip_send(fd, buf, len, 0);
  if (n < 0) return -1;
  if (n == 0) return MBEDTLS_ERR_SSL_WANT_WRITE;
  return n;
}

int tls_bio_recv(void *ctx, unsigned char *buf, size_t len) {
  const int fd = *reinterpret_cast<const int *>(ctx);
  const int n = lwip_recv(fd, buf, len, 0);
  if (n == 0) return 0;
  if (n < 0) return -1;
  return n;
}

class SmtpConn {
 public:
  ~SmtpConn() { close(); }

  bool open(const std::string &host, int port) {
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port_s[16];
    std::snprintf(port_s, sizeof(port_s), "%d", port);
    struct addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), port_s, &hints, &res) != 0 || res == nullptr) return false;
    for (struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
      fd_ = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
      if (fd_ < 0) continue;
      if (connect(fd_, ai->ai_addr, ai->ai_addrlen) == 0) break;
      lwip_close(fd_);
      fd_ = -1;
    }
    freeaddrinfo(res);
    if (fd_ < 0) return false;
    struct timeval tv = {};
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return true;
  }

  void close() {
    if (tls_) {
      mbedtls_ssl_close_notify(&ssl_);
      mbedtls_ssl_free(&ssl_);
      mbedtls_ssl_config_free(&conf_);
      mbedtls_ctr_drbg_free(&ctr_drbg_);
      mbedtls_entropy_free(&entropy_);
      tls_ = false;
    }
    if (fd_ >= 0) {
      lwip_shutdown(fd_, SHUT_RDWR);
      lwip_close(fd_);
      fd_ = -1;
    }
  }

  bool start_tls(const std::string &host) {
    if (fd_ < 0 || tls_) return false;
    mbedtls_ssl_init(&ssl_);
    mbedtls_ssl_config_init(&conf_);
    mbedtls_entropy_init(&entropy_);
    mbedtls_ctr_drbg_init(&ctr_drbg_);
    static const unsigned char kPers[] = "bambuddy-smtp";
    if (mbedtls_ctr_drbg_seed(&ctr_drbg_, mbedtls_entropy_func, &entropy_, kPers, sizeof(kPers) - 1) != 0) {
      return false;
    }
    if (mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
      return false;
    }
    mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &ctr_drbg_);
    esp_crt_bundle_attach(&conf_);
    if (mbedtls_ssl_setup(&ssl_, &conf_) != 0) return false;
    mbedtls_ssl_set_hostname(&ssl_, host.c_str());
    mbedtls_ssl_set_bio(&ssl_, &fd_, tls_bio_send, tls_bio_recv, nullptr);
    int rc = 0;
    while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
      if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
    }
    tls_ = true;
    return true;
  }

  bool write_all(const std::string &data) {
    size_t off = 0;
    while (off < data.size()) {
      int n = 0;
      if (tls_) {
        n = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char *>(data.data() + off), data.size() - off);
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
      } else {
        n = lwip_send(fd_, data.data() + off, data.size() - off, 0);
      }
      if (n <= 0) return false;
      off += static_cast<size_t>(n);
    }
    return true;
  }

  bool read_line(std::string &line) {
    for (;;) {
      const size_t pos = rx_buf_.find('\n');
      if (pos != std::string::npos) {
        line = rx_buf_.substr(0, pos);
        rx_buf_.erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return true;
      }
      if (rx_buf_.size() > 16384) return false;
      if (!fill_rx()) return false;
    }
  }

  bool read_response(int &code, std::string *response = nullptr) {
    std::string all;
    code = 0;
    for (int i = 0; i < 128; ++i) {
      std::string line;
      if (!read_line(line)) return false;
      all += line;
      all += "\n";
      if (line.size() >= 3 && std::isdigit(static_cast<unsigned char>(line[0])) &&
          std::isdigit(static_cast<unsigned char>(line[1])) && std::isdigit(static_cast<unsigned char>(line[2]))) {
        code = std::atoi(line.substr(0, 3).c_str());
        if (line.size() == 3 || line[3] == ' ') break;
      }
    }
    if (response != nullptr) *response = all;
    return code != 0;
  }

  bool cmd(const std::string &line, int expect, std::string *response = nullptr) {
    if (!write_all(line + "\r\n")) return false;
    int code = 0;
    if (!read_response(code, response)) return false;
    return code == expect || (expect == 250 && (code == 251 || code == 252));
  }

 private:
  bool fill_rx() {
    char tmp[256];
    int n = 0;
    if (tls_) {
      n = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char *>(tmp), sizeof(tmp));
      if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) return true;
    } else {
      n = lwip_recv(fd_, tmp, sizeof(tmp), 0);
    }
    if (n <= 0) return false;
    rx_buf_.append(tmp, static_cast<size_t>(n));
    return true;
  }

  int fd_ = -1;
  bool tls_ = false;
  std::string rx_buf_;
  mbedtls_ssl_context ssl_;
  mbedtls_ssl_config conf_;
  mbedtls_entropy_context entropy_;
  mbedtls_ctr_drbg_context ctr_drbg_;
};

std::string sanitize_header_value(const std::string &value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) out += (c == '\r' || c == '\n') ? ' ' : c;
  return out;
}

std::string wrap76(const std::string &text) {
  std::string out;
  for (size_t i = 0; i < text.size(); i += 76) {
    out += text.substr(i, 76);
    out += "\r\n";
  }
  return out;
}

std::string b64_body(const std::string &text) {
  return wrap76(b64_encode(reinterpret_cast<const unsigned char *>(text.data()), text.size(), false, true));
}

std::string dot_stuff(const std::string &data) {
  std::string out;
  out.reserve(data.size() + data.size() / 32 + 8);
  bool line_start = true;
  for (char c : data) {
    if (line_start && c == '.') out.push_back('.');
    out.push_back(c);
    line_start = (c == '\n');
  }
  return out;
}

std::string build_mail_message(const SmtpSettings &s, const std::string &to, const std::string &subject,
                               const std::string &text_body, const std::string &html_body) {
  const std::string from_name = sanitize_header_value(s.from_name);
  const std::string from_email = sanitize_header_value(s.from_email);
  const std::string from_field = from_name.empty() ? ("<" + from_email + ">") : (from_name + " <" + from_email + ">");
  time_t now_t = static_cast<time_t>(now_utc());
  struct tm tmv = {};
  gmtime_r(&now_t, &tmv);
  char date_buf[64] = "";
  std::strftime(date_buf, sizeof(date_buf), "%a, %d %b %Y %H:%M:%S +0000", &tmv);
  const size_t at = from_email.find('@');
  const std::string domain = at != std::string::npos ? from_email.substr(at + 1) : "bambuddy.local";

  std::string msg;
  msg += "From: " + from_field + "\r\n";
  msg += "To: " + sanitize_header_value(to) + "\r\n";
  msg += "Subject: " + sanitize_header_value(subject) + "\r\n";
  msg += "Date: " + std::string(date_buf) + "\r\n";
  msg += "Message-ID: <" + random_hex(12) + "@" + domain + ">\r\n";
  msg += "MIME-Version: 1.0\r\n";
  if (html_body.empty()) {
    msg += "Content-Type: text/plain; charset=UTF-8\r\n";
    msg += "Content-Transfer-Encoding: base64\r\n\r\n";
    msg += b64_body(text_body);
  } else {
    const std::string boundary = "bambuddy-" + random_hex(12);
    msg += "Content-Type: multipart/alternative; boundary=\"" + boundary + "\"\r\n\r\n";
    msg += "--" + boundary + "\r\n";
    msg += "Content-Type: text/plain; charset=UTF-8\r\n";
    msg += "Content-Transfer-Encoding: base64\r\n\r\n";
    msg += b64_body(text_body);
    msg += "--" + boundary + "\r\n";
    msg += "Content-Type: text/html; charset=UTF-8\r\n";
    msg += "Content-Transfer-Encoding: base64\r\n\r\n";
    msg += b64_body(html_body);
    msg += "--" + boundary + "--\r\n";
  }
  if (msg.size() < 2 || msg.compare(msg.size() - 2, 2, "\r\n") != 0) msg += "\r\n";
  return msg;
}

bool send_email_smtp(const SmtpSettings &s, const std::string &to, const std::string &subject,
                     const std::string &text_body, const std::string &html_body) {
  if (!s.configured || s.host.empty() || to.empty() || s.from_email.empty()) return false;
  SmtpConn conn;
  if (!conn.open(s.host, s.port)) return false;
  int code = 0;
  if (!conn.read_response(code) || code != 220) return false;
  if (s.security == "ssl") {
    if (!conn.start_tls(s.host)) return false;
    if (!conn.cmd("EHLO bambuddy", 250)) return false;
  } else {
    if (!conn.cmd("EHLO bambuddy", 250)) return false;
    if (s.security == "starttls") {
      if (!conn.cmd("STARTTLS", 220)) return false;
      if (!conn.start_tls(s.host)) return false;
      if (!conn.cmd("EHLO bambuddy", 250)) return false;
    }
  }
  if (s.auth_enabled && !s.username.empty()) {
    if (!conn.cmd("AUTH LOGIN", 334)) return false;
    const std::string user_b64 =
        b64_encode(reinterpret_cast<const unsigned char *>(s.username.data()), s.username.size(), false, true);
    if (!conn.cmd(user_b64, 334)) return false;
    const std::string pass_b64 =
        b64_encode(reinterpret_cast<const unsigned char *>(s.password.data()), s.password.size(), false, true);
    if (!conn.cmd(pass_b64, 235)) return false;
  }
  if (!conn.cmd("MAIL FROM:<" + sanitize_header_value(s.from_email) + ">", 250)) return false;
  if (!conn.cmd("RCPT TO:<" + sanitize_header_value(to) + ">", 250)) return false;
  if (!conn.cmd("DATA", 354)) return false;
  const std::string message = build_mail_message(s, to, subject, text_body, html_body);
  if (!conn.write_all(dot_stuff(message) + ".\r\n")) return false;
  if (!conn.read_response(code) || code != 250) return false;
  conn.cmd("QUIT", 221);
  return true;
}

std::string reset_email_text(const std::string &username, const std::string &reset_url) {
  return "A password reset was requested for your BamBuddy account.\r\n\r\nUsername: " + username +
         "\r\n\r\nClick the link below to set a new password (valid for 1 hour):\r\n" + reset_url +
         "\r\n\r\nIf you did not request this reset, you can safely ignore this email.\r\n\r\nBest regards,\r\n"
         "BamBuddy Team\r\n";
}

std::string reset_email_html(const std::string &username, const std::string &reset_url) {
  return "<!DOCTYPE html><html><body style=\"font-family: Arial, sans-serif;\">"
         "<h1>Password Reset Request</h1><p>A password reset was requested for your BamBuddy account (<strong>" +
         username + "</strong>).</p><p>Click the button below to set a new password. This link is valid for "
         "<strong>1 hour</strong>.</p><p><a href=\"" + reset_url + "\">Reset Password</a></p></body></html>";
}

}  // namespace
}  // namespace bamauth

// ---- shared email-OTP helpers (bamauth namespace) --------------------------

namespace bamauth {

bool email_2fa_enabled_locked(int64_t user_id) {
  return setting_bool_locked(("user_" + std::to_string(user_id) + "_email_2fa_enabled").c_str(), false);
}

bool set_email_2fa_enabled_locked(int64_t user_id, bool enabled) {
  return setting_set_locked(("user_" + std::to_string(user_id) + "_email_2fa_enabled").c_str(),
                            enabled ? "true" : "false");
}

int verify_email_otp_locked(int64_t user_id, const std::string &code) {
  sqlite3 *db = bam_storage_db();
  if (db == nullptr) return 1;
  sqlite3_stmt *st = nullptr;
  const char *sql =
      "SELECT id, code_hash, attempts FROM user_otp_codes WHERE user_id = ?1 AND used = 0 "
      "AND expires_at > datetime('now') ORDER BY created_at DESC, id DESC LIMIT 1;";
  if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return 1;
  sqlite3_bind_int64(st, 1, user_id);
  int64_t id = 0;
  std::string hash;
  int attempts = 0;
  bool found = false;
  if (sqlite3_step(st) == SQLITE_ROW) {
    found = true;
    id = sqlite3_column_int64(st, 0);
    const unsigned char *h = sqlite3_column_text(st, 1);
    if (h != nullptr) hash.assign(reinterpret_cast<const char *>(h), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
    attempts = sqlite3_column_int(st, 2);
  }
  sqlite3_finalize(st);
  if (!found) return 1;
  if (attempts >= kEmailOtpMaxAttempts) {
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE user_otp_codes SET used = 1 WHERE id = ?1;", -1, &up, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(up, 1, id);
      sqlite3_step(up);
      sqlite3_finalize(up);
    }
    return 2;
  }
  if (!password_hash_verify(code, hash)) {
    sqlite3_stmt *up = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE user_otp_codes SET attempts = attempts + 1 WHERE id = ?1;", -1, &up,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(up, 1, id);
      sqlite3_step(up);
      sqlite3_finalize(up);
    }
    return 3;
  }
  sqlite3_stmt *up = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE user_otp_codes SET used = 1 WHERE id = ?1;", -1, &up, nullptr) == SQLITE_OK) {
    sqlite3_bind_int64(up, 1, id);
    sqlite3_step(up);
    sqlite3_finalize(up);
  }
  return 0;
}

}  // namespace bamauth

extern "C" {

cJSON *bam_auth_smtp_get_json(int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  SmtpSettings s;
  bool configured = false;
  {
    DbLock lock;
    configured = load_smtp_settings_locked(s);
  }
  if (!configured) {
    if (status != nullptr) *status = 200;
    return cJSON_CreateNull();
  }
  cJSON *obj = smtp_settings_json(s);
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_smtp_set_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  SmtpSettings incoming;
  if (!parse_smtp_payload(body, incoming)) return error_body(422, "Invalid request", status, nullptr, false);
  bool drop_password = false;
  std::string password_error;
  {
    DbLock lock;
    SmtpSettings stored;
    const bool has_stored = load_smtp_settings_locked(stored);
    if (has_stored && !stored.password.empty() && incoming.password.empty()) {
      const std::string moved = smtp_moved_fields(incoming, stored);
      if (!moved.empty() && incoming.auth_enabled) {
        password_error = "Enter the SMTP password again: " + moved + " changed";
      }
      drop_password = !moved.empty();
    }
    if (password_error.empty()) {
      if (!save_smtp_settings_locked(incoming)) {
        return error_body(500, "Failed to save SMTP settings", status, nullptr, false);
      }
      if (drop_password) setting_set_locked("smtp_password", "");
    }
  }
  if (!password_error.empty()) return error_body(400, password_error.c_str(), status, nullptr, false);
  cJSON *obj = cJSON_CreateObject();
  if (obj != nullptr) cJSON_AddStringToObject(obj, "message", "SMTP settings saved successfully");
  if (obj != nullptr && status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_smtp_test_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *recipient = cJSON_GetObjectItemCaseSensitive(body, "test_recipient");
  if (!cJSON_IsString(recipient) || recipient->valuestring == nullptr) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  const cJSON *smtp_j = cJSON_GetObjectItemCaseSensitive(body, "smtp");
  SmtpSettings effective;
  bool configured = false;
  std::string password_error;
  {
    DbLock lock;
    SmtpSettings stored;
    const bool has_stored = load_smtp_settings_locked(stored);
    if (!is_null_or_missing_j(smtp_j)) {
      if (!cJSON_IsObject(smtp_j)) return error_body(422, "Invalid request", status, nullptr, false);
      if (!parse_smtp_payload(smtp_j, effective)) {
        return error_body(422, "Invalid request", status, nullptr, false);
      }
      if (effective.auth_enabled && effective.password.empty() && has_stored && !stored.password.empty()) {
        const std::string moved = smtp_moved_fields(effective, stored);
        if (!moved.empty()) {
          password_error = "Enter the SMTP password again: " + moved + " changed";
        } else {
          effective.password = stored.password;
        }
      }
      configured = password_error.empty();
    } else if (has_stored) {
      effective = stored;
      configured = true;
    }
  }
  if (!password_error.empty()) {
    cJSON *obj = cJSON_CreateObject();
    if (obj == nullptr) return nullptr;
    cJSON_AddBoolToObject(obj, "success", false);
    cJSON_AddStringToObject(obj, "message", password_error.c_str());
    if (status != nullptr) *status = 200;
    return obj;
  }
  if (!configured) {
    cJSON *obj = cJSON_CreateObject();
    if (obj == nullptr) return nullptr;
    cJSON_AddBoolToObject(obj, "success", false);
    cJSON_AddStringToObject(obj, "message", "SMTP settings not configured. Save SMTP settings first.");
    if (status != nullptr) *status = 200;
    return obj;
  }
  const bool sent = send_email_smtp(
      effective, recipient->valuestring, "BamBuddy SMTP Test",
      "This is a test email from BamBuddy. If you received this, your SMTP settings are working correctly!",
      "<p>This is a test email from <strong>BamBuddy</strong>.</p>"
      "<p>If you received this, your SMTP settings are working correctly!</p>");
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddBoolToObject(obj, "success", sent);
  cJSON_AddStringToObject(obj, "message", sent ? "Test email sent successfully" : "Failed to send test email");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_advanced_toggle_json(const char *authorization, bool enable, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (!user.is_admin()) {
    return error_body(403, enable ? "Only admins can enable advanced authentication"
                                  : "Only admins can disable advanced authentication",
                      status, www_auth, false);
  }
  {
    DbLock lock;
    SmtpSettings settings;
    if (enable && !load_smtp_settings_locked(settings)) {
      return error_body(400, "SMTP settings must be configured before enabling advanced authentication", status,
                        www_auth, false);
    }
    if (!setting_set_locked("advanced_auth_enabled", enable ? "true" : "false")) {
      return error_body(500, enable ? "Failed to enable advanced authentication"
                                    : "Failed to disable advanced authentication",
                        status, www_auth, false);
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", enable ? "Advanced authentication enabled successfully"
                                                : "Advanced authentication disabled successfully");
  cJSON_AddBoolToObject(obj, "advanced_auth_enabled", enable);
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_forgot_password_json(const cJSON *body, const char *client_ip, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *email_j = cJSON_GetObjectItemCaseSensitive(body, "email");
  if (!cJSON_IsString(email_j) || email_j->valuestring == nullptr || std::strlen(email_j->valuestring) > 254) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  const std::string email = email_j->valuestring;
  SmtpSettings smtp;
  bool configured = false;
  bool send_reset = false;
  std::string to_email, username, reset_url;
  std::string ip_bucket = to_lower_ascii((client_ip != nullptr && client_ip[0] != '\0') ? client_ip : "unknown");
  {
    DbLock lock;
    if (!setting_bool_locked("local_login_enabled", true)) {
      return error_body(403, "Local login is disabled \xE2\x80\x94 use SSO instead.", status, nullptr, false);
    }
    if (!advanced_auth_enabled_locked()) {
      return error_body(400, "Advanced authentication is not enabled", status, nullptr, false);
    }
    const std::string identifier = to_lower_ascii(email);
    const std::string too_many = "Too many password reset requests. Please wait 15 minutes.";
    if (count_events_locked(identifier, kPwdResetSendEvent, kPwdResetWindowSeconds) >= kPwdResetMaxSends) {
      return error_body(429, too_many.c_str(), status, nullptr, false);
    }
    if (count_events_locked(ip_bucket, kPwdResetIpEvent, kPwdResetWindowSeconds) >= kPwdResetMaxIpSends) {
      return error_body(429, too_many.c_str(), status, nullptr, false);
    }
    record_event_locked(ip_bucket, kPwdResetIpEvent);
    if (!load_smtp_settings_locked(smtp)) {
      return error_body(500, "Email service is not configured", status, nullptr, false);
    }
    configured = true;
    UserRow user;
    if (load_user_by_email_locked(email, user) && user.is_active && user.auth_source != "ldap" &&
        user.auth_source != "oidc" && user.has_email && !user.email.empty()) {
      record_event_locked(identifier, kPwdResetSendEvent);
      const std::string token = issue_password_reset_token_locked(user.username);
      if (!token.empty()) {
        send_reset = true;
        username = user.username;
        to_email = user.email;
        reset_url = external_login_url_locked() + "#reset_token=" + token;
      }
    }
  }
  if (configured && send_reset) {
    const bool sent = send_email_smtp(smtp, to_email, "BamBuddy - Password Reset Request",
                                      reset_email_text(username, reset_url),
                                      reset_email_html(username, reset_url));
    if (!sent) {
      DbLock lock;
      exec_sql_locked("DELETE FROM auth_ephemeral_tokens WHERE token_type='password_reset' AND expires_at < "
                      "datetime('now');");
      // Remove only the token from the reset URL (never reveal delivery failure).
      const size_t marker = reset_url.find("#reset_token=");
      if (marker != std::string::npos) {
        const std::string token = reset_url.substr(marker + std::strlen("#reset_token="));
        sqlite3 *db = bam_storage_db();
        sqlite3_stmt *st = nullptr;
        if (db != nullptr &&
            sqlite3_prepare_v2(db, "DELETE FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'password_reset';",
                               -1, &st, nullptr) == SQLITE_OK) {
          sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
          sqlite3_step(st);
          sqlite3_finalize(st);
        }
      }
    }
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message",
                          "If the email address is associated with an account, a password reset email has been sent.");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_forgot_password_confirm_json(const cJSON *body, int *status) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, nullptr, false);
  const cJSON *token_j = cJSON_GetObjectItemCaseSensitive(body, "token");
  const cJSON *pw_j = cJSON_GetObjectItemCaseSensitive(body, "new_password");
  if (!cJSON_IsString(token_j) || token_j->valuestring == nullptr ||
      std::strlen(token_j->valuestring) > 128 || !cJSON_IsString(pw_j) || pw_j->valuestring == nullptr) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  const std::string token = token_j->valuestring;
  const std::string new_password = pw_j->valuestring;
  if (new_password.size() < 8 || new_password.size() > 256) {
    return error_body(422, "Invalid request", status, nullptr, false);
  }
  if (const char *problem = password_complexity_error(new_password)) {
    return error_body(422, problem, status, nullptr, false);
  }
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, nullptr, false);
    sqlite3_stmt *st = nullptr;
    std::string username, expires_at, created_at;
    bool found = false;
    const char *sel =
        "SELECT username, expires_at, created_at FROM auth_ephemeral_tokens "
        "WHERE token = ?1 AND token_type = 'password_reset' LIMIT 1;";
    if (sqlite3_prepare_v2(db, sel, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) {
        found = true;
        const unsigned char *u = sqlite3_column_text(st, 0);
        const unsigned char *e = sqlite3_column_text(st, 1);
        const unsigned char *c = sqlite3_column_text(st, 2);
        if (u != nullptr) username.assign(reinterpret_cast<const char *>(u), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
        if (e != nullptr) expires_at.assign(reinterpret_cast<const char *>(e), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
        if (c != nullptr) created_at.assign(reinterpret_cast<const char *>(c), static_cast<size_t>(sqlite3_column_bytes(st, 2)));
      }
      sqlite3_finalize(st);
    }
    if (!found) return error_body(400, "Invalid or expired password reset token", status, nullptr, false);
    // Single-use: consume the token before validating it like upstream.
    if (sqlite3_prepare_v2(db,
                           "DELETE FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'password_reset';", -1,
                           &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    int64_t expires_epoch = 0;
    if (!parse_sqlite_datetime_utc(expires_at.c_str(), &expires_epoch) || expires_epoch < now_utc() ||
        token_outlived_session_locked(username, created_at)) {
      return error_body(400, "Invalid or expired password reset token", status, nullptr, false);
    }
    UserRow user;
    if (!load_user_by_username_locked(username, user) || !user.is_active || user.auth_source == "ldap" ||
        user.auth_source == "oidc") {
      return error_body(400, "Invalid or expired password reset token", status, nullptr, false);
    }
    const std::string hash = password_hash_create(new_password);
    const std::string changed = format_sqlite_datetime_utc(now_utc());
    const char *upd =
        "UPDATE users SET password_hash = ?1, password_changed_at = ?2, updated_at = CURRENT_TIMESTAMP "
        "WHERE username = ?3;";
    if (sqlite3_prepare_v2(db, upd, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Password reset failed", status, nullptr, false);
    }
    sqlite3_bind_text(st, 1, hash.c_str(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, changed.c_str(), static_cast<int>(changed.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, username.c_str(), static_cast<int>(username.size()), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Password reset failed", status, nullptr, false);
    drop_pending_tokens_locked(username);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Password has been reset successfully.");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_reset_password_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow admin;
  if (cJSON *err = require_jwt_user_json(authorization, admin, status, www_auth)) return err;
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *uid_j = cJSON_GetObjectItemCaseSensitive(body, "user_id");
  if (!cJSON_IsNumber(uid_j) || uid_j->valuedouble != std::floor(uid_j->valuedouble)) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  if (!admin.is_admin()) return error_body(403, "Only admins can reset user passwords", status, www_auth, false);
  const int64_t user_id = static_cast<int64_t>(uid_j->valuedouble);
  SmtpSettings smtp;
  std::string target_email, target_username, reset_url;
  {
    DbLock lock;
    if (!advanced_auth_enabled_locked()) {
      return error_body(400, "Advanced authentication is not enabled", status, www_auth, false);
    }
    if (!load_smtp_settings_locked(smtp)) {
      return error_body(500, "Email service is not configured", status, www_auth, false);
    }
    UserRow target;
    if (!load_user_by_id_locked(user_id, target)) {
      return error_body(404, "User not found", status, www_auth, false);
    }
    if (target.auth_source == "ldap" || target.auth_source == "oidc") {
      return error_body(400,
                        "Cannot reset password for LDAP/OIDC users \xE2\x80\x94 authentication is managed by their "
                        "provider",
                        status, www_auth, false);
    }
    if (!target.has_email || target.email.empty()) {
      return error_body(400, "User does not have an email address configured", status, www_auth, false);
    }
    const std::string token = issue_password_reset_token_locked(target.username);
    if (token.empty()) return error_body(500, "Failed to send password reset link. Check server logs.", status,
                                         www_auth, false);
    target_email = target.email;
    target_username = target.username;
    reset_url = external_login_url_locked() + "#reset_token=" + token;
  }
  const bool sent = send_email_smtp(smtp, target_email, "BamBuddy - Password Reset Request",
                                    reset_email_text(target_username, reset_url),
                                    reset_email_html(target_username, reset_url));
  if (!sent) {
    {
      DbLock lock;
      sqlite3 *db = bam_storage_db();
      sqlite3_stmt *st = nullptr;
      const size_t marker = reset_url.find("#reset_token=");
      if (db != nullptr && marker != std::string::npos &&
          sqlite3_prepare_v2(db,
                             "DELETE FROM auth_ephemeral_tokens WHERE token = ?1 AND token_type = 'password_reset';",
                             -1, &st, nullptr) == SQLITE_OK) {
        const std::string token = reset_url.substr(marker + std::strlen("#reset_token="));
        sqlite3_bind_text(st, 1, token.c_str(), static_cast<int>(token.size()), SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
    }
    return error_body(500, "Failed to send password reset link. Check server logs.", status, www_auth, false);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", ("Password reset link sent to " + target_email).c_str());
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_email_enable_json(const char *authorization, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  const std::string bucket = to_lower_ascii(user.username);
  SmtpSettings smtp;
  std::string code, setup_token, to_email;
  {
    DbLock lock;
    if (count_events_locked(bucket, kEmailSendEvent, kEmailOtpSendWindowSeconds) >= kEmailOtpMaxSends) {
      return error_body(429, "Too many OTP email requests. Please wait 10 minutes.", status, www_auth, false);
    }
    if (!user.has_email || user.email.empty()) {
      return error_body(400, "You must have an email address configured to enable email OTP 2FA", status, www_auth,
                        false);
    }
    if (!load_smtp_settings_locked(smtp)) {
      return error_body(500, "Email service is not configured", status, www_auth, false);
    }
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "DELETE FROM auth_ephemeral_tokens WHERE token_type='email_otp_setup' AND username=?1;",
                           -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, user.username.c_str(), static_cast<int>(user.username.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    code = generate_otp_code();
    const std::string hash = password_hash_create(code);
    setup_token = random_token_urlsafe(32);
    const std::string expires = format_sqlite_datetime_utc(now_utc() + kEmailOtpTtlSeconds);
    const char *ins =
        "INSERT INTO auth_ephemeral_tokens (token, token_type, username, nonce, expires_at, created_at) "
        "VALUES (?1, 'email_otp_setup', ?2, ?3, ?4, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, ins, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Email OTP setup failed", status, www_auth, false);
    }
    sqlite3_bind_text(st, 1, setup_token.c_str(), static_cast<int>(setup_token.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, user.username.c_str(), static_cast<int>(user.username.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, hash.c_str(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Email OTP setup failed", status, www_auth, false);
    to_email = user.email;
  }
  const std::string subject = "Verify your Bambuddy email address for 2FA";
  const std::string text =
      "Your Bambuddy email 2FA setup code is: " + code +
      "\r\n\r\nEnter this code to confirm email-based two-factor authentication.\r\nThe code expires in 10 minutes.";
  const std::string html = "<p>To enable <strong>email-based two-factor authentication</strong> on your Bambuddy "
                           "account, enter the code below:</p><h2 style=\"letter-spacing:4px\">" +
                           code +
                           "</h2><p>The code expires in <strong>10 minutes</strong>. If you did not request this, "
                           "you can safely ignore this email.</p>";
  const bool sent = send_email_smtp(smtp, to_email, subject, text, html);
  if (!sent) {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (db != nullptr &&
        sqlite3_prepare_v2(db, "DELETE FROM auth_ephemeral_tokens WHERE token = ?1;", -1, &st, nullptr) ==
            SQLITE_OK) {
      sqlite3_bind_text(st, 1, setup_token.c_str(), static_cast<int>(setup_token.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    return error_body(500, "Failed to send verification email", status, www_auth, false);
  }
  {
    DbLock lock;
    record_event_locked(bucket, kEmailSendEvent);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Verification code sent to your email address");
  cJSON_AddStringToObject(obj, "setup_token", setup_token.c_str());
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_email_enable_confirm_json(const char *authorization, const cJSON *body, int *status,
                                              bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *token_j = cJSON_GetObjectItemCaseSensitive(body, "setup_token");
  const cJSON *code_j = cJSON_GetObjectItemCaseSensitive(body, "code");
  if (!cJSON_IsString(token_j) || token_j->valuestring == nullptr || std::strlen(token_j->valuestring) > 128 ||
      !cJSON_IsString(code_j) || code_j->valuestring == nullptr) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string setup_token = token_j->valuestring;
  const std::string code = trim_copy(code_j->valuestring);
  if (code.size() != 6 ||
      !std::all_of(code.begin(), code.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string bucket = to_lower_ascii(user.username);
  {
    DbLock lock;
    if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
      return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
    }
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
    sqlite3_stmt *st = nullptr;
    std::string nonce, created_at;
    bool found = false;
    const char *sel =
        "SELECT nonce, created_at FROM auth_ephemeral_tokens WHERE token=?1 AND token_type='email_otp_setup' "
        "AND username=?2 AND expires_at > datetime('now') LIMIT 1;";
    if (sqlite3_prepare_v2(db, sel, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, setup_token.c_str(), static_cast<int>(setup_token.size()), SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, user.username.c_str(), static_cast<int>(user.username.size()), SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) {
        found = true;
        const unsigned char *n = sqlite3_column_text(st, 0);
        const unsigned char *c = sqlite3_column_text(st, 1);
        if (n != nullptr) nonce.assign(reinterpret_cast<const char *>(n), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
        if (c != nullptr) created_at.assign(reinterpret_cast<const char *>(c), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
      }
      sqlite3_finalize(st);
    }
    if (!found || token_outlived_session_locked(user.username, created_at)) {
      return error_body(400, "Invalid or expired setup token", status, www_auth, false);
    }
    if (!password_hash_verify(code, nonce)) {
      record_rate_limit_locked(bucket, kTwoFaEvent);
      return error_body(400, "Invalid verification code", status, www_auth, false);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM auth_ephemeral_tokens WHERE token = ?1;", -1, &st, nullptr) ==
        SQLITE_OK) {
      sqlite3_bind_text(st, 1, setup_token.c_str(), static_cast<int>(setup_token.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    clear_rate_limit_events_locked(bucket, kTwoFaEvent);
    set_email_2fa_enabled_locked(user.id, true);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Email OTP 2FA enabled");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_email_disable_json(const char *authorization, const cJSON *body, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  UserRow user;
  if (cJSON *err = require_jwt_user_json(authorization, user, status, www_auth)) return err;
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *pw_j = cJSON_GetObjectItemCaseSensitive(body, "password");
  if (!cJSON_IsString(pw_j) || pw_j->valuestring == nullptr || std::strlen(pw_j->valuestring) > 256) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string bucket = to_lower_ascii(user.username);
  {
    DbLock lock;
    if (rate_limited_locked(bucket, kTwoFaEvent, kMaxPasswordChangeAttempts)) {
      return error_body(429, "Too many failed attempts. Please try again later.", status, www_auth, false);
    }
    if (user.has_password_hash && !user.password_hash.empty() &&
        !password_hash_verify(pw_j->valuestring, user.password_hash)) {
      record_rate_limit_locked(bucket, kTwoFaEvent);
      return error_body(401, "Invalid password", status, www_auth, false);
    }
    set_email_2fa_enabled_locked(user.id, false);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Email OTP 2FA disabled");
  if (status != nullptr) *status = 200;
  return obj;
}

cJSON *bam_auth_2fa_email_send_json(const cJSON *body, const char *challenge_cookie, int *status, bool *www_auth) {
  using namespace bamauth;
  if (status != nullptr) *status = 500;
  if (www_auth != nullptr) *www_auth = false;
  if (!s_initialized) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
  if (body == nullptr || !cJSON_IsObject(body)) return error_body(422, "Invalid request", status, www_auth, false);
  const cJSON *token_j = cJSON_GetObjectItemCaseSensitive(body, "pre_auth_token");
  if (!cJSON_IsString(token_j) || token_j->valuestring == nullptr || token_j->valuestring[0] == '\0' ||
      std::strlen(token_j->valuestring) > 128) {
    return error_body(422, "Invalid request", status, www_auth, false);
  }
  const std::string pre_token = token_j->valuestring;
  const std::string challenge = challenge_cookie != nullptr ? challenge_cookie : "";
  SmtpSettings smtp;
  std::string username, stored_challenge, to_email, code;
  int64_t inserted_otp_id = 0;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
    sqlite3_stmt *st = nullptr;
    std::string created_at;
    bool found = false;
    bool has_challenge = false;
    const char *sel =
        "SELECT username, challenge_id, created_at FROM auth_ephemeral_tokens WHERE token=?1 "
        "AND token_type='pre_auth' AND expires_at > datetime('now') LIMIT 1;";
    if (sqlite3_prepare_v2(db, sel, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, pre_token.c_str(), static_cast<int>(pre_token.size()), SQLITE_TRANSIENT);
      if (sqlite3_step(st) == SQLITE_ROW) {
        found = true;
        const unsigned char *u = sqlite3_column_text(st, 0);
        if (u != nullptr) username.assign(reinterpret_cast<const char *>(u), static_cast<size_t>(sqlite3_column_bytes(st, 0)));
        if (sqlite3_column_type(st, 1) != SQLITE_NULL) {
          has_challenge = true;
          const unsigned char *c = sqlite3_column_text(st, 1);
          if (c != nullptr) stored_challenge.assign(reinterpret_cast<const char *>(c), static_cast<size_t>(sqlite3_column_bytes(st, 1)));
        }
        const unsigned char *c = sqlite3_column_text(st, 2);
        if (c != nullptr) created_at.assign(reinterpret_cast<const char *>(c), static_cast<size_t>(sqlite3_column_bytes(st, 2)));
      }
      sqlite3_finalize(st);
    }
    if (!found) return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    if (has_challenge && stored_challenge != challenge) {
      return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    }
    UserRow user;
    if (username.empty() || token_outlived_session_locked(username, created_at)) {
      return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    }
    const std::string bucket = to_lower_ascii(username);
    if (count_events_locked(bucket, kEmailSendEvent, kEmailOtpSendWindowSeconds) >= kEmailOtpMaxSends) {
      return error_body(429, "Too many OTP email requests. Please wait 10 minutes.", status, www_auth, false);
    }
    if (!load_user_by_username_locked(username, user) || !user.is_active) {
      return error_body(401, "User not found or inactive", status, www_auth, false);
    }
    if (!user.has_email || user.email.empty()) {
      return error_body(400, "User has no email address configured", status, www_auth, false);
    }
    if (!load_smtp_settings_locked(smtp)) {
      return error_body(500, "Email service is not configured", status, www_auth, false);
    }
    if (sqlite3_prepare_v2(db, "UPDATE user_otp_codes SET used = 1 WHERE user_id = ?1 AND used = 0;", -1, &st,
                           nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, user.id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    code = generate_otp_code();
    const std::string hash = password_hash_create(code);
    const std::string expires = format_sqlite_datetime_utc(now_utc() + kEmailOtpTtlSeconds);
    const char *ins =
        "INSERT INTO user_otp_codes (user_id, code_hash, attempts, used, expires_at, created_at) "
        "VALUES (?1, ?2, 0, 0, ?3, CURRENT_TIMESTAMP);";
    if (sqlite3_prepare_v2(db, ins, -1, &st, nullptr) != SQLITE_OK) {
      return error_body(500, "Failed to send OTP email", status, www_auth, false);
    }
    sqlite3_bind_int64(st, 1, user.id);
    sqlite3_bind_text(st, 2, hash.c_str(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, expires.c_str(), static_cast<int>(expires.size()), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok) return error_body(500, "Failed to send OTP email", status, www_auth, false);
    inserted_otp_id = sqlite3_last_insert_rowid(db);
    to_email = user.email;
  }
  const std::string subject = "Your Bambuddy verification code";
  const std::string text = "Your Bambuddy login code is: " + code +
                           "\r\n\r\nThis code expires in 10 minutes and can only be used once.";
  const std::string html = "<p>Your <strong>Bambuddy</strong> login verification code is:</p>"
                           "<h2 style=\"letter-spacing:4px\">" +
                           code +
                           "</h2><p>This code expires in <strong>10 minutes</strong> and can only be used once.</p>"
                           "<p>If you did not request this code, you can safely ignore this email.</p>";
  if (!send_email_smtp(smtp, to_email, subject, text, html)) {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    sqlite3_stmt *st = nullptr;
    if (db != nullptr && inserted_otp_id > 0 &&
        sqlite3_prepare_v2(db, "DELETE FROM user_otp_codes WHERE id = ?1;", -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_int64(st, 1, inserted_otp_id);
      sqlite3_step(st);
      sqlite3_finalize(st);
    }
    return error_body(500, "Failed to send OTP email", status, www_auth, false);
  }
  std::string fresh_token;
  {
    DbLock lock;
    sqlite3 *db = bam_storage_db();
    if (db == nullptr) return error_body(503, kStorageNotReadyDetail, status, www_auth, false);
    record_event_locked(to_lower_ascii(username), kEmailSendEvent);
    sqlite3_stmt *st = nullptr;
    const char *del =
        "DELETE FROM auth_ephemeral_tokens WHERE token=?1 AND token_type='pre_auth' "
        "AND expires_at > datetime('now') AND (challenge_id IS NULL OR challenge_id = ?2);";
    int changes = 0;
    if (sqlite3_prepare_v2(db, del, -1, &st, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, pre_token.c_str(), static_cast<int>(pre_token.size()), SQLITE_TRANSIENT);
      sqlite3_bind_text(st, 2, challenge.c_str(), static_cast<int>(challenge.size()), SQLITE_TRANSIENT);
      sqlite3_step(st);
      sqlite3_finalize(st);
      changes = sqlite3_changes(db);
    }
    if (changes != 1) return error_body(401, "Invalid or expired pre-auth token", status, www_auth, false);
    fresh_token = create_pre_auth_token_locked(username, stored_challenge);
    if (fresh_token.empty()) return error_body(500, "Could not create pre-auth token", status, www_auth, false);
  }
  cJSON *obj = cJSON_CreateObject();
  if (obj == nullptr) return nullptr;
  cJSON_AddStringToObject(obj, "message", "Code sent to your email address");
  cJSON_AddStringToObject(obj, "pre_auth_token", fresh_token.c_str());
  if (status != nullptr) *status = 200;
  return obj;
}

}  // extern "C"

namespace bamauth {

bool send_email_config_impl(const char *smtp_host, int smtp_port, const char *security, bool auth_enabled,
                            const char *username, const char *password, const char *from_email,
                            const char *from_name, const char *to_email, const char *subject,
                            const char *text_body, const char *html_body) {
  SmtpSettings s;
  s.configured = true;
  s.host = smtp_host != nullptr ? smtp_host : "";
  s.port = smtp_port;
  s.security = security != nullptr && security[0] != '\0' ? security : "starttls";
  if (s.security != "starttls" && s.security != "ssl" && s.security != "none") s.security = "starttls";
  s.auth_enabled = auth_enabled;
  s.username = username != nullptr ? username : "";
  s.password = password != nullptr ? password : "";
  s.from_email = from_email != nullptr ? from_email : "";
  s.from_name = from_name != nullptr && from_name[0] != '\0' ? from_name : "Bambuddy";
  return send_email_smtp(s, to_email != nullptr ? to_email : "", subject != nullptr ? subject : "",
                         text_body != nullptr ? text_body : "", html_body != nullptr ? html_body : "");
}

void sweep_prune_impl() {
  if (!s_initialized) return;
  DbLock lock;
  exec_sql_locked("DELETE FROM auth_ephemeral_tokens WHERE expires_at < datetime('now');");
  exec_sql_locked("DELETE FROM auth_rate_limit_events WHERE occurred_at < datetime('now', '-1 day');");
  exec_sql_locked("DELETE FROM user_otp_codes WHERE expires_at < datetime('now', '-1 day');");
}

}  // namespace bamauth

extern "C" {

bool bam_auth_send_email_config(const char *smtp_host, int smtp_port, const char *security, bool auth_enabled,
                               const char *username, const char *password, const char *from_email,
                               const char *from_name, const char *to_email, const char *subject,
                               const char *text_body, const char *html_body) {
  return bamauth::send_email_config_impl(smtp_host, smtp_port, security, auth_enabled, username, password,
                                         from_email, from_name, to_email, subject, text_body, html_body);
}

void bam_auth_sweep_prune(void) { bamauth::sweep_prune_impl(); }

}  // extern "C"
