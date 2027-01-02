<p align="center">
  <img src="Logo/klein.png" alt="BambuTagger" width="220">
</p>

# BambuTagger-BamBuddy-P4

Native ESP-IDF-Portierung des **[Bambuddy](https://github.com/maziggy/bambuddy)**-Servers auf das
**Waveshare ESP32-P4-NANO-WIFI6-DB** — persistenter Speicher auf microSD, kabelgebundenes 100-Mbit-Ethernet,
Wi-Fi 6 / Bluetooth 5 LE über den integrierten ESP32-C5-Coprozessor.

Repository: <https://github.com/VID-PRO/BambuTagger-BamBuddy-P4> · Upstream: <https://github.com/maziggy/bambuddy>

<p align="center">
  <a href="docs/screenshots/mockup.png"><img src="docs/screenshots/mockup.png" alt="BambuTagger-BamBuddy-P4 Mockup: 3D-gedrucktes Gehäuse mit geprägtem BambuTagger-Logo, BAMBUDDY-P4-Schriftzug, Lüftungsschlitzen und vorderer Port-Aussparung" width="760"></a><br>
  <sub><b>Mockup</b> — 3D-gedrucktes BamBuddy-P4-Gehäuse mit geprägtem BambuTagger-Logo, BAMBUDDY-P4-Schriftzug, Lüftungsschlitzen und vorderer Port-Aussparung.</sub>
</p>

[English](README.md) | **Deutsch**

> [!IMPORTANT]
> **Machbarkeit / Ansatz:** Upstream Bambuddy ist ein Python-3.11+-/FastAPI-/SQLAlchemy-Server
> mit 498 Backend-App-Python-Dateien (~252.000 Zeilen), 75 Routenmodulen mit 873 API-
> Endpunkten, 233 Dienstmodulen, 73 SQLAlchemy-Modellen, einer React-SPA mit 41 Seiten und Host-
> Werkzeugen (ffmpeg, PDFium, git, Slicer, …). Der ESP32-P4 hat keine MMU/Linux und nur 32 MB PSRAM +
> 16 MB Flash, daher kann „den vollständigen Server migrieren“ nicht bedeuten, den Python-Stack laufen zu lassen. Dieses Projekt
> ist eine **native C++/ESP-IDF-Neuimplementierung**, die Bambuddys HTTP-API, Datenmodell und
> Web-UI kompatibel hält, die Datenbank und Dateien von der SD-Karte ausführt und Upstream-Commits
> über einen Import-/Portierungsworkflow verfolgt. Siehe [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
> [docs/upstream/INVENTORY.md](docs/upstream/INVENTORY.md) und
> [docs/ROADMAP.md](docs/ROADMAP.md).

## Hardware

| Komponente | Detail |
| --- | --- |
| Board | **Waveshare ESP32-P4-NANO-WIFI6-DB** (SKU 35554) |
| SoC | ESP32-P4NRW32X, Dual-Core RISC-V HP bis 360 MHz + LP-Core, FPU/DSP, 32 MB PSRAM im Package |
| Flash | 16 MB NOR-Flash |
| Funk | ESP32-C5-MINI-1U-Coprozessor: 2,4/5 GHz Wi-Fi 6 + Bluetooth 5 LE über ESP-Hosted via 4-Bit-SDIO |
| Ethernet | 100 Mbit RJ45, interner EMAC (RMII) + IP101GRI-PHY (Adresse 1) |
| Speicher | microSD-Slot auf SDIO 3.0 / SDMMC 4-Bit (Power-Enable GPIO45 aktiv low) |
| Sonstiges | MIPI-DSI, MIPI-CSI, USB 2.0 HS OTG, ES8311-Audio, PoE-Modul-Header |

**Speicher:** Alle persistenten Daten liegen auf der microSD-Karte unter `/sdcard/bambuddy/`
(SQLite-Datenbank `bambuddy.db`, Archive, Bibliothek, Backups, Logs, hochgeladenes Frontend, Zertifikate
und Konfiguration). Nur eine kleine Boot-/Recovery-NVS-Partition verbleibt im Flash. Details:
[docs/STORAGE.md](docs/STORAGE.md), Pin-Map: [docs/HARDWARE.md](docs/HARDWARE.md).

### Web-UI-Simulation (Host, ohne ESP32-P4)

Der aktuelle Server (Phase 2, Software-Slices) lässt sich auf dem PC simulieren – inklusive Web-UI-Vorschau,
Health-API, SQLite-Status, Settings, Auth-Kern mit TOTP-2FA (inkl. QR-PNG), ws/media-Token,
Admin-APIs (API-Keys, Benutzer, Gruppen, Permission-Gate) und Domain-APIs (Drucker, Lagerorte,
Spulen-Inventar, Filament-Katalog, AMS-Slot-Zuweisungen und Drucker-Standorte):

```powershell
python scripts/build_spa.py   # Upstream-SPA host-seitig bauen (npm ci + build -> .upstream/bambuddy/static)
python tools/simulate_p4.py
# -> http://127.0.0.1:8080  echte Bambuddy-SPA (Login admin / Admin123! im Demo-Zustand)
# -> http://127.0.0.1:8080/__preview__?demo=1  eingebaute Status-Vorschau (Demo-Login)
# Optionen: --port, --ip, --no-sd, --reset-sim-db, --spa-dir, --no-spa (siehe docs/SIMULATION.md)
```

Die Seite ruft `GET /api/health` und `GET /api/v1/auth/status` per `fetch()` ab (gleiches
JSON-Schema wie die Firmware) und zeigt Board, Speicher auf microSD (`/sdcard/bambuddy/...`),
SQLite-Status, Ethernet/C5-WLAN-Status, den Auth-Status mit Login-Testformular, nach dem Login
Benutzer, Gruppen, API-Keys sowie Drucker, Lagerorte, Spulen, Filament-Katalog,
AMS-Zuweisungen, Drucker-Standorte und Wartungsstand (inkl. „API-Key erstellen“),
die rohe API-Antwort und das geplante SD-Kartenlayout. Die echte Bambuddy-React-SPA wird
mit `scripts/build_spa.py` host-seitig gebaut und vom Simulator automatisch unter `/`
ausgeliefert (History-Fallback für tiefe Routen; `/__preview__` bleibt die Status-Vorschau;
für das P4 werden die Dateien nach `/sdcard/bambuddy/static/` kopiert). Das Branding
(BambuTagger-Logo mit `Powered by` unter dem Bambuddy-Logo in Sidebar, Login und Setup;
GitHub-Links unten im Menü auf `VID-PRO/BambuTagger-BamBuddy-P4`) setzt
`scripts/apply_spa_branding.py` vor jedem Build.
wird von der SD-Karte unter `/sdcard/bambuddy/static` ausgeliefert.

#### Screenshots der Simulation

Die Screenshots zeigen die eingebaute Status-Vorschau unter `/__preview__?demo=1`.

![BambuTagger-BamBuddy-P4 Simulation – Übersicht](docs/screenshots/simulation-overview.png)

*Dashboard-Ansicht: simuliertes Board, microSD-Speicher, Ethernet/WLAN und Auth-Kern inkl.
2FA-Endpunkten (1280×1120).*

![BambuTagger-BamBuddy-P4 Simulation – vollständige Seite](docs/screenshots/simulation-full.png)

*Vollständige Seite inkl. Demo-Login, Benutzer/Gruppen/API-Keys, Drucker/Lagerorte/Spulen,
Filament-Katalog/AMS-Zuweisungen, Drucker-Standorten, API-Antwort, SD-Layout und Roadmap
(1280×2775).*

Details und Optionen: [docs/SIMULATION.md](docs/SIMULATION.md).

## Aktueller Stand — Phase 2 (2a/2b + 2c Software-Slices; Hardware-Verifikation & Live-Druckerverbindung offen)

### Phase 0 (Bootstrap) — erledigt

- [x] Upstream-Baseline in `upstream.lock.json` fixiert (Bambuddy `1.4.1`)
- [x] Blobless-Upstream-Cache + Import-/Report-/Inventar-Werkzeuge (`scripts/import_upstream.py`)
- [x] Upstream-Routen-/Datei-Inventar aus dem fixierten Commit erzeugt
- [x] ESP-IDF-Gerüst für `esp32p4`: NVS, microSD (`/sdcard/bambuddy`), Ethernet
  (interner EMAC + IP101GRI, DHCP), HTTP-Server auf Port 8000

### Phase 1a (Speicher- & API-Fundament) — erledigt

- [x] **SQLite auf microSD** über die verwaltete Komponente `chunlinboss/esp_sqlite3` 0.3.3
  (SQLite 3.54.1, PSRAM-bevorzugter Allocator): `/sdcard/bambuddy/bambuddy.db`,
  Rollback-Journal (`DELETE`), `synchronous=FULL`, Foreign Keys an, 1-MiB-Seitencache,
  mutex-serialisierter Single-Process-Zugriff, Schema-Version in `bam_meta`
- [x] Upstream-kompatible `settings`-Tabelle (`id, key, value, created_at, updated_at`) und eine
  14-Felder-Teilmenge von `AppSettings` für Phase 1 (`auto_archive`, `save_thumbnails`,
  `default_filament_cost`, `currency`, `energy_*`, `language`, …); unbekannte Schlüssel werden
  bei PUT/PATCH für Vorwärtskompatibilität ignoriert
- [x] `GET /api/health` mit `database`-Block (bereit, SQLite-Version, Journal-Modus, Schema-
  Version, Tabellenanzahl, Größe, belegter Speicher, Fehler)
- [x] `GET/PUT/PATCH /api/v1/settings` (und Varianten mit abschließendem Schrägstrich) — typisierte Validierung,
  SQLite-gestützt, Standardwerte aus dem Upstream-Schema
- [x] Statisches SPA-Hosting: liefert Dateien aus `/sdcard/bambuddy/static` (gebautes Upstream-
  React-SPA), SPA-History-Fallback auf `index.html` und eine eingebaute Platzhalterseite mit
  Logo, falls das SPA noch nicht installiert ist
- [x] SD-Datenlayout beim Booten angelegt (`archives/`, `library/`, `uploads/`, `backups/`,
  `logs/`, `plate_calibration/`, `static/`, `virtual_printer/`)

### Phase 1b (Auth-Kern) — erledigt (Details: [docs/AUTH.md](docs/AUTH.md))

- [x] Tabellen `users`, `groups`, `user_groups`, `auth_ephemeral_tokens`, `auth_rate_limit_events`
  (Schema v2) + Systemgruppen aus dem fixierten Upstream-Permissions-JSON befüllt
- [x] `POST /api/v1/auth/setup`, `GET /api/v1/auth/status`, `POST /api/v1/auth/login`,
  `GET /api/v1/auth/me`, `POST /api/v1/auth/logout`, `POST /api/v1/auth/disable`
- [x] Passlib-kompatible `pbkdf2_sha256`-Hashes (29000 Runden, ab64, mbedTLS-PBKDF2 mit P4-
  SHA-Beschleunigung), HS256-JWTs (`sub/exp/jti/iat`, 24 h Standard, `session_max_hours`-Clamp),
  `jti`-Revocationstabelle, Freshness-Check nach Passwortänderung
- [x] Login-Rate-Limiting (10 Fehlversuche/Benutzername, 20/IP pro 15 min), Benutzer-/Gruppen-
  Berechtigungen in `/me`, Setup-Passwortkomplexität und Admin-Erstellung
- [x] Clock-Floor in `bam_meta` persistiert (keine Batterie-RTC), `/sdcard/bambuddy/.jwt_secret`
  und SNTP-Zeitsynchronisation, sobald Ethernet ein Lease hat
- [x] Host-Simulator spiegelt den Auth-Kern (stdlib-PBKDF2/HMAC/JWT, gleiches Schema, Tests in
  `tests/test_simulator_auth.py`), Web-UI-Vorschau mit Auth-Karte und Login-Formular

### Phase 1c (Permission-Gate & Admin-APIs) — erledigt (Details: [docs/AUTH.md](docs/AUTH.md))

- [x] Permission-Gate auf geschützten Routen: JWT-Benutzer (Admin-Bypass, Gruppenberechtigungen) und
  API-Keys (`X-API-Key` / `Bearer bb_...`, Upstream-Scope-Map); `GET/PUT/PATCH
  /api/v1/settings` erfordern jetzt `settings:read` / `settings:update`, wenn Auth aktiviert ist
- [x] API-Keys: `GET/POST /api/v1/api-keys`, `GET/PATCH/DELETE /api/v1/api-keys/{id}`;
  `bb_` + 32 Zufallsbytes, Passlib-Hash + Präfix-Lookup, `last_used` pro Minute, Ablauf,
  `can_*`-Flags, Owner-Bindung, `can_access_cloud`-Guard, `/auth/me` für API-Keys
- [x] Benutzer: `GET /api/v1/users`, `/users/slim`, `/users/{id}`, `POST/PATCH/DELETE`, eigenes
  `POST /users/me/change-password` (rate-limited, widerruft das vorgelegte JWT); Admin- + Last-Admin-
  Guard-Rails, Rolle folgt der Administrators-Mitgliedschaft, API-Keys werden mit dem Owner entfernt
- [x] Gruppen: `GET /api/v1/groups/permissions` (Upstream-Kategorien/Labels),
  `GET/POST /api/v1/groups`, `GET/PATCH/DELETE /groups/{id}`, Mitglieder-hinzufügen/-entfernen-Endpunkte;
  Systemgruppen-Schutz, Berechtigungsvalidierung, Bereinigung von Standort- + Filament-Regeln
- [x] Schema v3 (10 Tabellen): `api_keys`, `group_printers`, `group_locations` ergänzt;
  `permissions.json` aus Upstream `permissions.py` + `core/auth.py` erzeugt
- [x] Simulator spiegelt die Admin-APIs und liefert eine authentifizierte Vorschau (`?demo=1`);
  Tests in `tests/test_simulator_admin.py`

### Phase 1d (TOTP-2FA) — erledigt (Details: [docs/AUTH.md](docs/AUTH.md))

- [x] `GET /api/v1/auth/2fa/status`, `POST /api/v1/auth/2fa/totp/setup`,
  `/totp/enable`, `/totp/disable`, `/totp/regenerate-backup-codes`, `POST
  /api/v1/auth/2fa/verify`
- [x] RFC-6238-TOTP (SHA-1, 30 s, 6 Ziffern, ±1-Fenster) mit streng steigendem Replay-
  Zähler; 10 Einmal-Backup-Codes (Passlib-Hashes); Rate-Limit-Bucket `2fa_attempt`
- [x] Login-Challenge: `requires_2fa: true` + Einmal-Pre-Auth-Token, gebunden an ein HttpOnly-
  Cookie `2fa_challenge`; Verify tauscht es gegen ein normales JWT; Schema v4 (`user_totp`)
- [x] Simulator spiegelt den TOTP-Ablauf (`tests/test_simulator_twofa.py`, RFC-6238-Vektoren)

### Phase 1e Host-Slice (TOTP-QR-PNG, opake ws/media-Tokens & Auth-E-Mail-Abläufe) — erledigt (Details: [docs/AUTH.md](docs/AUTH.md))

- [x] `/api/v1/auth/2fa/totp/setup` liefert `qr_code_b64` als Base64-PNG (nativer Byte-Mode-QR-
  Encoder `components/bam_auth/bam_qr.cpp`: ECC M, Versionen 1..12, 6 px/Modul, 2-Modul-Quiet-
  Zone, beste Maske; ROM-miniz-PNG-Writer); `otpauth_uri` bleibt als Overflow-Fallback
- [x] `POST /api/v1/auth/ws-token` (`websocket:connect`; API-Keys `can_read_status`) und
  `POST /api/v1/auth/media-token` (jeder authentifizierte Aufrufer): 60 Minuten wiederverwendbare,
  typ-isolierte Tokens in `auth_ephemeral_tokens`, Session-Datierung über JWT-`iat`, API-Key-ID/Präfix-Bindung
- [x] Verify-Helfer (`bam_auth_verify_ws_token`, `bam_auth_verify_media_token`,
  `bam_auth_ws_principal_may_connect`) bereit für die Phase-2c-Routen `/api/v1/ws` und Medienrouten;
  Simulator + `tests/test_simulator_tokens.py` und QR-Prüfungen in `test_simulator_twofa.py`
- [x] Rest von Phase 1e: SMTP-Einstellungen + Test (`/auth/smtp`, `/auth/smtp/test`, lwIP/mbedTLS-SMTP-
  Client), Advanced-Auth aktivieren/deaktivieren, Einmal-Links für Passwort vergessen/zurücksetzen mit Rate-
  Limits, E-Mail-OTP-2FA (`/2fa/email/*`, `method=email` Verify, `user_otp_codes`), Admin-2FA-
  Reset, der beide Faktoren löscht, Fernet-kompatible Verschlüsselung des TOTP-Secrets at Rest
  (`.mfa_encryption_key`, Boot-Migration) und `/auth/encryption-status`; Schema v26;
  Simulator + `tests/test_simulator_auth_email.py`;
  OIDC-Provider-Verwaltung mit verschlüsselten Client-Secrets, LDAP-Einstellungen/-Test (Verzeichnis-
  Suche/Provisionierung + Live-LDAP/OIDC-Login-Abläufe zurückgestellt) und langlebige Kamera-Tokens
  (`bblt_`, gehasht, widerrufbar) in Schema v28 / 50 Tabellen ergänzt; Simulator +
  `tests/test_simulator_oidc_ldap_tokens.py`

### Phase 2a (Drucker & Kerninventar) — erledigt (Details: [docs/DOMAIN.md](docs/DOMAIN.md))

- [x] Drucker-CRUD (`/api/v1/printers`, `/api/v1/printers/{id}`): Teilmenge der Upstream-Felder,
  `printers:*`-Berechtigungen, `access_code` vor API-Keys verborgen; noch kein MQTT-Verbindungstest
- [x] Inventarstandorte-CRUD (`/api/v1/inventory/locations`), case-insensitiver Duplikat-
  Check, Umbenennen mit Kaskade auf Spulen-`storage_location`, Löschen gesperrt, solange Spulen zugewiesen sind
- [x] Spuleninventar-CRUD (`/api/v1/inventory/spools`, `?include_archived=true`): Standardwerte
  und Validierung, Gewichts-Auto-Lock, Trocknungsdatum-Semantik, Standort-Auflösungsregeln
- [x] Schema v5 (`printers`, `locations`, `spool`; insgesamt 14 Tabellen); Simulator spiegelt die
  APIs (`tests/test_simulator_domain.py`), Vorschau zeigt eine Phase-2-Domain-Karte

### Phase 2b (Filament-Katalog, Spulen-Lebenszyklus, AMS-Zuweisungen & Druckerstandorte) — erledigt (Details: [docs/DOMAIN.md](docs/DOMAIN.md))

- [x] Filament-Katalog `/api/v1/filament-catalog`: Liste/Anlegen/Abrufen/Patch/Löschen,
  `seed-defaults` (9 idempotente eingebaute Einträge), `calculate-cost`, `by-type/{type}` (case-insensitive
  Teilstring); `filaments:*`-Berechtigungen (`filaments:read` bildet auf `can_read_status` ab)
- [x] Spulen-Lebenszyklus: `POST /api/v1/inventory/spools/{id}/archive|restore|reset-consumed-counter`
  (Archivieren gibt AMS-Slots frei und setzt `archived_at`)
- [x] AMS-Slot-Zuweisungen: `GET/POST /api/v1/inventory/assignments` (`?printer_id=`),
  `DELETE /api/v1/inventory/assignments/{printer_id}/{ams_id}/{tray_id}`; Upsert pro Slot,
  `move=true` weist neu zu; `inventory:view_assignments` / `inventory:update`; Antworten spiegeln
  `SpoolAssignmentResponse` (`configured=false`, `printer_offline=true`, bis MQTT vorhanden ist)
- [x] Druckerstandorte `/api/v1/printer-locations`: Vereinigung ausgestalteter Zeilen und
  `printers.location` in natürlicher Reihenfolge, Anlegen/Patch (Umbenennen mit Kaskade auf Drucker und
  `group_locations`-Grants)/Löschen/Zuweisen, case-insensitiver Duplikat-`409`, Grant-Änderungen
  nur für Admins bei aktiver Auth; `printers.location` normalisiert (Trim, leer → null)
- [x] Schema v7 (`filaments`, `spool_assignment`, `printer_locations`; insgesamt 17 Tabellen);
  Simulator + `tests/test_simulator_catalog.py`; Vorschau-Domain-Karte zeigt Filamentanzahl,
  Zuweisungen und Druckerstandorte

### Phase 2c Slices: Echtzeit-WebSocket & Wartungsverfolgung — erledigt (Details: [docs/REALTIME.md](docs/REALTIME.md), [docs/MAINTENANCE.md](docs/MAINTENANCE.md))

- [x] `GET /api/v1/ws?token=<ws-token>` (RFC 6455, ESP-IDF `CONFIG_HTTPD_WS_SUPPORT` +
  `PRE_HANDSHAKE_CB_SUPPORT`): ws-token + `websocket:connect` vor dem Handshake geprüft
  (Auth aus akzeptiert anonym), Post-Upgrade-Recheck, max. 8 Clients, Ping/Pong-JSON,
  `get_status` wird stillschweigend akzeptiert, bis MQTT-Telemetrie existiert, ungültiges JSON schließt den Socket
- [x] Domain-Event-Hook `bam_domain_set_event_callback` (nach Commits, außerhalb von DB-Locks):
  `inventory_changed`, `spool_assignment_changed` (Ziel, freigegebene Slots bei Move, freigegebene Slots
  bei Archive/Delete), `printer_locations_changed`, `printer_plates_changed`; Filament-Katalog-
  Schreibvorgänge bleiben wie upstream still
- [x] Simulator betreibt einen echten stdlib-RFC-6455-Server mit Token-/Berechtigungs-Revalidierung bei jedem
  Broadcast (Close 4401), Auth-Setup/Disable schließt Clients, Tests in
  `tests/test_simulator_websocket.py`
- [x] Wartungsverfolgung `/api/v1/maintenance/*` (`components/bam_maintenance`, Schema v15 /
  30 Tabellen): Typen-CRUD + 9 Standardtypen (`restore-defaults`), Drucker-Wartungs-
  Übersicht/Status (Stunden/Tage/Drucke/Gramm-Intervalle, fällig/Warnung), Item-Patch/-Zuweisung/-Entfernung,
  `perform`-Reset mit Historie + Audit-Log (Akteur-Identität), Log-Paging/alterungsbasiertes Löschen und
  Eintrags-Löschen, Zusammenfassung, Druckstunden-Offset (`PATCH /printers/{id}/hours?total_hours=`);
  Simulator-Spiegel + `tests/test_simulator_maintenance.py`, Vorschau zeigt fällige Wartungszähler
- [x] Externe Sidebar-Links-Kern (`/api/v1/external-links` CRUD + `PUT /reorder`, Berechtigungen
  `external_links:*`, Schema v9 ergänzt `external_links` + `external_link_badges`; Icon-Upload/Badge-
  Meldung zurückgestellt); Simulator + `tests/test_simulator_external_links.py`
- [x] Druckarchive-Kern (`/api/v1/archives/*`, `components/bam_archives`, Schema v15 /
  30 Tabellen inkl. `print_archives`): Multipart-3MF-Upload (Extraktion von Metadaten/Zeit/Filament/Bett/Düse/Layer
  + PNG-Thumbnail aus `Metadata/slice_info.config`, `project_settings.config`,
  `plate_1.png`), Liste/Abruf/PATCH (Null/Max/Enum-Regeln)/Soft-+Hard-Delete/Favorit, Raw-Download
  (Attachment/Inline), Media-Token- oder Header-gesteuertes Thumbnail mit ETag, Ownership-Gates
  `archives:read|update|delete_all|own` (404 verbirgt unsichtbare Zeilen, 403 bei eigenem Lösch-Mismatch);
  Dateien unter `/sdcard/bambuddy/archives/`; Simulator + `tests/test_simulator_archives.py`
  (Merge/Suche/Statistik/Bulk-Upload zurückgestellt)
- [x] Archiv-Tags + Admin-Purge + Delete-Queue-Guard (`GET /api/v1/archives/tags`, `PUT/DELETE
  /api/v1/archives/tags/{tag_name}`, `GET /api/v1/archives/purge/preview`, `POST
  /api/v1/archives/purge`, `GET/PUT /api/v1/archives/purge/settings`; Schema bleibt v15 / 30
  Tabellen): CSV-Tag-Zählungen nach Ownership eingegrenzt, Token-Umbenennen/Löschen über aktive Archive
  (getrimmt, dedupliziert, URL-dekodierter Pfad, `archives:update_all`), Purge-Vorschau/-Ausführung nach letzter
  Aktivität (`COALESCE(completed_at, started_at, created_at)`), Favoriten bleiben immer erhalten, Druck-
  warteschlangen-Einträge übersprungen, Soft- vs. `purge_stats=true`-Hard-Delete, Queue-Zeilen kaskadiert; Löschen
  antwortet jetzt mit `409`, solange zugehörige Queue-Einträge drucken, und entfernt zugehörige Queue-Zeilen auf beiden Pfaden;
  Admin-only-`archives:purge`-Einstellungen in `settings` persistiert (`archive_auto_purge_*`);
  Simulator + `tests/test_simulator_archives_tags_purge.py` (Statistik/Merge/Suche und
  Auto-Purge-Sweeper zurückgestellt)
- [x] G-Code-Extraktion + Slicer-Download-Tokens (`GET /api/v1/archives/{id}/gcode`, `GET
  /api/v1/library/files/{id}/gcode`, `POST .../slicer-token`, `GET
  .../dl/{token}/{filename}`; Schema bleibt v15 / 30 Tabellen): Plattenauswahl über niedrigste
  `plate_<n>.gcode` / exaktes `?plate=N` (Null-aufgefüllte Nummern passen, Archive lesen nur
  `Metadata/*.gcode`, Bibliothek akzeptiert jedes `*.gcode`), `text/plain; charset=utf-8`-G-Code-
  Antworten (16-MiB-Eintragslimit -> 413), Inline-Validierungs-/404-Meldungen; 5-Minuten-
  `slicer_download`-Tokens in `auth_ephemeral_tokens`, gebunden an `archive:<id>` /
  `library:<id>` (mehrfach nutzbar innerhalb TTL, Token-only-Download, falsche Ressource/abgelaufen -> 403,
  `Content-Disposition`-Dateiname aus der Zeile); Ownership-Read-Gates; Simulator +
  `tests/test_simulator_gcode_slicer.py`
- [x] Druckwarteschlange-Kern (`/api/v1/queue/*`, `components/bam_queue`, Schema v11 ergänzt `print_queue`):
  Liste mit `printer_id` (`-1` = nicht zugewiesen, schließt passende unzugewiesene Modell-Jobs ein), `target_model`,
  kommagetrenntem `status`; Anlegen aus Archiven mit `quantity`, `insert_at_top`/`insert_position`-
  Verschiebung, Modellnormalisierung + Aktiv-Drucker-Prüfung, Cross-Model-G-Code-Gate, Scheduler-Review-
  Gate (`queue:start_unreviewed`/`queue:update_all`), Archiv-Ownership + `archives:reprint_*`-
  Gates, tri-state Druckoptionen, `ams_mapping`/`filament_overrides`, `scheduled_time` mit UTC-
  Offset-Konvertierung; PATCH auf ausstehende Einträge (Null-Leeren, Drucker/Modell gegenseitiger Ausschluss, G-Code-
  Gate, `clears_plate`-Berechtigung, `manual_start`-Review-Gate), Abbrechen, Löschen (`printing` blockiert),
  Umsortieren (`queue:update_all`), Eigen-/Alle-Ownership (`queue:*_all|own`, API-Keys `can_queue`/
  `can_read_status`); Simulator + `tests/test_simulator_queue.py` (Dispatch/Start/Stop, Batches,
  Queue-Varianten implementiert (Dispatch-Zeit-Auflösung zurückgestellt); History/Todo/Bulk/Duplicate/
  Batches implementiert; Library-Datei-Quellen seit dem Library-Slice)
- [x] Bibliotheksdateien-Kern (`/api/v1/library/files/*`, `components/bam_library`, Schema v12 ergänzt
  `library_files`; jetzt Schema v15 / 30 Tabellen): Multipart-3MF-Upload (FAT32-sichere Dateinamen-Validierung, PNG-
  Thumbnail + Metadaten-Extraktion mit entferntem `print_name`, SHA-256-Duplikate/`duplicate_of`,
  `?clears_plate=` erfordert `printers:clear_plate`, Dateien unter `/sdcard/bambuddy/library/`),
  Liste (`folder_id`/`include_root`/`internal_only`/`external_only`), Abruf (FileResponse mit
  Metadaten/Duplikaten), PUT (`filename`-Revalidierung, Notizen/external_url/clears_plate, null
  ignoriert), Soft-Delete in den Papierkorb (`deleted_at`), Download, Media-Token-/Header-Thumbnail;
  Ownership `library:read|update|delete_all|own` + `library:upload`; Queue-`library_file_id`-
  Quellen mit G-Code-Gate, Metadaten-Anreicherung und geerbtem `clears_plate`; Simulator +
  `tests/test_simulator_library.py` (Nicht-3MF zurückgestellt; Sliced-Klassifizierung und Varianten im späteren Slice)
- [x] Bibliotheksordner (`/api/v1/library/folders*`, Schema v13 ergänzt `library_folders`, jetzt 30 Tabellen):
  Baumauflistung mit verschachtelten Kindern, Dateizählern und hochgereichtem `latest_activity_at`; Anlegen/Abrufen/
  PUT (`name`, `parent_id` mit Selbst-/Zyklus-Prüfungen, `project_id`/`archive_id`-Verknüpfung + Aufhebung,
  `shared`); Ownership-/Shared-Sichtbarkeit + `can_write`/`can_rename`/`can_delete`-Felder
  (read_own sieht eigene, geteilte, Ordner mit eigenen aktiven Dateien + Vorfahren); Upload `?folder_id=` und
  PUT `folder_id`-Move mit Writable-Folder-Gates; Kaskaden-Löschen entfernt Dateien/Thumbnails/Zeilen,
  bricht ausstehende Queue-Zeilen ab und leert `library_file_id`; Simulator +
  `tests/test_simulator_library_folders.py` (externe Ordner/Scan/README zurückgestellt)
- [x] Bibliotheks-Papierkorb + Admin-Purge (`/api/v1/library/trash*`, `/api/v1/library/purge*`): Papierkorb-
  Liste (`limit`/`offset`, `retention_days`, `auto_purge_at`, delete_all sieht alles / delete_own eigene
  Zeilen), Wiederherstellen, endgültiges Löschen mit Datei-/Thumbnail-Unlink + Queue-Referenz-Freigabe
  (ausstehende/übersprungene Zeilen abgebrochen mit `'<file>' was deleted from the library`), Papierkorb leeren im
  Aufrufer-Scope; Papierkorb-/Auto-Purge-Einstellungen unter `settings` persistiert (`library:purge`, nur Admin);
  Purge-Vorschau (`older_than_days`, `include_never_printed`, Anzahl/Bytes/Beispiel) und
  Purge-Ausführung (verschiebt passende aktive Dateien in den Papierkorb, idempotent); Schema bleibt v15 / 30
  Tabellen; Simulator + `tests/test_simulator_library_trash.py` (Hintergrund-Sweeper/Auto-Purge-
  Schleife zurückgestellt)
- [x] Bibliotheks-Tags (`/api/v1/library/tags*`, Schema v14 ergänzt `library_tags` +
  `library_file_tags`, jetzt 30 Tabellen): Katalogliste (sortiert nach `lower(name)`, `file_count` gefiltert auf
  eigene aktive Dateien bei read_own), Anlegen/Dedupe (201/409 case-insensitiver `name_key`),
  PATCH-Umbenennen (409 bei Duplikat mit anderem Key), DELETE-Tag (204, Zuordnungen entfernt); Bulk-Zuweisung
  `add`/`remove`/`replace` über den für den Aufrufer sichtbaren aktiven Datei-Scope mit idempotenten Zählern;
  Dateiliste `tags: [{id, name}]`; querschnittlicher `?tag_ids=`-UND-Filter (wiederholte Parameter,
  umgeht Ordner-/Root-Scoping); Berechtigungen `library:update_all|own` (API-Keys
  `can_manage_library`); Simulator + Vorschau `Tags: N` + `tests/test_simulator_library_tags.py`
- [x] Bibliotheks-Variantengruppen (`/api/v1/library/variant-groups*`, Schema v15 ergänzt
  `file_variant_groups` + nutzt `library_files.variant_group_id|variant_position|variant_target_model`,
  30 Tabellen): 3MF-Upload klassifiziert geslicte Ausgabe als `file_type: "gcode.3mf"`, wenn das ZIP eine
  `*.gcode`-Platte enthält; Anlegen (201, >=2 Mitglieder, mindestens ein Modell pro Mitglied, Fehler bei doppelter Datei/Gruppe/Modell,
  Standardname, explizites `target_model` normalisiert persistiert), Abruf per Datei und per ID
  (read_own sieht nur eigene Mitglieder, maskierte Namen / `another file`-Meldungen), PATCH-Umbenennen +
  exakte-Set-Neusortierung, Mitglied hinzufügen (angehängt), Mitglied entfernen (204, löst unter zwei aktiven
  Mitgliedern auf), Gruppe löschen (204, gruppiert Dateien aus), Ownership `library:update_all|own` mit
  Fremdmitglied-403; Dateiliste enthält immer `variant_group_id`/`variant_count` und
  `variant_group_name`/`variant_position`/`variant_group_editable`/`variant_elsewhere` +
  Extras angehängt mit `?with_variant_members=true`; Simulator + Vorschau `Varianten: N` +
  `tests/test_simulator_variants.py` (Queue-Cross-Model-Varianten/Fotos zurückgestellt)
- [x] Bibliotheks-Statistik + Bulk-Operationen (`GET /api/v1/library/stats`, `POST
  /api/v1/library/files/move`, `POST /api/v1/library/bulk-delete`; Schema bleibt v15 / 30
  Tabellen): read-gescopte Statistik (`total_files`, sichtbare `total_folders`, `total_size_bytes`,
  `files_by_type`, `total_prints`, SD `disk_*_bytes`), Move (`file_ids`, `folder_id` null =
  Root, Writable-Folder-Gate, nicht eigene übersprungen mit strukturierten `skipped_reasons`,
  Duplikate pro Vorkommen verarbeitet), Bulk-Delete (aktive Dateien soft-gelöscht in den Papierkorb;
  Ordner-IDs löschen ihren Teilbaum kaskadiert, geben Queue-Referenzen frei und zählen nur direkte aktive
  Dateien); Ownership `library:update_all|own` / `delete_all|own`; Simulator +
  `tests/test_simulator_library_bulk.py`
- [x] Bibliotheks-Bulk-Hinzufügen-zur-Queue (`POST /api/v1/library/files/add-to-queue`, Schema bleibt v15 /
  30 Tabellen): `queue:create`-Gate (API-Keys `can_queue`), Batch-`printer_id` / normalisiertes
  `target_model`-Targeting mit kanonischer Schreibweise des aktiven Druckers, Ownership-gescopte Datei-
  Sichtbarkeit, Fehler pro Datei (`File not found`, `Not a sliced file...`, Unsliced-3MF-Meldung,
  `File not found on disk`, G-Code-Mismatch), abgeleitetes Modell über `variant_target_model` /
  Metadaten, Multi-Plate-`plate_id` (niedrigste nummerierte `Metadata/plate_<n>.gcode`), benötigte
  Filamente pro gedruckter Platte, Einstellungs-basierte Standardwerte (`default_confirm_outcome`,
  `default_*_cali`, `default_vibration_cali`, `default_layer_inspect`, `default_timelapse`),
  Review-Gate `manual_start`, geerbtes `clears_plate`, Anhängen an Max-Position über alle Queue-
  Zeilen; strukturiertes 400, wenn nichts hinzugefügt wurde; 3MF-Platten-/Filament-Helfer in `bam_threemf`;
  Simulator + `tests/test_simulator_library_add_to_queue.py` (Benachrichtigungen/WS-Job-Added
  zurückgestellt; Drucker-Scope in einem späteren Slice ergänzt)
- [x] Bibliotheks-Ordner-Lookups + Markdown-README (`GET /api/v1/library/folders/by-project/{id}`,
  `/by-archive/{id}`, `/folders/{id}/readme`; Schema bleibt v15 / 30 Tabellen): Projekt-/Archiv-
  Ordnerlisten als `FolderResponse`-Arrays, gefiltert nach Lesbarkeits-Sichtbarkeit (`by-archive` liefert
  `[]` für fehlende/gelöschte/unsichtbare Archive), README-Auswahl (aktive `.md`-Dateien im
  Ordner, nur eigene bei read_own; `README`/`readme`, dann `description`, sonst alphabetisch
  kleingeschriebener Dateiname), 512-KiB-Limit + UTF-8-Ersetzung, Meldungen für fehlende Dateien/Markdown;
  Simulator + `tests/test_simulator_library_folder_lookups.py` (Markdown-Uploads benötigen künftige
  Nicht-3MF-Dateitypen)
- [x] Archiv- + Bibliotheksplatten + Platten-Thumbnails (`GET /api/v1/archives/{id}/plates`,
  `/archives/{id}/plate-thumbnail/{i}`, `/library/files/{id}/plates`,
  `/library/files/{id}/plate-thumbnail/{i}`; Schema bleibt v15 / 30 Tabellen): Plattenindizes aus
  nummerierten `Metadata/plate_<n>.gcode`, sonst `plate_<n>.json`/`.png`-Fallback; Name/Objekt-
  Präzedenz (`plater_name` -> slice_info-Objekt -> Platten-JSON `bbox_objects` ->
  `model_settings`-Objekt-IDs / `Object <id>`); Zeit/Gewicht/Filamente pro Platte (Used-Flags,
  `slot_id`-Sortierung, Rundung auf 1 Nachkommastelle) und nur für Archive `bed_type`/`has_gcode`; früh-minimale
  Form, wenn ein lesbares ZIP keine Plattenmetadaten enthält oder der Bibliotheksdateiname nicht `.3mf` ist; fehlerhafte
  `slice_info.config` / ungültige Filament-ID oder `used_m` brechen auf die volle Leer-Platten-Form ab; signierte
  Platten-Thumbnail-Auslieferung von `Metadata/plate_<n>.png` über das bestehende Media-Token-/Header-
  Ownership-Gate; Platten berechnen außerdem `mixed_filaments`/`has_mixed_filaments` (geslicte
  Einträge pro Platte mit Sublayer-Ratio/Gradient-Rezepten, unsliced alle Projektmischungen),
  eingebettete Presets, Bauraum und Design-/Filament-Setting-Overrides; Simulator +
  `tests/test_simulator_plates.py`
- [x] Filament-Anforderungen + gemischte Filamente (`GET /api/v1/archives/{id}/filament-requirements`,
  `GET /api/v1/library/files/{id}/filament-requirements`; Schema bleibt v15 / 30 Tabellen):
  slice_info-Filamente gesammelt pro angeforderter `plate_id` (erste passende `<plate>` nach `index`)
  oder über alle Platten ohne Filter (Dokumentreihenfolge, Duplikate bleiben erhalten), Used-Flag-
  Filterung, Gramm auf 1 Nachkommastelle, `used_m` 0 wenn leer, Tray-Index, sortiert nach Slot; `full_slots`
  erweitert auf physische Projekt-Slots (`used_in_plate`-false-Zeilen ohne Tray-Index, Reste
  angehängt); Projekt-Settings-Fallback mit allen physischen Projekt-Slots + Mischungen; gemischte Slots
  aus `<mixed_filament>`-Einträgen (erster pro Slot, Komponenten, Verhältnisse, Gradient) mit
  `filament_mixed_*`-Rezepten; `variable_layer_height` aus `layer_heights_profile.txt`;
  minimale Nicht-3MF-Bibliotheksform; fehlerhafte slice_info / ungültiges UTF-8 / ungültige Filament-ID oder
  `used_m` behalten Teilzeilen (Mixed + Layer-Flag bleiben erhalten); Query-Validierung + Ownership-/API-Key-
  Gates; Simulator + `tests/test_simulator_filament_requirements.py` (Slicer-Sidecar-Vorschau,
  3MF-Geometrie-Slot-Scoping und Düsen-/Rack-Annotationen zurückgestellt)
- [x] Platten-Metadaten-Extras (Archive/Bibliothek `/plates`; Schema bleibt v15 / 30 Tabellen):
  `embedded_printer`/`embedded_process` aus `printer_settings_id`/`print_settings_id`
  (String oder erster nicht-leerer Listeneintrag, getrimmt); `build_volume` `{x, y, z}` aus
  `printable_area`-`"XxY"`-Eckenspannen + `printable_height` (256-Standardwerte für fehlende Seiten,
  `null` ohne Fläche oder positive Höhe, auch in der früh-minimalen Nicht-Platten-Form enthalten);
  `design_overrides` aus `different_settings_to_system[0]`, nach Schlüssel sortiert mit Rohwerten,
  drucker-gekoppelte Exakt-/Teilstring-Regeln und Preset-definierende Flags; pro Slot
  `design_filament_setting_overrides` für `nozzle_temperature[_initial_layer]` (int 165..360),
  `filament_flow_ratio` (>0..2), `filament_retraction_length` (0..20),
  `filament_max_volumetric_speed` (>0..200), normalisiert als numerische Strings (String-/Zahlen-
  Eingaben, einfache Dezimalzahlen, `nil`/außerhalb des Bereichs/ungültig übersprungen, erster nutzbarer Wert, pro Slot oder
  Dual-Nozzle-`filament_self_index`-Layout, `{}` für Slots ohne Werte; falsche
  `different_settings_to_system`-Länge deaktiviert beide Override-Listen); Extras bleiben auf
  fehlerhafter `slice_info.config` mit voller Form hängen; Simulator +
  `tests/test_simulator_plate_extras.py`
- [x] Queue-Bulk-Update (`PATCH /api/v1/queue/bulk`; Schema bleibt v15 / 30 Tabellen):
  Ownership-Gate `queue:update_all|own`, Schema-Validierung für item_ids/printer_id/
  scheduled_time/Bools/Tri-States/Preheat/Kammertemperatur 0..65/Label/Billing-Felder
  (unbekannte Felder ignoriert, explizite NOT-NULL-Nulls verworfen, nullable Nulls geleert), leere IDs
  und Keine-Felder ergeben 400, Unique-ID-Abruf (unbekannte ignoriert, Duplikate dedupliziert), nicht ausstehende /
  nicht eigene / review-gated `manual_start=false`-Einträge übersprungen, clears_plate-Vorprüfung 403 vor jedem
  Schreibzugriff, Drucker-Rebind (inkl. null) leert target_model/target_location/ams_mapping/
  skip_filament_check mit Cross-Model-Mismatch-Skips und Same-Printer-No-op, transaktionale
  Zeilen-Updates, exakte Meldung/Antwort `Updated N items[, skipped ...]`; Simulator +
  `tests/test_simulator_queue_bulk.py` (Queue-Duplicate/Batches/Varianten/Todo,
  Echtzeit-Queue-Toasts und Billing-Speicherung zurückgestellt)
- [x] Queue-Duplizieren (`POST /api/v1/queue/duplicate`; Schema bleibt v15 / 30 Tabellen):
  `queue:create`-Gate, 1..500 ganzzahlige `item_ids` (Extras ignoriert, in Reihenfolge dedupliziert),
  Sichtbarkeit via Queue-Read-All/Read-Own-Ownership, duplizierbare Status (`pending`, `printing`,
  `completed`, `failed`, `cancelled`, `skipped`), aktive Archiv-/Bibliotheks- + Read-/Reprint-
  Berechtigungsprüfungen, übersprungene Bereinigungszeilen ohne Archiv, SQL-Klon bei max(position)+1 mit
  kopierten Datei-/Ziel-/Drucker-/Druckoptionen/Mappings/Overrides/Label, frischer `pending`-Lauf mit
  geleerten Schedule-/Run-/Error-Feldern, Modell-Ziel-Jobs, die vom Scheduler gewählten
  Drucker/ams_mapping/skip_filament_check verwerfen, `manual_start`-Reset und Review-Erzwingung bei gehaltenen Jobs,
  `created_ids` + `skipped_count` über eindeutige IDs; Simulator +
  `tests/test_simulator_queue_duplicate.py` (Batches, Varianten, Budgets, Ankündigungen zurückgestellt)
- [x] Queue-Fortsetzen nach Fehler (`POST /api/v1/queue/printer/{id}/resume`,
  `POST /api/v1/queue/model/{model}/resume`; Schema bleibt v15 / 30 Tabellen): `queue:update_all`-
  Gate, Drucker-Existenz/404, Bestätigung von `failed`/`aborted`-Zeilen mit
  `gate_acknowledged=0`, exakt `Previous print failed or was aborted`-übersprungene Zeilen zurück auf
  pending mit geleertem error/completed_at, URL-dekodierter normalisierter Modell-Lookup über aktive
  Drucker (`{acknowledged, restored}` / `{acknowledged, printers}`), idempotente Null-Zähler;
  Simulator + `tests/test_simulator_queue_resume.py`
- [x] Archiv-Löschauswirkung + benannter Datei-Download (`GET /api/v1/archives/{id}/delete-impact`,
  `/archives/{id}/file/{filename}`; Schema bleibt v15 / 30 Tabellen): Anzahl zugehöriger Queue-Zeilen und
  aktuell druckender Zähler über `print_queue.archive_id`, Download des gespeicherten 3MF unter kosmetischem
  URL-Dateinamen mit Archiv-Dateinamen-Disposition und 3MF-Content-Type, Sichtbarkeits-/Read-Scope-
  Gates und Fehlerpfade; Simulator + `tests/test_simulator_archive_impact_file.py`
- [x] Archiv-Duplikate + Ähnliche (`GET /api/v1/archives/{id}/duplicates`,
  `/archives/{id}/similar`; Schema bleibt v15 / 30 Tabellen): exakte Hash-Treffer, dann
  Name+Hash-/Nur-Name-ähnliche Duplikate mit Neueste-zuerst-Reihenfolge und 10-Zeilen-Limits, Ähnlich-
  Liste gerankt nach gleichem Drucknamen (100) / gleichem Content-Hash (95) / gleichem Filamenttyp (50),
  dedupliziert und begrenzt (`limit`-Validierung), nur-eigene-Ersteller-Filterung bei read_own,
  Soft-Deleted-Ausschluss; Simulator + `tests/test_simulator_archive_similar.py`
- [x] Archiv-Capabilities (`GET /api/v1/archives/{id}/capabilities`; Schema bleibt v15 / 30
  Tabellen): `has_model` (`*.model` mit `<mesh`/`<vertex`), `has_gcode` (`*.gcode`-Member),
  `has_source` false, `build_volume` aus Projekt-Settings mit 256-Standardwerten, `filament_colors`
  aus verwendeten `slice_info.config`-Filamenten/gemischten Slots (`#00AE42`-Lücken) oder Projekt-Settings
  `filament_colour`, ungültige ZIP 400/fehlende Datei 404/Sichtbarkeits-Scopes; Simulator +
  `tests/test_simulator_archive_capabilities.py`
- [x] Archiv-Nicht-3MF-Warnung (`GET /api/v1/archives/no-3mf-warning`; Schema bleibt v15 / 30
  Tabellen): Erkennung von `extra_data.no_3mf_available` bei aktiven Archiven der letzten 30 Tage mit Grund-Priorität
  (`ftps_cooloff` > `ftp_transfer_failed` > `internal_storage` > `no_external_storage` >
  `internal_history`), fehlerhafte/alte/gelöschte Zeilen ignoriert, Ownership-/API-Key-Read-Scopes;
  Simulator + `tests/test_simulator_archive_warning.py`
- [x] Archiv-Quell-3MF (`POST/GET/DELETE /api/v1/archives/{id}/source`,
  `/source/{filename}`; Schema bleibt v15 / 30 Tabellen): Multipart-Quell-Upload mit Basisname
  `.3mf` + `PK\x03\x04`-Validierung, Speicherung unter `<archive dir>/source/` mit Ersetzen vorheriger
  Dateien, Downloads mit gespeichertem Basisnamen/URL-Namen und 3MF-Content-Type, Löschen leert
  `source_3mf_path`, Capabilities-Quell-Präferenz/Fallback; Simulator +
  `tests/test_simulator_archive_source.py`
- [x] Quell-Slicer-Tokens + Upload-Source (`POST /archives/{id}/source-slicer-token`,
  `GET /archives/{id}/source-dl/{token}/{filename}`, `POST /archives/upload-source`; Schema
  bleibt v15 / 30 Tabellen): `source:<id>` wiederverwendbare 300-s-Token-Download-Route mit URL-Dateinamen-
  `.3mf`-Suffix und Fehlern bei fehlender Datei/im Archiv, Upload-Source ordnet dem neuesten aktiven Archiv
  per exaktem `print_name`, Dateinamen-Präfix, dann case-insensitivem `print_name`-Teilstring zu, mit
  `_source`-Ableitung und `.3mf`/ZIP-Validierung, `archives:update_all`/`can_manage_archives`-
  Gates; Simulator + `tests/test_simulator_archive_source_tokens.py`
- [x] Archiv-F3D-Anhang (`POST/GET/DELETE /api/v1/archives/{id}/f3d`; Schema bleibt
  v15 / 30 Tabellen): `.f3d`-Multipart-Upload unter `<archive dir>/f3d/` mit Ersetzen und
  Altdatei-Bereinigung, Download mit Octet-Stream/gespeichertem Basisnamen-Disposition, Löschen leert
  `f3d_path`, Sichtbarkeits-/Ownership-/API-Key-Scopes; Simulator +
  `tests/test_simulator_archive_f3d.py`
- [x] Archiv-/Bibliotheks-Echtzeitereignisse (`/api/v1/ws`): `archive_created` beim Archiv-Upload,
  `archive_updated` bei PATCH/Favorit/Löschen/Quelle/F3D/Upload-Source, `library_files_changed`
  bei Bibliotheksdatei-/Ordner-/Tag-/Varianten-/Move-/Bulk-/Purge-/Papierkorb-Änderungen (GETs/Einstellungen still);
  Simulator + `tests/test_simulator_realtime_archive_library.py`
- [x] Archiv-Reprint-Deprecation-Stub (`POST /api/v1/archives/{id}/reprint?printer_id=N`):
  `queue:create`-Gate (API-Keys `can_queue`), erforderliche `printer_id`-Query mit Vorzeichen (`422
  Invalid request`), feste Antwort `410 Direct archive reprint has been removed...`; Simulator
  + `tests/test_simulator_archive_reprint.py`
- [x] Queue-Sofort-starten + Stopp-DB-Pfade (`POST /api/v1/queue/{id}/start-now|stop`; Schema bleibt
  v15 / 30 Tabellen): Ownership-/404-Prüfungen, Start-now 409 wenn nicht preheating, Stopp nur bei
  druckenden Einträgen validiert + Offline-Abbruchfehler/`completed_at`, verknüpftes druckendes Archiv abgebrochen
  mit `userCancelled` + archive_updated-Event, API-Key-Scopes; Simulator +
  `tests/test_simulator_queue_start_stop.py`
- [x] Queue-Manuell-Starten-DB-Pfad (`POST /api/v1/queue/{id}/start`; Schema bleibt v15 / 30
  Tabellen): Ownership + Review-Gate, Nur-Pending-Validierung, `skip_filament_check`-Query/Flag-
  Persistenz, leert `manual_start`/`filament_short`, beansprucht unbesessenes `created_by_id`,
  liefert aktualisierten Eintrag; Simulator + `tests/test_simulator_queue_start.py`
- [x] Archiv-QR-Code (`GET /api/v1/archives/{id}/qrcode`): Media-Token-/Ownership-Gate,
  QR-PNG über die Archiv-Download-URL (ECC M, Box 10, Border 2; Standard natürliche Größe,
  für andere `size`-Werte skaliert), RFC-6266-Dateiname, Größenvalidierung; Simulator +
  `tests/test_simulator_archive_qrcode.py`
- [x] Archiv-Such-Fallback (`GET /api/v1/archives/search`, `POST /api/v1/archives/search/rebuild-index`):
  LIKE-Suche über print_name/filename/tags/notes/designer/filament_type mit
  Drucker-/Projekt-/Status-/Paging-Filtern und Ownership-Gates; Rebuild-Index-Zählmeldung;
  Simulator + `tests/test_simulator_archive_search.py`
- [x] Archiv-Projektseite (`GET/PATCH /api/v1/archives/{id}/project-page`,
  `GET /api/v1/archives/{id}/project-image/{path}`): 3D-Modell-Metadaten mit HTML-Entity-
  Dekodierung + Mesh-Überspringen, Auxiliaries-Bildlisten, Media-Token-Bildauslieferung, escapte
  PATCH-Metadaten-Umschreibung des gespeicherten 3MF-ZIP; Simulator +
  `tests/test_simulator_archive_project_page.py`
- [x] Archiv-Letzter-pro-Drucker-Fallback (`GET /api/v1/archives/last-per-printer`): eine
  neueste aktive Archivkarte pro Drucker, sortiert nach started_at/created_at/id innerhalb des
  Ownership-Scopes (noch keine Print-Log-Läufe); Simulator +
  `tests/test_simulator_archive_last_per_printer.py`
- [x] Archiv-CSV-Export (`GET /api/v1/archives/export`): 34-Spalten-Whitelist/Labels/Defaults,
  formelsichere CSV-Zellen, Such-/Drucker-/Projekt-/Status-/Datums-Filter, Ownership- + API-Key-
  Gates, xlsx-Fehler bei fehlendem openpyxl; Simulator +
  `tests/test_simulator_archive_export.py`
- [x] Archiv-Hash-Backfill (`POST /api/v1/archives/backfill-hashes`): SHA-256 für Zeilen mit
  NULL-content_hash, Fehler pro ID bei fehlender Datei, idempotent; Simulator +
  `tests/test_simulator_archive_backfill_hashes.py`
- [x] Archiv-Bulk-Upload (`POST /api/v1/archives/upload-bulk`): mehrere `files`-Parts mit
  Validierungs-/Fehlerindex-Berichten pro Datei, Bevorzugungsregeln für Dateiname/Drucker/Ownership und
  `archive_created`-Events; Simulator + `tests/test_simulator_archive_upload_bulk.py`
- [x] Archiv-Vergleich (`GET /api/v1/archives/compare?archive_ids=...`): 2-5-Archiv-
  Feldvergleich (formatierte/Roh-Werte, Unterschiede) und Erfolgs-/Fehlschlag-Korrelations-
  Einblicke mit Ownership-/API-Key-Gates; Simulator +
  `tests/test_simulator_archive_compare.py`
- [x] Archiv-Ergebnisfotos (`POST/GET/DELETE /api/v1/archives/{id}/photos*`, Schema v16 ergänzt
  `print_archives.photos`, weiterhin 30 Tabellen): `.jpg/.jpeg/.png/.webp`-Upload, Foto-Verzeichnis pro Archiv,
  `photos`-Liste in ArchiveResponse, Media-Token-Bildauslieferung, Löschen mit
  NULL, wenn das letzte Foto entfernt wurde; Simulator + `tests/test_simulator_archive_photos.py`
- [x] Archiv-Timelapse-Video (`POST /api/v1/archives/{id}/timelapse/upload`,
  `GET/DELETE /api/v1/archives/{id}/timelapse`, `POST /api/v1/archives/{id}/media-download-token`,
  `GET /api/v1/archives/{id}/media/dl/{token}/{filename}`, Schema v17 ergänzt
  `print_archives.timelapse_path`, weiterhin 30 Tabellen): `.mp4/.avi/.mkv`-Upload, Media-
  Streaming-Header/ETag, Einmal-Download-Tokens, Media-Token-Auth; Simulator +
  `tests/test_simulator_archive_timelapse.py`
- [x] Print-Log-Tabelle + Archiv-Läufe (`print_log_entries`, Schema v18 / 31 Tabellen, jetzt v19 / 32 mit Archiv-Merge;
  `GET /api/v1/archives/{id}/runs`): beendete Läufe neueste zuerst, versteckte `running`-Zeilen,
  Archiv-Foto-Filterung, Einzellauf-Schätz-Fallback; Simulator +
  `tests/test_simulator_archive_runs.py`
- [x] Print-Log-API (`GET/DELETE /api/v1/print-log`, `PATCH/DELETE /api/v1/print-log/{id}`,
  `GET /api/v1/print-log/{id}/thumbnail`, Schema v18 / 31 Tabellen, v19 / 32 mit Archiv-Merge): Filterung, whitelist-basierte
  Sortierung mit NULLs zuletzt, Paging, Klassifizierungs-Änderungen + Archiv-Letzter-Lauf-Spiegel,
  Clear-/Open-Run-Schutz, Thumbnail-Self-Heal, Ownership-/Media-Token-/API-Key-Gates;
  Simulator + `tests/test_simulator_print_log.py`
- [x] Archiv-Druckkalender + Lauf-Timelapse (`GET /api/v1/archives/prints`,
  `GET /api/v1/archives/{id}/runs/{run_id}/timelapse`): beendete Läufe im Datumsbereich über sichtbare
  aktive Archive, Timelapse-Auslieferung pro Lauf mit Pfadsicherheit, ETag und Media-Token-Gate;
  Simulator + `tests/test_simulator_archive_prints.py`
- [x] Archiv-Slim-Events (`GET /api/v1/archives/slim`): Print-Log-Events pro Lauf, verknüpft
  mit Archiv-Schätzungen, Actual-Time-Fallback, Datums-/Paging-/created_by-Filter und
  `stats:filter_by_user`-Gate; Simulator + `tests/test_simulator_archive_slim.py`
- [x] Fehleranalyse (`GET /api/v1/archives/analysis/failures`): Raten, Rejects-/Fehler-
  Aufschlüsselungen inkl. Namen gelöschter Drucker, 24-h-Histogramm, aktuelle Fehler, Wochen-Trend,
  Datums-/Tage-/Projekt-/Benutzer-Filter + `stats:filter_by_user`-Gate; Simulator +
  `tests/test_simulator_failure_analysis.py`
- [x] Statistik-CSV-Export (`GET /api/v1/archives/stats/export`): Fehleranalyse-Zusammenfassung mit
  Grund-/Filament-/Drucker-/Wochen-Trend-Abschnitten, `stats:read` + `stats:filter_by_user`-
  Gates, xlsx-Stub-Fehler; Simulator + `tests/test_simulator_stats_export.py`
- [x] Archiv-Schnellstatistik (`GET /api/v1/archives/stats`): Zähler pro Lauf, Zeit-/Filament-/
  Kosten-/Verschleiß-Summen, Filament-/Drucker-Aufschlüsselungen + historische Druckernamen, Zeitgenauigkeit,
  Pro-Druck- vs. Gesamt-Energie-Modus, Datums-/created_by-Filter und Stats-Gates; Simulator +
  `tests/test_simulator_archive_stats.py`
- [x] Archiv-Kosten neu berechnen (`POST /api/v1/archives/recalculate-costs`): Filament-
  Katalog-/Standardraten-Preisbildung, Half-Up-Rundung, Letzter-abgeschlossener-Lauf-Spiegel, Spoolman-
  Preserve-Modus, `archives:update_all`-Gate; Simulator +
  `tests/test_simulator_archive_recalculate_costs.py`
- [x] Archiv-Alias-Auflösung und Print-Datei-Guard (`GET /api/v1/archives/{id}` löst
  zusammengeführte IDs über `archive_aliases` auf; `POST /api/v1/archives/{id}/print-file` liefert den
  409-Konflikt für vorhandene Print-Dateien mit Ownership-/Sichtbarkeits-Gates); Simulator +
  `tests/test_simulator_archive_alias_print_file.py`
- [x] Ergebnis-Bestätigungslinks (`GET/POST /api/v1/archives/confirm/{token}/{verdict}`,
  Schema v20 ergänzt Archiv-Verdict-/Confirm-Spalten, v21 ergänzt Print-Batches / 34 Tabellen):
  unauthentifizierte Capability-Tokens, HTML-Prompt-/Bereits-beantwortet-Seiten, Ein-Tipp-Selbstauslöser-Gating,
  Einmal-Token-Außerkraftsetzung, Letzter-Lauf-Archiv-Spiegel, external_url-Link; Simulator +
  `tests/test_simulator_archive_confirm.py`
- [x] Archiv-Merge (`GET /api/v1/archives/merge-count|merge-preview`,
  `POST /api/v1/archives/merge`, Schema v19 ergänzt `archive_aliases`, jetzt v20 / 32): Duplikat-
  Gruppen nach Hash/Owner/Projekt, Skips bei beschäftigt/kürzlich/laufend/in Queue und Dateikonflikten,
  Lauf-/Queue-/Ordner-Moves, Foto-Merge, flache Aliase, Soft-Delete; Simulator +
  `tests/test_simulator_archive_merge.py`
- [x] Bibliotheks-ZIP-Extraktion (`POST /api/v1/library/files/extract-zip`): Wiederherstellung
  verschachtelter Ordner, Wiederverwendung von ZIP-benannten Ordnern, Flattening, External-Folder-Gates, clears_plate-
  Berechtigung, Fehler pro Datei; Simulator + `tests/test_simulator_library_extract_zip.py`
- [x] Nicht-3MF-Bibliotheks-Uploads (`POST /api/v1/library/files`): generische file_type-
  Klassifizierung, Raw-Speicherung, Extraktion eingebetteter G-Code-Thumbnails, Thumbnail-Kopie kleiner Bilder,
  Duplikaterkennung; Simulator + `tests/test_simulator_library_non3mf.py`
- [x] Legacy-Bibliotheks-Print-410-Stub und statische Drucker-Stubs (`/printers/usb-cameras`,
  `/printers/developer-mode-warnings`): Simulator +
  `tests/test_simulator_library_print_printers_stubs.py`
- [x] Bibliotheks-Vorschau-Thumbnails (`POST /api/v1/library/files/{id}/preview-thumbnail`):
  Client-PNG-Validierung (Größe/Abmessungen), einmalige Speicherung unter `library/thumbnails/`,
  Dateityp-/Ownership-Gates; Simulator + `tests/test_simulator_library_preview_thumbnail.py`
- [x] Upstream-Bambuddy-React-SPA (host-seitiger Build): `scripts/build_spa.py` baut das fixierte
  Upstream-`frontend/` nach `.upstream/bambuddy/static`; der Simulator liefert es automatisch unter `/`
  aus (Asset-MIME/Cache, SPA-History-Fallback, `--spa-dir`/`--no-spa`, eingebaute Status-Vorschau unter
  `/__preview__`); BambuTagger-Branding-Overlay (`scripts/apply_spa_branding.py`: Logo mit
  `Powered by` unter dem Bambuddy-Logo in Sidebar/Login/Setup, Favicons/PWA-Icons, Sidebar-
  GitHub-Links auf dieses Repo, WLED-Spulen-Such-Einstellungsbereich + Filament-Such-Hook);
  SPA-Kompatibilitäts-Stubs + Archivlimit 10000, Headless-Chrome-
  Routen-Smoke-Test (`scripts/spa_smoke.mjs`), Fixture-Konformitäts-Harness
  (`scripts/conformance_report.py`, `docs/upstream/CONFORMANCE.md`); Simulator +
  `tests/test_simulator_spa*.py`, `tests/test_conformance_fixtures.py`
- [x] Drucker-Scope für Bibliotheksordner-Archivlinks + Hinzufügen-zur-Queue (#1727): verborgene
  Out-of-Scope-Links/404s, lauf-sichtbare Archive, Hinzufügen-zur-Queue-Drucker-/Modell-Scope; Simulator +
  `tests/test_simulator_printer_scope_library.py`
- [x] Drucker-Scope für Projekte (#1727): gescopte Archivvorschauen/-archive und Queue-Listen/
  Timeline/File-Progress-Queue-Zähler, BOM-Archivlinks und Batch-Hinzufügen-/Entfernen-Links; Simulator
  + `tests/test_simulator_printer_scope_projects.py`
- [x] Drucker-Scope für Archive (#1727): Sichtbarkeit pro Lauf, gescopte Ansichten, verborgene Medien,
  Ganz-Archiv-403s, Stats-/Prints-/Merge-/Recalc-/Backfill-/Upload-Scope; Simulator +
  `tests/test_simulator_printer_scope_archives.py`
- [x] Filament-Scope-Richtlinien (#3522): Gruppen-Allow-/Block-Regeln in `/auth/me` und Benutzer-/API-Key-
  Antworten (`filament_policies`), `POST /queue`-3MF-Anforderungsprüfung mit Overrides (403
  nennt blockierte Filamente); Simulator + `tests/test_simulator_filament_scope.py`
- [x] Drucker-Scope-Filterung für WebSocket-Broadcasts (#1727): Ereignisse pro Drucker gefiltert nach
  Live-Scope des Token-Prinzipals; Simulator + `tests/test_simulator_printer_scope_ws.py`
- [x] Drucker-Scope in der Druckwarteschlange (#1727): nicht-strikte Liste/History/Todo/Clear/Reorder,
  Item-404s, Archiv-printed-in-Scope-Prüfungen, Modell-Ziel-Ablehnung für eingeschränkte API-
  Keys, gescopte Batches/Duplicate/Resume/Update/Bulk; Simulator +
  `tests/test_simulator_printer_scope_queue.py`
- [x] Drucker-Scope in Print-Log, Wartung und Inventar-AMS-Zuweisungen (#1727): gescopte
  Liste/Clear/Export/Cleanup, 404-Gates pro ID, Media-Token-Scope, scope-begrenzter Move; Simulator
  + `tests/test_simulator_printer_scope_routes.py`
- [x] Drucker-Scope-Kern (#1727): Gruppen-/API-Key-`printer_ids`-Validierung + Persistenz (unbekannte
  IDs -> `400 Invalid printers`), Picks eingeschränkter Gruppen + gewährte Standorte und API-Key-∩-
  Owner-Scope-Auflösung, Filterung von `/api/v1/printers` + `/api/v1/printer-locations` und
  Write-Guards, `access_code`-Sichtbarkeit, Drucker-Lösch-Bereinigung; Simulator +
  `tests/test_simulator_printer_scope.py`
- [x] Externe Bibliotheksordner + Scan (Schema v25 ergänzt `library_files.fs_modified_at`; 50 Tabellen
  seit v28 `user_otp_codes` + Notification- + OIDC-/Token-Tabellen ergänzt):
  `/api/v1/library/folders/external`-Validierung und rekursive Synchronisation
  `/api/v1/library/folders/{id}/scan` (Thumbnails/Metadaten, Hidden-Filterung, FS-Mtimes, Bereinigung, Queue-/Varianten-
  Freigabe); Simulator + `tests/test_simulator_library_external_folders.py`; Firmware behält die
  Upstream-Standardantwort „deaktiviert“ für externe Mounts (keine Host-Env-Allowlist auf P4)
- [x] Finanz-Wallet-Transaktionen & Ledger: Einzahlung/Auszahlung/manuelle Belastung, Transaktions-
  auflistungen/Bearbeiten/Void, Ledger-Neuaufbau; Simulator + `tests/test_simulator_finance_transactions.py`
- [x] Finanz-Kostenstellen & Wallets (Schema v24 / 42 Tabellen ergänzt `cost_centers`,
  `cost_center_members`, `user_wallets`, `wallet_transactions`, `budget_reservations`):
  Benutzer-Standardwerte, Salden/Währung, Kostenstellen-CRUD/Budgets/Mitglieder, Nutzungs-/Reserviert-Berechnung,
  Permission-/Admin-/API-Key-Gates; Simulator + `tests/test_simulator_finance_cost_centers.py`
  (`docs/FINANCE.md`)
- [x] Projekt-Export/-Import: `/projects/{id}/export?format=json|zip`, `/projects/import`,
  `/projects/import/file` (JSON/ZIP, verknüpfte Bibliotheksdateien, Pfadsicherheit, Scopes); Simulator +
  `tests/test_simulator_projects_export.py`
- [x] Projekt-Aktivität: `/projects/{id}/archives`, `/projects/{id}/queue` (Owner-gescoptt),
  `/projects/{id}/file-progress`, `/projects/{id}/timeline`; Simulator +
  `tests/test_simulator_projects_activity.py`
- [x] Projekt-Extras: Templates (Liste/aus Template/Anlegen eines Templates mit BOM-Kopie), BOM-
  Endpunkte, Archiv hinzufügen/entfernen + zur Queue hinzufügen (Owner-basiertes Zeilen-Scoping), Cover-Bild-
  Upload/Ausliefern/Löschen mit Media-Tokens; Simulator + `tests/test_simulator_projects_extras.py`
- [x] Projekt-Kern (Schema v23 / 37 Tabellen ergänzt `projects` + `project_bom_items`): CRUD,
  Prioritäten-/Status-/URL-Validierung, Hierarchie-/Teilbaum-Rollup-Statistiken, Schnelllisten-Statistiken und
  Archivvorschauen, Löschen mit Reparent/Unlink, Permission-/API-Key-Scopes; Simulator +
  `tests/test_simulator_projects.py` (`docs/PROJECTS.md`)
- [x] Cross-Model-Queue-Varianten (`print_queue_variants`, Schema v22 / 35 Tabellen): `POST
  /api/v1/queue`-`variants`-Validierung/-Auflösung, Einstellungen/Anforderungen pro Kandidat,
  Spiegelung des Ersten-Modell-Eintrags, Mengenkopien + Auto-Batch, Varianten-Zusammenfassungen in der Antwort;
  Simulator + `tests/test_simulator_queue_variants.py`
- [x] Bibliotheks-Dateifotos (`POST/GET/DELETE /api/v1/library/files/{id}/photos*`): gespeichert
  unter `library/photos/<id>/`, 10-MB-Bild-Allowlist-Validierung, `photos`-Liste und
  `photo_count` in Dateiantworten, Media-Token-/Ownership-Gates; Simulator +
  `tests/test_simulator_library_photos.py`
- [x] Print-Batches (`POST/GET /api/v1/queue/batches`, `GET/PATCH/DELETE
  /api/v1/queue/batches/{id}`, `POST /api/v1/queue/batches/{id}/dispatch|ungroup`,
  Schema v21 / 34 Tabellen ergänzt `print_batches`/`print_batch_plates`): Ziele, Fortschritts-/Kosten-
  Rollup, Status-Refresh, externe Links, Platten-Klon-Dispatch, Ungroup/Cancel, Queue-Batch-
  Bindung und Mengen-Auto-Batching; Simulator + `tests/test_simulator_queue_batches.py`
- [x] Queue-Todo-Liste (`GET /api/v1/queue/todo`): gruppierte start_staged/restore_file/
  plate_changer_empty-Einträge, Namens-Fallbacks, Modell-/Standort-Matching, Ausschluss geplanter Einträge,
  berechtigungsabhängiges can_start und API-Key-Scopes; Simulator +
  `tests/test_simulator_queue_todo.py`
- [x] Queue-History (`GET /api/v1/queue/history`, `POST /api/v1/queue/history/clear`):
  Drucker-/Status-/Standort-/Label-Filter, Datums-/Namens-/Drucker-Sortierung mit Reverse,
  Paging, gescopte Standortliste, Ownership-/API-Key-Gates und gefiltertes Clear (batchless
  `kept=0`); Simulator + `tests/test_simulator_queue_history.py`
- [x] Archiv-Plattenvorschau (`GET /api/v1/archives/{id}/plate-preview`): slice_info-Platten-
  Index-Auswahl mit Fallbacks auf plate_1/Thumbnail/jedes nicht-kleine Platten-PNG,
  Fehler bei ungültigem ZIP/nicht gefunden und Media-Token-Gate; Simulator +
  `tests/test_simulator_archive_plate_preview.py`
- [x] Rest von Phase 1e: E-Mail-OTP, Passwort vergessen/zurücksetzen, SMTP, Advanced-Auth-Modus,
  `user_totp.secret`-Verschlüsselung, OIDC-Provider-CRUD (verschlüsselte Client-Secrets),
  LDAP-Einstellungen/Verbindungstest, langlebige Kamera-Tokens; Live-LDAP-Suche/Provisionierung +
  OIDC-/LDAP-Login-Abläufe weiterhin zurückgestellt
- [x] Host-Live-Druckertelemetrie im Simulator (`tools/bambu_lan.py`,
  `--live-printers`/`BAM_SIM_LIVE_PRINTERS=1`): schreibgeschützter MQTT/TLS-`pushall`-Report, gemappt
  auf `PrinterStatus` (Status/Fortschritt/Layer/Temps/AMS-Trays/vt_tray/SD/Wi-Fi/Licht) mit
  3-s-Cache und gecachtem/Stub-Fallback; `POST /printers/{id}/refresh-status`; Tests in
  `tests/test_simulator_live_printer.py` (Firmware-Live-MQTT/FTPS weiterhin Teil des Board-Bring-ups)
- [x] **WLED-Spulensuche** (`docs/WLED_SEARCH.md`): portiert aus Bambuddys
  WLED-Spulensuch-Änderungen – **Einstellungen → WLED → Spulensuch-Hervorhebung**
  (aktiviert, Standortformat, Helligkeit/Farbe/Puls/Spulenfarbe, bis zu 4 Regale mit WLED-URL/Segment/Zeilen/Spalten/Pixeln + Verbindungstest) und der
  Filamentsuch-Hervorhebungs-Hook (180-ms-Debounce, leert bei leerer Suche und
  Unmount). REST unter `/api/v1/inventory/wled-search` (`GET/PUT /config`,
  `POST /highlight`, `/clear`, `/test-connection`), Konfiguration in `settings`
  unter Schlüssel `wled_spool_search_config` gespeichert (Schema bleibt v28 / 50 Tabellen); Firmware
  `components/bam_wled_search` (lwIP-WLED-Client, Puls-Worker, Retry-Backoff,
  einfaches HTTP), Simulator `tools/wled_spool_search.py` + stdlib-Routen,
  `tests/test_simulator_wled_spool_search.py`; Freitext-`storage_location`-
  Werte legen jetzt automatisch Location-Zeilen an (DOMAIN.md)
- [x] Phase-3-Software-Slice: Benachrichtigungen, Nachrichtenvorlagen & Hintergrund-Sweeper
  (`docs/NOTIFICATIONS.md`): Provider-CRUD mit Write-only-Secret-Masking/Merge und Drucker-
  Scope, Test-Config/Test-All/Provider-Test, Log-Liste/Statistik/Clear mit Scope-Filterung,
  App-Message-Kanäle + 20/min-Ratelimit, 44 geseedete Templates + Variablen/Vorschau/Update/Reset,
  E-Mail-Präferenzen pro Benutzer und der 15-Minuten-Sweeper (Auth-Token-/Rate-Event-/OTP-Bereinigung,
  Bibliotheks-Papierkorb-Aufbewahrung, gedrosselte Bibliotheks-/Archiv-Auto-Purges); Schema v27 / 47 Tabellen;
  E-Mail-Versand über den gemeinsamen SMTP-Client auf dem P4 (Simulator liefert auch HTTP-Provider);
  Simulator + `tests/test_simulator_notifications.py`, `tests/test_simulator_sweepers.py`
- [ ] Verbleibende Phase-2c-Hardware-/Companion-Arbeiten: MQTT-/FTPS-Druckerverbindung und Live-
  Telemetrie (`printer_status`/`get_status`, automatische Zuweisungskonfiguration, Live-Queue-
  Dispatch/Scheduler/Start/Stop gegen echte Drucker), Kamera/WLED/Trocknung/Platten-Erkennung,
  Live-Benachrichtigungs-Event-Dispatch, Cloud/HA/Spoolman, serverseitiges Slicing/Geometrie-
  Vorschau/STL/PDF-Thumbnails, verbleibende Medienrouten für Bibliotheks-/Druckerbilder/-Icons und
  Laufzeit-Varianten-Dispatch
- [ ] Verbleibende `/api/v1/*`-Routen/-Modelle (LDAP/OIDC-SSO-Abläufe, langlebige Tokens, ...) und
  API-Konformitäts-Harness-Erweiterungen
- [ ] ESP32-C5 Wi-Fi 6 / BLE über ESP-Hosted als zweite Netzwerkschnittstelle

> Die Firmware kompiliert mit ESP-IDF 5.5.1 (`idf.py set-target esp32p4 && idf.py build`).
> Hardware-Laufzeitverifikation (SD-Mount, Ethernet-Link, SQLite auf SD, Auth-Ablauf, SPA-
> Auslieferung) steht noch aus. Build-Ausgaben liegen in `build/` (von Git ignoriert).

## Deployment / microSD-Bundle / CI

Siehe [docs/DEPLOY.md](docs/DEPLOY.md) für den vollständigen Deployment-Ablauf. Kurzfassung:

```powershell
idf.py set-target esp32p4
idf.py build                     # -> build/BambuTagger-BamBuddy-P4.bin
python scripts/build_spa.py      # optional: branded upstream SPA -> .upstream/bambuddy/static
python scripts/build_sd_bundle.py --out dist/bambuddy-sd --zip dist/bambuddy-sd.zip
# copy dist/bambuddy-sd/* to SD:/bambuddy, insert card, flash the board:
idf.py -p COMx flash monitor
python scripts/verify_release.py --skip-git   # static checks used by CI
```

Die Firmware erstellt `bambuddy.db`, `.jwt_secret` und `.mfa_encryption_key` beim ersten Boot
auf der Karte; diese gemeinsam sichern (Schema v27 / 47 Tabellen). Persistente Daten liegen ausschließlich auf der microSD-
Karte (`/sdcard/bambuddy`), niemals im Flash.

## Build (ESP-IDF 5.5+)

Voraussetzungen: ESP-IDF v5.5.x mit der ESP32-P4-RISC-V-Toolchain (Waveshare-BSP-Beispiele erfordern
`>= 5.5`).

```powershell
# Windows PowerShell, adapt paths to your ESP-IDF installation
. C:\Users\info\esp\v5.5\esp-idf\export.ps1
idf.py set-target esp32p4
idf.py build
# optional hardware flash / monitor (serial is UART0 via the board's USB-C CH343 at 115200)
idf.py -p COMx flash monitor
```

> **Windows-Hinweis:** Die `esp_sqlite3`-Kconfig enthält nicht-ASCII-Prompts; wenn `kconfgen`
> mit einem `UnicodeDecodeError` fehlschlägt, den Build mit `PYTHONUTF8=1` ausführen und einmal eine veraltete `sdkconfig`
> entfernen (z. B. `set PYTHONUTF8=1` vor `export.bat` / `idf.py`). Der Component Manager
> lädt `chunlinboss/esp_sqlite3` in das von Git ignorierte Verzeichnis `managed_components/` herunter;
> `dependencies.lock` zeichnet die aufgelöste Version auf.

Für eine bestimmte Chip-Revision die Waveshare-Revisionsstandards wie in
[docs/HARDWARE.md](docs/HARDWARE.md) beschrieben verwenden. Der Build erzeugt `build/BambuTagger-BamBuddy-P4.bin` /
`build/BambuTagger-BamBuddy-P4.elf`; das Partitionslayout steht in `partitions.csv` (zwei ~7,5 MB große OTA-
Slots).

## Upstream-Synchronisierung / Portierungs-Workflow

Der Upstream-Quellcode ist **nicht vendored**; er wird bei Bedarf in einen von Git ignorierten blobless
Cache (`.upstream/bambuddy`) geladen. Die importierte Revision ist in `upstream.lock.json` fixiert und wird
durch `upstream/port-map.json` auf lokale Komponenten abgebildet.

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

Erzeugte Artefakte:

- `upstream/inventory.json` — Datei-/Domain-Zusammenfassung des fixierten Upstream-Commits
- `upstream/routes.json` — alle FastAPI-Endpunkte (Methode, Pfad, Funktion, Datei, Zeile)
- `docs/upstream/INVENTORY.md` — menschenlesbare Zusammenfassung
- `upstream/reports/<date>-<old>..<new>.md` — Portierungs-Checkliste für importierte Commits

Workflow für einen neuen Upstream-Commit: `report` ausführen → geänderte Pfade nach Handling-Klasse
(`port`, `port-with-adaptation`, `host-only-or-companion`, `upstream-spa`, …) prüfen → lokalen C++-Code
am vorgeschlagenen Ziel implementieren/anpassen → `frontend` neu bauen, falls geändert, und `dist/` auf die
SD-Karte kopieren → `import` ausführen, um die Fixierung weiterzuschieben. Wenn `backend/app/core/permissions.py` oder
`core/auth.py` geändert wurde, `python scripts/gen_default_groups.py` ausführen, um
`components/bam_auth/default_groups.json` und `permissions.json` zu aktualisieren.
Mehr: [docs/UPSTREAM_SYNC.md](docs/UPSTREAM_SYNC.md).

## Repository-Struktur

```text
CMakeLists.txt             ESP-IDF project entry
sdkconfig.defaults         P4 board defaults (16 MB flash, 32 MB PSRAM, FATFS LFN, SQLite, ...)
partitions.csv             two OTA app slots (~7.5 MB each), NVS, coredata
components/
  bam_storage/             SQLite on SD + settings table/subset + DB access helpers (esp_sqlite3)
  bam_auth/                auth core + admin APIs + TOTP 2FA + QR PNG encoder + ws/media tokens
    default_groups.json    generated upstream system groups (seeded into `groups`)
    permissions.json       generated upstream permission catalog + API-key scope map
  bam_domain/              Phase-2 domain: printers, locations, spools, filament catalog, assignments, printer locations
  bam_maintenance/         Phase-2c maintenance: types, per-printer tasks, history, audit log, summary
  bam_archives/            Phase-2c print archives: 3MF ZIP/XML/JSON metadata + thumbnail/gcode extraction, archive CRUD, tags, purge/settings, delete queue guard, gcode
  bam_queue/               Phase-2c print queue: create from archives/library files + bulk add-to-queue, PATCH/cancel/delete/reorder, ownership gates
  bam_library/             Phase-2c library: folders tree/CRUD + access rules, tags + bulk-assign, variant groups, stats/bulk move+delete, managed 3MF uploads (gcode.3mf), list/get/PUT, trash/restore/purge
  bam_notifications/       Phase 3: notification providers/logs/templates, user email preferences, seeded default templates JSON
  bam_wled_search/         WLED spool search: config validation/storage, location parser, zigzag plan, pulse frames, WLED JSON client, worker
main/
  board_config.h           pins for ESP32-P4-NANO-WIFI6-DB + app constants
  main.cpp                 boot: NVS, SD layout, Ethernet, SQLite + auth + domain init, SNTP, HTTP
  http_api.h/.cpp          /api/* routes (health, settings, auth, 2fa, admin, domain) + SPA
  ws_hub.h/.cpp            Phase-2c realtime WebSocket hub (/api/v1/ws, token gate, broadcasts)
  sweepers.h/.cpp          Phase 3 background task: auth pruning, trash retention, library/archive auto-purge
  idf_component.yml        managed dependency chunlinboss/esp_sqlite3 ^0.3.3
docs/
  ARCHITECTURE.md          native port architecture + upstream mapping
  AUTH.md                  auth/admin/2FA contract: endpoints, gate, hashing/JWT/TOTP, limits
  DOMAIN.md                Phase-2 contract: printers, locations, spools, filaments, assignments, printer locations, deviations
  REALTIME.md              Phase-2c contract: /api/v1/ws auth gate, messages, domain broadcast events, deviations
  MAINTENANCE.md           Phase-2c contract: maintenance types/tasks/status, perform/log, summary, deviations
  EXTERNAL_LINKS.md        Phase-2c contract: external sidebar links CRUD + reorder, deferred badge/icon
  ARCHIVES.md              Phase-2c contract: 3MF print archives upload/metadata/ownership, tags, admin purge, delete queue guard, gcode/slicer tokens, deferred routes
  QUEUE.md                 Phase-2c contract: print queue create/filter/patch/cancel/reorder, deferred dispatch
  LIBRARY.md               Phase-2c contract: library files 3MF upload/list/PUT/trash/download/thumbnail, gcode/slicer tokens, folders tree/CRUD/lookups/readme, tags, variant groups, stats/bulk ops + add-to-queue, queue sources
  NOTIFICATIONS.md         Phase-3 contract: notification providers/logs/templates, app messages, user email prefs, sweepers
  WLED_SEARCH.md           WLED spool search: Filament search highlight, shelf mapping/frames, API/storage, tests
  DEPLOY.md                Build, flash, microSD bundle, backup/restore, verification and CI guide
PROJECTS.md              Phase-2c contract: projects CRUD, hierarchy/tree, stats, archive previews, BOM table
FINANCE.md               Phase-2c contract: finance defaults, cost centers, budgets, balances, ledger tables
  STORAGE.md               SD card layout, SQLite-on-SD rules, data migration
  HARDWARE.md              board specs, pin table, network co-processor
  ROADMAP.md               phased migration plan and feature priority
  UPSTREAM_SYNC.md         branch/import workflow for upstream commits
  SIMULATION.md            host Web-UI simulation + screenshot commands
  NOTIFICATIONS.md         Phase-3 contract: notification providers/logs/templates, app messages, user prefs, sweepers
  screenshots/             README/simulation screenshots
  upstream/INVENTORY.md    generated upstream stats/route list
tools/
  simulate_p4.py           stdlib host simulator (health, settings, auth/2FA/email/SMTP, admin, domain, maintenance, archives, queue, library, notifications/templates/sweepers, WLED spool search, WS hub, schema v28)
  wled_spool_search.py     stdlib WLED spool-search config validation, location parser, frame builder + manager (pulse/backoff)
  bambu_lan.py             stdlib Bambu LAN client for host live telemetry (MQTT/TLS 8883 + implicit FTPS 990)
  sim_web/index.html       Phase-1d/2 Web-UI preview (auth, admin, domain cards, demo login)
upstream.lock.json         pinned upstream commit + app version
upstream/port-map.json     upstream path -> area/handling/local target rules
upstream/inventory.json    generated file/domain inventory
upstream/routes.json       generated FastAPI route inventory
scripts/import_upstream.py sync/inventory/report tool (stdlib only)
scripts/gen_default_groups.py  regenerates default_groups.json + permissions.json from upstream
tests/                     unittest suite (import tooling + simulator auth/2FA/tokens/admin/domain/WS/maintenance/archives(+tags/purge/gcode)/queue/library contract, incl. gcode/slicer tokens, folders/tags/variants/bulk ops/add-to-queue)
scripts/build_spa.py          build upstream SPA + branding overlay into .upstream/bambuddy/static
scripts/apply_spa_branding.py idempotent BambuTagger branding overlay (logo stack, repo links, icons, WLED spool search)
scripts/spa_smoke.mjs         headless-Chrome SPA route smoke test (CDP, no npm deps)
scripts/build_sd_bundle.py    stage /sdcard/bambuddy layout (+ optional zip) for deployment
scripts/conformance_report.py fixture vs upstream/routes.json coverage report (docs/upstream/CONFORMANCE.md)
scripts/verify_release.py     fast static checks for CI (compile, JSON, conformance, schema, git whitespace)
scripts/export_readme_pdf.py  headless README -> BambuTagger-BamBuddy-P4-en.pdf export (run before pushing)
.upstream/                 git-ignored blobless upstream git cache
```

## Lizenz

Upstream Bambuddy ist unter **AGPL-3.0** lizenziert. Diese Portierung steht ebenfalls unter der
GNU Affero General Public License v3.0 (AGPL-3.0) — siehe [LICENSE](LICENSE).
Lizenz- und Namensnennungshinweise beibehalten, wenn Upstream-Code portiert oder eine
netzwerkzugängliche geänderte Version ausgeliefert wird.
