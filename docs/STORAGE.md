# Storage concept — microSD card

All persistent Bambuddy data lives on the **microSD card** (SDIO 3.0 / SDMMC 4-bit slot on the
ESP32-P4-NANO-WIFI6-DB). Flash only contains the bootloader, partition table, app firmware and a
small NVS partition for boot/network recovery.

## Card layout

Mount point: `/sdcard` (FatFS, long file names enabled via `CONFIG_FATFS_LFN_HEAP`).

```text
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

Implemented in Phase 1 using the managed component `chunlinboss/esp_sqlite3` (0.3.3, SQLite
3.54.1; see `main/idf_component.yml` and `components/bam_storage/`). The component provides an
ESP-IDF VFS adapter (real `.journal` files, locks, `ftruncate`, WAL/FTS5 compile options) and a
PSRAM-preferred allocator. Current firmware settings (`cfg` in `bam_storage.cpp`):

- `PRAGMA page_size=4096;`
- `PRAGMA journal_mode=DELETE;` — rollback journal instead of WAL on FatFS/SD
- `PRAGMA synchronous=FULL;` — durability first; tune to NORMAL later after power-loss testing
- `PRAGMA foreign_keys=ON;`
- `PRAGMA temp_store=MEMORY;`
- `cache_size_kib=1024` — 1 MiB page cache (PSRAM-preferred), `busy_timeout=5000`
- `defensive=ON`, mutex-serialized access in `bam_storage.cpp`

Schema created on first open (schema v28, 50 tables, upstream-compatible; see
`components/bam_storage`, `components/bam_auth` and `components/bam_domain`):

```sql
-- Phase 1a: settings + internal metadata
CREATE TABLE IF NOT EXISTS settings (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  key VARCHAR(100) NOT NULL UNIQUE,
  value TEXT NOT NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_settings_key ON settings (key);
CREATE TABLE IF NOT EXISTS bam_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
INSERT OR IGNORE INTO bam_meta (key, value) VALUES ('schema_version', '1');

-- Phase 1b: auth core (subset of upstream users/groups), schema_version -> '2'
CREATE TABLE IF NOT EXISTS users (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  username VARCHAR(100) NOT NULL UNIQUE, email VARCHAR(255) UNIQUE,
  password_hash VARCHAR(255), role VARCHAR(20) DEFAULT 'user',
  auth_source VARCHAR(20) DEFAULT 'local', is_active BOOLEAN DEFAULT 1,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  password_changed_at DATETIME
);
CREATE TABLE IF NOT EXISTS groups (
  id INTEGER PRIMARY KEY, name VARCHAR(100) NOT NULL UNIQUE, description VARCHAR(500),
  permissions JSON, is_system BOOLEAN DEFAULT 0, restrict_printers BOOLEAN DEFAULT 0,
  restrict_filaments BOOLEAN DEFAULT 0, filament_rule_mode VARCHAR(10) DEFAULT 'block',
  filament_rules JSON, created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS user_groups (user_id INTEGER, group_id INTEGER, PRIMARY KEY (user_id, group_id));
CREATE TABLE IF NOT EXISTS auth_ephemeral_tokens (...);   -- revoked jti, pre_auth, websocket/media tokens
CREATE TABLE IF NOT EXISTS auth_rate_limit_events (...);  -- login / password-change buckets

-- Phase 1c: admin APIs, schema_version -> '3'
CREATE TABLE IF NOT EXISTS group_printers (group_id INTEGER, printer_id INTEGER, PRIMARY KEY (group_id, printer_id));
CREATE TABLE IF NOT EXISTS group_locations (group_id INTEGER, location VARCHAR(100), PRIMARY KEY (group_id, location));
CREATE TABLE IF NOT EXISTS api_keys (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL,
  key_hash VARCHAR(255) NOT NULL, key_prefix VARCHAR(20) NOT NULL,
  user_id INTEGER REFERENCES users (id) ON DELETE CASCADE,
  can_queue BOOLEAN DEFAULT 1, can_control_printer BOOLEAN DEFAULT 0,
  can_read_status BOOLEAN DEFAULT 1, can_manage_library BOOLEAN DEFAULT 1,
  can_manage_inventory BOOLEAN DEFAULT 1, can_manage_maintenance BOOLEAN DEFAULT 1,
  can_manage_archives BOOLEAN DEFAULT 1, can_manage_projects BOOLEAN DEFAULT 1,
  can_access_cloud BOOLEAN DEFAULT 0, can_update_energy_cost BOOLEAN DEFAULT 0,
  can_send_notifications BOOLEAN DEFAULT 0, printer_ids JSON,
  enabled BOOLEAN DEFAULT 1, last_used DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, expires_at DATETIME
);

-- Phase 1d: TOTP 2FA, schema_version -> '4'
-- Phase 3: notification providers, logs, templates, user email preferences (schema v27)
CREATE TABLE IF NOT EXISTS notification_providers (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL,
  provider_type VARCHAR(50) NOT NULL, enabled BOOLEAN DEFAULT 1, config TEXT NOT NULL,
  attach_photo BOOLEAN DEFAULT 1, photo_skip_events JSON,
  on_print_start BOOLEAN DEFAULT 0, on_print_complete BOOLEAN DEFAULT 1,
  on_print_failed BOOLEAN DEFAULT 1, on_print_stopped BOOLEAN DEFAULT 1,
  on_print_progress BOOLEAN DEFAULT 0, on_print_missing_spool_assignment BOOLEAN DEFAULT 0,
  on_billing_charge_failed BOOLEAN DEFAULT 1, on_printer_offline BOOLEAN DEFAULT 0,
  on_printer_error BOOLEAN DEFAULT 0, on_ai_failure_detection BOOLEAN DEFAULT 0,
  on_filament_low BOOLEAN DEFAULT 0, on_maintenance_due BOOLEAN DEFAULT 0,
  on_ams_humidity_high BOOLEAN DEFAULT 0, on_ams_temperature_high BOOLEAN DEFAULT 0,
  on_ams_drying_complete BOOLEAN DEFAULT 0, on_ams_drying_suspended BOOLEAN DEFAULT 1,
  on_ams_ht_humidity_high BOOLEAN DEFAULT 0, on_ams_ht_temperature_high BOOLEAN DEFAULT 0,
  on_ha_sensor_alert BOOLEAN DEFAULT 0, on_location_ha_sensor_alert BOOLEAN DEFAULT 0,
  on_plate_not_empty BOOLEAN DEFAULT 1, on_plate_clear_required BOOLEAN DEFAULT 0,
  on_plate_changer_empty BOOLEAN DEFAULT 1, on_print_confirm_request BOOLEAN DEFAULT 1,
  telegram_verdict_mode VARCHAR(16) DEFAULT 'buttons', on_bed_cooled BOOLEAN DEFAULT 0,
  on_first_layer_complete BOOLEAN DEFAULT 0, on_print_pause_upcoming BOOLEAN DEFAULT 0,
  on_print_paused BOOLEAN DEFAULT 0, on_app_message BOOLEAN DEFAULT 0,
  on_stock_reorder_alert BOOLEAN DEFAULT 0, on_stock_break_alert BOOLEAN DEFAULT 0,
  on_queue_job_added BOOLEAN DEFAULT 0, on_queue_job_assigned BOOLEAN DEFAULT 0,
  on_queue_job_started BOOLEAN DEFAULT 0, on_queue_job_waiting BOOLEAN DEFAULT 1,
  on_queue_job_skipped BOOLEAN DEFAULT 1, on_queue_job_failed BOOLEAN DEFAULT 1,
  on_queue_completed BOOLEAN DEFAULT 0, on_filament_out_of_stock BOOLEAN DEFAULT 0,
  quiet_hours_enabled BOOLEAN DEFAULT 0, quiet_hours_start VARCHAR(5), quiet_hours_end VARCHAR(5),
  daily_digest_enabled BOOLEAN DEFAULT 0, daily_digest_time VARCHAR(5),
  printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL,
  last_success DATETIME, last_error TEXT, last_error_at DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS notification_logs (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  provider_id INTEGER NOT NULL REFERENCES notification_providers (id) ON DELETE CASCADE,
  event_type VARCHAR(50) NOT NULL, title VARCHAR(255) NOT NULL, message TEXT NOT NULL,
  success BOOLEAN DEFAULT 1, error_message TEXT, printer_id INTEGER,
  printer_name VARCHAR(100), created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS notification_templates (
  id INTEGER PRIMARY KEY AUTOINCREMENT, event_type VARCHAR(50) NOT NULL UNIQUE,
  name VARCHAR(100) NOT NULL, title_template TEXT NOT NULL, body_template TEXT NOT NULL,
  is_default BOOLEAN DEFAULT 1, created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS user_email_preferences (
  id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE,
  notify_print_start BOOLEAN NOT NULL DEFAULT 1, notify_print_complete BOOLEAN NOT NULL DEFAULT 1,
  notify_print_failed BOOLEAN NOT NULL DEFAULT 1, notify_print_stopped BOOLEAN NOT NULL DEFAULT 1,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

-- Phase 1e rest: OIDC providers/links + long-lived camera tokens (schema v28)
CREATE TABLE IF NOT EXISTS oidc_providers (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL UNIQUE,
  issuer_url VARCHAR(500) NOT NULL, client_id VARCHAR(255) NOT NULL,
  client_secret VARCHAR(512) NOT NULL, scopes VARCHAR(500) NOT NULL DEFAULT 'openid email profile',
  is_enabled BOOLEAN DEFAULT 1, auto_create_users BOOLEAN DEFAULT 0,
  auto_link_existing_accounts BOOLEAN DEFAULT 0, email_claim VARCHAR(64) DEFAULT 'email',
  require_email_verified BOOLEAN DEFAULT 1, group_claim VARCHAR(64) DEFAULT 'groups',
  group_mapping JSON DEFAULT '{}', icon_url TEXT, icon_data BLOB, icon_content_type VARCHAR(20),
  icon_etag VARCHAR(64), default_group_id INTEGER, is_autologin BOOLEAN DEFAULT 0,
  autologin_remember BOOLEAN DEFAULT 0, is_env_managed BOOLEAN DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS user_oidc_links (
  id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  provider_id INTEGER NOT NULL REFERENCES oidc_providers (id) ON DELETE CASCADE,
  provider_user_id VARCHAR(255), provider_email VARCHAR(255),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  UNIQUE (provider_id, provider_user_id), UNIQUE (user_id, provider_id)
);
CREATE TABLE IF NOT EXISTS long_lived_tokens (
  id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  name VARCHAR(100) NOT NULL, lookup_prefix VARCHAR(8) NOT NULL, secret_hash VARCHAR(255) NOT NULL,
  scope VARCHAR(32) NOT NULL DEFAULT 'camera_stream', expires_at DATETIME NOT NULL,
  last_used_at DATETIME, revoked_at DATETIME, created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
);

-- Phase 1e rest: email OTP login codes (schema v26)
CREATE TABLE IF NOT EXISTS user_otp_codes (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  code_hash VARCHAR(255) NOT NULL, attempts INTEGER NOT NULL DEFAULT 0,
  used BOOLEAN NOT NULL DEFAULT 0, expires_at DATETIME NOT NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_user_otp_codes_user_id ON user_otp_codes (user_id);

CREATE TABLE IF NOT EXISTS user_totp (
  id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE,
  secret VARCHAR(64) NOT NULL, is_enabled BOOLEAN DEFAULT 0, backup_codes_json TEXT,
  last_totp_counter INTEGER, created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

-- Phase 2a: domain tables (subset of upstream printer/location/spool models), schema_version -> '5'
CREATE TABLE IF NOT EXISTS printers (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL, serial_number VARCHAR(50) NOT NULL UNIQUE,
  ip_address VARCHAR(253) NOT NULL, access_code VARCHAR(20) NOT NULL, model VARCHAR(50), location VARCHAR(100),
  nozzle_count INTEGER DEFAULT 1, is_active BOOLEAN DEFAULT 1, auto_archive BOOLEAN DEFAULT 1,
  print_hours_offset REAL DEFAULT 0, wear_cost_per_hour REAL, dispatch_priority INTEGER,
  runtime_seconds INTEGER DEFAULT 0, print_count INTEGER DEFAULT 0, filament_grams_total REAL DEFAULT 0,
  external_camera_url VARCHAR(500), external_camera_type VARCHAR(20), external_camera_enabled BOOLEAN DEFAULT 0,
  external_camera_snapshot_url VARCHAR(500), camera_rotation INTEGER DEFAULT 0, camera_light_auto BOOLEAN DEFAULT 0,
  plate_detection_enabled BOOLEAN DEFAULT 0, plate_capacity INTEGER, plates_remaining INTEGER,
  plate_changer_show_count BOOLEAN DEFAULT 1, require_plate_clear BOOLEAN,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS locations (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL UNIQUE, name_key VARCHAR(255) NOT NULL UNIQUE,
  identifier VARCHAR(100), created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS spool (
  id INTEGER PRIMARY KEY AUTOINCREMENT, material VARCHAR(50) NOT NULL, subtype VARCHAR(50), color_name VARCHAR(100),
  rgba VARCHAR(8), extra_colors VARCHAR(255), effect_type VARCHAR(20), brand VARCHAR(100),
  label_weight INTEGER DEFAULT 1000, core_weight INTEGER DEFAULT 250, core_weight_catalog_id INTEGER,
  weight_used REAL DEFAULT 0, weight_used_baseline REAL DEFAULT 0, weight_locked BOOLEAN DEFAULT 0,
  last_scale_weight INTEGER, last_weighed_at DATETIME, slicer_filament VARCHAR(50), slicer_filament_name VARCHAR(100),
  nozzle_temp_min INTEGER, nozzle_temp_max INTEGER, note VARCHAR(500), added_full BOOLEAN, category VARCHAR(50),
  low_stock_threshold_pct INTEGER, material_number VARCHAR(64), cost_per_kg REAL, storage_location VARCHAR(255),
  location_id INTEGER REFERENCES locations (id) ON DELETE SET NULL, last_used DATETIME, last_dried_at DATETIME,
  last_dried_temp INTEGER, last_dried_hours REAL, encode_time DATETIME, tag_uid VARCHAR(32), tray_uuid VARCHAR(32),
  data_origin VARCHAR(20), tag_type VARCHAR(20), archived_at DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

-- Phase 2b: filament catalog + AMS assignments, schema_version -> '6'
CREATE TABLE IF NOT EXISTS filaments (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL, type VARCHAR(50) NOT NULL,
  brand VARCHAR(100), color VARCHAR(50), color_hex VARCHAR(7),
  cost_per_kg REAL DEFAULT 25.0, spool_weight_g REAL DEFAULT 1000.0, currency VARCHAR(3) DEFAULT 'USD',
  density REAL, print_temp_min INTEGER, print_temp_max INTEGER, bed_temp_min INTEGER, bed_temp_max INTEGER,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS spool_assignment (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  spool_id INTEGER NOT NULL REFERENCES spool (id) ON DELETE CASCADE,
  printer_id INTEGER NOT NULL REFERENCES printers (id) ON DELETE CASCADE,
  ams_id INTEGER NOT NULL, tray_id INTEGER NOT NULL,
  fingerprint_color VARCHAR(8), fingerprint_type VARCHAR(50),
  assigned_by_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  UNIQUE (printer_id, ams_id, tray_id)
);
CREATE INDEX IF NOT EXISTS ix_spool_assignment_spool_id ON spool_assignment (spool_id);
CREATE INDEX IF NOT EXISTS ix_spool_assignment_printer_id ON spool_assignment (printer_id);

-- Phase 2b: printer locations (styled groups), schema_version -> '7'
CREATE TABLE IF NOT EXISTS printer_locations (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL UNIQUE,
  icon VARCHAR(50), color VARCHAR(7),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);

-- Phase 2c: maintenance tracking, schema_version -> '8'
CREATE TABLE IF NOT EXISTS maintenance_types (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(100) NOT NULL, description TEXT,
  default_interval_hours REAL NOT NULL DEFAULT 100.0, interval_type VARCHAR(20) NOT NULL DEFAULT 'hours',
  icon VARCHAR(50), wiki_url VARCHAR(500), is_system BOOLEAN DEFAULT 0, is_deleted BOOLEAN DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS printer_maintenance (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER NOT NULL REFERENCES printers (id) ON DELETE CASCADE,
  maintenance_type_id INTEGER NOT NULL REFERENCES maintenance_types (id) ON DELETE CASCADE,
  custom_interval_hours REAL, custom_interval_type VARCHAR(20), enabled BOOLEAN DEFAULT 1,
  last_performed_at DATETIME, last_performed_hours REAL DEFAULT 0.0,
  last_performed_prints INTEGER DEFAULT 0, last_performed_grams REAL DEFAULT 0.0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  UNIQUE (printer_id, maintenance_type_id)
);
CREATE TABLE IF NOT EXISTS maintenance_history (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_maintenance_id INTEGER NOT NULL REFERENCES printer_maintenance (id) ON DELETE CASCADE,
  performed_at DATETIME DEFAULT CURRENT_TIMESTAMP, hours_at_maintenance REAL DEFAULT 0.0, notes TEXT
);
CREATE TABLE IF NOT EXISTS maintenance_log_entries (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL, printer_name VARCHAR(255) NOT NULL,
  maintenance_type_id INTEGER REFERENCES maintenance_types (id) ON DELETE SET NULL,
  maintenance_type_name VARCHAR(100) NOT NULL, hours_at_maintenance REAL DEFAULT 0.0, notes TEXT,
  performed_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, performed_by_username VARCHAR(100),
  performed_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  history_id INTEGER REFERENCES maintenance_history (id) ON DELETE SET NULL
);

-- Phase 2c: print archives (3MF uploads), schema_version -> '10'
CREATE TABLE IF NOT EXISTS print_archives (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL, project_id INTEGER, library_file_id INTEGER, cost_center_id INTEGER,
  filename VARCHAR(255) NOT NULL, file_path VARCHAR(500) NOT NULL, file_size INTEGER NOT NULL DEFAULT 0,
  content_hash VARCHAR(64), thumbnail_path VARCHAR(500), source_3mf_path VARCHAR(500), f3d_path VARCHAR(500),
  print_name VARCHAR(255), print_time_seconds INTEGER, filament_used_grams REAL, filament_type VARCHAR(200),
  filament_color VARCHAR(200), layer_height REAL, total_layers INTEGER, nozzle_diameter REAL,
  bed_temperature INTEGER, bed_type VARCHAR(64), nozzle_temperature INTEGER, sliced_for_model VARCHAR(50),
  status VARCHAR(20) DEFAULT 'completed', started_at DATETIME, completed_at DATETIME, extra_data TEXT,
  makerworld_url VARCHAR(500), designer VARCHAR(255), external_url VARCHAR(500), is_favorite BOOLEAN DEFAULT 0,
  tags TEXT, notes TEXT, cost REAL, failure_reason VARCHAR(100), quantity INTEGER DEFAULT 1,
  user_verdict VARCHAR(10), user_verdict_source VARCHAR(16),
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, deleted_at DATETIME
);
CREATE INDEX IF NOT EXISTS ix_print_archives_printer_id ON print_archives (printer_id);

-- Phase 2c: print queue, schema_version -> '11'
CREATE TABLE IF NOT EXISTS print_queue (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER REFERENCES printers (id) ON DELETE CASCADE, target_model VARCHAR(50), target_location VARCHAR(100),
  required_filament_types TEXT, waiting_reason TEXT, archive_id INTEGER REFERENCES print_archives (id) ON DELETE CASCADE,
  library_file_id INTEGER, cost_center_id INTEGER, estimated_cost REAL, project_id INTEGER, batch_id INTEGER,
  position INTEGER NOT NULL DEFAULT 0, scheduled_time DATETIME, manual_start BOOLEAN NOT NULL DEFAULT 0,
  require_previous_success BOOLEAN NOT NULL DEFAULT 0, auto_off_after BOOLEAN NOT NULL DEFAULT 0,
  ams_mapping TEXT, slicer_ams_mapping TEXT, filament_overrides TEXT, plate_id INTEGER, print_time_seconds INTEGER,
  been_jumped BOOLEAN NOT NULL DEFAULT 0, gcode_injection BOOLEAN NOT NULL DEFAULT 0, dispatch_attempts INTEGER NOT NULL DEFAULT 0,
  cleanup_library_after_dispatch BOOLEAN NOT NULL DEFAULT 0, bed_levelling VARCHAR(8) NOT NULL DEFAULT 'auto',
  flow_cali VARCHAR(8) NOT NULL DEFAULT 'auto', vibration_cali BOOLEAN NOT NULL DEFAULT 1, layer_inspect BOOLEAN NOT NULL DEFAULT 0,
  timelapse BOOLEAN NOT NULL DEFAULT 0, use_ams BOOLEAN NOT NULL DEFAULT 1, nozzle_offset_cali VARCHAR(8) NOT NULL DEFAULT 'auto',
  confirm_outcome BOOLEAN NOT NULL DEFAULT 0, clears_plate BOOLEAN NOT NULL DEFAULT 0,
  preheat_override VARCHAR(10) NOT NULL DEFAULT 'inherit', preheat_chamber_target_override INTEGER, preheat_note TEXT,
  label VARCHAR(100), status VARCHAR(20) NOT NULL DEFAULT 'pending', dispatching_at DATETIME,
  gate_acknowledged BOOLEAN NOT NULL DEFAULT 0, filament_short BOOLEAN NOT NULL DEFAULT 0,
  skip_filament_check BOOLEAN NOT NULL DEFAULT 0, started_at DATETIME, completed_at DATETIME, error_message TEXT,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL
);
CREATE INDEX IF NOT EXISTS ix_print_queue_printer_id ON print_queue (printer_id);
CREATE INDEX IF NOT EXISTS ix_print_queue_archive_id ON print_queue (archive_id);

-- Phase 2c: library files core, schema_version -> '12'
CREATE TABLE IF NOT EXISTS library_files (
  id INTEGER PRIMARY KEY AUTOINCREMENT, folder_id INTEGER, project_id INTEGER, is_external BOOLEAN NOT NULL DEFAULT 0,
  filename VARCHAR(255) NOT NULL, file_path VARCHAR(500) NOT NULL, file_type VARCHAR(10) NOT NULL DEFAULT '3mf',
  file_size INTEGER NOT NULL DEFAULT 0, file_hash VARCHAR(64), thumbnail_path VARCHAR(500), file_metadata TEXT,
  print_count INTEGER NOT NULL DEFAULT 0, last_printed_at DATETIME, notes TEXT, clears_plate BOOLEAN NOT NULL DEFAULT 0,
  external_url VARCHAR(500), photos TEXT, source_type VARCHAR(32), source_url VARCHAR(512), variant_group_id INTEGER,
  variant_position INTEGER NOT NULL DEFAULT 0, variant_target_model VARCHAR(50),
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, deleted_at DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
-- Phase 2c: external library file mtime (#2680), schema_version -> '25' (ALTER TABLE ADD COLUMN)
ALTER TABLE library_files ADD COLUMN fs_modified_at DATETIME;
CREATE INDEX IF NOT EXISTS ix_library_files_deleted_at ON library_files (deleted_at);
CREATE INDEX IF NOT EXISTS ix_library_files_file_hash ON library_files (file_hash);

-- Phase 2c: library folders, schema_version -> '13'
CREATE TABLE IF NOT EXISTS library_folders (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL,
  parent_id INTEGER REFERENCES library_folders (id) ON DELETE CASCADE, project_id INTEGER, archive_id INTEGER,
  is_external BOOLEAN NOT NULL DEFAULT 0, external_readonly BOOLEAN NOT NULL DEFAULT 0,
  external_show_hidden BOOLEAN NOT NULL DEFAULT 0, external_path VARCHAR(500),
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL, shared BOOLEAN NOT NULL DEFAULT 0,
  fs_modified_at DATETIME, created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_library_folders_parent_id ON library_folders (parent_id);

-- Phase 2c: library tags + associations, schema_version -> '14'
CREATE TABLE IF NOT EXISTS library_tags (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(64) NOT NULL, name_key VARCHAR(64) NOT NULL UNIQUE,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_library_tags_name_key ON library_tags (name_key);
CREATE TABLE IF NOT EXISTS library_file_tags (
  file_id INTEGER NOT NULL REFERENCES library_files (id) ON DELETE CASCADE,
  tag_id INTEGER NOT NULL REFERENCES library_tags (id) ON DELETE CASCADE,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, PRIMARY KEY (file_id, tag_id)
);
CREATE INDEX IF NOT EXISTS ix_library_file_tags_tag_id ON library_file_tags (tag_id);

-- Phase 2c: library variant groups (#671 / #2570), schema_version -> '15'
CREATE TABLE IF NOT EXISTS file_variant_groups (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(255) NOT NULL,
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP, updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_library_files_variant_group_id ON library_files (variant_group_id);

-- Phase 2c: archive photos + timelapse, schema_version -> '16' / '17'
ALTER TABLE print_archives ADD COLUMN photos TEXT;
ALTER TABLE print_archives ADD COLUMN timelapse_path VARCHAR(500);

-- Phase 2c: print log entries, schema_version -> '18'
CREATE TABLE IF NOT EXISTS print_log_entries (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL,
  queue_item_id INTEGER, print_name VARCHAR(255), plate_id INTEGER, printer_name VARCHAR(255),
  printer_id INTEGER, status VARCHAR(20) NOT NULL, started_at DATETIME, completed_at DATETIME,
  duration_seconds INTEGER, filament_type VARCHAR(50), filament_color VARCHAR(200),
  filament_used_grams REAL, cost REAL, energy_kwh REAL, energy_cost REAL, wear_cost REAL,
  duration_unmeasured BOOLEAN, failure_reason VARCHAR(100), user_verdict VARCHAR(10),
  thumbnail_path VARCHAR(500), created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_by_username VARCHAR(100), created_at DATETIME DEFAULT CURRENT_TIMESTAMP, subtask_id VARCHAR(64),
  billing_run_id VARCHAR(36), cost_center_id INTEGER, wallet_charge_skipped BOOLEAN,
  energy_start_kwh REAL, energy_start_at DATETIME, energy_start_plug_id INTEGER, energy_start_price REAL,
  user_verdict_source VARCHAR(16), user_verdict_at DATETIME, confirm_requested BOOLEAN,
  confirm_token VARCHAR(64), confirm_token_used_at DATETIME, photos TEXT, timelapse_path VARCHAR(500),
  timelapse_baseline TEXT, timelapse_baseline_unread BOOLEAN, timelapse_baseline_sizes TEXT,
  bambuddy_forced_timelapse BOOLEAN, notes TEXT, quantity INTEGER, ended_offline BOOLEAN,
  planned_cost REAL, planned_grams REAL, pending_charge TEXT
);
CREATE INDEX IF NOT EXISTS ix_print_log_entries_archive_id ON print_log_entries (archive_id);
CREATE INDEX IF NOT EXISTS ix_print_log_entries_queue_item_id ON print_log_entries (queue_item_id);
CREATE UNIQUE INDEX IF NOT EXISTS ix_print_log_entries_confirm_token ON print_log_entries (confirm_token)
  WHERE confirm_token IS NOT NULL;

-- Phase 2c: archive merge aliases, schema_version -> '19'
CREATE TABLE IF NOT EXISTS archive_aliases (
  merged_archive_id INTEGER PRIMARY KEY,
  archive_id INTEGER NOT NULL REFERENCES print_archives (id) ON DELETE CASCADE,
  merged_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_archive_aliases_archive_id ON archive_aliases (archive_id);

-- Phase 2c: archive outcome confirmation columns, schema_version -> '20'
ALTER TABLE print_archives ADD COLUMN user_verdict_at DATETIME;
ALTER TABLE print_archives ADD COLUMN confirm_requested BOOLEAN DEFAULT 0;
ALTER TABLE print_archives ADD COLUMN confirm_token VARCHAR(64);
ALTER TABLE print_archives ADD COLUMN confirm_token_used_at DATETIME;
CREATE UNIQUE INDEX IF NOT EXISTS ix_print_archives_confirm_token
  ON print_archives (confirm_token) WHERE confirm_token IS NOT NULL;

-- Phase 2c: print batches, schema_version -> '21'
CREATE TABLE IF NOT EXISTS print_batches (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(255) NOT NULL,
  archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL,
  library_file_id INTEGER REFERENCES library_files (id) ON DELETE SET NULL,
  quantity INTEGER DEFAULT 1,
  status VARCHAR(20) DEFAULT 'active',
  project_id INTEGER,
  due_date DATETIME,
  notes TEXT,
  external_source VARCHAR(32),
  external_ref VARCHAR(255),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  completed_at DATETIME,
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL
);
CREATE UNIQUE INDEX IF NOT EXISTS uq_print_batches_external
  ON print_batches (external_source, external_ref);
CREATE TABLE IF NOT EXISTS print_batch_plates (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  batch_id INTEGER NOT NULL REFERENCES print_batches (id) ON DELETE CASCADE,
  plate_id INTEGER,
  plate_name VARCHAR(255),
  quantity_target INTEGER DEFAULT 1 NOT NULL,
  sort_order INTEGER DEFAULT 0 NOT NULL,
  UNIQUE (batch_id, plate_id)
);
CREATE INDEX IF NOT EXISTS ix_print_batch_plates_batch_id ON print_batch_plates (batch_id);

-- Phase 2c: cross-model queue variants, schema_version -> '22'
CREATE TABLE IF NOT EXISTS print_queue_variants (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  queue_item_id INTEGER NOT NULL REFERENCES print_queue (id) ON DELETE CASCADE,
  position INTEGER DEFAULT 0,
  library_file_id INTEGER NOT NULL REFERENCES library_files (id) ON DELETE CASCADE,
  target_model VARCHAR(50) NOT NULL,
  plate_id INTEGER,
  ams_mapping TEXT,
  nozzle_mapping TEXT,
  nozzle_rack_choice TEXT,
  filament_overrides TEXT,
  required_filament_types TEXT,
  print_time_seconds INTEGER,
  clears_plate BOOLEAN NOT NULL DEFAULT 0,
  attempt_count INTEGER NOT NULL DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_print_queue_variants_queue_item_id ON print_queue_variants (queue_item_id);

-- Phase 2c: projects + project BOM items, schema_version -> '23'
CREATE TABLE IF NOT EXISTS projects (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(255) NOT NULL,
  description TEXT,
  color VARCHAR(20),
  status VARCHAR(20) NOT NULL DEFAULT 'active',
  url VARCHAR(2048),
  cover_image_filename VARCHAR(255),
  target_count INTEGER,
  target_parts_count INTEGER,
  target_sets INTEGER,
  notes TEXT,
  attachments TEXT,
  tags TEXT,
  due_date DATETIME,
  priority VARCHAR(20) NOT NULL DEFAULT 'normal',
  budget REAL,
  is_template BOOLEAN NOT NULL DEFAULT 0,
  template_source_id INTEGER,
  parent_id INTEGER REFERENCES projects (id),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_projects_parent_id ON projects (parent_id);
CREATE TABLE IF NOT EXISTS project_bom_items (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  project_id INTEGER NOT NULL REFERENCES projects (id) ON DELETE CASCADE,
  name VARCHAR(255) NOT NULL,
  quantity_needed INTEGER NOT NULL DEFAULT 1,
  quantity_acquired INTEGER NOT NULL DEFAULT 0,
  unit_price REAL,
  sourcing_url VARCHAR(512),
  archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL,
  stl_filename VARCHAR(255),
  remarks TEXT,
  sort_order INTEGER NOT NULL DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_project_bom_items_project_id ON project_bom_items (project_id);

-- Phase 2c: finance (cost centers, members, wallets, ledger, reservations), schema_version -> '24'
CREATE TABLE IF NOT EXISTS cost_centers (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  code VARCHAR(32) NOT NULL UNIQUE,
  name VARCHAR(150) NOT NULL,
  is_active BOOLEAN NOT NULL DEFAULT 1,
  is_private BOOLEAN NOT NULL DEFAULT 0,
  owner_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  total_budget REAL,
  monthly_budget REAL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_cost_centers_code ON cost_centers (code);
CREATE INDEX IF NOT EXISTS ix_cost_centers_name ON cost_centers (name);
CREATE TABLE IF NOT EXISTS cost_center_members (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  cost_center_id INTEGER NOT NULL REFERENCES cost_centers (id) ON DELETE CASCADE,
  user_id INTEGER NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  can_print BOOLEAN NOT NULL DEFAULT 1,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  UNIQUE (cost_center_id, user_id)
);
CREATE INDEX IF NOT EXISTS ix_cost_center_members_cost_center_id ON cost_center_members (cost_center_id);
CREATE INDEX IF NOT EXISTS ix_cost_center_members_user_id ON cost_center_members (user_id);
CREATE TABLE IF NOT EXISTS user_wallets (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE,
  balance REAL NOT NULL DEFAULT 0,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_user_wallets_user_id ON user_wallets (user_id);
CREATE TABLE IF NOT EXISTS wallet_transactions (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  cost_center_id INTEGER REFERENCES cost_centers (id) ON DELETE SET NULL,
  transaction_type VARCHAR(40) NOT NULL CHECK (transaction_type IN ('print_charge', 'deposit', 'withdraw', 'manual_adjustment')),
  amount REAL NOT NULL,
  balance_after REAL,
  description TEXT,
  created_by_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  print_run_id VARCHAR(100),
  print_archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL,
  print_queue_id INTEGER REFERENCES print_queue (id) ON DELETE SET NULL,
  is_voided BOOLEAN NOT NULL DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_wallet_transactions_user_id ON wallet_transactions (user_id);
CREATE INDEX IF NOT EXISTS ix_wallet_transactions_cost_center_id ON wallet_transactions (cost_center_id);
CREATE INDEX IF NOT EXISTS ix_wallet_transactions_created_at ON wallet_transactions (created_at);
CREATE TABLE IF NOT EXISTS budget_reservations (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  cost_center_id INTEGER NOT NULL REFERENCES cost_centers (id) ON DELETE CASCADE,
  amount REAL NOT NULL,
  status VARCHAR(20) NOT NULL DEFAULT 'active',
  source_type VARCHAR(50) NOT NULL,
  source_id INTEGER,
  print_archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  released_at DATETIME
);
CREATE INDEX IF NOT EXISTS ix_budget_reservations_cost_center_id ON budget_reservations (cost_center_id);
CREATE INDEX IF NOT EXISTS ix_budget_reservations_status ON budget_reservations (status);
CREATE INDEX IF NOT EXISTS ix_budget_reservations_source_id ON budget_reservations (source_id);
```

The Phase-2 tables are a **subset** of the upstream SQLAlchemy models (no MQTT/project/queue-batch
relations); the domain contract and deviations are in [DOMAIN.md](DOMAIN.md). `filaments` rows
are standalone (no filament-preset links yet); `spool_assignment` holds one spool per
`(printer_id, ams_id, tray_id)` slot; `printer_locations` only adds styled entries for the
free-text `printers.location` values (ungrouped printers keep `location = NULL`).
`user_totp.secret` is stored Fernet-encrypted (`fernet:` prefix, AES-128-CBC + HMAC-SHA256)
with the key in `/sdcard/bambuddy/.mfa_encryption_key` (URL-safe base64 of 32 bytes, generated
on first boot and never overwritten when invalid); legacy plaintext rows are re-encrypted at
boot and `GET /api/v1/auth/encryption-status` reports the state. Backup codes are stored as
passlib hashes in `backup_codes_json`. SMTP settings/password live in the `settings` table
(auth state flags likewise); `user_<id>_email_2fa_enabled` enables email OTP per user.
Notification tables (schema v27) seed 44 default templates from
`components/bam_notifications/notification_defaults.json`; provider configs keep write-only
secrets masked in API responses. Background sweeper timestamps live in `settings`
(`library_auto_purge_last_run`, `archive_auto_purge_last_run`). OIDC `client_secret` is
Fernet-encrypted at rest; long-lived camera tokens store only a PBKDF2 hash + 8-char lookup
prefix; LDAP settings (including write-only `ldap_bind_password`) live in `settings`.

Upstream system groups (**Administrators**, **Operators**, **Viewers**) are seeded from
`components/bam_auth/default_groups.json`; the permission catalog/categories and the API-key
scope map are embedded from `components/bam_auth/permissions.json` (both generated from the
pinned upstream tree by `scripts/gen_default_groups.py`). Auth state keys (`auth_enabled`,
`setup_completed`, `session_max_hours`, …) live as rows in `settings` and are not part of the
public settings subset. `bam_meta` also stores `clock_floor` (last wall-clock epoch; used to
resume time after power loss, see `docs/AUTH.md`). `/sdcard/bambuddy/.jwt_secret` holds the
HS256 JWT secret (96 hex chars, generated on first boot). API keys are stored only as passlib
`pbkdf2_sha256` hashes plus the 8-character display prefix; the full `bb_...` key is shown once
at creation.

The SQLite compile profile is `FULL` (WAL-capable build, FTS5, RTREE, JSON) so later phases
can use FTS5 for archive search; the current runtime opens with `DELETE` journal mode.

- A single DB mutex serializes access inside the firmware; auth DB helpers
  (`bam_storage_lock`/`bam_storage_db` in `bam_storage.h`) are also used by `components/bam_auth`.
  Password hashing (PBKDF2) deliberately runs outside the mutex. Future service workers should go
  through a DB worker/task rather than long-blocking HTTP handlers.
- SD card wear/corruption: minimize write amplification, keep VACUUM/backup off the hot path,
  offer a maintenance "backup DB" action (SQLite online backup to `backups/`), and always
  write config/DB temp files via rename where FatFS allows.

## Flash / NVS split

- **NVS** (`nvs` partition, flash): board/network recovery settings (hostname, static IP
  fallback, AP/hotspot flag/provisioning state, maybe Wi-Fi credentials) so the device can always
  be reached even with a missing/broken SD card. NVS is small and wear-limited — not for
  archives, logs or the database.
- **FATFS on SD**: user/app data as listed above. Because FatFS has no POSIX permissions, any
  secrets on SD (`.jwt_secret`, Bambuddy API tokens, printer access codes, TLS keys, virtual
  printer CA) should be encrypted at rest with a device key (future: NVS-backed key or
  ESP32-P4 eFuse/key manager) or kept in a dedicated encrypted partition where required. The
  Phase-1b `.jwt_secret` file is protected only by being on the removable card; file
  permissions/encryption remain a hardening item.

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
