# BuddySearch configuration (Settings tab)

Host/software slice porting SpoolBuddy's **System → BuddySearch** card to the
Bambuddy settings UI. The upstream Bambuddy SPA is extended at build time by
`scripts/apply_spa_branding.py`; no upstream source file is forked in git.

## UI

- `scripts/spa_overlay/BuddySearchSettings.tsx` is copied into the cached
  upstream SPA and rendered as a new **BuddySearch** tab in **Settings**.
- The tab is placed directly **below WLED** in the Settings navigation (not in
  the alphabetically sorted tab list); without WLED permission it appears at
  the end of the list. The settings search registers
  `settings.tabs.buddysearch` (label/fallback `BuddySearch`).
- The card mirrors SpoolBuddy:
  - up to 8 host inputs (hostname or IP only; `http://` is added
    automatically), add/remove rows, save button with enabled/disabled badge;
  - **Find BuddySearch devices** button running the mDNS scan and listing
    discovered devices (hostname/IP, version, chip) with **Add** buttons;
  - read-only when the user lacks `settings:update` (viewing needs
    `settings:read`).
- Locale keys are injected by `apply_spa_branding.py`: `settings.tabs.buddysearch`
  in all 17 locales, full English/German `settings.buddysearch.*` strings
  (other locales fall back to the English strings built into the component).

## API

All routes live under `/api/v1/buddysearch` and are permission-gated like
`/api/v1/settings` when auth is enabled:

| Method | Path | Permission | Notes |
| --- | --- | --- | --- |
| `GET` | `/api/v1/buddysearch/config` (and `/`) | `settings:read` | `{urls, enabled, max_targets: 8, discovery}`; default `["http://bambutagger-buddysearch.local"]` until saved; `[]` disables forwarding; `503` when the SD database is not ready |
| `PUT`/`PATCH`/`POST` | `/api/v1/buddysearch/config` (and `/`) | `settings:update` | Body `{"urls": [...]}` or legacy `{"url": "..."}` / `{"buddysearch_url": "..."}`; returns the same config object; validation errors `422` |
| `POST` | `/api/v1/buddysearch/scan` (and `/`) | `settings:update` | Runs mDNS discovery synchronously and returns the `discovery` object |
| `POST` | `/api/v1/buddysearch/search` (and `/`) | `inventory:read` | Body `{"query": "...", "ids": [1, 2, ...]}`; queues forwarding to every configured target (`POST <url>/api/search` with the same JSON body, max 512 ids), returns `{"ok", "targets", "queued", "changed"}` |
| `GET` | `/api/v1/buddysearch/locations` (and `/`) | `settings:read` | `{locationFormat, led, saved, targets:[{url, loaded, allowedPins, shelves}], sync}` merged from `buddysearch_locations` and the current target list; `503` when the SD database is not ready |
| `PUT`/`PATCH`/`POST` | `/api/v1/buddysearch/locations` (and `/`) | `settings:update` | Body `{locationFormat, led, targets:[{url, shelves:[4x{name,pin,enabled,rows,cols,pixelsPerSpool}}]}]`; validates, stores and pushes to every target; returns the updated locations object including per-device `sync.results` |
| `POST` | `/api/v1/buddysearch/locations/pull` (and `/`) | `settings:update` | Body `{includeShared: true|false}`; `GET <url>/api/config` from every target, merges per-device shelves/allowed pins (and shared format/LED when `includeShared`), returns the locations object with `sync.results` |

`urls` entries are normalized like SpoolBuddy: surrounding whitespace is
trimmed, `http://` is accepted or prepended, trailing slashes are stripped,
`https://` / other schemes / paths / whitespace / `? # @` are rejected,
addresses longer than 180 characters are rejected, at most 8 entries and no
duplicates after normalization. Validation errors mirror SpoolBuddy
(`detail` strings in German). The update is persisted as a JSON array in the
`settings` table under key `buddysearch_urls` - no schema/table change (still
schema v28 / 50 tables).

`discovery` shape (same in `GET /config`, update responses and `/scan`):

```json
{
  "running": false,
  "done": true,
  "generation": 2,
  "message": "1 BuddySearch-Gerät gefunden.",
  "results": [
    {
      "host": "192.168.1.200:8080",
      "hostname": "bambutagger-buddysearch.local",
      "ip": "192.168.1.200",
      "version": "1.2.3",
      "chip": "ESP32-S3",
      "mac": "AA:BB:CC:DD:EE:FF"
    }
  ]
}
```

### Inventory/Filament search forwarding

The upstream **Filament** (Inventory) page is patched by
`scripts/apply_spa_branding.py` (helper `scripts/spa_overlay/buddySearchForward.ts`):
whenever the global search is active (`search.trim()` non-empty) the page sends
the shown/filtered spool IDs to `POST /api/v1/buddysearch/search` after a 250 ms
debounce (deduplicated by `query + ids`); an empty search sends
`{"query":"","ids":[]}`, clearing the highlight on all BuddySearch devices.
Forwarding is fire-and-forget, so failures never disturb the inventory UI.
The backend coalesces rapid edits (120 ms, stopping a stale broadcast when a
newer search arrives) and broadcasts `POST <target>/api/search` with
`{"query": "<search>", "ids": [...]}` (max 512 ids) to all configured targets.
With no configured targets the request still succeeds (`targets: 0`,
`queued: false`) and nothing is sent.

### BuddySearch device settings (Location-Format, LED, shelves)

Ports SpoolBuddy's **Lagerorte** central config into the same Settings tab:

- The simulator/firmware stores the shared `locationFormat` (default
  `{shelf} Row {row} Col {col}`, `{shelf}`/`{row}`/`{col}` exactly once, max 63
  chars), the shared LED appearance (`brightness` 0..100, `highlightColor`
  `#RRGGBB` normalized upper-case, `pulse`, `spoolColor`) and up to 4 shelf slots
  per configured BuddySearch host (`name` ≤ 31 chars, `pin` from the device's
  `allowedPins` or fallback `10, 11, 12, 13, 14, 17, 18`, `enabled`, `rows`/`cols`
  1..12, `pixelsPerSpool` 1..8, max 300 LEDs per shelf) under the settings key
  `buddysearch_locations` (JSON; schema stays v28 / 50 tables).
- **Von Geräten laden** calls `GET <url>/api/config` for every configured host
  (response wrapper `{config:{bambuddy:{locationFormat}, led:{brightness,
  highlightColor, pulse, spoolColor, allowedPins, shelves}}}`), validates that
  exactly 4 shelves are returned, merges per-device values and — with
  `includeShared` — the shared format and LED values from the first reachable
  device. On Settings -> BuddySearch the UI auto-pulls once for unloaded
  targets (`includeShared = !saved`), like SpoolBuddy does on opening Lagerorte.
- **Speichern & an alle Geräte verteilen** validates all inputs (at least one
  enabled shelf per device, shelf names unique across all devices
  case-insensitively, pins unique per device among enabled shelves, at least one
  BuddySearch target configured), persists the config and pushes to each host:
  `PUT /api/config/bambuddy` with `{"locationFormat": ...}` followed by
  `PUT /api/config/led` with the LED fields and that device's 4 shelves. Push
  failures are reported per device in `sync.results` (other devices still get
  the update; config remains saved).
- The UI shows the device settings cards even when a device is offline/unloaded
  (with placeholder shelves, badge "Nicht geladen" and the sync error message);
  editing/saving is disabled without `settings:update`.
- `.local` hostnames are resolved via mDNS before any HTTP request
  (`GET /api/meta`, `/api/config`, `/api/search`): the simulator sends an mDNS A
  query/listens on port 5353 joined to 224.0.0.251, the firmware uses
  `espressif/mdns` `mdns_query_a`; the scan also now binds 5353 correctly to
  receive multicast responses.

Discovery queries `_http._tcp.local` via mDNS (2.5 s timeout, max 24
candidates, `buddy`/`spool` names prioritized), then verifies each candidate
with `GET http://<host>/api/meta` (1.2 s timeout) and accepts it only when the
JSON `name` contains `BuddySearch`. Scan failures are reported in `message`
with HTTP 200, like SpoolBuddy (`mDNS-Suche fehlgeschlagen: ...`, `Keine
BuddySearch-Geräte im lokalen Netzwerk gefunden.`).

API keys: `settings:read` maps to `can_read_status`, so a status API key can
read the config; updates and scans are admin-only for API keys (not in the
upstream API-key scope map), exactly like `/api/v1/settings` updates.

## Implementation

- Firmware: `components/bam_buddysearch/bam_buddysearch.{h,cpp}` - settings
  read/write via `bam_storage`, validation for URLs + locations config,
  `espressif/mdns` (`mdns_query_ptr`, `mdns_query_a`) + lwIP socket HTTP client
  (`GET/PUT/POST` with chunked decoding and `.local` resolution); a FreeRTOS
  worker (`buddy_fwd`) coalesces search updates and POSTs them to `/api/search`;
  locations pull/push run synchronously in the settings handlers with 1.5 s
  timeouts; routes in `main/http_api.cpp`. `main/idf_component.yml` adds the
  managed `espressif/mdns` dependency.
- Simulator: `tools/simulate_p4.py` mirrors the same endpoints, validation,
  storage and messages; mDNS A/PTR queries use stdlib UDP sockets on port 5353
  joined to the multicast group, HTTP uses urllib with `.local` resolution; a
  daemon worker thread coalesces and forwards searches.
- UI: `scripts/spa_overlay/BuddySearchSettings.tsx` (hosts + search forwarding
  endpoint calls) and `scripts/spa_overlay/BuddySearchLocations.tsx`
  (Location-Format, LED and per-device shelves with auto-pull/push results),
  copied and patched into SettingsPage/InventoryPage/locales by
  `scripts/apply_spa_branding.py`.
- Tests: `tests/test_simulator_buddysearch.py` (config defaults/persistence,
  normalization/validation, scan success/empty/failure + real `/api/meta`
  HTTP probe, DNS packet parsing + `.local` A lookup/cache, search forwarding to
  a local sink + clear payload + 512-id cap, locations defaults/save/push/pull +
  validation/per-target errors, permissions/API keys, missing SD 503, SPA
  overlay injection order/idempotence).

## Deferred

- Live hardware verification of mDNS discovery and BuddySearch POST delivery on
  the ESP32-P4 board (the firmware build compiles the same flow; the simulator
  exercises it against local HTTP sinks).
