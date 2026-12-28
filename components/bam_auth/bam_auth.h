#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Phase-1b auth core: upstream-compatible users/groups/auth tables in the
// SD-card SQLite database, passlib-format pbkdf2_sha256 password hashes,
// HS256 JWTs with jti revocation, login rate limiting and clock-floor
// handling (see docs/AUTH.md).
//
// Endpoint helpers return a new cJSON response body (caller deletes it) and
// write the HTTP status code they should be sent with. `*www_auth` is set when
// the response should carry `WWW-Authenticate: Bearer`.

// Initialize/auth tables + seed default system groups + load/generate the JWT
// secret from <data_dir>/.jwt_secret + restore the persisted clock floor.
// Call after bam_storage_init() succeeded (needs an open database).
esp_err_t bam_auth_init(const char *data_dir);
bool bam_auth_initialized(void);

// Persist the current wall-clock time as the new clock floor (called after an
// SNTP time sync so the board keeps roughly correct time across power loss).
void bam_auth_persist_clock(void);

// GET /api/v1/auth/status (public)
cJSON *bam_auth_status_json(void);

// SPA compatibility defaults (public): advanced-auth status flags and LDAP
// enabled/configured flags read from the settings table (no SMTP/LDAP/OIDC
// login flow is implemented on the P4).
cJSON *bam_auth_advanced_status_json(void);
cJSON *bam_auth_ldap_status_json(void);
// POST /api/v1/printers/camera/stream-token: opaque 60-minute token stored in
// auth_ephemeral_tokens (camera stream routes themselves remain deferred).
bool bam_auth_create_camera_stream_token(char *token_out, size_t token_len);

// POST /api/v1/auth/setup
cJSON *bam_auth_setup_json(const cJSON *request, int *status);

// POST /api/v1/auth/login. `client_ip` is used for the per-IP rate-limit bucket.
cJSON *bam_auth_login_json(const cJSON *request, const char *client_ip, int *status, bool *www_auth);

// Same as bam_auth_login_json, but when the account has TOTP enabled it binds
// the pre-auth token to a fresh challenge id and returns it in `challenge_out`
// (caller sends `Set-Cookie: 2fa_challenge=<value>; HttpOnly; Path=/api/v1/auth/2fa;
// Max-Age=300; SameSite=Lax`). Pass challenge_out=NULL for no cookie binding.
cJSON *bam_auth_login_2fa_json(const cJSON *request, const char *client_ip, int *status, bool *www_auth,
                               char *challenge_out, size_t challenge_len);

// ---- /api/v1/auth/2fa/* (TOTP subset, Phase 1d; JWT required) --------------
cJSON *bam_auth_2fa_status_json(const char *authorization, int *status, bool *www_auth);
cJSON *bam_auth_2fa_totp_setup_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);
cJSON *bam_auth_2fa_totp_enable_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);
cJSON *bam_auth_2fa_totp_disable_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);
cJSON *bam_auth_2fa_totp_regenerate_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);
// POST /api/v1/auth/2fa/verify: exchanges a pre-auth token + TOTP/backup code
// for a full access token. `challenge_cookie` is the value of the 2fa_challenge
// cookie (empty when absent).
cJSON *bam_auth_2fa_verify_json(const cJSON *body, const char *challenge_cookie, int *status, bool *www_auth);

// ---- Phase-1e rest: SMTP, advanced auth, password reset, email OTP ---------
// Router-level permission gates live in main/http_api.cpp (settings:read for
// GET /auth/smtp, settings:update + admin for SMTP writes/tests, settings:update
// for /auth/encryption-status), matching upstream auth.py dependencies.
cJSON *bam_auth_smtp_get_json(int *status);
cJSON *bam_auth_smtp_set_json(const cJSON *body, int *status);
cJSON *bam_auth_smtp_test_json(const cJSON *body, int *status);
cJSON *bam_auth_advanced_toggle_json(const char *authorization, bool enable, int *status, bool *www_auth);
cJSON *bam_auth_encryption_status_json(int *status);
cJSON *bam_auth_forgot_password_json(const cJSON *body, const char *client_ip, int *status);
cJSON *bam_auth_forgot_password_confirm_json(const cJSON *body, int *status);
cJSON *bam_auth_reset_password_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);
cJSON *bam_auth_2fa_email_enable_json(const char *authorization, int *status, bool *www_auth);
cJSON *bam_auth_2fa_email_enable_confirm_json(const char *authorization, const cJSON *body, int *status,
                                              bool *www_auth);
cJSON *bam_auth_2fa_email_disable_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);
cJSON *bam_auth_2fa_email_send_json(const cJSON *body, const char *challenge_cookie, int *status, bool *www_auth);
// Sends a mail through an explicit SMTP config (notification provider "email").
bool bam_auth_send_email_config(const char *smtp_host, int smtp_port, const char *security, bool auth_enabled,
                               const char *username, const char *password, const char *from_email,
                               const char *from_name, const char *to_email, const char *subject,
                               const char *text_body, const char *html_body);
// Prunes expired auth tokens/rate-limit events/OTP codes (background sweeper).
void bam_auth_sweep_prune(void);

// ---- Phase-1e rest: OIDC providers, LDAP test/search, long-lived tokens ----
cJSON *bam_auth_oidc_public_providers_json(int *status);
cJSON *bam_auth_oidc_all_providers_json(int *status);
cJSON *bam_auth_oidc_provider_create_json(const cJSON *body, int *status);
cJSON *bam_auth_oidc_provider_update_json(int64_t provider_id, const cJSON *body, int *status);
cJSON *bam_auth_oidc_provider_delete_json(int64_t provider_id, int *status);
cJSON *bam_auth_oidc_links_json(const char *authorization, int *status, bool *www_auth);
cJSON *bam_auth_oidc_link_remove_json(const char *authorization, int64_t provider_id, int *status, bool *www_auth);
cJSON *bam_auth_ldap_test_json(const cJSON *body, int *status);
cJSON *bam_auth_ldap_search_json(const char *q, int *status);
cJSON *bam_auth_ldap_provision_json(const cJSON *body, int *status);
// Verifies an unrevoked, unexpired bblt_ token with one of the accepted scopes.
bool bam_auth_verify_long_lived_token(const char *token, const char *const *scopes, size_t scope_count,
                                      int64_t *user_id_out);

// GET /api/v1/auth/me. `authorization` is the raw header value ("Bearer ..."),
// `x_api_key` the optional X-API-Key header.
cJSON *bam_auth_me_json(const char *authorization, const char *x_api_key, int *status, bool *www_auth);

// POST /api/v1/auth/logout (revokes the presented JWT's jti; idempotent)
cJSON *bam_auth_logout_json(const char *authorization, int *status);

// POST /api/v1/auth/disable (admin JWT required)
cJSON *bam_auth_disable_json(const char *authorization, int *status, bool *www_auth);

// DELETE /api/v1/auth/2fa/admin/{user_id}: body optional {"admin_password": "..."}.
// Admin JWT (users:update + admin role); re-auth with the admin's own local
// password when one exists; deletes the target's TOTP record, bumps
// password_changed_at and drops the target's ephemeral tokens.
cJSON *bam_auth_2fa_admin_disable_json(const char *authorization, int64_t user_id, const cJSON *body, int *status,
                                       bool *www_auth);

// ---- Phase 1e: opaque websocket/media tokens (POST /api/v1/auth/ws-token,
// /auth/media-token). Tokens live in auth_ephemeral_tokens for 60 minutes and
// are reusable; verification helpers are for the Phase-2c WS/media routes. ----
cJSON *bam_auth_ws_token_json(const char *authorization, const char *x_api_key, int *status, bool *www_auth);
cJSON *bam_auth_media_token_json(const char *authorization, const char *x_api_key, int *status, bool *www_auth);
// Verifies an unexpired, non-outlived token; fills username ("" for API-key /
// auth-off tokens) and api_key_id (0 when not minted by an API key).
bool bam_auth_verify_ws_token(const char *token, char *username_out, size_t username_len, int64_t *api_key_id_out);
bool bam_auth_verify_media_token(const char *token, char *username_out, size_t username_len);
// Whether a verified WS token's principal still holds websocket:connect.
bool bam_auth_ws_principal_may_connect(const char *username, int64_t api_key_id);
// Whether auth is enabled; fail-closed (true) when auth storage is not ready.
bool bam_auth_auth_enabled(void);
// Media-token ownership gate (mirrors upstream require_media_token_ownership):
// resolves a `?token=` media token to an active local user and reports whether
// that user holds all_perm (read_all=true) or only own_perm (read_all=false,
// user_id set). Returns 0 on success, 401 for an invalid/expired/API-key token
// or missing/inactive user, 403 when the user holds neither permission.
int bam_auth_media_token_access(const char *token, const char *all_perm, const char *own_perm,
                                int64_t *user_id_out, bool *read_all_out);

// ---- Slicer download tokens (5 minutes, resource-bound "<type>:<id>") ------
// Mirrors upstream core/auth.py create_slicer_download_token /
// verify_slicer_download_token (auth_ephemeral_tokens.token_type=
// 'slicer_download', nonce=resource key). The download routes redeem them with
// single_use=false so a slicer may retry/resume within the TTL.
bool bam_auth_create_slicer_token(const char *resource_type, int64_t resource_id, char *token_out,
                                  size_t token_len);
bool bam_auth_verify_slicer_token(const char *token, const char *resource_type, int64_t resource_id,
                                  bool single_use);

// ---- Phase-1c permission gate (mirrors upstream RequireAdminIfAuthEnabled /
// RequirePermissionIfAuthEnabled / RequireAnyPermissionIfAuthEnabled) -------
typedef struct {
  bool auth_enabled;
  bool via_api_key;
  bool via_jwt;
  bool has_user;
  int64_t user_id;
  char username[100];
  bool is_admin;
  bool has_api_key;
  int64_t api_key_id;
} bam_auth_caller_t;

// require_notification_send: JWT users need notifications:update; API keys need
// can_send_notifications plus owner notifications:update (upstream core/auth.py).
bool bam_auth_authorize_notification_send(const char *authorization, const char *x_api_key,
                                          bam_auth_caller_t *caller_out, int *status, bool *www_auth,
                                          char *detail, size_t detail_len);

// Returns true when the request may proceed. On false, *status/*www_auth/detail
// describe the HTTP error to send. With auth disabled everything is allowed
// and the caller has auth_enabled=false.
bool bam_auth_authorize(const char *authorization, const char *x_api_key,
                        const char *const *permissions, size_t permission_count,
                        bool require_any, bool require_admin,
                        bam_auth_caller_t *caller, int *status, bool *www_auth,
                        char *detail, size_t detail_len);

// Long-lived camera tokens (user-owned bblt_ tokens; see services/long_lived_tokens.py).
cJSON *bam_auth_tokens_create_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);
cJSON *bam_auth_tokens_list_json(const bam_auth_caller_t *caller, bool has_user_id, int64_t user_id, int *status);
cJSON *bam_auth_tokens_all_json(const bam_auth_caller_t *caller, int *status);
cJSON *bam_auth_token_revoke_json(const bam_auth_caller_t *caller, int64_t token_id, int *status);

// ---- /api/v1/api-keys (gated by api_keys:* permissions) --------------------
// Return a new cJSON body plus *status (200/201/204 error). A 204 result has a
// NULL body; the HTTP layer must send an empty response then.
cJSON *bam_api_keys_list_json(int *status);
cJSON *bam_api_keys_create_json(const bam_auth_caller_t *caller, const cJSON *body, int *status);
cJSON *bam_api_keys_get_json(int64_t key_id, int *status);
cJSON *bam_api_keys_update_json(int64_t key_id, const cJSON *body, int *status);
cJSON *bam_api_keys_delete_json(int64_t key_id, int *status);

// ---- /api/v1/users (users:* permissions; writes also require admin) --------
cJSON *bam_users_list_json(bool slim, int *status);
cJSON *bam_users_get_json(int64_t user_id, int *status);
cJSON *bam_users_create_json(const cJSON *body, int *status);
cJSON *bam_users_update_json(int64_t user_id, const cJSON *body, int *status);
cJSON *bam_users_delete_json(const bam_auth_caller_t *caller, int64_t user_id, int *status);
// POST /api/v1/users/me/change-password: verifies the Bearer JWT itself (also
// when auth is disabled, like upstream get_current_user_optional) and revokes
// the presented token on success.
cJSON *bam_users_change_password_json(const char *authorization, const cJSON *body, int *status, bool *www_auth);

// ---- /api/v1/groups (groups:* permissions; writes also require admin) ------
cJSON *bam_groups_permissions_json(int *status);
cJSON *bam_groups_list_json(int *status);
cJSON *bam_groups_create_json(const cJSON *body, int *status);
cJSON *bam_groups_get_json(int64_t group_id, int *status);
cJSON *bam_groups_update_json(int64_t group_id, const cJSON *body, int *status);
cJSON *bam_groups_delete_json(int64_t group_id, int *status);
cJSON *bam_groups_add_user_json(int64_t group_id, int64_t user_id, int *status);
cJSON *bam_groups_remove_user_json(int64_t group_id, int64_t user_id, int *status);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <vector>
// Printer scope (#1727). `unrestricted` is true when the caller reaches every
// printer; otherwise `ids` holds the sorted allowed printer ids (empty = none).
// The `_locked` variant expects the bam_storage mutex to be held already.
bool bam_auth_printer_scope_ids_locked(const bam_auth_caller_t *caller, bool *unrestricted,
                                       std::vector<int64_t> *ids);
bool bam_auth_printer_scope_ids(const bam_auth_caller_t *caller, bool *unrestricted,
                                std::vector<int64_t> *ids);
bool bam_auth_caller_has_permission(const bam_auth_caller_t *caller, const char *permission);
// Printer scope for a token principal (username for JWT tokens; api_key_id > 0
// for API-key tokens). Fail-closed for missing/inactive principals.
bool bam_auth_printer_scope_ids_for_principal(const char *username, int64_t api_key_id, bool *unrestricted,
                                              std::vector<int64_t> *ids);
// Filament scope (#3522): whether user `user_id` may print with a filament
// named by material type and/or slicer filament id (acquires the storage
// lock). `restricted` reports whether the user is subject to any restricted
// group (a missing/inactive user counts as restricted).
bool bam_auth_filament_scope_allows(int64_t user_id, const char *filament_type, const char *filament_id);
bool bam_auth_filament_scope_restricted(int64_t user_id);
// Removes deleted printer ids from every API key's printer_ids allowlist.
void bam_auth_drop_printers_from_api_keys(const int64_t *printer_ids, size_t count);
#endif
