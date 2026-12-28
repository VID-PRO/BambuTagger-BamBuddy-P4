# WLED spool search (Filament search → shelf LEDs)

Port of Bambuddy's **WLED spool search** feature (`docs/wled-spool-search.md` in
the Bambuddy working tree). While the Filament/Inventory search is active, the
matching spools light up on the WLED strips mapped to their storage shelves via
the existing WLED controllers/segments. Existing printer-status presets remain
untouched: the search only writes the configured shelf segments.

## Behavior

- Layout: each shelf is wired row by row in a **zigzag** starting at the top
  left; a spool occupies `pixels_per_spool` consecutive LEDs. The location is
  parsed from `storage_location` using the shared location format (default
  `{shelf} Row {row} Col {col}`; `{shelf}`, `{row}`, `{col}` exactly once,
  case-insensitive literals, flexible whitespace).
- Visuals: configured highlight colour or the spool's own `rgba` when
  `spool_color` is enabled; brightness 0–100; optional pulse fades between 28 %
  and 100 % over 1.6 s.
- WLED API: `{"on": true, "tt": 0}` switches a controller on before per-LED
  frames; frames are `{"seg":[{"id":X,"i":[...]}]}` with full LED arrays (black
  for unlit LEDs). Arrays longer than 256 colours are split into sequential
  requests using WLED's start-index form; multiple segments of one controller
  share a request up to 256 colours.
- Clearing the search sends `{"seg":[{"id":X,"frz":false}]}` for touched
  segments only, so earlier effects resume. Only shelves with matches are
  touched. Empty search clears even when filters are set.
- Unreachable controllers retry with exponential backoff (2 s, 4 s, …, max 30 s)
  without blocking the Filament page; a pending clear is retried too. A new
  search/clear resets the backoff window.
- Configuration is stored in the `settings` table under
  `wled_spool_search_config` (JSON, same shape as Bambuddy); schema stays
  v28 / 50 tables. Invalid stored JSON falls back to defaults.

## Configuration

Defaults: `enabled=false`, `location_format="{shelf} Row {row} Col {col}"`,
`brightness=100`, `color="#00E676"`, `pulse=true`, `spool_color=false`,
`shelves=[]`.

Limits: at most 4 shelves, names 1–100 chars (trimmed, unique
case-insensitively), enabled shelves require a WLED URL (`http://` or
`https://`, no credentials, max 500; metadata/link-local/numeric-encoded IPs
rejected), segment ID 0–31, rows/cols 1–12, pixels per spool 1–8, at most 300
LEDs per shelf, enabled shelves may not share the same `(url, segment_id)`.

## REST API

All endpoints live under `/api/v1/inventory/wled-search`:

| Method | Path | Permission | Description |
| --- | --- | --- | --- |
| GET | `/config` | `inventory:update` | Read the stored (or default) configuration |
| PUT | `/config` | `inventory:update` | Validate, persist and apply immediately (active highlight recomputed) |
| POST | `/highlight` | `inventory:read` | Highlight matching spools; empty list clears |
| POST | `/clear` | `inventory:read` | Clear highlight and unfreeze touched segments |
| POST | `/test-connection` | `inventory:update` | `GET <url>/json/info`; returns `{name, version, leds, max_segments}`; 422 invalid URL, 502 WLED error (`WLED returned HTTP <code>` / `Could not connect to WLED`) |

`inventory:update` maps to the `can_manage_inventory` API-key scope, so SpoolBuddy's
standard API key (and other inventory-managing keys) can load/save the WLED config and
run connection tests. `printers:update` is admin-only for API keys.

`POST /highlight` accepts either the payload sent by the Filament page (works
for Spoolman IDs too; duplicate/negative IDs skipped, first duplicate wins):

```json
{"spools": [{"id": 12, "storage_location": "Billy-01 Row 2 Col 5", "rgba": "FF0000FF"}]}
```

or internal spool IDs looked up in the active (non-archived) `spool` rows:

```json
{"spool_ids": [12, 13]}
```

Response: `{"active": true, "matched_spools": 1, "located_spools": 1, "shelves": [{"name": "Billy-01", "count": 1}]}`.

## SPA

- `scripts/spa_overlay/WLEDSpoolSearchSettings.tsx` + `wledSpoolSearch.ts`
  are copied into the cached upstream SPA by `scripts/apply_spa_branding.py`;
  the section is rendered inside **Settings → WLED** right below
  `WLEDSettings` (`registerSettingsSearch` anchors it at
  `card-wled-spool-search`).
- The overlay adds the WLED spool-search types/API helpers to
  `api/client.ts` (including `highlightWledSpools`), patches `SettingsPage.tsx`
  and hooks `InventoryPage.tsx`: while the search text is non-empty, the
  visible/filtered spools (`id`, `storage_location`, `rgba`) are posted after a
  180 ms debounce; empty results/clearing sends `[]`; leaving the page releases
  an active highlight immediately.
- Translations for all 17 locales are stored in
  `scripts/spa_overlay/wled_spool_search_locales.json` and injected after the
  `wled: {` block.

## Storage / domain note

WLED shelf locations rely on free-text `storage_location` values such as
`Billy-01 Row 2 Col 5`. The simulator and firmware spool create/update now
auto-create a `locations` row when the name does not exist (upstream
`resolve_location_by_name(create=True)`), instead of dropping free text.

## Implementation / tests

- Firmware: `components/bam_wled_search/bam_wled_search.{h,cpp}` - config
  validation/storage, location parser, zigzag plan, pulse frames, WLED JSON
  client (lwIP sockets, plain `http://` WLED URLs; `https://` is accepted by
  validation but not connected by the device client), FreeRTOS worker with
  120 ms debounce, 100 ms tick and retry backoff; routes in
  `main/http_api.cpp`; boot init in `main/main.cpp`.
- Simulator: `tools/wled_spool_search.py` (stdlib port of schema/service/manager)
  and routes in `tools/simulate_p4.py`; manager initialised from the DB at
  startup.
- Tests: `tests/test_simulator_wled_spool_search.py` (location parsing, zigzag
  mapping, colours/pulse, config validation/persistence, REST endpoints,
  Spoolman payload, test-connection, manager pulse/debounce/segment switching/
  backoff/reset, SPA overlay injection/idempotence).
- `tests/test_simulator_domain.py` pins the auto-created storage location.
