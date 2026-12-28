# Authentication & admin API (Phase 1b/1c)

Native C++ port of the upstream Bambuddy auth and identity-management endpoints: first-run
setup, login, session validation and — since Phase 1c — the permission gate, API keys, user
and group management. It lives in `components/bam_auth/` (core in `bam_auth.cpp`, admin/API
keys/users/groups in `bam_auth_admin.cpp`, shared helpers in `bam_auth_internal.h`) with HTTP
glue in `main/http_api.cpp`, and stores everything in the SQLite database on the microSD card
(`/sdcard/bambuddy/bambuddy.db`).

Upstream references (pinned revision in `upstream.lock.json`):

- `backend/app/api/routes/auth.py` — `/auth/setup`, `/status`, `/disable`, `/login`, `/me`, `/logout`
- `backend/app/api/routes/api_keys.py` — `/api-keys` CRUD
- `backend/app/api/routes/users.py` — `/users` CRUD + `/users/me/change-password`
- `backend/app/api/routes/groups.py` — `/groups` CRUD, `/groups/permissions`, membership
- `backend/app/core/auth.py` — password hashing, JWT claims, jti revocation, freshness check,
  permission dependencies (`RequirePermissionIfAuthEnabled`, `RequireAdminIfAuthEnabled`) and
  the API-key scope map (`_APIKEY_SCOPE_BY_PERMISSION`)
- `backend/app/core/permissions.py` — `Permission`, `DEFAULT_GROUPS`, `PERMISSION_CATEGORIES`
- `backend/app/models/{user,group,api_key,auth_ephemeral}.py` — SQLite table shapes

## Endpoints

All paths are under `/api/v1` (same prefix as the upstream router), JSON bodies and FastAPI-style
`{"detail": "..."}` errors.

| Method | Path | Auth | Behaviour |
| --- | --- | --- | --- |
| `GET` | `/api/v1/auth/status` | public | `{"auth_enabled": bool, "requires_setup": bool}` (`requires_setup = !setup_completed`) |
| `POST` | `/api/v1/auth/setup` | public, only while auth is disabled | Enable/disable auth, optionally create the first admin → `{"auth_enabled": bool, "admin_created": bool}` |
| `POST` | `/api/v1/auth/login` | public | Username (or email when `advanced_auth_enabled`) + password → `access_token`, `token_type: "bearer"`, `user` (`requires_2fa: false`, `pre_auth_token: null`, `two_fa_methods: []`) |
| `GET` | `/api/v1/auth/me` | `Authorization: Bearer <jwt>` | Current user as `UserResponse` (`id, username, email, role, is_active, is_admin, auth_source, groups, permissions, filament_policies, created_at`) |
| `POST` | `/api/v1/auth/logout` | optional Bearer | Revokes the presented JWT's `jti` (idempotent, also accepts expired but correctly signed tokens) → `{"message": "Logged out successfully"}` |
| `POST` | `/api/v1/auth/disable` | admin Bearer | Sets `auth_enabled=false` → `{"message": "Authentication disabled successfully", "auth_enabled": false}` |

Common error responses (status codes match upstream):

| Situation | Status | `detail` |
| --- | --- | --- |
| malformed JSON body / invalid field types | 400 / 422 | `Invalid JSON body`, `Invalid request` |
| setup while auth already enabled | 403 | `Authentication is already configured. Use the admin panel to modify auth settings.` |
| setup enabling auth without admin credentials (no admin exists) | 400 | `Admin username and password are required when enabling authentication (no admin users exist)` |
| admin password fails complexity (uppercase, lowercase, digit, special) | 400 | e.g. `Password must contain at least one uppercase letter` |
| setup username already exists | 400 | `User with this username already exists` |
| storage/database unavailable | 503 | `Authentication storage not ready (microSD missing or database open failed)` |
| login while auth disabled | 400 | `Authentication is not enabled` |
| login rate limit hit | 429 | `Too many failed attempts. Please try again later.` |
| wrong credentials | 401 | `Incorrect username or password` (+ `WWW-Authenticate: Bearer`) |
| `/me` / `/disable` without token | 401 | `Authentication required` (+ `WWW-Authenticate: Bearer`) |
| invalid, expired, revoked or stale token | 401 | `Could not validate credentials` (+ `WWW-Authenticate: Bearer`) |
| non-admin calls `/disable` | 403 | `Only admins can disable authentication` |

`POST /api/v1/auth/setup` with `{"auth_enabled": false}` only marks setup as completed
(`admin_created: false`); admin credentials are ignored. Re-enabling auth when an admin user
already exists (`role='admin'`) does not create a new user.

## Phase 1c: permission gate, API keys, users, groups

When authentication is **disabled**, every route is allowed (upstream
`require_*_if_auth_enabled` semantics). When it is **enabled**, every protected route resolves
the caller and checks permissions:

- Credentials: `X-API-Key: bb_...` or `Authorization: Bearer <jwt | bb_...>` (X-API-Key takes
  precedence; an invalid X-API-Key falls through to Bearer, like upstream).
- JWT callers: `is_admin` passes everything, otherwise the user's group permissions are checked
  (`403 {"detail": "Missing required permissions: p1, p2"}`).
- API-key callers: a key can only use permissions present in `api_key_scopes` (generated from
  upstream `_APIKEY_SCOPE_BY_PERMISSION`) and only if every required `can_*` flag is set and the
  owner (if any) holds the permission. Unmapped/admin permissions → `403 API keys cannot be used
  for administrative operations`; missing flag → `403 API key does not have 'can_read_status'
  permission`; owner lacking the permission → `403 API key owner does not have '<perm>'
  permission`; deactivated/deleted owner → `403 API key owner is deactivated or no longer exists`.
- Admin-only routes reject API keys with `403 Admin operations require a user role; API keys
  cannot be admins`, and non-admin users with `403 Requires admin role`.
- No credentials → `401 Authentication required` (+ `WWW-Authenticate: Bearer`); bad/expired/
  revoked/stale JWT → `401 Could not validate credentials`; bad API key via Bearer → `401 Invalid
  API key`; auth storage unavailable → `503 Authentication storage not ready (...)`.

Protected routes so far:

| Method | Path | Gate (auth enabled) |
| --- | --- | --- |
| `GET` | `/api/v1/settings` | `settings:read` (API key: `can_read_status`) |
| `PUT/PATCH` | `/api/v1/settings` | `settings:update` (admin; API keys denied) |
| any | `/api/v1/api-keys...` | `api_keys:read/create/update/delete` (admin-only; API keys denied) |
| `GET` | `/api/v1/users`, `/users/{id}` | `users:read` (admin-only; API keys denied) |
| `GET` | `/api/v1/users/slim` | any of `users:read_slim`, `users:read` (API key: `can_read_status`) |
| `POST` | `/api/v1/users` | admin + `users:create` |
| `PATCH` | `/api/v1/users/{id}` | admin + `users:update` |
| `DELETE` | `/api/v1/users/{id}` | admin + `users:delete` |
| `POST` | `/api/v1/users/me/change-password` | valid JWT only (self-service) |
| `GET` | `/api/v1/groups/permissions`, `/groups`, `/groups/{id}` | `groups:read` (admin-only) |
| `POST/PATCH/DELETE` | `/api/v1/groups...`, membership | admin + `groups:create/update/delete` |

### API keys (`/api/v1/api-keys`)

- Format: `bb_` + 32 random bytes base64url (46 chars). Stored as passlib `pbkdf2_sha256`
  hash + display prefix (`<first 8 chars>...`); the full key is returned **only** in the creation
  response (`201`, response = `APIKeyResponse` fields + trailing `key`).
- Fields/defaults mirror upstream `APIKeyCreate`: `name` (required), `can_queue=true`,
  `can_control_printer=false`, `can_read_status=true`, `can_manage_library=true`,
  `can_manage_inventory=true`, `can_manage_maintenance=true`, `can_manage_archives=true`,
  `can_manage_projects=true`, `can_access_cloud=false`, `can_update_energy_cost=false`,
  `can_send_notifications=false`, `printer_ids=null`, `expires_at=null` (ISO/SQLite UTC
  datetime). A key is owned by the creating JWT user (`user_id`).
- Routes: `GET /api/v1/api-keys` (list, no key/hash, newest first), `POST /api/v1/api-keys`
  (201), `GET/PATCH/DELETE /api/v1/api-keys/{id}`. `PATCH` accepts the optional flags,
  `name`, `enabled`, `printer_ids`, `expires_at`; `DELETE` returns `{"message": "API key
  deleted"}`.
- Authentication: prefix lookup (`LIKE` on the first 8 chars, escaped) + PBKDF2 verify + expiry
  check; `last_used` is written at most once per minute (SD wear). Disabled/expired keys are
  rejected.
- `/auth/me` accepts API keys too: owned keys return the owner identity (`id`, `username`,
  `email: null`, `role: "user"`, `is_admin: false`, `groups: []`, `permissions` = effective
  key permissions, `created_at` = key creation time); legacy ownerless keys return `id: 0`,
  `username: "api-key:<prefix>"`, `auth_source: "local"`.
- `POST /api/v1/api-keys` and `PATCH .../api-keys/{id}` reject `can_access_cloud=true` when the
  key has no owner (`400`, upstream message).
- **Printer scope:** `printer_ids` (`null` = all printers, `[]` = none, list = only those
  printers) is validated against the `printers` table: unknown ids -> `400 Invalid printers:
  <sorted missing ids>`; `null`/`[]` need no validation. Stored as the compact JSON array and
  intersected with the key owner's printer scope on every request (#1727).

### Users (`/api/v1/users`)

- `GET /api/v1/users` (created_at order), `GET /api/v1/users/slim` (`{id, username}`, username
  order), `GET /api/v1/users/{id}`, `POST /api/v1/users` (201), `PATCH /api/v1/users/{id}`,
  `DELETE /api/v1/users/{id}` (204, no body), `POST /api/v1/users/me/change-password`.
- `UserCreate`: `username` (required, ≤150), `password` (required while advanced auth is
  disabled; complexity checked → 422 with the same messages), `email` (optional, unique
  case-insensitively), `role` (`admin`/`user`), `group_ids`. Like upstream, **groups decide**:
  `role="admin"` without `group_ids` joins Administrators; `role="admin"` with an explicit
  non-admin group list ends up `role="user"`; a user added to Administrators becomes admin.
- `PATCH`: optional `username`, `password`, `email` (`null` = unchanged, `""` = remove),
  `role`, `is_active`, `group_ids` (`group_ids` wins over `role`). Renames and password changes
  update `password_changed_at` (old JWTs become stale) and drop pending ephemeral tokens; for
  LDAP users a password change is refused (`400 Cannot set password for LDAP users`).
- Guard rails: last active admin cannot be deactivated or lose admin rights (`400 Cannot
  deactivate the last admin user` / `Cannot remove admin rights from the last admin user`),
  last admin cannot be deleted (`400 Cannot delete the last admin user`), and a caller cannot
  delete their own account (`400 Cannot delete your own account`). Deleting a user also removes
  their API keys and pending tokens.
- **Change own password:** JWT only (API-key bearer → 401; missing bearer → `401 Authentication
  required to change password`). Body `current_password` + `new_password` (min 8 chars +
  complexity → 422). Wrong current password → `400 Current password is incorrect`; 5 failures
  per 15 minutes rate-limit the bucket → 429. On success: new PBKDF2 hash,
  `password_changed_at`, pending tokens dropped, the presented JWT's `jti` revoked, returns
  `{"message": "Password changed successfully"}`.

### Groups (`/api/v1/groups`)

- `GET /api/v1/groups/permissions` → `{"categories": [{name, permissions: [{value, label}]}],
  "all_permissions": [...]}` generated from upstream `PERMISSION_CATEGORIES` (labels and
  overrides identical).
- `GET /api/v1/groups` (name order, with `user_count`), `GET /api/v1/groups/{id}` (adds `users:
  [{id, username, is_active}]`), `POST /api/v1/groups` (201), `PATCH /api/v1/groups/{id}`,
  `DELETE /api/v1/groups/{id}` (204), `POST /api/v1/groups/{id}/users/{user_id}` (204),
  `DELETE /api/v1/groups/{id}/users/{user_id}` (204).
- Group payloads mirror `GroupCreate/GroupUpdate/GroupResponse`: `name`, `description`,
  `permissions` (validated against all upstream permissions → `400 Invalid permissions: ...`),
  `restrict_printers`, `printer_ids` (validated against `printers`: unknown ids ->
  `400 Invalid printers: <sorted missing ids>`, stored in `group_printers` sorted/deduped;
  omitted/`null` keeps the existing list, `[]` clears it), `locations` (trimmed, unique,
  ≤100 chars), `restrict_filaments`, `filament_rule_mode` (`allow`/`block`),
  `filament_rules` (`{match: material|filament_id, value}` trimmed/deduped case-insensitively,
  ≤64 chars; `material` values are stored uppercase; empty rules with mode `block` block every
  identifiable filament, with `allow` allow none).
- System groups (Administrators, Operators, Viewers) cannot be renamed, deleted or have their
  permissions changed; Administrators cannot be restricted (`400 Administrators always see
  every printer` / `Administrators can always use every filament`).
- Membership changes keep the legacy `role` in sync: joining Administrators sets
  `role='admin'`; leaving it sets `role='user'` unless that would remove the last active admin
  (`400 Cannot remove admin rights from the last admin user`). Duplicate/absent membership →
  `400 User is already in this group` / `400 User is not in this group`.
- `permissions.json` is generated by `scripts/gen_default_groups.py` from the pinned upstream
  `permissions.py` + `core/auth.py` and embedded into the firmware (`EMBED_TXTFILES`); the
  simulator reads the same file.

## Phase 1d: TOTP two-factor authentication

TOTP (RFC 6238, SHA-1, 30 s steps, 6 digits, ±1 step window — the `pyotp.TOTP`
defaults) with backup codes and the pre-auth login challenge. Code:
`components/bam_auth/bam_auth_totp.cpp` + `bam_auth.cpp` login branch; tables
`user_totp` (schema v4). All management routes require a **JWT** (API-key bearers are rejected
with `401 Could not validate credentials`).

| Method | Path | Body | Result |
| --- | --- | --- | --- |
| `GET` | `/api/v1/auth/2fa/status` | – | `{"totp_enabled": bool, "email_otp_enabled": false, "backup_codes_remaining": int}` |
| `POST` | `/api/v1/auth/2fa/totp/setup` | `{}` or `{"code": "<current 6-digit code>"}` when replacing an active authenticator | `{"secret": "<base32>", "qr_code_b64": "<base64 PNG>", "issuer": "Bambuddy", "otpauth_uri": "otpauth://totp/..."}` (pending, not yet enabled) |
| `POST` | `/api/v1/auth/2fa/totp/enable` | `{"code": "123456"}` | `{"message": "TOTP enabled successfully. Store your backup codes in a safe place.", "backup_codes": [10 × 8 chars]}` |
| `POST` | `/api/v1/auth/2fa/totp/disable` | `{"code": "<TOTP or backup code>"}` | `{"message": "TOTP disabled"}` |
| `POST` | `/api/v1/auth/2fa/totp/regenerate-backup-codes` | `{"code": "<TOTP or backup code>"}` | `{"backup_codes": [10 × 8 chars], "message": "Backup codes regenerated. Store them safely — they will not be shown again."}` |
| `POST` | `/api/v1/auth/2fa/verify` | `{"pre_auth_token": "...", "code": "123456", "method": "totp"|"email"|"backup"}` + `Cookie: 2fa_challenge=...` | `{"access_token": "...", "token_type": "bearer", "user": UserResponse}` |

### Setup / enable / disable / regenerate

- Setup requires auth to be enabled (`400 Authentication is not enabled`). A new 20-byte random
  secret (32 base32 chars) is generated and stored as a **pending** record. If an active
  authenticator already exists, the current TOTP code is required in the body
  (`400 Current TOTP code required to replace an active authenticator`) and the accepted counter
  is kept, mirroring upstream M-R7-A.
- Enable checks the code (`422 TOTP code must be exactly 6 digits` for bad format,
  `400 Invalid TOTP code`, `400 TOTP code already used` for a replayed step), sets
  `is_enabled=1`, generates **10 backup codes** (8 uppercase alphanumeric chars each), returns
  them once and stores only passlib `pbkdf2_sha256` hashes in `backup_codes_json`.
- Disable and regenerate accept a valid TOTP code (replay-checked) or any backup code
  (`400 TOTP is not enabled`, `400 Invalid code` / `Invalid TOTP or backup code`).
- **Replay protection:** `user_totp.last_totp_counter` stores the last accepted 30 s step; a
  code is only accepted when its counter is strictly greater (`400 TOTP code already used`).
- **Rate limit:** failed 2fa attempts share the `2fa_attempt` bucket per username (5 failures /
  15 min → `429 Too many failed attempts. Please try again later.`) for setup-replacement,
  enable, disable, regenerate and verify; a successful step clears the bucket.

### Login challenge and `/auth/2fa/verify`

- `POST /api/v1/auth/login` with a TOTP-enabled account (password still verified first, login
  failure buckets cleared) returns
  `{"access_token": null, "token_type": "bearer", "user": null, "requires_2fa": true,
  "pre_auth_token": "<43-char token>", "two_fa_methods": ["totp", "backup"]}` and sets
  `Set-Cookie: 2fa_challenge=<random>; HttpOnly; Path=/api/v1/auth/2fa; Max-Age=300; SameSite=Lax`.
- The pre-auth token is stored in `auth_ephemeral_tokens` (`token_type='pre_auth'`, username,
  `challenge_id`, `expires_at = now + 300 s`) and is single-use.
- `/auth/2fa/verify` validates the body (`code` is trimmed/uppercased; must match
  `^[A-Za-z0-9]{6,8}$` → else `422 Code must be 6-8 alphanumeric characters`), then peeks the
  pre-auth token and enforces the `2fa_challenge` cookie when the stored token is bound to one
  (`401 Invalid or expired pre-auth token`). Order of checks mirrors upstream: rate limit →
  user active (`401 User not found or inactive`) → method:
  - `totp`: enabled check (`400 TOTP is not enabled for this user`), code match
    (`401 Invalid TOTP code`), replay guard (`400 TOTP code already used`; the counter is
    persisted before the token is consumed), then the pre-auth token is consumed atomically.
  - `backup`: enabled check, constant-iteration hash check (`401 Invalid backup code`),
    consume the pre-auth token first, then remove the matched code.
  - `email`: not implemented; answers like upstream when no OTP exists
    (`401 No valid OTP code found. Request a new one.`).
- On success the `2fa_attempt` bucket is cleared and a normal HS256 access token + `UserResponse`
  are returned.

### Deviations / deferred TOTP parts

- **QR PNG (implemented natively):** `qr_code_b64` is the base64 of an 8-bit grayscale PNG of
  the provisioning URI, rendered with `box_size=6` and `border=2` like upstream
  `qrcode.QRCode(box_size=6, border=2)` (default ECC level M). The encoder lives in
  `components/bam_auth/bam_qr.cpp` (byte mode, ECC M, versions 1..12, Reed-Solomon blocks per
  ISO 18004, best-mask penalty selection); the PNG is compressed with the ESP32-P4 ROM miniz
  writer (`tdefl_write_image_to_png_file_in_memory_ex`, 1-channel grayscale) and standard
  base64-encoded with padding. Its module matrix matches python-qrcode 8.3.1 for the same
  version and mask; it uses byte mode only (python-qrcode may choose a smaller mixed-mode
  version for the same URI) and URIs longer than 287 bytes (very long usernames after
  percent-encoding) exceed version 12-M, leaving `qr_code_b64` empty. The extra field
  `otpauth_uri` is always returned as a fallback.
- **SPA compatibility / status:** `GET /api/v1/auth/advanced-auth/status` reports
  `advanced_auth_enabled`, `smtp_configured` (full SMTP settings present), `local_login_enabled`
  and the active OIDC autologin provider (`autologin_provider_id`, `autologin_remember` from
  the first enabled provider with `is_autologin=true`); `GET /api/v1/auth/ldap/status` returns
  `{ldap_enabled, ldap_configured}` (from `ldap_enabled`/`ldap_server_url`).
- **LDAP/OIDC login flows / WebAuthn** remain deferred (OIDC provider CRUD, links and LDAP
  settings/test are implemented, see the OIDC/LDAP/tokens section below). Email OTP 2FA is
  implemented, see the Phase-1e-rest section below.
- **Admin 2FA reset** (`DELETE /api/v1/auth/2fa/admin/{user_id}`) requires an admin JWT with
  `users:update` (`403` otherwise; API keys are refused by the admin gate) and re-authenticates
  the admin with their own local password in the optional JSON body (`401 Admin password
  required` when missing/wrong; external accounts without a local password hash are exempt).
  Auth disabled: no password/authorization needed. Unknown target → `404 User not found`.
  Effect: deletes the target's `user_totp` row, bumps `password_changed_at` (invalidating their
  JWTs), drops their ephemeral ws/media/pre-auth tokens, and closes realtime sockets. The
  response reports `had_2fa` (TOTP enabled before the call). Deviation: because socket clients
  do not track a user id yet, the firmware/simulator close all WS clients with 4401 instead of
  only the target user's sockets.
- `user_totp.secret` is encrypted at rest with a Fernet-compatible token (`fernet:` prefix,
  AES-128-CBC + HMAC-SHA256) using `<data_dir>/.mfa_encryption_key`; legacy plaintext rows are
  re-encrypted on boot. Backup codes are hashed like passwords. See the Phase-1e-rest section.
- The simulator runs `init_db()` with the same schema and identical TOTP/cookie logic
  (`tests/test_simulator_twofa.py` pins RFC 6238 vectors, the replay guard, backup-code
  consumption, cookie binding, the verify rate limit and the QR encoder/PNG pixels).

## Phase 1e rest: SMTP, password reset, email OTP & secret encryption

Implemented natively in `components/bam_auth/bam_auth_email.cpp` and
`bam_auth_crypto.cpp` with simulator parity (`tests/test_simulator_auth_email.py`):

- **SMTP settings** (`GET/POST /api/v1/auth/smtp`, `POST /api/v1/auth/smtp/test`): stored as
  `smtp_host`, `smtp_port`, `smtp_security` (`starttls`/`ssl`/`none`), `smtp_auth_enabled`,
  `smtp_from_email`, `smtp_from_name`, optional `smtp_username`/`smtp_password` in `settings`.
  GET is `settings:read` and never returns the password (`smtp_password: null`); POST/test
  require `settings:update` + admin. An empty password keeps the stored one only while
  `smtp_host`/`smtp_port`/`smtp_security` are unchanged (`400 Enter the SMTP password again:
  ... changed`; with auth disabled the stored password is dropped). Test mail uses the form
  settings over saved ones and answers `{success, message}` (`success:false` on any SMTP
  error). The firmware speaks SMTP over lwIP sockets with mbedTLS STARTTLS/SSL and the ESP-IDF
  certificate bundle; the simulator uses `smtplib`.
- **Advanced auth mode** (`POST /api/v1/auth/advanced-auth/enable|disable`): admin JWT only;
  enabling requires complete SMTP settings (`400 SMTP settings must be configured before
  enabling advanced authentication`). Sets `advanced_auth_enabled`, which enables email-based
  login lookup and the reset flows. User creation/update under advanced auth still rejects
  email-OTP/auto-password provisioning.
- **Password reset links** (`POST /api/v1/auth/forgot-password`,
  `/forgot-password/confirm`, admin `POST /api/v1/auth/reset-password`): advanced auth must be
  on (`400`), local login enabled (`403`), SMTP configured (`500`); forgot-password is always
  `200` with the generic enumeration-safe message and applies per-email (3/15 min) and per-IP
  (10/15 min) rate limits (`429`). Links are `{external_url|APP_URL}/login#reset_token=<token>`
  with a 1-hour single-use token in `auth_ephemeral_tokens` (`password_reset`). Confirm
  validates password complexity (422), consumes the token even when expired, rejects
  LDAP/OIDC/inactive users, sets `password_changed_at`, drops pending tokens and closes WS
  clients (4401). The admin reset route emails the link and never sees the password; errors:
  `403` non-admin, `400` advanced off/LDAP-OIDC/no email, `404` unknown user, `500` mail
  failure.
- **Email OTP 2FA** (`POST /auth/2fa/email/enable`, `/enable/confirm`, `/disable`,
  `/2fa/email/send`, plus `method=email` on `/2fa/verify`): enable emails a 6-digit setup code
  (PBKDF2-hashed in `auth_ephemeral_tokens.nonce`, 10-minute `setup_token`, 3 sends/10 min
  per user), confirm checks the code without burning the token until it matches (2FA attempt
  bucket 5/15 min) and stores `user_<id>_email_2fa_enabled=true` in `settings`; disable
  re-authenticates with the account password (local accounts). Login returns
  `requires_2fa: true` with `email` in `two_fa_methods`; `/2fa/email/send` takes the
  pre-auth token + `2fa_challenge` cookie (peek, rate-limit 3/10 min, send email, consume old
  token, issue a fresh bound token). Codes live PBKDF2-hashed in the new `user_otp_codes`
  table (10-minute TTL, max 5 attempts), one active code per user. `/2fa/verify` with
  `method=email` checks the code, consumes the pre-auth token and returns a JWT. Admin 2FA
  reset (`DELETE /auth/2fa/admin/{id}`) also clears email OTP state and `had_2fa` covers either
  factor.
- **Secret encryption at rest** (`GET /api/v1/auth/encryption-status`, `settings:update`):
  `user_totp.secret` (and OIDC client secrets once that table exists) is stored as
  `fernet:<token>`, a Fernet-compatible AES-128-CBC + HMAC-SHA256 token. The key is loaded
  from `<data_dir>/.mfa_encryption_key` (URL-safe base64 of 32 bytes; generated when absent,
  never overwritten when invalid/corrupt). Legacy plaintext rows are re-encrypted at boot;
  `encryption-status` reports `key_configured`, `key_source` (`generated`/`file`/`none`),
  legacy vs encrypted row counts, a sample-decrypt `decryption_broken` flag and
  `migration_error_count`. The simulator honours `MFA_ENCRYPTION_KEY` before the key file
  (upstream priority) and uses `cryptography.fernet`; the firmware mirrors the token format
  with mbedTLS.

## Phase 1e rest: OIDC providers, LDAP test & long-lived camera tokens

Implemented in `components/bam_auth/bam_auth_oidc.cpp` (+ LDAP settings keys in
`components/bam_storage` and the simulator; `tests/test_simulator_oidc_ldap_tokens.py`):

- **OIDC providers** (`GET /api/v1/auth/oidc/providers` public slim list `{id, name, has_icon,
  is_autologin}` of enabled providers; `GET /auth/oidc/providers/all` gated `settings:read`
  full list without client_secret; `POST /auth/oidc/providers`, `PUT/DELETE
  /auth/oidc/providers/{id}` admin + `settings:update`): validates name (unique -> `409`),
  HTTPS issuer/icon URLs (public hosts only), `scopes` containing `openid`, claim names,
  `group_mapping`/`default_group_id` against existing groups (`422`), and the auto-link guard
  (`auto_link_existing_accounts` + `email` claim requires `require_email_verified=true`).
  `client_secret` is stored Fernet-encrypted (`fernet:` prefix) and never returned; updates
  without a secret keep the stored one. Setting `is_autologin=true` clears the flag on other
  providers. `GET /auth/oidc/links` lists the JWT user's linked accounts (`provider_name`
  `"<deleted>"` for orphans) and `DELETE /auth/oidc/links/{provider_id}` unlinks (refuses the
  last login path of an OIDC-only account with `400`). Provider icons are not fetched on the
  device (`has_icon=false`; `GET .../icon` -> `404 No icon`, `DELETE` -> `204`); the login flow
  endpoints (`/oidc/authorize/{id}`, `/oidc/callback`, `/oidc/exchange`) answer `503 OIDC login
  is not implemented on this device yet`.
- **LDAP settings & connection test**: `/api/v1/settings` now exposes `ldap_enabled`,
  `ldap_server_url`, `ldap_bind_dn`, `ldap_search_base`, `ldap_user_filter`,
  `ldap_security` (`starttls`/`ldaps`), `ldap_auto_provision`, `ldap_default_group`,
  `ldap_group_mapping` and write-only `ldap_bind_password` (always returned empty; posting an
  empty password keeps the stored one). `POST /api/v1/auth/ldap/test` (admin +
  `settings:update`, optional body overrides saved values) merges form over stored settings,
  requires re-entering the bind password when `ldap_server_url`/`ldap_security` changes
  (`200 {"success": false, "message": "Enter the LDAP bind password again: ... changed"}`), and
  performs a 3-second TCP connectivity probe (`ldap://` port 389, `ldaps://` port 636) answering
  `{success: true, message: "LDAP connection successful"}` / `LDAP connection failed` /
  `LDAP server URL is not configured` / `Invalid LDAP server URL`. `GET /auth/ldap/search?q=`
  (min 2 chars, admin `users:create`) and `POST /auth/ldap/provision` validate
  enabled/configured state, then return `503 ... not implemented on this device yet` (no LDAP
  bind/search client or LDAP login on the P4 yet).
- **Long-lived camera tokens** (`POST/GET /api/v1/auth/tokens`, `GET /auth/tokens/all`,
  `DELETE /auth/tokens/{id}`, permission `camera:view`; auth must be enabled): body
  `{name, expires_in_days, scope?}` with positive days `<=365` (no infinite tokens) and scope
  `camera_stream` (default), `camwall` or `overlay`. Token format
  `bblt_<8 hex prefix>_<32 alnum>`; only the PBKDF2-SHA256 hash and indexed lookup prefix are
  stored, plaintext appears once in the create response (`201`). List responses never include
  the plaintext; own tokens by default, admins may pass `?user_id=` or call `/tokens/all`.
  Revocation marks `revoked_at` (`204`, idempotent second call -> `404`); owners revoke their own
  and admins any token. `bam_auth_verify_long_lived_token` / simulator
  `verify_long_lived_token` check format, scope, revocation, expiry and hash and throttle
  `last_used_at` updates to once per minute (for future camera stream/snapshot routes).

## Phase 1e: opaque websocket/media tokens

Browser `<img>`/`<video>`/WebSocket URLs cannot attach `Authorization` headers, so the browser
mints short-lived opaque tokens behind the normal auth gate and appends them as
`?token=<value>`. Code: `components/bam_auth/bam_auth_tokens.cpp`; storage:
`auth_ephemeral_tokens` (`token_type` `websocket` / `media`; no schema change).

| Method | Path | Gate (auth enabled) | Result |
| --- | --- | --- | --- |
| `POST` | `/api/v1/auth/ws-token` | `websocket:connect` (API key: `can_read_status`; admin bypass) | `{"token": "<32-char url-safe>"}` |
| `POST` | `/api/v1/auth/media-token` | authenticated (any active JWT user or valid API key) | `{"token": "<32-char url-safe>"}` |

- **Auth disabled:** both routes answer `200 {"token": ...}` without inspecting credentials and
  mint anonymous tokens (`username = ""`, no API-key id). **Auth enabled:** no credentials →
  `401 Authentication required` + `WWW-Authenticate: Bearer`; bad/revoked/expired JWT →
  `401 Could not validate credentials`; missing permission → `403 Missing required permissions:
  websocket:connect` (or the API-key scope message, e.g. `API key does not have 'can_read_status'
  permission`).
- Tokens are `secrets.token_urlsafe(24)` equivalents (32 base64url chars), valid for **60
  minutes** (`expires_at = now + 3600`), **reusable** (not consumed: one media token serves a
  page of thumbnails, a websocket token survives reconnects) and **type-isolated**
  (`websocket` tokens never verify as media and vice versa). Expired rows of the same type are
  pruned opportunistically at mint; verification requires `expires_at > now`.
- Principal recorded at mint:
  - **JWT user:** `username`; `created_at` = the presented JWT's `iat` second
    (`session_dated` / `_minting_session_start`). If `password_changed_at` is newer than
    `created_at` (or the user was deleted) the token counts as **outlived** and is rejected;
    a token minted in the same second as the password change stays valid (matches upstream's
    `iat`-second semantics at this database's whole-second timestamp resolution).
  - **API key on `/ws-token`:** `username = ""`, `api_key_id = key.id`, `nonce = key_prefix`.
    Verification requires the key to still be enabled/unexpired and its prefix to match, so a
    deleted/disabled/expired key (or a reused key id carrying another prefix) kills the token.
  - **API key on `/media-token`:** anonymous (`username = ""`, no `api_key_id`, no `nonce`);
    media tokens carry no per-row identity because media routes accept `X-API-Key` directly.
  - **Auth disabled:** anonymous, `created_at = now`.
- Verification helpers exported for the Phase-2c WebSocket/media routes:
  - `bam_auth_verify_ws_token(token, username, len, &api_key_id)` and
    `bam_auth_verify_media_token(token, username, len)` (simulator
    `verify_websocket_token_principal` / `verify_media_token`): reject unknown, wrong-type,
    expired (`now >= expires_at`), outlived and mismatched-key-prefix tokens; never consume.
    `api_key_id` is `0`/`None` for user or anonymous tokens.
  - `bam_auth_ws_principal_may_connect(username, api_key_id)` (simulator
    `principal_may_connect`): re-checks `websocket:connect` at connect time for JWT users
    (exists, active, permission via role/groups) or API keys (enabled/unexpired, scope flags,
    owner active and permitted). Losing the permission leaves the token row intact but fails
    the principal check (upstream GHSA-r2qv follow-up). The `/api/v1/ws` endpoint and media
    routes themselves are not ported yet (Phase 2c).
- Password change, user disable/delete and API-key delete/revoke drop the affected ephemeral
  tokens through the existing `drop_pending_tokens_locked` / `drop_api_key_tokens_locked` hooks
  in addition to the outlived/prefix checks.

## Password hashing

- **passlib `pbkdf2_sha256` format**, verified against passlib 1.7.4:
  `$pbkdf2-sha256$29000$<salt>$<checksum>`
  - 29000 rounds, 16-byte random salt, 32-byte derived key (SHA-256 HMAC, mbedTLS
    `mbedtls_pkcs5_pbkdf2_hmac_ext` with the ESP32-P4 hardware SHA accelerator)
  - salt/checksum use passlib's `ab64` encoding (standard base64 with `.` instead of `+`,
    no padding)
- Hashes created by upstream Bambuddy verify on the P4 and vice versa, so an existing
  `bambuddy.db` keeps working. Only `auth_source='local'` users with an active account and a
  password hash can log in; unknown users and wrong passwords both return the same 401.
- Verification runs **outside** the storage mutex; the PBKDF2 time is logged in ms on each
  login (`Login ok for '...' (... pw verify N ms ...)`).
- Password complexity is enforced only when setup actually creates the first admin (same
  checks/messages as upstream `_validate_password_complexity`).

## JWTs and sessions

- **HS256** JWTs compatible with PyJWT: header `{"alg":"HS256","typ":"JWT"}`, payload
  `{"sub": <username>, "exp": <epoch s>, "jti": <32 hex>, "iat": <epoch s>}`, base64url without
  padding.
- Lifetime: 24 h default; the `session_max_hours` setting (raw `settings` row) overrides it,
  clamped to 1..720 h like upstream.
- Secret: 48 random bytes (96 hex chars via `esp_fill_random`) persisted in
  `/sdcard/bambuddy/.jwt_secret` (outside SQLite, mirrors upstream's `.jwt_secret` in the data
  directory). If the file cannot be created the firmware falls back to a RAM-only secret and
  tokens do not survive a reboot.
- Every request checks: signature (constant-time), `alg`, `exp`, `jti` not revoked, user exists
  and is active, and token freshness (`iat >= password_changed_at`, whole seconds) — the same
  checks as upstream `get_current_user_info` / `_is_token_fresh`.
- **Revocation:** `POST /auth/logout` stores the `jti` in `auth_ephemeral_tokens`
  (`token_type='revoked_jti'`, `username`, `expires_at`) with `INSERT OR IGNORE`; expired rows
  are pruned at boot.

## Login rate limiting

Mirrors upstream `mfa.py` with the same tables/windows:

- per username (lowercased): 10 failures in 15 minutes → HTTP 429
- per client IP (peer address of the HTTP connection): 20 failures in 15 minutes → HTTP 429
- Both buckets are checked before verifying credentials and recorded on failure; a successful
  login clears both. Events live in `auth_rate_limit_events`, old rows are pruned.

## Groups and permissions

- At init the firmware seeds the upstream system groups **Administrators**, **Operators** and
  **Viewers** from `components/bam_auth/default_groups.json`. That file is generated from the
  pinned upstream `backend/app/core/permissions.py` (all permissions + default groups) by
  `scripts/gen_default_groups.py` and is embedded into the binary (`EMBED_TXTFILES`).
- Setup adds the first admin to the Administrators group; `/me` merges permissions from all
  groups and sorts them. `is_admin` is true for `role='admin'` or membership in
  Administrators.

## Time and the clock floor

The ESP32-P4 has no battery-backed RTC; the default clock starts at the Unix epoch after power
loss. To keep JWTs, `password_changed_at` and rate limits consistent:

- `bam_auth_init()` reads `clock_floor` from `bam_meta` and, if the system clock is behind,
  sets it forward with `settimeofday()`. The current time is persisted as the new floor.
- Login/setup/logout/disable update the floor at most every 30 seconds; after an SNTP sync
  `bam_auth_persist_clock()` stores the real time immediately.
- `main.cpp` starts the ESP-IDF SNTP client (`pool.ntp.org`) once Ethernet obtains a DHCP
  lease.
- Datetimes in SQLite are UTC (`CURRENT_TIMESTAMP` format `YYYY-MM-DD HH:MM:SS`); `/me`
  returns `created_at` with `T` (upstream `isoformat()` style).

## Storage schema (schema v28)

`components/bam_auth` creates these upstream-compatible tables (see `docs/STORAGE.md`):

- `users` — Phase-1 subset: `id, username, email, password_hash, role, auth_source, is_active,
  created_at, updated_at, password_changed_at` (cloud/3D-Filament-Profiles/TOTP columns are
  not present yet)
- `groups` — `id, name, description, permissions (JSON), is_system, restrict_printers,
  restrict_filaments, filament_rule_mode, filament_rules, created_at, updated_at`
- `user_groups` — `(user_id, group_id)`; `group_printers` — `(group_id, printer_id)`;
  `group_locations` — `(group_id, location)` with cascading foreign keys
- `api_keys` — upstream columns: `id, name, key_hash, key_prefix, user_id, can_queue,
  can_control_printer, can_read_status, can_manage_library, can_manage_inventory,
  can_manage_maintenance, can_manage_archives, can_manage_projects, can_access_cloud,
  can_update_energy_cost, can_send_notifications, printer_ids, enabled, last_used, created_at,
  expires_at`
- `user_totp` — `id, user_id (UNIQUE), secret, is_enabled, backup_codes_json,
  last_totp_counter, created_at, updated_at` (schema v4; TOTP 2FA, secret encrypted with the
  `fernet:` prefix since schema v26)
- `user_otp_codes` — `id, user_id, code_hash, attempts, used, expires_at, created_at`
  (schema v26; email OTP login codes)
- `auth_ephemeral_tokens` — revoked `jti` rows, single-use `pre_auth` challenge rows
  (`challenge_id`, 5-minute expiry), and reusable `websocket` / `media` tokens (60-minute
  expiry; `api_key_id` + `nonce` key-prefix binding, `created_at` = JWT `iat` for user tokens)
- `auth_rate_limit_events` — `username, event_type, occurred_at` (login, password-change and
  `2fa_attempt` buckets)

Phase 2b adds the domain tables (`printers`, `locations`, `spool`, `filaments`, `spool_assignment`,
`printer_locations`) and bumps the schema to v7 - see [DOMAIN.md](DOMAIN.md) and `docs/STORAGE.md`
(17 tables in total).

Auth state flags (`auth_enabled`, `setup_completed`, `session_max_hours`,
`local_login_enabled`, `advanced_auth_enabled`) are stored in the existing `settings` table,
not in the public `/api/v1/settings` subset. Schema v27 adds the Phase-3 notification tables
(`notification_providers`, `notification_logs`, `notification_templates`,
`user_email_preferences`; 47 tables total) - see [NOTIFICATIONS.md](NOTIFICATIONS.md).

## Not ported yet / known deviations

- **LDAP/OIDC login flows** (LDAP bind/search/provision, OIDC authorize/callback/exchange,
  OIDC icon fetching) and **WebAuthn** remain deferred; live camera/WLED endpoints and
  notification HTTP transports follow with the hardware connectivity work.
- `advanced_auth_enabled=true` is rejected by user creation/update/e-mail removal with
  `400 ... not supported yet` / upstream email-required messages; the email-OTP/auto-generated
  password flow is not implemented.
- `POST /api/v1/users/{id}/items-count`, user notification preferences, finance defaults and
  per-user cloud/OIDC/TOTP token tables are not present (`print_archives` since schema v10,
  `print_queue` since v11, `library_files` since v12, `library_folders` since v13,
  `library_tags`/`library_file_tags` since v14 and `file_variant_groups` since v15 use the
  ownership/permission gates; library trash/purge settings live in `settings` and
  `library:purge` is admin-only without an API-key scope mapping; variant groups reuse the
  library ownership gates for own-scoped group changes and read_own member masking).
- **Printer scope core (#1727) is enforced** on `/printers` (list/read/update/delete) and
  `/printer-locations` (list/rename/delete/assign), plus printer secret visibility
  (`access_code` only for auth-off, admins, or JWT callers holding `printers:update`; never
  API keys), grant-changing write admin checks, and printer-delete cleanup of API-key ids.
  Scope = auth-off/admin/all non-restricted groups: all printers; restricted groups: union of
  their picked printers (`group_printers`) and printers in granted locations
  (`group_locations`); API keys: own `printer_ids` ∩ owner scope (ownerless key: own list).
  Out-of-scope printer ids are `404 Printer not found`; a limited caller cannot rename/delete a
  location holding out-of-scope printers (`403`), and assign drops out-of-scope ids as missing
  `404`. Also enforced for print log, maintenance (overview/summary, per-printer routes,
  items/history, log export/cleanup), inventory AMS assignments and the print queue (queue,
  history, todo, item routes, create/update/bulk/duplicate, batches, reorder/resume; model
  target/variant jobs are refused to restricted API keys) and WebSocket event delivery
  (per-printer events filtered by the token principal's scope, re-resolved per broadcast).
  Archives are scoped too: lists/search/tags/duplicates/no-3MF-warning/export use
  by-run visibility (archive printer NULL/in scope or a run on an in-scope printer),
  detail/media routes answer `404 Archive not found` out of scope, scoped views show
  the caller's latest in-scope run and hide out-of-scope finish photos/timelapse,
  whole-archive changes (delete/PATCH non-file fields/project page/source/timelapse/
  print-file/F3D) answer `403 This archive was also printed on printers outside your
  access, so only someone who can see all of them can change or remove it`, and
  stats/slim/prints/analysis/export/merge/recalculate-costs/backfill-hashes/upload and
  upload-source enforce printer scope. Projects scope archive previews (strict archive
  printer), archive/queue lists and timeline (by-run archive visibility, run/queue
  printer scope), file-progress queue counts, BOM archive links and batch add/remove
  links; project stats remain unscoped as upstream. All printer-scoped route families
  are now enforced.
- **Filament rules policies (#3522) are enforced**: `UserResponse.filament_policies` (JWT
  `/auth/me`, `/users` list/get/create/update, and API-key `/auth/me` using its owner) reports
  `null` when the user is admin or in no `restrict_filaments` group, else one
  `{group, mode, rules}` entry per restricted group (mode invalid/missing -> `block`). A
  filament is allowed when any policy allows it: `material` matches equality on the upper-cased
  canonical type (PA-CF / PA12-CF / PAHT-CF are equivalent; PETG does not match PETG-CF),
  `filament_id` matches case-insensitive exact id; a filament with neither type nor id is
  always allowed; an inactive/deleted user allows only such unidentified filaments.
  `POST /api/v1/queue` judges each file's 3MF filament requirements (and every variant file for
  cross-model jobs) with `filament_overrides` applied like the scheduler (an override with
  `force_color_match=true` and a `tray_info_idx` is judged as the override `type`/id, other
  overrides remove that slot from judging); blocked requirements answer `403 Your group can't
  print with: <TYPE (ID)|TYPE|ID, ...>` (unique, sorted). The actor's owner id is used for API
  keys; auth-off and ownerless keys are unrestricted. Scheduler-side holds stay deferred (no
  live scheduler on the P4).
- `expires_at` inputs accept SQLite/ISO-8601 UTC datetimes (optionally with fractional
  seconds/`Z`/`+00:00`); non-UTC offsets are not converted. `PATCH` cannot clear an expiry
  (same as upstream's `if data.expires_at is not None`).
- API-key validation performs one PBKDF2 verification (29000 rounds) per API-key request, like
  upstream. The duration is logged (`API key '...' verified (N ms)`); the verification itself
  is not cached between requests.
- `users` is a subset of upstream columns; importing a full upstream DB drops nothing but only
  reads the columns listed above. Migrations for future upstream schema changes are still
  manual (see `docs/STORAGE.md`).
- A database look-up failure fails closed (401/403/503, never an unauthenticated allow).
- Secrets (JWT secret file, API-key hashes) live on FATFS without POSIX file permissions;
  `user_totp.secret` is encrypted at rest with `.mfa_encryption_key` since the Phase-1e-rest
  slice (see above); SMTP passwords and API-key hashes remain protected by the SD card's
  physical access boundary.
