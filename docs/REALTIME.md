# Phase 2c — Realtime WebSocket (`/api/v1/ws`) and domain events

First Phase-2c slice: a native WebSocket endpoint with the upstream token gate and live domain
broadcasts. Firmware: `main/ws_hub.h` / `main/ws_hub.cpp` (hub + pre-handshake auth) and the
domain event hook in `components/bam_domain/` (`bam_domain_set_event_callback`); simulator:
`tools/simulate_p4.py` (`_WsHub`, `Handler._handle_websocket`, `ws_broadcast_*`). The opaque
token minters/verifiers come from Phase 1e (see [AUTH.md](AUTH.md)).

Upstream references (pinned revision in `upstream.lock.json`):

- `backend/app/api/routes/websocket.py` — `/api/v1/ws` connect auth, initial statuses, ping,
  `get_status`
- `backend/app/core/websocket.py` — `ConnectionManager` broadcast payloads
- `backend/app/api/routes/{inventory,printers,printer_locations}.py` — broadcast call sites

Build options enabled in `sdkconfig.defaults`: `CONFIG_HTTPD_WS_SUPPORT=y`,
`CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT=y`; `httpd` runs with `max_open_sockets = 10`.

## Endpoint

`GET /api/v1/ws?token=<ws-token>` with `Upgrade: websocket` (RFC 6455). No HTTP response for
plain GETs without the upgrade headers (firmware: server closes after the failed handshake).

### Connection auth

- **Auth disabled:** the handshake is accepted without a token (anonymous connection); every
  broadcast is delivered.
- **Auth enabled:** `token` must be an unexpired `websocket` token minted by
  `POST /api/v1/auth/ws-token` (Phase 1e). The **pre-handshake callback**
  (`bam_ws_pre_handshake`) verifies the token and
  `bam_auth_ws_principal_may_connect(username, api_key_id)` **before** `esp_http_server`
  answers the upgrade. Missing/invalid/expired/outlived tokens, `media` tokens and principals
  that no longer hold `websocket:connect` are refused: the TCP socket is closed without a 101
  upgrading (the simulator answers `HTTP 403 Forbidden`, matching Starlette closing before
  `accept()`).
- After the upgrade the handler re-checks `ws_auth_ok` once more (session ended during connect →
  Close 4401). `POST /api/v1/auth/setup` and `/auth/disable` close all connected clients with
  Close 4401 so clients reconnect with the new auth state.
- API-key ws tokens connect with principal username `""` + the key id; JWT tokens with the
  username; auth-off anonymous connections carry `""`/no key.
- At most **8 concurrent clients** (`kMaxClients` / `WS_MAX_CLIENTS`); a ninth gets Close 1013.
- **Revalidation on every broadcast:** before sending, each client is re-checked (mirrors
  upstream token/scope refresh): socket still a WebSocket, token still present/unexpired/not
  outlived and API-key prefix still matching (`bam_auth_verify_ws_token`), and the principal
  still passes `websocket:connect` (`bam_auth_ws_principal_may_connect`). A client that fails
  receives Close **4401** and is dropped. Invalid JSON input also closes the socket (simulator
  sends Close 1003; firmware returns an error which closes it).

### Client → server messages (JSON text frames)

| Message | Behaviour |
| --- | --- |
| `{"type": "ping"}` | Reply `{"type": "pong"}` to that socket |
| `{"type": "get_status", "printer_id": N}` | Accepted; **no reply yet** — there is no live MQTT printer state in Phase 2c-first-slice (upstream replies `printer_status` only when `printer_manager` has a state for that printer) |
| any other JSON object | Ignored |
| non-JSON / binary / continuation / frame > 2048 bytes | Connection is closed |

RFC 6455 control frames are handled by `esp_http_server` (PING → PONG automatically in the
firmware; the simulator replies explicitly). No initial `printer_status` frames are sent on
connect for the same reason (no connected printers / live telemetry yet).

### Server → client events (JSON text frames)

Payloads match upstream `ws_manager.broadcast(...)` messages. They are emitted by
`components/bam_domain` **after successful commits and outside the DB lock**, through the
callback registered by `bam_http_start` (`bam_domain_set_event_callback(bam_ws_broadcast_json)`);
the simulator calls the matching `ws_broadcast_*` helpers in the same places.

| Event | When | Payload |
| --- | --- | --- |
| `inventory_changed` | Inventory locations create/update/delete; spools create/update/delete/archive/restore/reset-consumed-counter. Filament catalog writes stay silent (upstream `filaments.py` broadcasts nothing). | `{"type":"inventory_changed"}` |
| `spool_assignment_changed` | Assignment create (target slot); `move=true` also announces each vacated slot **before** the target slot; assignment delete; spool delete/archive announce each freed slot **after** `inventory_changed`. | `{"type":"spool_assignment_changed","printer_id":P,"ams_id":A,"tray_id":T}` |
| `printer_locations_changed` | Printer locations create/patch/delete/assign. | `{"type":"printer_locations_changed"}` |
| `printer_plates_changed` | `PATCH /api/v1/printers/{id}` when the body carries `plate_capacity` or `plates_remaining`. | `{"type":"printer_plates_changed","printer_id":P,"data":{"plates_remaining":int\|null,"plate_capacity":int\|null}}` |
| `archive_created` | Archive upload (`POST /api/v1/archives/upload` on success). | `{"type":"archive_created","data":{"printer_id":P\|null}}` |
| `archive_updated` | Archive PATCH, favorite toggle, delete, source upload/delete, F3D upload/delete, `POST /archives/upload-source` (after successful commit). | `{"type":"archive_updated","printer_id":P\|null,"data":{"printer_id":P\|null}}` |
| `library_files_changed` | Library mutations: file upload/update/soft+hard delete/restore/trash-empty, folder create/update/delete, tags create/update/delete/bulk-assign, variant-group create/update/members/delete, move, bulk-delete, purge (not GETs or settings PUTs). | `{"type":"library_files_changed","data":{}}` |

Not yet emitted / not ported: `printer_status`, `print_start`, `print_complete`,
`print_confirm_request`, `missing_spool_assignment`, queue toasts (`queue_item_*`),
`spoolbuddy_*` — these depend on MQTT/FTPS telemetry, scheduler dispatch or SpoolBuddy
features from the remaining Phase-2c work. Archive and library writes now emit
`archive_created`, `archive_updated` and `library_files_changed` (table above).

## Deviations / deferred

- **Printer scoping (#1727) is enforced per broadcast:** events carrying a numeric
  `printer_id` (top-level, or `data.printer_id` for `archive_created`) are only sent to a
  connected client when that client's token principal (JWT user or API-key token) resolves to
  an unrestricted scope or a scope containing that printer. The scope is re-resolved from the
  DB on every filtered broadcast, so group/API-key scope changes apply to open sockets without
  a reconnect (fail-closed when the principal/token/key is gone or disabled). Unscoped events
  (`inventory_changed`, `printer_locations_changed`, `library_files_changed`) and events whose
  `printer_id` is null go to every authorized client; archive events carry only the archive's
  own `printer_id`, not run printers, so an archive with a null printer is visible to all.
- **No live telemetry:** `/api/v1/ws` does not send initial `printer_status` frames and
  `get_status` is a no-op until the MQTT printer client exists.
- **Refusal semantics:** a rejected handshake on the P4 closes the TCP connection before the
  WebSocket upgrade (pre-handshake callback), not with a Close 4401 frame; the simulator
  returns HTTP 403. Mid-session revocations use Close 4401.
- **`get_status` / queue toasts** as above; user-targeted broadcasts
  (`broadcast_to_user` for queue notifications) are not implemented.
- The firmware tracks clients by socket fd and validates with `httpd_ws_get_fd_info` before
  sending; broadcasts happen from the single httpd task (HTTP handlers), so frames are
  serialized with request handling.

## Tests

`tests/test_simulator_websocket.py` runs a real `ThreadingHTTPServer` with a stdlib RFC 6455
client and pins: handshake acceptance/refusal (403 for missing/invalid/media/expired tokens),
API-key ws tokens, ping/pong, silent `get_status`/unknown messages, every event payload and
ordering above (including fan-out to multiple clients and vacated slots), auth-toggle closure
(4401), token deletion/expiry/key disable/permission removal closing sockets on the next
broadcast, and invalid-JSON closing with 1003.
`tests/test_simulator_printer_scope_ws.py` covers per-printer event filtering for restricted
JWT and API-key clients, null-printer/unscoped fan-out, and live scope changes on open sockets.
