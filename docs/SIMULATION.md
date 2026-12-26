# Web-UI simulation on the host

The Phase-1 firmware exposes `GET /api/health`, `GET/PUT/PATCH /api/v1/settings`,
`GET /api/v1/auth/status` and static SPA hosting on port 8000. To try the HTTP/Web-UI access
without a flashed ESP32-P4-NANO-WIFI6-DB, a host simulator is included in `tools/`.

## Start

```powershell
python tools/simulate_p4.py
# -> http://127.0.0.1:8080
```

Options:

| Option | Default | Meaning |
| --- | --- | --- |
| `--host` | `127.0.0.1` | Bind address (use `0.0.0.0` to reach it from the LAN) |
| `--port` | `8080` | HTTP port (the real firmware uses 8000) |
| `--ip` | `192.168.88.220` | Simulated Ethernet IPv4 reported by `/api/health` |
| `--no-sd` | off | Simulate an unmounted/missing microSD card (safe-mode display) |

The simulator uses only the Python standard library (`http.server`, `sqlite3`); no packages to
install. It serves:

- `GET /api/health` — same JSON schema as `main/http_api.cpp` (`status`, `service`, `board`,
  `firmware_version`, `upstream_target`, `storage`, `database`, `network`, `uptime_ms`)
- `GET/PUT/PATCH /api/v1/settings` (and trailing slash) — SQLite-backed Phase-1 settings subset
  (same table/defaults/validation as `components/bam_storage`), stored in `.sim/bambuddy.db`
  (git-ignored; use `--reset-sim-db` to reset)
- `GET /api/v1/auth/status` — Phase-1 placeholder (`auth_enabled: false`, `requires_setup: false`)
- `GET /` — Phase-1 Web-UI preview (`tools/sim_web/index.html`) with the BambuTagger logo from
  `Logo/`, live `/api/health` data, SQLite status, SD layout preview, raw API response and the
  roadmap.

Example API checks against the simulator:

```powershell
Invoke-RestMethod http://127.0.0.1:8080/api/health
Invoke-RestMethod http://127.0.0.1:8080/api/v1/settings
Invoke-RestMethod http://127.0.0.1:8080/api/v1/settings -Method Patch `
  -ContentType 'application/json' -Body '{"currency":"EUR","auto_archive":false}'
```

## What is simulated vs. real

| Simulated | Real implementation |
| --- | --- |
| `/api/health`, `/api/v1/settings`, `/api/v1/auth/status` values | `main/http_api.cpp` + `components/bam_storage` on ESP32-P4 |
| Host SQLite file `.sim/bambuddy.db` (Python `sqlite3`) | SQLite 3.54.1 on microSD via `esp_sqlite3` (`/sdcard/bambuddy/bambuddy.db`) |
| Phase-1 preview page | Later: upstream React SPA built with `npm run build` and served from `/sdcard/bambuddy/static` |
| SD layout list (demo data) | Data directories created on microSD at boot |

The simulator intentionally does **not** fake the full Bambuddy REST API; it verifies the access
path, health contract and storage/network presentation while the native port grows.

## Screenshots

The images in `docs/screenshots/` were captured from this simulator (headless Chrome,
1280 px viewport):

- `simulation-overview.png` — dashboard viewport (board, storage, network, API response)
- `simulation-full.png` — full page including SD layout and next-steps roadmap

Regenerate after UI changes:

```powershell
# with the simulator running on 127.0.0.1:8080
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,900 `
  --virtual-time-budget=4000 --screenshot=docs/screenshots/simulation-overview.png http://127.0.0.1:8080/
chrome --headless=new --disable-gpu --hide-scrollbars --window-size=1280,1240 `
  --virtual-time-budget=4000 --screenshot=docs/screenshots/simulation-full.png http://127.0.0.1:8080/
```
