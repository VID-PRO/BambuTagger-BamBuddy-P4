# Phase 3 - Notifications & background sweepers

Subset of upstream `api/routes/notifications.py`, `api/routes/notification_templates.py`,
`api/routes/user_notifications.py`, `services/secret_fields.py`, `services/notification_service.py`,
`models/notification.py`, `models/notification_template.py`, `models/user_email_pref.py`,
`services/library_trash.py` and `services/archive_purge.py`.

Firmware lives in `components/bam_notifications/bam_notifications.cpp` (+ generated
`notification_defaults.json` from the pinned upstream templates/variables/sample data) and
`main/sweepers.cpp`; the simulator mirrors the same contract in `tools/simulate_p4.py`.
Schema **v27** adds `notification_providers`, `notification_logs`, `notification_templates` and
`user_email_preferences` (47 tables total on the 16MB P4 database).

## Providers (`/api/v1/notifications`)

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| GET | `/notifications` (and `/`) | `notifications:read` | providers ordered `created_at DESC`; printer-scope filtered |
| POST | `/notifications` | `notifications:create` | validates name/type/config/flags/time formats/printer binding; returns the masked provider |
| GET | `/notifications/{id}` | `notifications:read` | out-of-scope or missing -> `404 Notification provider not found` |
| PATCH | `/notifications/{id}` | `notifications:update` | partial update; secret placeholder merge + destination check; type change requires config |
| DELETE | `/notifications/{id}` | `notifications:delete` | deletes provider + its logs; returns `{"message": "Notification provider '<name>' deleted"}` |
| POST | `/notifications/test-config` | `notifications:create` (saved provider: `notifications:update`) | sends a test with the form config or merged saved config (placeholder without stored value -> `400`) |
| POST | `/notifications/test-all` | `notifications:update` | tests enabled in-scope providers, updates `last_success`/`last_error`, returns `{tested, success, failed, results[]}` |
| POST | `/notifications/{id}/test` | `notifications:update` | tests one saved provider, updates status and logs the attempt |
| GET/DELETE | `/notifications/logs` | `notifications:read` / `notifications:delete` | filters `limit` (1..500), `offset`, `provider_id`, `event_type`, `success=true|false`, `days` (1..90); DELETE `older_than_days` (default 30) |
| GET | `/notifications/logs/stats` | `notifications:read` | `{total, success_count, failure_count, by_event_type, by_provider}` over `days` (1..90) |
| GET | `/notifications/app-message/channels` | `can_send_notifications` (API key) / `notifications:update` (JWT) | enabled `on_app_message` channels, names/types only |
| POST | `/notifications/app-message` | same as channels | `{title, message, url?}`; 20/min per sender; returns `{"channels": n}` |
| GET | `/notifications/photos/{filename}` | public | no live notification photos on the P4 -> `404 Photo not found` |

Provider types: `callmebot`, `ntfy`, `pushover`, `telegram`, `email`, `discord`, `webhook`,
`homeassistant`, `bark`, `gotify`, `notify`. Defaults mirror upstream: `enabled=true`,
`attach_photo=true`, `photo_skip_events=[]`, event flags (`on_print_complete/failed/stopped`,
`on_billing_charge_failed`, `on_ams_drying_suspended`, `on_plate_not_empty`,
`on_plate_changer_empty`, `on_print_confirm_request`, `on_queue_job_waiting/skipped/failed` true;
the rest false), `telegram_verdict_mode=buttons`, quiet hours/digest disabled, `printer_id=null`.
Time fields accept `H:MM`/`HH:MM` and normalize to `HH:MM`; invalid values -> `422`.

Secret handling matches `services/secret_fields.py`: config keys `apikey`, `auth_token`,
`user_key`, `app_token`, `bot_token`, `password`, `webhook_url`, `auth_header`, `device_key`,
`token` are write-only (`********` in responses). On PATCH, `********` keeps the stored value only
for the same provider type and the same destination fields (`email`: `smtp_server`/`smtp_port`/
`security`; `ntfy`/`bark`/`gotify`: `server`; `webhook`: `webhook_url`; email security defaults to
`starttls`); otherwise `400 Enter <fields> again...`; changing type without a config answers
`400 A new provider type needs its own configuration`. Creating/testing with a placeholder and no
stored secret answers `400 Enter the secret values; nothing is stored for this provider yet`.
`notify` requires non-empty `device_id` + `token` (`422`).

Printer scope: a restricted caller sees only providers bound to one of its printers; creating or
updating an unbound provider answers `400 Choose one of your printers for this provider`, an
out-of-scope printer `404 Printer not found`, unknown printer ids `400 Unknown printer: <id>`.

### Delivery

- **email** providers are delivered on the P4 through the shared lwIP + mbedTLS SMTP sender
  (`bam_auth_send_email_config`; config: `smtp_server`, `smtp_port` default 587, `security`
  `starttls`/`ssl`/`none`, `auth_enabled` string/bool default true, `username`, `password`,
  `from_email`, `to_email`); subject is `[Bambuddy] <title>` and the body is the rendered message.
  Success is `Email sent successfully`; validation errors are
  `SMTP server, from email, and to email are required` / `Username and password are required when
  authentication is enabled`.
- **both the P4 and the simulator** also deliver `webhook` (generic `{title, message, source}`
  or `slack` `{text}` payloads, optional `auth_header`), `ntfy`, `discord`, `gotify`, `bark`,
  `telegram`, `pushover`, `callmebot` and `homeassistant` over HTTP(S) with SSRF guards for
  local/private URLs. The firmware uses a compact lwIP + mbedTLS + ESP-IDF certificate-bundle
  client (`components/bam_notifications/bam_notifications.cpp`, 10 s socket timeouts, HTTP
  status parsed, non-2xx reported as `HTTP <status>`); the simulator uses `urllib`. Only
  `notify` still reports `Notify! delivery is not available on this device`.
- Every test delivery appends a `test` log row (success or error text) and updates
  `last_success` / `last_error` + `last_error_at`; `app-message` deliveries log `app_message`.
  Logs hide provider names/errors when the provider is outside the caller's printer scope and
  are filtered by scope (printer id or null-printer rows whose provider is in scope).

## Notification templates (`/api/v1/notification-templates`)

- `GET /notification-templates` (+ `/`) -> 44 seeded templates (`is_default=true`), ordered by id;
  `GET /notification-templates/{id}` -> one (404 `Template not found`).
- `PUT /notification-templates/{id}` updates `title_template` (1..200 chars) and/or
  `body_template` (1..2000; `null` leaves unchanged; empty/too long -> `422`).
- `POST /notification-templates/{id}/reset` restores the default title/body for that event type.
- `GET /notification-templates/variables` returns `{event_type, event_name, variables,
  supports_photo}` for every event type from the generated defaults JSON.
- `POST /notification-templates/preview` takes `{event_type, title_template, body_template}` and
  renders it with upstream `SAMPLE_DATA` (unknown placeholders removed).
- Gates: `notification_templates:read` for all reads/preview, `notification_templates:update` for
  PUT/reset. Templates are seeded on init (`notification_defaults.json`, extracted from upstream
  `models/notification_template.py` / `schemas/notification_template.py` / route event names).

## User email preferences (`/api/v1/user-notifications/preferences`)

`GET` returns `{notify_print_start, notify_print_complete, notify_print_failed,
notify_print_stopped}` (all true by default; auth off returns defaults). `PUT` requires
`notifications:user_email`, all four boolean fields, auth enabled, and a user with an email
address (`400 User must have an email address to receive notifications`); stores/upserts
`user_email_preferences`.

## Background sweepers (`main/sweepers.cpp`, `run_sweepers()` in the simulator)

Runs every 15 minutes on the P4 in a FreeRTOS task (stack 6144, low priority) and is exposed as
`sim.run_sweepers(now)`; mirrors upstream's 15-minute asyncio sweepers:

- **Auth pruning**: removes `auth_ephemeral_tokens` with `expires_at < now`,
  `auth_rate_limit_events` older than 1 day and `user_otp_codes` expired more than 1 day ago.
- **Library trash retention**: reads `library_trash_retention_days` (1..365, default 30) and
  hard-deletes trashed `library_files` rows past retention (bytes/thumbnail unlink, tag rows and
  queue reference release via the existing hard-delete path).
- **Library auto-purge**: when `library_auto_purge_enabled` is true, throttled to once per 24 h
  via `library_auto_purge_last_run`; moves active non-external files matching
  `library_auto_purge_days` (7..3650, default 90) and
  `library_auto_purge_include_never_printed` (default true) to trash.
- **Archive auto-purge**: when `archive_auto_purge_enabled` is true, throttled to once per 24 h
  via `archive_auto_purge_last_run`; purges non-favorite archives past
  `archive_auto_purge_days` (7..3650, default 365) keeping favorites and printing queue rows;
  respects `archive_auto_purge_stats` (soft-delete vs hard-delete with queue cascade).

The simulator starts a daemon sweeper thread when run normally; tests call `run_sweepers(now)`
directly for deterministic time control (`tests/test_simulator_sweepers.py`).

## Known deviations

- Notification trigger dispatch for live printer/queue/sweeper events needs the printer
  connectivity layer (no live events are generated by the P4 yet); test/app-message delivery
  and provider CRUD are functional. `notify` companion delivery and provider-specific
  photo/action payloads are deferred.
- Notification photo cache and `notify` companion worker are not implemented.
- Template/delivery caching for performance is not implemented (reads hit SQLite directly).
