# Build, flash & microSD deployment

Target hardware: **Waveshare ESP32-P4-NANO-WIFI6-DB** (ESP32-P4 + 32 MB PSRAM, 16 MB flash,
microSD on SDMMC 4-bit with GPIO45 power enable, internal 100 Mbps Ethernet + IP101GRI PHY).
Persistent data lives **only** on the microSD card under `/sdcard/bambuddy`; flash holds the
bootloader, partition table, application and NVS.

## 1. Build firmware

```powershell
. C:\Users\info\esp\v5.5\esp-idf\export.ps1   # or export.bat/sh from your ESP-IDF 5.5 install
idf.py set-target esp32p4
idf.py build
```

Outputs:

- `build/BambuTagger-BamBuddy-P4.bin` (application, current build ~3.2 MB; 57% free in the
  ~7.5 MB OTA app partition)
- `build/BambuTagger-BamBuddy-P4.elf`
- `build/bootloader/bootloader.bin`
- `build/partition_table/partition-table.bin`

Windows note: if `kconfgen` raises `UnicodeDecodeError` (non-ASCII prompts in the
`esp_sqlite3` Kconfig), run with `PYTHONUTF8=1` and remove a stale `sdkconfig` once.

## 2. Optional: build the branded upstream SPA

The simulator and the SD bundle use the upstream React SPA with the BambuTagger branding
overlay (Bambuddy logo with "Powered by" + BambuTagger logo below it in sidebar and login/setup,
GitHub links to `VID-PRO/BambuTagger-BamBuddy-P4`, generated favicons/PWA icons):

```bash
python scripts/build_spa.py            # sparse checkout + npm ci + build + branding overlay
python scripts/build_spa.py --skip-install   # rebuild after node_modules exists
```

Result: `.upstream/bambuddy/static/` (host-local, git-ignored). Node 20+/25 and npm are needed;
the upstream pin is read from `upstream.lock.json`.

## 3. Stage the microSD bundle

```bash
python scripts/build_sd_bundle.py \
  --out dist/bambuddy-sd \
  --zip dist/bambuddy-sd.zip
```

The output directory mirrors `/sdcard/bambuddy`:

```text
bambuddy/                    <- copy the *contents* of dist/bambuddy-sd into SD:/bambuddy
  static/                    built SPA (index.html, assets/, favicons/PWA icons)
  archives/ library/ uploads/ backups/ logs/ plate_calibration/ virtual_printer/
  manifest.json              sizes, SHA-256s, upstream pin (informational; firmware ignores it)
```

`.zip` archives contain a top-level `bambuddy/` folder so extracting at the SD card root creates
`SD:/bambuddy`. Without a built SPA use `--skip-spa` (firmware then serves its built-in
placeholder/page and `/api/health` works). The firmware creates all data directories itself on
boot if missing, and creates `bambuddy.db`, `.jwt_secret` and `.mfa_encryption_key` on first boot
(never copy host secret files from `.sim/` onto a production card).

### Flash & copy to the card

```powershell
# USB-C CH343 UART0 at 115200 baud (or use the board's USB-JTAG/flash flow)
idf.py -p COMx flash monitor
```

Then copy the staged bundle to the card, e.g. on Windows with the card mounted as `E:`:

```powershell
robocopy dist\bambuddy-sd E:\bambuddy /E /XF .keep
```

Safely eject the card, insert it into the P4 board and power-cycle/reset. Expected boot log
lines: SD mount, `Auth core ready`, `Notification tables ready (schema v27)`, Ethernet DHCP IP,
`HTTP server ...`. Open `http://<board-ip>:8000/` (first run shows the SPA setup page or
`/api/health` returns `database.ready=true`, `schema_version=27`, `table_count=47`).

## 4. First-run & data layout

| Path on SD | Created by | Notes |
| --- | --- | --- |
| `/sdcard/bambuddy/bambuddy.db` | firmware (`bam_storage`) | SQLite database (schema v27, 47 tables); back up together with the secrets below |
| `/sdcard/bambuddy/.jwt_secret` | firmware (`bam_auth`) | HS256 signing secret; keep secret |
| `/sdcard/bambuddy/.mfa_encryption_key` | firmware (`bam_auth`) | URL-safe base64 32-byte Fernet key for TOTP/OIDC secrets; losing it makes encrypted TOTP secrets unreadable |
| `/sdcard/bambuddy/static/` | SD bundle script | built SPA; replace independently of the database |
| `/sdcard/bambuddy/archives/`, `library/`, `uploads/`, `backups/`, `logs/`, `plate_calibration/`, `virtual_printer/` | firmware boot / features | archive/library 3MF files, thumbnails, uploads, logs |

**Backup:** stop the board (or wait for no active writes), copy the whole `/bambuddy` folder
from the card. **Restore:** copy the folder back to a FAT32 card, preserving `.jwt_secret` and
`.mfa_encryption_key` together with `bambuddy.db` (otherwise existing sessions become invalid and
encrypted TOTP/OIDC secrets cannot be decrypted). The firmware refuses to overwrite an invalid
`.mfa_encryption_key` and falls back to legacy/plaintext handling for new secrets; fix or restore
the original key file instead of deleting it.

## 5. Verification without hardware

```bash
# Host simulator with the same database schema + built SPA on http://127.0.0.1:8080
python tools/simulate_p4.py --port 8080 --reset-sim-db
python scripts/spa_smoke.mjs --base http://127.0.0.1:8080
python scripts/conformance_report.py --markdown docs/upstream/CONFORMANCE.md
python scripts/verify_release.py --skip-git
python -m unittest discover -s tests
```

## 6. CI

`.github/workflows/ci.yml` runs on pushes/PRs:

- **tools**: Python unit tests (`python -m unittest discover -s tests`), static release checks
  (`scripts/verify_release.py`), upstream inventory/permission regeneration diff, and uploads
  `docs/upstream/CONFORMANCE.md` as an artifact.
- **firmware**: ESP-IDF v5.5 container `idf.py set-target esp32p4 && idf.py build`, uploads the
  app/bootloader/partition-table binaries. The firmware build in CI does not need the upstream
  SPA or the SD bundle (both are host-side deployable artifacts).

Hardware-only checks (SD mount, Ethernet link, live printer MQTT/FTPS, camera/WLED/drying,
real SMTP/LDAP/OIDC endpoints) remain manual until verified on the board; see
[docs/HARDWARE.md](HARDWARE.md) and [docs/ROADMAP.md](ROADMAP.md).
