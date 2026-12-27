#pragma once

// Phase 2c realtime WebSocket hub behind GET /api/v1/ws?token=<ws-token>.
//
// Mirrors upstream api/routes/websocket.py + core/websocket.py:
// - auth disabled: handshake accepted without token (anonymous connection);
// - auth enabled: the token (minted by POST /api/v1/auth/ws-token) is verified
//   in the pre-handshake callback (esp_http_server closes the socket without a
//   101 upgrade when it is missing/invalid/expired/outlived or when the
//   principal no longer holds websocket:connect);
// - incoming JSON {"type":"ping"} gets {"type":"pong"}; {"type":"get_status"}
//   is accepted but produces no reply until MQTT telemetry exists;
// - broadcasts send JSON text frames to every connection whose token is still
//   valid and whose principal still holds websocket:connect (invalid sockets
//   are closed with 4401 when the next broadcast notices);
// - printer scoping for restricted groups/API keys is not enforced yet.
//
// Broadcasts are called from HTTP handlers (the single httpd task), so frame
// sends are serialized with request handling.

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

// Stores the server handle used for async frame sends (call after httpd_start).
void bam_ws_hub_init(httpd_handle_t server);

// httpd_uri_t hooks: ws_pre_handshake_cb and handler for GET /api/v1/ws.
esp_err_t bam_ws_pre_handshake(httpd_req_t *req);
esp_err_t bam_ws_handler(httpd_req_t *req);

// Sends `json_text` as a text frame to every still-authorized client.
void bam_ws_broadcast_json(const char *json_text);
// Sends a Close frame (with 2-byte big-endian code) to every client and drops them.
void bam_ws_close_all(uint16_t code);

// Typed helpers matching the upstream broadcast payloads.
void bam_ws_broadcast_inventory_changed(void);
void bam_ws_broadcast_spool_assignment_changed(int64_t printer_id, int64_t ams_id, int64_t tray_id);
void bam_ws_broadcast_printer_locations_changed(void);
void bam_ws_broadcast_printer_plates_changed(int64_t printer_id, bool has_remaining, int64_t remaining,
                                             bool has_capacity, int64_t capacity);
void bam_ws_broadcast_archive_created(bool has_printer, int64_t printer_id);
void bam_ws_broadcast_archive_updated(bool has_printer, int64_t printer_id);
void bam_ws_broadcast_library_files_changed(void);

#ifdef __cplusplus
}
#endif
