# BambuTagger-BamBuddy-P4

Native ESP-IDF port of the **[Bambuddy](https://github.com/maziggy/bambuddy)** server to the
**Waveshare ESP32-P4-NANO-WIFI6-DB** — persistent storage on microSD, wired 100 Mbps Ethernet,
Wi-Fi 6 / Bluetooth 5 LE through the onboard ESP32-C5 co-processor.

Repository: <https://github.com/VID-PRO/BambuTagger-BamBuddy-P4> · Upstream: <https://github.com/maziggy/bambuddy>

> [!IMPORTANT]
> **Feasibility / approach:** Upstream Bambuddy is a Python 3.11+ / FastAPI / SQLAlchemy server
> with 498 backend-app Python files (~252,000 lines), 75 route modules exposing 873 API
> endpoints, 233 service modules, 73 SQLAlchemy models, a React SPA with 41 pages, and host
> tooling (ffmpeg, PDFium, git, slicers, …). The ESP32-P4 has no MMU/Linux and only 32 MB PSRAM +
> 16 MB flash, so "migrating the full server" cannot mean running the Python stack. This project
> is a **native C++/ESP-IDF reimplementation** that keeps Bambuddy's HTTP API, data model and
> web UI compatible, runs the database and files from the SD card, and tracks upstream commits
> through an import/porting workflow. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
> [docs/upstream/INVENTORY.md](docs/upstream/INVENTORY.md) and
> [docs/ROADMAP.md](docs/ROADMAP.md).

## Hardware

| Component | Detail |
| --- | --- |
| Board | **Waveshare ESP32-P4-NANO-WIFI6-DB** (SKU 35554) |
| SoC | ESP32-P4NRW32X, dual-core RISC-V HP up to 360 MHz + LP core, FPU/DSP, 32 MB PSRAM in package |
| Flash | 16 MB NOR flash |
| Wireless | ESP32-C5-MINI-1U co-processor: 2.4/5 GHz Wi-Fi 6 + Bluetooth 5 LE via ESP-Hosted over 4-bit SDIO |
| Ethernet | 100 Mbps RJ45, internal EMAC (RMII) + IP101GRI PHY (address 1) |
| Storage | microSD slot on SDIO 3.0 / SDMMC 4-bit (power enable GPIO45 active low) |
| Other | MIPI-DSI, MIPI-CSI, USB 2.0 HS OTG, ES8311 audio, PoE module header |

**Storage:** everything persistent lives on the microSD card under `/sdcard/bambuddy/`
(SQLite database `bambuddy.db`, archives, library, backups, logs, uploaded frontend, certificates
and configuration). Only a small boot/recovery NVS partition stays in flash. Details:
[docs/STORAGE.md](docs/STORAGE.md), pin map: [docs/HARDWARE.md](docs/HARDWARE.md).

## Current state — Phase 0 (bootstrap)

- [x] Upstream baseline pinned in `upstream.lock.json` (Bambuddy `1.4.1`)
- [x] Blobless upstream cache + import/report/inventory tooling (`scripts/import_upstream.py`)
- [x] Upstream route/file inventory generated from the pinned commit
- [x] ESP-IDF project skeleton for `esp32p4`:
  - NVS init
  - microSD mount (`/sdcard`, data root `/sdcard/bambuddy`)
  - Ethernet (internal EMAC + IP101GRI, DHCP)
  - HTTP server on port 8000 with `GET /api/health` and `/` (boot/storage/network status)
- [ ] Authentication, database VFS/schema, `/api/v1/*` routes, services, frontend serving
  (see [docs/ROADMAP.md](docs/ROADMAP.md))

> Phase 0 compiles successfully with ESP-IDF 5.5.1 (`idf.py set-target esp32p4 && idf.py build`);
> runtime verification on the board (SD mount, Ethernet link, `/api/health`) is the next step.
> Build outputs are in `build/` (ignored by git).

## Build (ESP-IDF 5.5+)

Requirements: ESP-IDF v5.5.x with the ESP32-P4 RISC-V toolchain (Waveshare BSP examples require
`>= 5.5`).

```powershell
# Windows PowerShell, adapt paths to your ESP-IDF installation
. C:\Users\info\esp\v5.5\esp-idf\export.ps1
idf.py set-target esp32p4
idf.py build
# optional hardware flash / monitor (serial is UART0 via the board's USB-C CH343 at 115200)
idf.py -p COMx flash monitor
```

For a specific chip revision use the Waveshare revision defaults as described in
[docs/HARDWARE.md](docs/HARDWARE.md). The build produces `build/BambuTagger-BamBuddy-P4.bin` /
`build/BambuTagger-BamBuddy-P4.elf`; partition layout is in `partitions.csv` (two ~7.5 MB OTA
slots).

## Upstream sync / porting workflow

The upstream source is **not vendored**; it is fetched on demand into a git-ignored blobless
cache (`.upstream/bambuddy`). The imported revision is pinned in `upstream.lock.json` and mapped
to local components by `upstream/port-map.json`.

```python
# Is upstream newer than the pin?
python scripts/import_upstream.py check

# Generate a porting report (commits, changed files, handling class, local target) — read only
python scripts/import_upstream.py report --ref main

# Import: fetch newest upstream, write report, update lock, regenerate inventory
python scripts/import_upstream.py import --ref main

# Regenerate inventory/routes for the pinned commit
python scripts/import_upstream.py inventory
```

Generated artifacts:

- `upstream/inventory.json` — file/domain summary of the pinned upstream commit
- `upstream/routes.json` — all FastAPI endpoints (method, path, function, file, line)
- `docs/upstream/INVENTORY.md` — human-readable summary
- `upstream/reports/<date>-<old>..<new>.md` — porting checklist for imported commits

Workflow for a new upstream commit: run `report` → review changed paths by handling class
(`port`, `port-with-adaptation`, `host-only-or-companion`, `upstream-spa`, …) → implement/adapt
the local C++ code at the suggested target → rebuild `frontend` if changed and copy `dist/` to the
SD card → `import` to advance the pin. More: [docs/UPSTREAM_SYNC.md](docs/UPSTREAM_SYNC.md).

## Repository layout

```
CMakeLists.txt             ESP-IDF project entry
sdkconfig.defaults         P4 board defaults (16 MB flash, 32 MB PSRAM, FATFS LFN, ...)
partitions.csv             two OTA app slots (~7.5 MB each), NVS, coredata
main/
  board_config.h           pins for ESP32-P4-NANO-WIFI6-DB + app constants
  main.cpp                 Phase 0 boot: NVS, SD, Ethernet, HTTP /api/health
docs/
  ARCHITECTURE.md          native port architecture + upstream mapping
  STORAGE.md               SD card layout, SQLite-on-SD rules, data migration
  HARDWARE.md              board specs, pin table, network co-processor
  ROADMAP.md               phased migration plan and feature priority
  UPSTREAM_SYNC.md         branch/import workflow for upstream commits
  upstream/INVENTORY.md    generated upstream stats/route list
upstream.lock.json         pinned upstream commit + app version
upstream/port-map.json     upstream path -> area/handling/local target rules
upstream/inventory.json    generated file/domain inventory
upstream/routes.json       generated FastAPI route inventory
scripts/import_upstream.py sync/inventory/report tool (stdlib only)
.upstream/                 git-ignored blobless upstream git cache
```

## License

Upstream Bambuddy is licensed under **AGPL-3.0**. This port is intended to be distributed under
the same license; keep the license and attribution notices when porting upstream code or
shipping a network-accessible modified version.
