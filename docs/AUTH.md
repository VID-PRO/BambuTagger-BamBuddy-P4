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
- **Printer scope:** Phase 1 has no printer table yet, so a non-empty `printer_ids` list is
  rejected with `400 Invalid printers: <ids>` (an empty list or `null` is accepted).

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
  `restrict_printers`, `printer_ids` (non-empty refused: no printers yet), `locations` (trimmed,
  unique, ≤100 chars), `restrict_filaments`, `filament_rule_mode` (`allow`/`block`),
  `filament_rules` (`{match: material|filament_id, value}` trimmed/deduped, ≤64 chars).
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

## Storage schema (schema v3)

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
- `auth_ephemeral_tokens` — revoked `jti` rows now; pre-auth/websocket/media/OTP tokens later
- `auth_rate_limit_events` — `username, event_type, occurred_at` (login + password-change buckets)

Auth state flags (`auth_enabled`, `setup_completed`, `session_max_hours`,
`local_login_enabled`, `advanced_auth_enabled`) are stored in the existing `settings` table,
not in the public `/api/v1/settings` subset. `bam_meta.schema_version` is bumped to `3`; the
schema is 10 tables in total (3 base + 7 auth/admin).

## Not ported yet / known deviations

- **2FA** (TOTP/backup codes/email OTP), forgot/reset-password, SMTP, LDAP/OIDC,
  `/auth/ws-token`, `/auth/media-token`, long-lived camera-stream tokens and the remaining auth
  sub-routes are deferred to Phase 1d/2. `login` therefore always returns
  `requires_2fa: false`.
- `advanced_auth_enabled=true` is rejected by user creation/update/e-mail removal with
  `400 ... not supported yet` / upstream email-required messages; the email-OTP/auto-generated
  password flow is not implemented.
- `POST /api/v1/users/{id}/items-count`, user notification preferences, finance defaults and
  per-user cloud/OIDC/TOTP token tables are not present (no archives/queue/library tables yet).
- **Printer/filament scopes are stored, not enforced**: group `restrict_printers`,
  `printer_ids`, `locations`, `restrict_filaments`, `filament_rules` round-trip through the
  API, but there is no printer table yet (non-empty `printer_ids` is rejected as invalid) and
  `/auth/me` always reports `filament_policies: null`.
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
  at-rest encryption with a device key is listed in `docs/STORAGE.md` as a future hardening step.
