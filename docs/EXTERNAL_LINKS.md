# Phase 2c — External sidebar links (core)

Subset of upstream `models/external_link.py` + `api/routes/external_links.py`: sidebar links
with `sort_order`, CRUD and drag-drop reorder. Schema v9 adds `external_links` and
`external_link_badges` (23 tables total). Firmware in `components/bam_domain/` (core CRUD) +
`main/http_api.cpp`; simulator mirror + `tests/test_simulator_external_links.py`.

## Endpoints

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/external-links` (and `/`) | `external_links:read` | Ordered by `sort_order, id`; `badge_count` is `null` until callers report badges |
| `POST` | `/api/v1/external-links` | `external_links:create` | `name` 1..50, `url` 1..500 starting `http://`/`https://`, `icon` ≤50 default `"link"`, `open_in_new_tab` default `false`; appended at `max(sort_order)+1` (0 for the first) |
| `GET` | `/api/v1/external-links/{id}` | `external_links:read` | `404 External link not found` |
| `PATCH` | `/api/v1/external-links/{id}` | `external_links:update` | `IgnoresNullForRequiredColumns`: `null` leaves name/url/icon/open_in_new_tab unchanged; `url` must keep the http(s) prefix; `icon: ""` is stored/returned as `""` |
| `DELETE` | `/api/v1/external-links/{id}` | `external_links:delete` | `{"message": "External link '<name>' deleted"}` |
| `PUT` | `/api/v1/external-links/reorder` | `external_links:update` | Body `{"ids": [id, ...]}`; existing ids get `sort_order = index`, unknown ids ignored, returns the new ordered list |

Response fields: `name, url, icon, open_in_new_tab, id, custom_icon, sort_order, created_at,
updated_at, badge_count` (timestamps ISO with `T`). API-key scopes: `external_links:read` →
`can_read_status`; writes are admin-only for API keys (not in the upstream API-key scope map).

## Deferred

- `PUT /api/v1/external-links/badge` (app badge reporting via `can_send_notifications`/`notifications:update`)
  and `external_link_badges` writes; `badge_count` is therefore always `null` for now.
- Custom icon upload/get/delete (`POST/DELETE /external-links/{id}/icon`, media-token `GET` icon)
  and `/sdcard/bambuddy/icons/` file storage — will land with the media/upload infrastructure.
