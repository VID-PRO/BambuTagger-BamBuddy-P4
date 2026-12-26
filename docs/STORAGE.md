# Storage concept — microSD card

All persistent Bambuddy data lives on the **microSD card** (SDIO 3.0 / SDMMC 4-bit slot on the
ESP32-P4-NANO-WIFI6-DB). Flash only contains the bootloader, partition table, app firmware and a
small NVS partition for boot/network recovery.

## Card layout

Mount point: `/sdcard` (FatFS, long file names enabled via `CONFIG_FATFS_LFN_HEAP`).

```
/sdcard/
└── bambuddy/
    ├── bambuddy.db              SQLite database (upstream-compatible schema)
    ├── archives/                Bambuddy archives / 3MF uploads
    ├── library/                 File library (models, gcodes, media)
    ├── plate_calibration/       Plate calibration data
    ├── uploads/                 Pending uploads / temp upload files
    ├── backups/                 Local backups (scheduled backups -> SD)
    ├── virtual_printer/         Virtual printer CA/certs/config (if enabled)
    ├── logs/                    Rotating application logs
    └── static/                  Built upstream React SPA (index.html, assets/...)
```

The directory layout intentionally mirrors upstream Bambuddy's `DATA_DIR` so that an existing
installation's data can be copied to the card. `main/board_config.h` defines
`BAM_SD_MOUNT_POINT` and `BAM_SD_DATA_DIR`.

## SD card bring-up (ESP32-P4-NANO-WIFI6-DB)

- Interface: SDMMC slot 0, 4-bit, SDIO 3.0.
- Pins: CLK=GPIO43, CMD=GPIO44, D0=GPIO39, D1=GPIO40, D2=GPIO41, D3=GPIO42.
- Card power enable: **GPIO45, active low** (drive low before initialising SDMMC).
- FatFS with long file names (`CONFIG_FATFS_LFN_HEAP=y`, `CONFIG_FATFS_MAX_LFN=255`).
- Recommended card: quality industrial/endurance microSD (A1/A2, ≥16 GB), FAT32/exFAT formatted
  by the operating system on a PC. The firmware does not format automatically
  (`format_if_mount_failed = false`) to protect existing data.

## SQLite on SD

The database is a normal SQLite 3 file opened through a custom VFS on top of ESP-IDF FATFS
(plus a memory/PSRAM page cache). Planned settings:

- `PRAGMA page_size=4096;`
- `PRAGMA journal_mode=DELETE;` (or `TRUNCATE`) — avoid WAL by default because FatFS lacks
  POSIX shared-memory locking semantics; WAL requires careful single-writer/SD-flush handling.
- `PRAGMA synchronous=NORMAL;` (review trade-off; use `FULL` if power loss safety matters more
  than write performance).
- `PRAGMA temp_store=MEMORY; PRAGMA busy_timeout=5000;`
- `PRAGMA foreign_keys=ON;` for schema compatibility.
- A single DB worker task owns writes; readers either use the same serialized connection or a
  dedicated read connection with strict busy handling. Never hold SQLite locks across network or
  HTTP work.
- SQLite's page cache can be sized in PSRAM (e.g. 4–8 MB); the file stays on SD.
- SD card wear/corruption: minimize write amplification (batch commits, avoid synchronous log
  writes on every event), keep VACUUM/backup features off the hot path, offer a maintenance
  "backup DB" action (SQLite online backup to `backups/`), and always write config/DB temp files
  via rename where FatFS allows.

## Flash / NVS split

- **NVS** (`nvs` partition, flash): board/network recovery settings (hostname, static IP
  fallback, AP/hotspot flag/provisioning state, maybe Wi-Fi credentials) so the device can always
  be reached even with a missing/broken SD card. NVS is small and wear-limited — not for
  archives, logs or the database.
- **FATFS on SD**: user/app data as listed above. Because FatFS has no POSIX permissions, any
  secrets on SD (Bambuddy API tokens, printer access codes, TLS keys, virtual printer CA) should
  be encrypted at rest with a device key (future: NVS-backed key or ESP32-P4 eFuse/key manager)
  or kept in a dedicated encrypted partition where required.

## Boot without an SD card

If mounting fails, the firmware enters a safe mode: logs the `esp_err_t`, keeps the health HTTP
endpoint available, and reports `storage.sdcard_mounted=false` in `/api/health`. A recovery page
/ serial console can report diagnostics and retry mounting. Sequence for normal boot:

1. NVS init
2. microSD power enable + mount `/sdcard`
3. create `/sdcard/bambuddy` if missing
4. open/migrate SQLite DB
5. start network (Ethernet first, optional Wi-Fi via ESP32-C5), HTTP server, services

## Migration from upstream Bambuddy

1. Stop the Python Bambuddy instance.
2. Copy `bambuddy.db` and data directories (`archives/`, `library/`, `plate_calibration/`, …)
   from the server's `DATA_DIR` to `/sdcard/bambuddy/`.
3. Build the upstream frontend (`npm ci && npm run build`) and copy `frontend/dist/` to
   `/sdcard/bambuddy/static/` (or use a release build).
4. Boot the P4 board; native schema migrations are applied if needed (once implemented).
5. For schema versions not yet supported natively, run the future host-side migration helper
   (`tools/`) against a copy of the DB before inserting the card.
