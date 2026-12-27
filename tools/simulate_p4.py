#!/usr/bin/env python3
"""Host simulator for the BambuTagger-BamBuddy-P4 HTTP/Web-UI access (Phase 1b).

Serves the same HTTP contract as the ESP32-P4 firmware
(main/http_api.cpp + components/bam_storage + components/bam_auth):

    GET  /api/health
    GET/PUT/PATCH /api/v1/settings
    GET  /api/v1/auth/status
    POST /api/v1/auth/setup | /login | /logout | /disable
    GET  /api/v1/auth/me

so the access path can be simulated on a PC without a flashed board. Standard
library only. The simulated SD-card database lives at ``.sim/bambuddy.db``
(git-ignored) and uses the same SQLite schema as the firmware (schema v2:
settings, bam_meta, users, groups, user_groups, auth_ephemeral_tokens,
auth_rate_limit_events). Password hashes are passlib-compatible
``$pbkdf2-sha256$...`` (29000 rounds, ab64) and access tokens are HS256 JWTs
with the same claims (sub, exp, jti, iat), so host tooling and firmware stay
interchangeable. The JWT secret is persisted at ``.sim/.jwt_secret``.

    python tools/simulate_p4.py
    # open http://127.0.0.1:8080
"""
from __future__ import annotations

import argparse
import base64
import calendar
import csv
import datetime
import email
import hashlib
import hmac
import html
import io
import json
import math
import os
import re
import secrets
import shutil
import socket
import sqlite3
import struct
import threading
import time
import xml.etree.ElementTree as ET
import zipfile
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import quote, unquote, urlparse

ROOT = Path(__file__).resolve().parents[1]
SIM_WEB = ROOT / "tools" / "sim_web"
SIM_DATA = ROOT / ".sim"
DEFAULT_GROUPS_PATH = ROOT / "components" / "bam_auth" / "default_groups.json"
PERMISSIONS_PATH = ROOT / "components" / "bam_auth" / "permissions.json"
BOARD_NAME = "Waveshare ESP32-P4-NANO-WIFI6-DB"
FIRMWARE_VERSION = "0.1.0-dev-sim"
UPSTREAM_VERSION = "1.4.1"
SQLITE_VERSION_SIM = "3.54.1 (sim)"

# Auth constants mirrored from components/bam_auth/bam_auth.cpp (upstream
# core/auth.py + api/routes/mfa.py).
PBKDF2_ROUNDS = 29000
MAX_LOGIN_ATTEMPTS = 10
MAX_LOGIN_IP_ATTEMPTS = 20
LOCKOUT_WINDOW_SECONDS = 15 * 60
ACCESS_TOKEN_MINUTES = 24 * 60
SESSION_MAX_HOURS_CEILING = 720
STORAGE_NOT_READY = "Authentication storage not ready (microSD missing or database open failed)"

# Mirrors components/bam_storage/bam_storage.cpp (Phase-1 subset of AppSettings).
# kind: bool, float, int, string, enum
SETTINGS_SPEC: dict[str, tuple] = {
    "auto_archive": ("bool", True),
    "save_thumbnails": ("bool", True),
    "capture_finish_photo": ("bool", True),
    "finish_photo_restore_plate": ("bool", True),
    "delete_timelapse_from_printer": ("bool", False),
    "default_filament_cost": ("float", 25.0, 0.0, 1000000.0),
    "currency": ("string", "USD", 8),
    "energy_cost_per_kwh": ("float", 0.15, 0.0, 1000000.0),
    "energy_tracking_mode": ("enum", "total", ["total", "print"]),
    "energy_price_source": ("enum", "fixed", ["fixed", "homeassistant"]),
    "pause_warning_minutes": ("int", 5, 0, 1440),
    "ams_humidity_good": ("int", 40, 0, 100),
    "ams_humidity_fair": ("int", 60, 0, 100),
    "language": ("string", "en", 16),
}

SETTINGS_SCHEMA = """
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
"""

# Mirrors components/bam_auth/bam_auth.cpp create_auth_schema_locked().
AUTH_SCHEMA = """
CREATE TABLE IF NOT EXISTS users (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  username VARCHAR(100) NOT NULL UNIQUE,
  email VARCHAR(255) UNIQUE,
  password_hash VARCHAR(255),
  role VARCHAR(20) DEFAULT 'user',
  auth_source VARCHAR(20) DEFAULT 'local',
  is_active BOOLEAN DEFAULT 1,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  password_changed_at DATETIME
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_users_username ON users (username);
CREATE UNIQUE INDEX IF NOT EXISTS ix_users_email ON users (email);
CREATE TABLE IF NOT EXISTS groups (
  id INTEGER PRIMARY KEY,
  name VARCHAR(100) NOT NULL UNIQUE,
  description VARCHAR(500),
  permissions JSON,
  is_system BOOLEAN DEFAULT 0,
  restrict_printers BOOLEAN DEFAULT 0,
  restrict_filaments BOOLEAN DEFAULT 0,
  filament_rule_mode VARCHAR(10) DEFAULT 'block',
  filament_rules JSON,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_groups_name ON groups (name);
CREATE TABLE IF NOT EXISTS user_groups (
  user_id INTEGER NOT NULL,
  group_id INTEGER NOT NULL,
  PRIMARY KEY (user_id, group_id),
  FOREIGN KEY(user_id) REFERENCES users (id) ON DELETE CASCADE,
  FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS auth_ephemeral_tokens (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  token VARCHAR(128) NOT NULL UNIQUE,
  token_type VARCHAR(20) NOT NULL,
  username VARCHAR(150),
  provider_id INTEGER,
  api_key_id INTEGER,
  nonce VARCHAR(128),
  code_verifier VARCHAR(128),
  challenge_id VARCHAR(128),
  expires_at DATETIME NOT NULL,
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_auth_ephemeral_tokens_token ON auth_ephemeral_tokens (token);
CREATE TABLE IF NOT EXISTS auth_rate_limit_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  username VARCHAR(150) NOT NULL,
  event_type VARCHAR(20) NOT NULL,
  occurred_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_auth_rate_limit_events_username ON auth_rate_limit_events (username);
CREATE TABLE IF NOT EXISTS group_printers (
  group_id INTEGER NOT NULL,
  printer_id INTEGER NOT NULL,
  PRIMARY KEY (group_id, printer_id),
  FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS group_locations (
  group_id INTEGER NOT NULL,
  location VARCHAR(100) NOT NULL,
  PRIMARY KEY (group_id, location),
  FOREIGN KEY(group_id) REFERENCES groups (id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS api_keys (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(100) NOT NULL,
  key_hash VARCHAR(255) NOT NULL,
  key_prefix VARCHAR(20) NOT NULL,
  user_id INTEGER REFERENCES users (id) ON DELETE CASCADE,
  can_queue BOOLEAN DEFAULT 1,
  can_control_printer BOOLEAN DEFAULT 0,
  can_read_status BOOLEAN DEFAULT 1,
  can_manage_library BOOLEAN DEFAULT 1,
  can_manage_inventory BOOLEAN DEFAULT 1,
  can_manage_maintenance BOOLEAN DEFAULT 1,
  can_manage_archives BOOLEAN DEFAULT 1,
  can_manage_projects BOOLEAN DEFAULT 1,
  can_access_cloud BOOLEAN DEFAULT 0,
  can_update_energy_cost BOOLEAN DEFAULT 0,
  can_send_notifications BOOLEAN DEFAULT 0,
  printer_ids JSON,
  enabled BOOLEAN DEFAULT 1,
  last_used DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  expires_at DATETIME
);
CREATE INDEX IF NOT EXISTS ix_api_keys_user_id ON api_keys (user_id);
CREATE TABLE IF NOT EXISTS user_totp (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user_id INTEGER NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE,
  secret VARCHAR(64) NOT NULL,
  is_enabled BOOLEAN DEFAULT 0,
  backup_codes_json TEXT,
  last_totp_counter INTEGER,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_user_totp_user_id ON user_totp (user_id);
CREATE TABLE IF NOT EXISTS printers (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(100) NOT NULL,
  serial_number VARCHAR(50) NOT NULL UNIQUE,
  ip_address VARCHAR(253) NOT NULL,
  access_code VARCHAR(20) NOT NULL,
  model VARCHAR(50),
  location VARCHAR(100),
  nozzle_count INTEGER DEFAULT 1,
  is_active BOOLEAN DEFAULT 1,
  auto_archive BOOLEAN DEFAULT 1,
  print_hours_offset REAL DEFAULT 0,
  wear_cost_per_hour REAL,
  dispatch_priority INTEGER,
  runtime_seconds INTEGER DEFAULT 0,
  print_count INTEGER DEFAULT 0,
  filament_grams_total REAL DEFAULT 0,
  external_camera_url VARCHAR(500),
  external_camera_type VARCHAR(20),
  external_camera_enabled BOOLEAN DEFAULT 0,
  external_camera_snapshot_url VARCHAR(500),
  camera_rotation INTEGER DEFAULT 0,
  camera_light_auto BOOLEAN DEFAULT 0,
  plate_detection_enabled BOOLEAN DEFAULT 0,
  plate_capacity INTEGER,
  plates_remaining INTEGER,
  plate_changer_show_count BOOLEAN DEFAULT 1,
  require_plate_clear BOOLEAN,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_printers_serial_number ON printers (serial_number);
CREATE INDEX IF NOT EXISTS ix_printers_name ON printers (name);
CREATE TABLE IF NOT EXISTS locations (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(255) NOT NULL UNIQUE,
  name_key VARCHAR(255) NOT NULL UNIQUE,
  identifier VARCHAR(100),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_locations_name_key ON locations (name_key);
CREATE TABLE IF NOT EXISTS spool (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  material VARCHAR(50) NOT NULL,
  subtype VARCHAR(50),
  color_name VARCHAR(100),
  rgba VARCHAR(8),
  extra_colors VARCHAR(255),
  effect_type VARCHAR(20),
  brand VARCHAR(100),
  label_weight INTEGER DEFAULT 1000,
  core_weight INTEGER DEFAULT 250,
  core_weight_catalog_id INTEGER,
  weight_used REAL DEFAULT 0,
  weight_used_baseline REAL DEFAULT 0,
  weight_locked BOOLEAN DEFAULT 0,
  last_scale_weight INTEGER,
  last_weighed_at DATETIME,
  slicer_filament VARCHAR(50),
  slicer_filament_name VARCHAR(100),
  nozzle_temp_min INTEGER,
  nozzle_temp_max INTEGER,
  note VARCHAR(500),
  added_full BOOLEAN,
  category VARCHAR(50),
  low_stock_threshold_pct INTEGER,
  material_number VARCHAR(64),
  cost_per_kg REAL,
  storage_location VARCHAR(255),
  location_id INTEGER REFERENCES locations (id) ON DELETE SET NULL,
  last_used DATETIME,
  last_dried_at DATETIME,
  last_dried_temp INTEGER,
  last_dried_hours REAL,
  encode_time DATETIME,
  tag_uid VARCHAR(32),
  tray_uuid VARCHAR(32),
  data_origin VARCHAR(20),
  tag_type VARCHAR(20),
  archived_at DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_spool_location_id ON spool (location_id);
CREATE TABLE IF NOT EXISTS filaments (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(100) NOT NULL,
  type VARCHAR(50) NOT NULL,
  brand VARCHAR(100),
  color VARCHAR(50),
  color_hex VARCHAR(7),
  cost_per_kg REAL DEFAULT 25.0,
  spool_weight_g REAL DEFAULT 1000.0,
  currency VARCHAR(3) DEFAULT 'USD',
  density REAL,
  print_temp_min INTEGER,
  print_temp_max INTEGER,
  bed_temp_min INTEGER,
  bed_temp_max INTEGER,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS spool_assignment (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  spool_id INTEGER NOT NULL REFERENCES spool (id) ON DELETE CASCADE,
  printer_id INTEGER NOT NULL REFERENCES printers (id) ON DELETE CASCADE,
  ams_id INTEGER NOT NULL,
  tray_id INTEGER NOT NULL,
  fingerprint_color VARCHAR(8),
  fingerprint_type VARCHAR(50),
  assigned_by_user_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  UNIQUE (printer_id, ams_id, tray_id)
);
CREATE INDEX IF NOT EXISTS ix_spool_assignment_spool_id ON spool_assignment (spool_id);
CREATE INDEX IF NOT EXISTS ix_spool_assignment_printer_id ON spool_assignment (printer_id);
CREATE TABLE IF NOT EXISTS printer_locations (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(100) NOT NULL UNIQUE,
  icon VARCHAR(50),
  color VARCHAR(7),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
-- Phase 2c: maintenance tracking, schema_version -> '8'
CREATE TABLE IF NOT EXISTS maintenance_types (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(100) NOT NULL,
  description TEXT,
  default_interval_hours REAL NOT NULL DEFAULT 100.0,
  interval_type VARCHAR(20) NOT NULL DEFAULT 'hours',
  icon VARCHAR(50),
  wiki_url VARCHAR(500),
  is_system BOOLEAN DEFAULT 0,
  is_deleted BOOLEAN DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS printer_maintenance (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER NOT NULL REFERENCES printers (id) ON DELETE CASCADE,
  maintenance_type_id INTEGER NOT NULL REFERENCES maintenance_types (id) ON DELETE CASCADE,
  custom_interval_hours REAL,
  custom_interval_type VARCHAR(20),
  enabled BOOLEAN DEFAULT 1,
  last_performed_at DATETIME,
  last_performed_hours REAL DEFAULT 0.0,
  last_performed_prints INTEGER DEFAULT 0,
  last_performed_grams REAL DEFAULT 0.0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  UNIQUE (printer_id, maintenance_type_id)
);
CREATE TABLE IF NOT EXISTS maintenance_history (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_maintenance_id INTEGER NOT NULL REFERENCES printer_maintenance (id) ON DELETE CASCADE,
  performed_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  hours_at_maintenance REAL DEFAULT 0.0,
  notes TEXT
);
CREATE INDEX IF NOT EXISTS ix_maintenance_history_item ON maintenance_history (printer_maintenance_id);
CREATE TABLE IF NOT EXISTS maintenance_log_entries (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL,
  printer_name VARCHAR(255) NOT NULL,
  maintenance_type_id INTEGER REFERENCES maintenance_types (id) ON DELETE SET NULL,
  maintenance_type_name VARCHAR(100) NOT NULL,
  hours_at_maintenance REAL DEFAULT 0.0,
  notes TEXT,
  performed_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  performed_by_username VARCHAR(100),
  performed_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  history_id INTEGER REFERENCES maintenance_history (id) ON DELETE SET NULL
);
CREATE INDEX IF NOT EXISTS ix_maintenance_log_printer ON maintenance_log_entries (printer_id);
-- Phase 2c: external sidebar links + badges, schema_version -> '9'
CREATE TABLE IF NOT EXISTS external_links (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(50) NOT NULL,
  url VARCHAR(500) NOT NULL,
  icon VARCHAR(50) DEFAULT 'link',
  custom_icon VARCHAR(255),
  open_in_new_tab BOOLEAN DEFAULT 0,
  sort_order INTEGER DEFAULT 0,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS external_link_badges (
  link_id INTEGER PRIMARY KEY REFERENCES external_links (id) ON DELETE CASCADE,
  count INTEGER DEFAULT 0,
  updated_at DATETIME NOT NULL
);
-- Phase 2c: print archives (3MF uploads), schema_version -> '10'
CREATE TABLE IF NOT EXISTS print_archives (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER REFERENCES printers (id) ON DELETE SET NULL,
  project_id INTEGER,
  library_file_id INTEGER,
  cost_center_id INTEGER,
  filename VARCHAR(255) NOT NULL,
  file_path VARCHAR(500) NOT NULL,
  file_size INTEGER NOT NULL DEFAULT 0,
  content_hash VARCHAR(64),
  thumbnail_path VARCHAR(500),
  source_3mf_path VARCHAR(500),
  f3d_path VARCHAR(500),
  print_name VARCHAR(255),
  print_time_seconds INTEGER,
  filament_used_grams REAL,
  filament_type VARCHAR(200),
  filament_color VARCHAR(200),
  layer_height REAL,
  total_layers INTEGER,
  nozzle_diameter REAL,
  bed_temperature INTEGER,
  bed_type VARCHAR(64),
  nozzle_temperature INTEGER,
  sliced_for_model VARCHAR(50),
  status VARCHAR(20) DEFAULT 'completed',
  started_at DATETIME,
  completed_at DATETIME,
  extra_data TEXT,
  makerworld_url VARCHAR(500),
  designer VARCHAR(255),
  external_url VARCHAR(500),
  is_favorite BOOLEAN DEFAULT 0,
  tags TEXT,
  photos TEXT,
  timelapse_path VARCHAR(500),
  notes TEXT,
  cost REAL,
  failure_reason VARCHAR(100),
  quantity INTEGER DEFAULT 1,
  user_verdict VARCHAR(10),
  user_verdict_source VARCHAR(16),
  user_verdict_at DATETIME,
  confirm_requested BOOLEAN DEFAULT 0,
  confirm_token VARCHAR(64),
  confirm_token_used_at DATETIME,
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  deleted_at DATETIME
);
CREATE INDEX IF NOT EXISTS ix_print_archives_printer_id ON print_archives (printer_id);
-- Phase 2c: print queue (mirrors components/bam_queue), schema_version -> '11'
CREATE TABLE IF NOT EXISTS print_queue (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  printer_id INTEGER REFERENCES printers (id) ON DELETE CASCADE,
  target_model VARCHAR(50),
  target_location VARCHAR(100),
  required_filament_types TEXT,
  waiting_reason TEXT,
  archive_id INTEGER REFERENCES print_archives (id) ON DELETE CASCADE,
  library_file_id INTEGER,
  cost_center_id INTEGER,
  estimated_cost REAL,
  project_id INTEGER,
  batch_id INTEGER,
  position INTEGER NOT NULL DEFAULT 0,
  scheduled_time DATETIME,
  manual_start BOOLEAN NOT NULL DEFAULT 0,
  require_previous_success BOOLEAN NOT NULL DEFAULT 0,
  auto_off_after BOOLEAN NOT NULL DEFAULT 0,
  ams_mapping TEXT,
  slicer_ams_mapping TEXT,
  filament_overrides TEXT,
  plate_id INTEGER,
  print_time_seconds INTEGER,
  been_jumped BOOLEAN NOT NULL DEFAULT 0,
  gcode_injection BOOLEAN NOT NULL DEFAULT 0,
  dispatch_attempts INTEGER NOT NULL DEFAULT 0,
  cleanup_library_after_dispatch BOOLEAN NOT NULL DEFAULT 0,
  bed_levelling VARCHAR(8) NOT NULL DEFAULT 'auto',
  flow_cali VARCHAR(8) NOT NULL DEFAULT 'auto',
  vibration_cali BOOLEAN NOT NULL DEFAULT 1,
  layer_inspect BOOLEAN NOT NULL DEFAULT 0,
  timelapse BOOLEAN NOT NULL DEFAULT 0,
  use_ams BOOLEAN NOT NULL DEFAULT 1,
  nozzle_offset_cali VARCHAR(8) NOT NULL DEFAULT 'auto',
  confirm_outcome BOOLEAN NOT NULL DEFAULT 0,
  clears_plate BOOLEAN NOT NULL DEFAULT 0,
  preheat_override VARCHAR(10) NOT NULL DEFAULT 'inherit',
  preheat_chamber_target_override INTEGER,
  preheat_note TEXT,
  label VARCHAR(100),
  status VARCHAR(20) NOT NULL DEFAULT 'pending',
  dispatching_at DATETIME,
  gate_acknowledged BOOLEAN NOT NULL DEFAULT 0,
  filament_short BOOLEAN NOT NULL DEFAULT 0,
  skip_filament_check BOOLEAN NOT NULL DEFAULT 0,
  started_at DATETIME,
  completed_at DATETIME,
  error_message TEXT,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL
);
CREATE INDEX IF NOT EXISTS ix_print_queue_printer_id ON print_queue (printer_id);
CREATE INDEX IF NOT EXISTS ix_print_queue_archive_id ON print_queue (archive_id);
-- Phase 2c: library files core (mirrors components/bam_library), schema_version -> '12'
CREATE TABLE IF NOT EXISTS library_files (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  folder_id INTEGER,
  project_id INTEGER,
  is_external BOOLEAN NOT NULL DEFAULT 0,
  filename VARCHAR(255) NOT NULL,
  file_path VARCHAR(500) NOT NULL,
  file_type VARCHAR(10) NOT NULL DEFAULT '3mf',
  file_size INTEGER NOT NULL DEFAULT 0,
  file_hash VARCHAR(64),
  thumbnail_path VARCHAR(500),
  file_metadata TEXT,
  print_count INTEGER NOT NULL DEFAULT 0,
  last_printed_at DATETIME,
  notes TEXT,
  clears_plate BOOLEAN NOT NULL DEFAULT 0,
  external_url VARCHAR(500),
  photos TEXT,
  source_type VARCHAR(32),
  source_url VARCHAR(512),
  variant_group_id INTEGER,
  variant_position INTEGER NOT NULL DEFAULT 0,
  variant_target_model VARCHAR(50),
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  deleted_at DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_library_files_deleted_at ON library_files (deleted_at);
CREATE INDEX IF NOT EXISTS ix_library_files_file_hash ON library_files (file_hash);
-- Phase 2c: library folders, schema_version -> '13'
CREATE TABLE IF NOT EXISTS library_folders (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(255) NOT NULL,
  parent_id INTEGER REFERENCES library_folders (id) ON DELETE CASCADE,
  project_id INTEGER,
  archive_id INTEGER,
  is_external BOOLEAN NOT NULL DEFAULT 0,
  external_readonly BOOLEAN NOT NULL DEFAULT 0,
  external_show_hidden BOOLEAN NOT NULL DEFAULT 0,
  external_path VARCHAR(500),
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  shared BOOLEAN NOT NULL DEFAULT 0,
  fs_modified_at DATETIME,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_library_folders_parent_id ON library_folders (parent_id);
-- Phase 2c: library tags + associations, schema_version -> '14'
CREATE TABLE IF NOT EXISTS library_tags (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(64) NOT NULL,
  name_key VARCHAR(64) NOT NULL UNIQUE,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE UNIQUE INDEX IF NOT EXISTS ix_library_tags_name_key ON library_tags (name_key);
CREATE TABLE IF NOT EXISTS library_file_tags (
  file_id INTEGER NOT NULL REFERENCES library_files (id) ON DELETE CASCADE,
  tag_id INTEGER NOT NULL REFERENCES library_tags (id) ON DELETE CASCADE,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (file_id, tag_id)
);
CREATE INDEX IF NOT EXISTS ix_library_file_tags_tag_id ON library_file_tags (tag_id);
-- Phase 2c: library variant groups (#671 / #2570), schema_version -> '15'
CREATE TABLE IF NOT EXISTS file_variant_groups (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  name VARCHAR(255) NOT NULL,
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  updated_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_library_files_variant_group_id ON library_files (variant_group_id);
-- Phase 2c: print log entries (archive runs / statistics), schema_version -> '18'
CREATE TABLE IF NOT EXISTS print_log_entries (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  archive_id INTEGER REFERENCES print_archives (id) ON DELETE SET NULL,
  queue_item_id INTEGER,
  print_name VARCHAR(255),
  plate_id INTEGER,
  printer_name VARCHAR(255),
  printer_id INTEGER,
  status VARCHAR(20) NOT NULL,
  started_at DATETIME,
  completed_at DATETIME,
  duration_seconds INTEGER,
  filament_type VARCHAR(50),
  filament_color VARCHAR(200),
  filament_used_grams REAL,
  cost REAL,
  energy_kwh REAL,
  energy_cost REAL,
  wear_cost REAL,
  duration_unmeasured BOOLEAN,
  failure_reason VARCHAR(100),
  user_verdict VARCHAR(10),
  thumbnail_path VARCHAR(500),
  created_by_id INTEGER REFERENCES users (id) ON DELETE SET NULL,
  created_by_username VARCHAR(100),
  created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
  subtask_id VARCHAR(64),
  billing_run_id VARCHAR(36),
  cost_center_id INTEGER,
  wallet_charge_skipped BOOLEAN,
  energy_start_kwh REAL,
  energy_start_at DATETIME,
  energy_start_plug_id INTEGER,
  energy_start_price REAL,
  user_verdict_source VARCHAR(16),
  user_verdict_at DATETIME,
  confirm_requested BOOLEAN,
  confirm_token VARCHAR(64),
  confirm_token_used_at DATETIME,
  photos TEXT,
  timelapse_path VARCHAR(500),
  timelapse_baseline TEXT,
  timelapse_baseline_unread BOOLEAN,
  timelapse_baseline_sizes TEXT,
  bambuddy_forced_timelapse BOOLEAN,
  notes TEXT,
  quantity INTEGER,
  ended_offline BOOLEAN,
  planned_cost REAL,
  planned_grams REAL,
  pending_charge TEXT
);
CREATE INDEX IF NOT EXISTS ix_print_log_entries_archive_id ON print_log_entries (archive_id);
CREATE INDEX IF NOT EXISTS ix_print_log_entries_queue_item_id ON print_log_entries (queue_item_id);
CREATE UNIQUE INDEX IF NOT EXISTS ix_print_log_entries_confirm_token ON print_log_entries (confirm_token) WHERE confirm_token IS NOT NULL;
-- Phase 2c: archive merge aliases, schema_version -> '19'
CREATE TABLE IF NOT EXISTS archive_aliases (
  merged_archive_id INTEGER PRIMARY KEY,
  archive_id INTEGER NOT NULL REFERENCES print_archives (id) ON DELETE CASCADE,
  merged_at DATETIME DEFAULT CURRENT_TIMESTAMP
);
CREATE INDEX IF NOT EXISTS ix_archive_aliases_archive_id ON archive_aliases (archive_id);
-- Phase 2c: archive outcome confirmation columns, schema_version -> '20'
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
CREATE UNIQUE INDEX IF NOT EXISTS uq_print_batches_external ON print_batches (external_source, external_ref);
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
INSERT INTO bam_meta (key, value) VALUES ('schema_version', '22')
  ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 22 THEN '22' ELSE value END;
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
INSERT INTO bam_meta (key, value) VALUES ('schema_version', '23')
  ON CONFLICT(key) DO UPDATE SET value = CASE WHEN CAST(value AS INTEGER) < 23 THEN '23' ELSE value END;
"""

STATE: dict[str, object] = {}


def db_path() -> Path:
    return Path(str(STATE["db_path"]))


def db_connect() -> sqlite3.Connection:
    con = sqlite3.connect(db_path(), timeout=5.0, isolation_level="")
    con.row_factory = sqlite3.Row
    return con


def default_groups() -> dict[str, dict]:
    cached = STATE.get("default_groups")
    if isinstance(cached, dict):
        return cached
    try:
        data = json.loads(DEFAULT_GROUPS_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    STATE["default_groups"] = data
    return data


def permissions_catalog() -> dict:
    cached = STATE.get("permissions_catalog")
    if isinstance(cached, dict):
        return cached
    try:
        data = json.loads(PERMISSIONS_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        data = {}
    if not isinstance(data, dict):
        data = {}
    all_permissions = [p for p in data.get("all_permissions", []) if isinstance(p, str)]
    scopes_raw = data.get("api_key_scopes", {})
    api_key_scopes: dict[str, list[str]] = {}
    if isinstance(scopes_raw, dict):
        for perm, flags in scopes_raw.items():
            if isinstance(perm, str) and isinstance(flags, list):
                api_key_scopes[perm] = [f for f in flags if isinstance(f, str)]
    catalog = {
        "all_permissions": all_permissions,
        "all_permissions_sorted": sorted(set(all_permissions)),
        "categories": data.get("categories", []),
        "api_key_scopes": api_key_scopes,
    }
    STATE["permissions_catalog"] = catalog
    return catalog


def permission_is_valid(perm: str) -> bool:
    return perm in permissions_catalog()["all_permissions_sorted"]


def init_db() -> None:
    SIM_DATA.mkdir(parents=True, exist_ok=True)
    con = db_connect()
    try:
        con.executescript(SETTINGS_SCHEMA)
        con.executescript(AUTH_SCHEMA)
        archive_cols = {r["name"] for r in con.execute("PRAGMA table_info(print_archives)")}
        if "photos" not in archive_cols:
            con.execute("ALTER TABLE print_archives ADD COLUMN photos TEXT")
        if "timelapse_path" not in archive_cols:
            con.execute("ALTER TABLE print_archives ADD COLUMN timelapse_path VARCHAR(500)")
        for col, decl in (
            ("user_verdict_at", "DATETIME"),
            ("confirm_requested", "BOOLEAN DEFAULT 0"),
            ("confirm_token", "VARCHAR(64)"),
            ("confirm_token_used_at", "DATETIME"),
        ):
            if col not in archive_cols:
                con.execute(f"ALTER TABLE print_archives ADD COLUMN {col} {decl}")
        con.execute("CREATE UNIQUE INDEX IF NOT EXISTS ix_print_archives_confirm_token "
                    "ON print_archives (confirm_token) WHERE confirm_token IS NOT NULL")
        for name, cfg in default_groups().items():
            if not isinstance(cfg, dict):
                continue
            if con.execute("SELECT 1 FROM groups WHERE name = ?", (name,)).fetchone():
                continue
            permissions = cfg.get("permissions") if isinstance(cfg.get("permissions"), list) else []
            con.execute(
                "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                "VALUES (?, ?, ?, ?, 0, 0, 'block', CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (
                    name,
                    str(cfg.get("description", "")),
                    json.dumps(permissions, separators=(",", ":")),
                    1 if cfg.get("is_system") else 0,
                ),
            )
        con.execute("DELETE FROM auth_ephemeral_tokens WHERE expires_at < datetime('now', '-1 day')")
        con.commit()
    finally:
        con.close()


def _setting_get(con: sqlite3.Connection, key: str) -> str | None:
    row = con.execute("SELECT value FROM settings WHERE key = ?", (key,)).fetchone()
    return None if row is None else str(row["value"])


def _setting_bool(con: sqlite3.Connection, key: str, default: bool) -> bool:
    raw = _setting_get(con, key)
    if raw is None:
        return default
    value = raw.strip().lower()
    if value == "true":
        return True
    if value == "false":
        return False
    return default


def _set_setting(con: sqlite3.Connection, key: str, value: str) -> None:
    con.execute(
        "INSERT INTO settings (key, value, created_at, updated_at) "
        "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP",
        (key, value),
    )


def _is_auth_enabled(con: sqlite3.Connection) -> bool:
    return _setting_bool(con, "auth_enabled", False)


def _is_setup_completed(con: sqlite3.Connection) -> bool:
    return _setting_bool(con, "setup_completed", False)


# ---- crypto (passlib pbkdf2_sha256 + HS256 JWT, stdlib only) ----------------


def ab64_encode(data: bytes) -> str:
    """passlib adapted base64: standard base64, '+' -> '.', no padding."""
    return base64.b64encode(data).decode("ascii").rstrip("=").replace("+", ".")


def ab64_decode(text: str) -> bytes:
    padded = text.replace(".", "+") + "=" * (-len(text) % 4)
    return base64.b64decode(padded, validate=True)


def password_hash_create(password: str, rounds: int = PBKDF2_ROUNDS) -> str:
    salt = secrets.token_bytes(16)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, rounds, dklen=32)
    return f"$pbkdf2-sha256${rounds}${ab64_encode(salt)}${ab64_encode(digest)}"


def password_hash_verify(password: str, encoded: str) -> bool:
    """Verifies passlib's $pbkdf2-sha256$<rounds>$<salt>$<checksum> format."""
    try:
        if not encoded.startswith("$pbkdf2-sha256$"):
            return False
        parts = encoded.split("$")
        if len(parts) != 5 or parts[0] != "":
            return False
        rounds = int(parts[2])
        if rounds < 1 or rounds > 1_000_000:
            return False
        salt = ab64_decode(parts[3])
        expected = ab64_decode(parts[4])
        if len(expected) != 32:
            return False
    except (ValueError, base64.binascii.Error):
        return False
    digest = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, rounds, dklen=32)
    return hmac.compare_digest(digest, expected)


def _b64url_encode(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).decode("ascii").rstrip("=")


def _b64url_decode(text: str) -> bytes:
    if not re.fullmatch(r"[A-Za-z0-9_-]*", text):
        raise ValueError("invalid base64url")
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def jwt_create(username: str, now: int, expire_minutes: int, jti: str, secret: str | None = None) -> str:
    key = str(STATE.get("jwt_secret", "")) if secret is None else secret
    header = {"alg": "HS256", "typ": "JWT"}
    payload = {"sub": username, "exp": now + expire_minutes * 60, "jti": jti, "iat": now}
    head = _b64url_encode(json.dumps(header, separators=(",", ":")).encode("utf-8"))
    body = _b64url_encode(json.dumps(payload, separators=(",", ":")).encode("utf-8"))
    signing_input = f"{head}.{body}"
    signature = hmac.new(key.encode("utf-8"), signing_input.encode("ascii"), hashlib.sha256).digest()
    return f"{signing_input}.{_b64url_encode(signature)}"


def jwt_decode_verify(token: str, secret: str | None = None) -> dict | None:
    """Returns verified claims or None (signature, header alg, claim types)."""
    key = str(STATE.get("jwt_secret", "")) if secret is None else secret
    if not key or len(token) > 2048:
        return None
    parts = token.split(".")
    if len(parts) != 3 or not all(parts):
        return None
    try:
        signing_input = f"{parts[0]}.{parts[1]}"
        signature = _b64url_decode(parts[2])
        expected = hmac.new(key.encode("utf-8"), signing_input.encode("ascii"), hashlib.sha256).digest()
        if len(signature) != 32 or not hmac.compare_digest(signature, expected):
            return None
        header = json.loads(_b64url_decode(parts[0]).decode("utf-8"))
        payload = json.loads(_b64url_decode(parts[1]).decode("utf-8"))
    except (ValueError, UnicodeDecodeError, json.JSONDecodeError):
        return None
    if not isinstance(header, dict) or header.get("alg") != "HS256":
        return None
    if not isinstance(payload, dict):
        return None
    sub, jti, iat, exp = payload.get("sub"), payload.get("jti"), payload.get("iat"), payload.get("exp")
    if not isinstance(sub, str) or not sub or not isinstance(jti, str) or not jti:
        return None
    if isinstance(iat, bool) or isinstance(exp, bool) or not isinstance(iat, (int, float)) or not isinstance(exp, (int, float)):
        return None
    if exp <= 0:
        return None
    return {"sub": sub, "jti": jti, "iat": int(iat), "exp": int(exp)}


def _load_or_create_jwt_secret() -> None:
    SIM_DATA.mkdir(parents=True, exist_ok=True)
    path = SIM_DATA / ".jwt_secret"
    try:
        existing = path.read_text(encoding="ascii").strip()
    except OSError:
        existing = ""
    if len(existing) >= 32:
        STATE["jwt_secret"] = existing
        return
    secret = secrets.token_hex(48)
    try:
        path.write_text(secret, encoding="ascii")
    except OSError:
        pass
    STATE["jwt_secret"] = secret


# ---- auth core (mirrors components/bam_auth/bam_auth.cpp) ------------------


def _now() -> int:
    return int(time.time())


def _utc_from_epoch(epoch: int) -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(epoch))


def _token_is_fresh(iat: int, user: dict) -> bool:
    changed = user.get("password_changed_at")
    if not changed:
        return True
    try:
        parsed = calendar.timegm(time.strptime(str(changed)[:19], "%Y-%m-%d %H:%M:%S"))
    except ValueError:
        return True
    return iat >= parsed


def _password_complexity_error(password: str) -> str | None:
    # Same checks/messages as upstream backend/app/schemas/auth.py.
    if not re.search(r"[A-Z]", password):
        return "Password must contain at least one uppercase letter"
    if not re.search(r"[a-z]", password):
        return "Password must contain at least one lowercase letter"
    if not re.search(r"\d", password):
        return "Password must contain at least one digit"
    if not re.search(r"[^A-Za-z0-9]", password):
        return "Password must contain at least one special character"
    return None


def _load_user(con: sqlite3.Connection, column: str, needle: str) -> dict | None:
    base = "SELECT id, username, email, password_hash, role, auth_source, is_active, created_at, password_changed_at FROM users "
    if column == "username":
        row = con.execute(base + "WHERE lower(username) = lower(?) LIMIT 1", (needle,)).fetchone()
    else:
        row = con.execute(base + "WHERE email IS NOT NULL AND lower(email) = lower(?) LIMIT 1", (needle,)).fetchone()
    if row is None:
        return None
    user = {
        "id": int(row["id"]),
        "username": row["username"],
        "email": row["email"],
        "password_hash": row["password_hash"],
        "role": row["role"] or "user",
        "auth_source": row["auth_source"] or "local",
        "is_active": bool(row["is_active"]),
        "created_at": row["created_at"] or "",
        "password_changed_at": row["password_changed_at"],
    }
    groups = con.execute(
        "SELECT g.id, g.name, g.permissions FROM groups g JOIN user_groups ug ON ug.group_id = g.id "
        "WHERE ug.user_id = ? ORDER BY g.name",
        (user["id"],),
    ).fetchall()
    permissions: set[str] = set()
    for group in groups:
        raw = group["permissions"]
        if not raw:
            continue
        try:
            parsed = json.loads(raw)
        except (TypeError, json.JSONDecodeError):
            continue
        if isinstance(parsed, list):
            permissions.update(item for item in parsed if isinstance(item, str))
    user["groups"] = [{"id": int(g["id"]), "name": g["name"]} for g in groups]
    user["permissions"] = sorted(permissions)
    user["is_admin"] = user["role"] == "admin" or any(g["name"] == "Administrators" for g in groups)
    return user


def _user_to_response(user: dict) -> dict:
    created = str(user.get("created_at") or "")
    if " " in created:
        created = created.replace(" ", "T", 1)
    return {
        "id": user["id"],
        "username": user["username"],
        "email": user.get("email"),
        "role": user["role"],
        "is_active": bool(user["is_active"]),
        "is_admin": bool(user["is_admin"]),
        "auth_source": user["auth_source"],
        "groups": user["groups"],
        "permissions": user["permissions"],
        "filament_policies": None,
        "created_at": created,
    }


def _rate_limited(con: sqlite3.Connection, bucket: str, event_type: str, max_attempts: int) -> bool:
    row = con.execute(
        "SELECT count(*) FROM auth_rate_limit_events WHERE username = ? AND event_type = ? "
        "AND occurred_at > datetime('now', ?)",
        (bucket, event_type, f"-{LOCKOUT_WINDOW_SECONDS} seconds"),
    ).fetchone()
    return int(row[0]) >= max_attempts


def _record_rate_limit(con: sqlite3.Connection, bucket: str, event_type: str) -> None:
    con.execute(
        "INSERT INTO auth_rate_limit_events (username, event_type, occurred_at) VALUES (?, ?, CURRENT_TIMESTAMP)",
        (bucket, event_type),
    )
    con.execute("DELETE FROM auth_rate_limit_events WHERE occurred_at < datetime('now', '-1 day')")
    con.commit()


def _session_max_minutes(con: sqlite3.Connection) -> int:
    raw = _setting_get(con, "session_max_hours")
    if raw is None or not raw.strip():
        return ACCESS_TOKEN_MINUTES
    try:
        hours = int(raw.strip())
    except ValueError:
        return ACCESS_TOKEN_MINUTES
    if hours < 1:
        return ACCESS_TOKEN_MINUTES
    return min(hours, SESSION_MAX_HOURS_CEILING) * 60


def _extract_bearer(authorization: str | None) -> str:
    if not authorization:
        return ""
    parts = authorization.strip().split(None, 1)
    if len(parts) != 2 or parts[0].lower() != "bearer":
        return ""
    return parts[1].strip()


def _resolve_token_user(token: str) -> dict | None:
    claims = jwt_decode_verify(token)
    if claims is None or _now() >= claims["exp"]:
        return None
    con = db_connect()
    try:
        if con.execute(
            "SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1",
            (claims["jti"],),
        ).fetchone():
            return None
        user = _load_user(con, "username", claims["sub"])
        if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
            return None
        return user
    finally:
        con.close()


def auth_status() -> dict:
    if not STATE.get("sd_mounted"):
        return {"auth_enabled": False, "requires_setup": True}
    con = db_connect()
    try:
        return {"auth_enabled": _is_auth_enabled(con), "requires_setup": not _is_setup_completed(con)}
    finally:
        con.close()


def auth_setup(payload: object) -> tuple[int, dict]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    want_auth = payload.get("auth_enabled")
    if not isinstance(want_auth, bool):
        return 422, {"detail": "Invalid request"}
    admin_username = payload.get("admin_username")
    admin_password = payload.get("admin_password")
    if admin_username is not None and (not isinstance(admin_username, str) or len(admin_username) > 150):
        return 422, {"detail": "Invalid request"}
    if admin_password is not None and (not isinstance(admin_password, str) or len(admin_password) > 256):
        return 422, {"detail": "Invalid request"}

    con = db_connect()
    try:
        if _is_auth_enabled(con):
            return 403, {"detail": "Authentication is already configured. Use the admin panel to modify auth settings."}

        need_create = False
        if want_auth:
            admin_count = con.execute("SELECT count(*) FROM users WHERE role = 'admin'").fetchone()[0]
            need_create = int(admin_count) == 0

        password_hash = None
        if want_auth and need_create:
            if not admin_username or not admin_password:
                return 400, {
                    "detail": "Admin username and password are required when enabling authentication "
                    "(no admin users exist)"
                }
            problem = _password_complexity_error(admin_password)
            if problem:
                return 400, {"detail": problem}
            if con.execute("SELECT 1 FROM users WHERE lower(username) = lower(?) LIMIT 1", (admin_username,)).fetchone():
                return 400, {"detail": "User with this username already exists"}
            password_hash = password_hash_create(admin_password)

        admin_created = False
        try:
            con.execute("BEGIN IMMEDIATE")
            if want_auth and need_create:
                cur = con.execute(
                    "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, "
                    "updated_at, password_changed_at) VALUES (?, NULL, ?, 'admin', 'local', 1, CURRENT_TIMESTAMP, "
                    "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                    (admin_username, password_hash),
                )
                user_id = cur.lastrowid
                row = con.execute("SELECT id FROM groups WHERE name = 'Administrators' LIMIT 1").fetchone()
                if row is None:
                    admins = default_groups().get("Administrators", {})
                    perms = admins.get("permissions") if isinstance(admins.get("permissions"), list) else ["*"]
                    cur2 = con.execute(
                        "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                        "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                        "VALUES ('Administrators', ?, ?, 1, 0, 0, 'block', CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                        (
                            str(admins.get("description", "Full access to all features and settings")),
                            json.dumps(perms, separators=(",", ":")),
                        ),
                    )
                    group_id = cur2.lastrowid
                else:
                    group_id = row["id"]
                con.execute("INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?, ?)", (user_id, group_id))
                admin_created = True
            _set_setting(con, "auth_enabled", "true" if want_auth else "false")
            _set_setting(con, "setup_completed", "true")
            con.execute("COMMIT")
        except sqlite3.Error:
            try:
                con.execute("ROLLBACK")
            except sqlite3.Error:
                pass
            return 500, {"detail": "Setup failed"}
        ws_close_all(4401)  # auth state may have changed: reconnect with fresh credentials
        return 200, {"auth_enabled": want_auth, "admin_created": admin_created}
    finally:
        con.close()


def auth_login(payload: object, client_ip: str) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}, False
    username = payload.get("username")
    password = payload.get("password")
    if not isinstance(username, str) or not isinstance(password, str):
        return 422, {"detail": "Invalid request"}, False
    if len(username) > 150 or len(password) > 256:
        return 422, {"detail": "Invalid request"}, False

    user_bucket = username.lower()
    ip_bucket = (client_ip or "unknown").lower()
    con = db_connect()
    try:
        if not _is_auth_enabled(con):
            return 400, {"detail": "Authentication is not enabled"}, False
        if _rate_limited(con, user_bucket, "login_attempt", MAX_LOGIN_ATTEMPTS) or _rate_limited(
            con, ip_bucket, "login_ip", MAX_LOGIN_IP_ATTEMPTS
        ):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False

        local_allowed = _setting_bool(con, "local_login_enabled", True)
        user = None
        if local_allowed:
            user = _load_user(con, "username", username)
            if user is None and _setting_bool(con, "advanced_auth_enabled", False):
                user = _load_user(con, "email", username)
        verified = bool(
            user
            and user["auth_source"] == "local"
            and user["is_active"]
            and user.get("password_hash")
            and password_hash_verify(password, user["password_hash"])
        )
        if not verified:
            _record_rate_limit(con, user_bucket, "login_attempt")
            _record_rate_limit(con, ip_bucket, "login_ip")
            return 401, {"detail": "Incorrect username or password"}, True

        con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = ?", (user_bucket, "login_attempt"))
        con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = ?", (ip_bucket, "login_ip"))
        con.commit()
        totp_row = _totp_row(con, user["id"])
        if totp_row is not None and totp_row["enabled"]:
            # TOTP 2FA: issue a single-use pre-auth token instead of a JWT.
            con.execute("DELETE FROM auth_ephemeral_tokens WHERE token_type = 'pre_auth' AND expires_at < datetime('now')")
            pre_token = secrets.token_urlsafe(32)
            con.execute(
                "INSERT INTO auth_ephemeral_tokens (token, token_type, username, challenge_id, expires_at, created_at) "
                "VALUES (?, 'pre_auth', ?, NULL, ?, CURRENT_TIMESTAMP)",
                (pre_token, user["username"], _utc_from_epoch(_now() + 300)),
            )
            con.commit()
            body = {
                "access_token": None,
                "token_type": "bearer",
                "user": None,
                "requires_2fa": True,
                "pre_auth_token": pre_token,
                "two_fa_methods": ["totp", "backup"],
            }
            return 200, body, False
        expire_minutes = _session_max_minutes(con)
        token = jwt_create(user["username"], _now(), expire_minutes, secrets.token_hex(16))
        body = {
            "access_token": token,
            "token_type": "bearer",
            "user": _user_to_response(user),
            "requires_2fa": False,
            "pre_auth_token": None,
            "two_fa_methods": [],
        }
        return 200, body, False
    finally:
        con.close()


def auth_me(authorization: str | None, x_api_key: str | None = None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    # X-API-Key takes precedence; an invalid key falls through to Bearer.
    if x_api_key:
        ks, key, owner = api_key_authenticate(x_api_key)
        if ks == "ok":
            return 200, _api_key_me_response(key, owner), False
        if ks == "owner_inactive":
            return 403, {"detail": "API key owner is deactivated or no longer exists"}, False
    token = _extract_bearer(authorization)
    if not token:
        return 401, {"detail": "Authentication required"}, True
    if token.startswith("bb_"):
        ks, key, owner = api_key_authenticate(token)
        if ks == "ok":
            return 200, _api_key_me_response(key, owner), False
        if ks == "owner_inactive":
            return 403, {"detail": "API key owner is deactivated or no longer exists"}, False
        return 401, {"detail": "Invalid API key"}, True
    user = _resolve_token_user(token)
    if user is None:
        return 401, {"detail": "Could not validate credentials"}, True
    return 200, _user_to_response(user), False


def auth_logout(authorization: str | None) -> tuple[int, dict]:
    if STATE.get("sd_mounted"):
        token = _extract_bearer(authorization)
        if token:
            claims = jwt_decode_verify(token)
            if claims is not None and claims["exp"] > 0:
                con = db_connect()
                try:
                    con.execute(
                        "INSERT OR IGNORE INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
                        "VALUES (?, 'revoked_jti', ?, ?, CURRENT_TIMESTAMP)",
                        (claims["jti"], claims["sub"], _utc_from_epoch(claims["exp"])),
                    )
                    con.commit()
                finally:
                    con.close()
    return 200, {"message": "Logged out successfully"}


def auth_disable(authorization: str | None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    token = _extract_bearer(authorization)
    if not token:
        return 401, {"detail": "Authentication required"}, True
    user = _resolve_token_user(token)
    if user is None:
        return 401, {"detail": "Could not validate credentials"}, True
    if not user["is_admin"]:
        return 403, {"detail": "Only admins can disable authentication"}, False
    con = db_connect()
    try:
        _set_setting(con, "auth_enabled", "false")
        con.commit()
    finally:
        con.close()
    ws_close_all(4401)
    return 200, {"message": "Authentication disabled successfully", "auth_enabled": False}, False


# ---- Phase-1c admin core: API keys, users, groups, permission gate --------
# Mirrors components/bam_auth/bam_auth_admin.cpp (upstream api_keys.py,
# users.py, groups.py and the permission dependencies in core/auth.py).

API_KEY_FLAGS = (
    "can_queue", "can_control_printer", "can_read_status", "can_manage_library", "can_manage_inventory",
    "can_manage_maintenance", "can_manage_archives", "can_manage_projects", "can_access_cloud",
    "can_update_energy_cost", "can_send_notifications",
)
API_KEY_CREATE_DEFAULTS = {
    "can_queue": True, "can_control_printer": False, "can_read_status": True, "can_manage_library": True,
    "can_manage_inventory": True, "can_manage_maintenance": True, "can_manage_archives": True,
    "can_manage_projects": True, "can_access_cloud": False, "can_update_energy_cost": False,
    "can_send_notifications": False,
}
_API_KEY_COLUMNS = "id, name, key_prefix, key_hash, user_id, " + ", ".join(API_KEY_FLAGS) + \
    ", printer_ids, enabled, last_used, created_at, expires_at"


def _iso(value: object) -> str | None:
    if value is None:
        return None
    return str(value).replace(" ", "T", 1)


def _parse_dt_input(raw: object) -> str | None:
    if not isinstance(raw, str) or len(raw) < 19:
        return None
    try:
        parsed = time.strptime(raw[:19].replace("T", " "), "%Y-%m-%d %H:%M:%S")
    except ValueError:
        return None
    tail = raw[19:]
    if tail and tail[0] not in ".Z+- ":
        return None
    return time.strftime("%Y-%m-%d %H:%M:%S", parsed)


def _is_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _has_permission(user: dict, perm: str) -> bool:
    return bool(user.get("is_admin")) or perm in user.get("permissions", [])


def _load_user_by_id(con: sqlite3.Connection, user_id: int) -> dict | None:
    row = con.execute("SELECT username FROM users WHERE id = ?", (user_id,)).fetchone()
    if row is None:
        return None
    return _load_user(con, "username", row["username"])


def _other_active_admin(con: sqlite3.Connection, user_id: int) -> bool:
    return con.execute(
        "SELECT 1 FROM users u WHERE u.id != ? AND u.is_active = 1 AND (u.role = 'admin' OR EXISTS ("
        "SELECT 1 FROM user_groups ug JOIN groups g ON g.id = ug.group_id WHERE ug.user_id = u.id AND "
        "g.name = 'Administrators')) LIMIT 1",
        (user_id,),
    ).fetchone() is not None


def _other_admin_for_delete(con: sqlite3.Connection, user_id: int) -> bool:
    return con.execute(
        "SELECT 1 FROM users u WHERE u.id != ? AND (u.role = 'admin' OR (u.is_active = 1 AND EXISTS ("
        "SELECT 1 FROM user_groups ug JOIN groups g ON g.id = ug.group_id WHERE ug.user_id = u.id AND "
        "g.name = 'Administrators'))) LIMIT 1",
        (user_id,),
    ).fetchone() is not None


def _is_group_member(con: sqlite3.Connection, group_id: int, user_id: int) -> bool:
    return con.execute(
        "SELECT 1 FROM user_groups WHERE group_id = ? AND user_id = ? LIMIT 1", (group_id, user_id)
    ).fetchone() is not None


def _find_group_id_by_name(con: sqlite3.Connection, name: str) -> int | None:
    row = con.execute("SELECT id FROM groups WHERE name = ? LIMIT 1", (name,)).fetchone()
    return int(row["id"]) if row is not None else None


def _resolve_group_ids(con: sqlite3.Connection, ids: list[int]) -> list[int] | None:
    resolved: list[int] = []
    for gid in ids:
        if con.execute("SELECT 1 FROM groups WHERE id = ? LIMIT 1", (gid,)).fetchone() is None:
            return None
        if gid not in resolved:
            resolved.append(gid)
    return resolved


def _replace_user_groups(con: sqlite3.Connection, user_id: int, group_ids: list[int]) -> None:
    con.execute("DELETE FROM user_groups WHERE user_id = ?", (user_id,))
    for gid in group_ids:
        con.execute("INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?, ?)", (user_id, gid))


def _drop_pending_tokens(con: sqlite3.Connection, username: str) -> None:
    con.execute(
        "DELETE FROM auth_ephemeral_tokens WHERE lower(username) = lower(?) AND token_type != 'revoked_jti'",
        (username,),
    )


def _drop_api_key_tokens(con: sqlite3.Connection, api_key_id: int) -> None:
    con.execute("DELETE FROM auth_ephemeral_tokens WHERE api_key_id = ?", (api_key_id,))


def _drop_api_keys_tokens_for_owner(con: sqlite3.Connection, user_id: int) -> None:
    con.execute(
        "DELETE FROM auth_ephemeral_tokens WHERE api_key_id IN (SELECT id FROM api_keys WHERE user_id = ?)",
        (user_id,),
    )


# -- API keys -----------------------------------------------------------------

def _api_key_row_to_dict(row: sqlite3.Row | dict) -> dict:
    data = dict(row)
    data["has_owner"] = data.get("user_id") is not None
    for flag in API_KEY_FLAGS:
        data[flag] = bool(data[flag])
    data["enabled"] = bool(data["enabled"])
    return data


def _api_key_expired(key: dict) -> bool:
    if not key.get("expires_at"):
        return False
    try:
        expires = calendar.timegm(time.strptime(str(key["expires_at"])[:19].replace("T", " "), "%Y-%m-%d %H:%M:%S"))
    except ValueError:
        return False
    return expires < _now()


def _api_key_to_response(key: dict, full_key: str | None = None) -> dict:
    out: dict[str, object] = {
        "id": int(key["id"]),
        "name": key["name"],
        "key_prefix": key["key_prefix"],
        "user_id": int(key["user_id"]) if key.get("user_id") is not None else None,
    }
    for flag in API_KEY_FLAGS:
        out[flag] = bool(key.get(flag))
    printer_ids = None
    if key.get("printer_ids") is not None:
        try:
            parsed = json.loads(key["printer_ids"])
            if isinstance(parsed, list):
                printer_ids = parsed
        except (TypeError, json.JSONDecodeError):
            printer_ids = None
    out["printer_ids"] = printer_ids
    out["enabled"] = bool(key.get("enabled", True))
    out["last_used"] = _iso(key.get("last_used"))
    out["created_at"] = _iso(key.get("created_at"))
    out["expires_at"] = _iso(key.get("expires_at"))
    if full_key is not None:
        out["key"] = full_key
    return out


def _api_key_effective_permissions(key: dict, owner: dict | None) -> list[str]:
    scopes = permissions_catalog()["api_key_scopes"]
    result: list[str] = []
    for perm, flags in scopes.items():
        if not flags or not all(bool(key.get(flag)) for flag in flags):
            continue
        if owner is not None and not _has_permission(owner, perm):
            continue
        result.append(perm)
    return sorted(set(result))


def _api_key_me_response(key: dict, owner: dict | None) -> dict:
    return {
        "id": owner["id"] if owner is not None else 0,
        "username": owner["username"] if owner is not None else f"api-key:{key['key_prefix']}",
        "email": None,
        "role": "user",
        "is_active": True,
        "is_admin": False,
        "auth_source": owner["auth_source"] if owner is not None else "local",
        "groups": [],
        "permissions": _api_key_effective_permissions(key, owner),
        "filament_policies": None,
        "created_at": _iso(key["created_at"]),
    }


def api_key_authenticate(key_value: str) -> tuple[str, dict | None, dict | None]:
    """Returns (status, key, owner): status is 'ok' | 'invalid' | 'owner_inactive'."""
    if not STATE.get("sd_mounted") or not isinstance(key_value, str) or len(key_value) < 8 or len(key_value) > 512:
        return "invalid", None, None
    lookup = key_value[:8].replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_") + "%"
    con = db_connect()
    try:
        rows = con.execute(
            f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE enabled = 1 AND key_prefix LIKE ? ESCAPE '\\'",
            (lookup,),
        ).fetchall()
        for row in rows:
            if not password_hash_verify(key_value, row["key_hash"]):
                continue
            fresh = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (row["id"],)).fetchone()
            if fresh is None or not fresh["enabled"]:
                continue
            key = _api_key_row_to_dict(fresh)
            if _api_key_expired(key):
                return "invalid", None, None
            con.execute(
                "UPDATE api_keys SET last_used = CURRENT_TIMESTAMP WHERE id = ? "
                "AND (last_used IS NULL OR last_used <= datetime('now', '-60 seconds'))",
                (key["id"],),
            )
            con.commit()
            if key["user_id"] is not None:
                owner = _load_user_by_id(con, int(key["user_id"]))
                if owner is None or not owner["is_active"]:
                    return "owner_inactive", key, None
                return "ok", key, owner
            return "ok", key, None
        return "invalid", None, None
    finally:
        con.close()


def api_keys_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute(
            f"SELECT {_API_KEY_COLUMNS} FROM api_keys ORDER BY created_at DESC, id DESC"
        ).fetchall()
        return 200, [_api_key_to_response(_api_key_row_to_dict(r)) for r in rows]
    finally:
        con.close()


def api_keys_create(caller: dict, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str) or not name or len(name) > 100:
        return 422, {"detail": "Invalid request"}
    flags = dict(API_KEY_CREATE_DEFAULTS)
    for flag in API_KEY_FLAGS:
        if flag in payload and payload[flag] is not None:
            if not isinstance(payload[flag], bool):
                return 422, {"detail": "Invalid request"}
            flags[flag] = payload[flag]
    printer_ids = None
    if payload.get("printer_ids") is not None:
        raw_ids = payload["printer_ids"]
        if not isinstance(raw_ids, list) or not all(_is_int(v) for v in raw_ids):
            return 422, {"detail": "Invalid request"}
        printer_ids = list(raw_ids)
    expires_at = None
    if payload.get("expires_at") is not None:
        expires_at = _parse_dt_input(payload["expires_at"])
        if expires_at is None:
            return 422, {"detail": "Invalid request"}
    has_owner = bool(caller and caller.get("has_user") and caller.get("user_id"))
    if flags["can_access_cloud"] and not has_owner:
        return 400, {"detail": "can_access_cloud requires authentication to be enabled (per-user cloud tokens)"}
    if printer_ids:
        return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in printer_ids)}

    full_key = "bb_" + secrets.token_urlsafe(32)
    key_prefix = full_key[:8] + "..."
    key_hash = password_hash_create(full_key)
    con = db_connect()
    try:
        columns = ["name", "key_hash", "key_prefix", "user_id", *API_KEY_FLAGS, "printer_ids", "enabled", "created_at", "expires_at"]
        values = [name, key_hash, key_prefix, caller["user_id"] if has_owner else None, *[flags[f] for f in API_KEY_FLAGS],
                  json.dumps(printer_ids) if printer_ids is not None else None, 1, _now_sqlite(), expires_at]
        cur = con.execute(
            f"INSERT INTO api_keys ({', '.join(columns)}) VALUES ({', '.join('?' for _ in columns)})", values
        )
        con.commit()
        row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (cur.lastrowid,)).fetchone()
        return 201, _api_key_to_response(_api_key_row_to_dict(row), full_key=full_key)
    finally:
        con.close()


def _now_sqlite() -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime())


def api_keys_get(key_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (key_id,)).fetchone()
        if row is None:
            return 404, {"detail": "API key not found"}
        return 200, _api_key_to_response(_api_key_row_to_dict(row))
    finally:
        con.close()


def api_keys_update(key_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (key_id,)).fetchone()
        if row is None:
            return 404, {"detail": "API key not found"}
        key = _api_key_row_to_dict(row)

        if payload.get("name") is not None:
            name = payload["name"]
            if not isinstance(name, str) or not name or len(name) > 100:
                return 422, {"detail": "Invalid request"}
            key["name"] = name
        for flag in API_KEY_FLAGS:
            if flag in payload and payload[flag] is not None:
                if not isinstance(payload[flag], bool):
                    return 422, {"detail": "Invalid request"}
                key[flag] = payload[flag]
        if payload.get("enabled") is not None:
            if not isinstance(payload["enabled"], bool):
                return 422, {"detail": "Invalid request"}
            key["enabled"] = payload["enabled"]
        if payload.get("can_access_cloud") is True and key.get("user_id") is None:
            return 400, {"detail": "can_access_cloud requires the API key to have an owner; recreate the key after upgrading"}
        if payload.get("printer_ids") is not None:
            raw_ids = payload["printer_ids"]
            if not isinstance(raw_ids, list) or not all(_is_int(v) for v in raw_ids):
                return 422, {"detail": "Invalid request"}
            if raw_ids:
                return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in raw_ids)}
            key["printer_ids"] = "[]"
        if payload.get("expires_at") is not None:
            expires_at = _parse_dt_input(payload["expires_at"])
            if expires_at is None:
                return 422, {"detail": "Invalid request"}
            key["expires_at"] = expires_at

        assignments = ["name = ?", *(f"{flag} = ?" for flag in API_KEY_FLAGS), "printer_ids = ?", "enabled = ?", "expires_at = ?"]
        values = [key["name"], *[1 if key[flag] else 0 for flag in API_KEY_FLAGS], key["printer_ids"],
                  1 if key["enabled"] else 0, key["expires_at"], key_id]
        con.execute(f"UPDATE api_keys SET {', '.join(assignments)} WHERE id = ?", values)
        if not key["enabled"] or _api_key_expired(key):
            _drop_api_key_tokens(con, key_id)
        con.commit()
        fresh = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (key_id,)).fetchone()
        return 200, _api_key_to_response(_api_key_row_to_dict(fresh))
    finally:
        con.close()


def api_keys_delete(key_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM api_keys WHERE id = ?", (key_id,)).fetchone() is None:
            return 404, {"detail": "API key not found"}
        _drop_api_key_tokens(con, key_id)
        con.execute("DELETE FROM api_keys WHERE id = ?", (key_id,))
        con.commit()
        return 200, {"message": "API key deleted"}
    finally:
        con.close()


# -- Users --------------------------------------------------------------------

def users_list(slim: bool = False) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if slim:
            rows = con.execute("SELECT id, username FROM users ORDER BY username").fetchall()
            return 200, [{"id": int(r["id"]), "username": r["username"]} for r in rows]
        ids = [int(r["id"]) for r in con.execute("SELECT id FROM users ORDER BY created_at, id").fetchall()]
        users = [_load_user_by_id(con, uid) for uid in ids]
        return 200, [_user_to_response(u) for u in users if u is not None]
    finally:
        con.close()


def users_get(user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        return 200, _user_to_response(user)
    finally:
        con.close()


def _user_ids_from_groups(con: sqlite3.Connection, group_ids: list[int]) -> bool:
    return all(con.execute("SELECT 1 FROM groups WHERE id = ?", (gid,)).fetchone() is not None for gid in group_ids)


def _group_set_is_admin(con: sqlite3.Connection, group_ids: list[int]) -> bool:
    admin_id = _find_group_id_by_name(con, "Administrators")
    return admin_id is not None and admin_id in group_ids


def users_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    username = payload.get("username")
    if not isinstance(username, str) or len(username) > 150:
        return 422, {"detail": "Invalid request"}
    password = payload.get("password")
    password_present = password is not None
    if password_present and (not isinstance(password, str) or len(password) > 256):
        return 422, {"detail": "Invalid request"}
    email = payload.get("email")
    if email is not None and (not isinstance(email, str) or len(email) > 254):
        return 422, {"detail": "Invalid request"}
    role = payload.get("role", "user")
    if role is None:
        role = "user"
    if not isinstance(role, str):
        return 422, {"detail": "Invalid request"}
    group_ids_raw = payload.get("group_ids")
    group_ids_present = group_ids_raw is not None
    if group_ids_present and (not isinstance(group_ids_raw, list) or not all(_is_int(v) for v in group_ids_raw)):
        return 422, {"detail": "Invalid request"}
    group_ids = list(group_ids_raw) if group_ids_present else []

    if password_present:
        problem = _password_complexity_error(password)
        if problem:
            return 422, {"detail": problem}
    con = db_connect()
    try:
        if _setting_bool(con, "advanced_auth_enabled", False):
            return 400, {"detail": "Advanced authentication is not supported yet"}
        if not password_present or not password:
            return 400, {"detail": "Password is required when advanced authentication is disabled"}
        if role not in ("admin", "user"):
            return 400, {"detail": "Role must be 'admin' or 'user'"}
        if con.execute("SELECT 1 FROM users WHERE lower(username) = lower(?) LIMIT 1", (username,)).fetchone():
            return 400, {"detail": "Username already exists"}
        has_email = isinstance(email, str) and email != ""
        if has_email and con.execute("SELECT 1 FROM users WHERE email IS NOT NULL AND lower(email) = lower(?) LIMIT 1", (email,)).fetchone():
            return 400, {"detail": "Email already exists"}
        groups: list[int] = []
        if group_ids_present:
            if not _user_ids_from_groups(con, group_ids):
                return 400, {"detail": "One or more group IDs are invalid"}
            groups = list(dict.fromkeys(group_ids))
        elif role == "admin":
            admin_id = _find_group_id_by_name(con, "Administrators")
            if admin_id is not None:
                groups = [admin_id]
        final_role = "admin" if _group_set_is_admin(con, groups) else "user"
        cur = con.execute(
            "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, updated_at, "
            "password_changed_at) VALUES (?, ?, ?, ?, 'local', 1, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
            (username, email if has_email else None, password_hash_create(password), final_role),
        )
        new_id = int(cur.lastrowid)
        _replace_user_groups(con, new_id, groups)
        con.commit()
        user = _load_user_by_id(con, new_id)
        return 201, _user_to_response(user)
    finally:
        con.close()


def users_update(user_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    username = payload.get("username")
    username_present = username is not None
    if username_present and (not isinstance(username, str) or len(username) > 150):
        return 422, {"detail": "Invalid request"}
    password = payload.get("password")
    password_present = password is not None
    if password_present and (not isinstance(password, str) or len(password) > 256):
        return 422, {"detail": "Invalid request"}
    email = payload.get("email")
    email_present = email is not None
    if email_present and (not isinstance(email, str) or len(email) > 254):
        return 422, {"detail": "Invalid request"}
    role = payload.get("role")
    role_present = role is not None
    if role_present and not isinstance(role, str):
        return 422, {"detail": "Invalid request"}
    is_active = payload.get("is_active")
    is_active_present = is_active is not None
    if is_active_present and not isinstance(is_active, bool):
        return 422, {"detail": "Invalid request"}
    group_ids_raw = payload.get("group_ids")
    group_ids_present = group_ids_raw is not None
    if group_ids_present and (not isinstance(group_ids_raw, list) or not all(_is_int(v) for v in group_ids_raw)):
        return 422, {"detail": "Invalid request"}
    if password_present:
        problem = _password_complexity_error(password)
        if problem:
            return 422, {"detail": problem}

    con = db_connect()
    try:
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        if role_present and role not in ("admin", "user"):
            return 400, {"detail": "Role must be 'admin' or 'user'"}
        row = con.execute("SELECT email FROM users WHERE id = ?", (user_id,)).fetchone()
        has_email_now = row["email"] is not None
        current_email = row["email"] or ""

        have_new_groups = False
        new_groups: list[int] = []
        if group_ids_present:
            resolved = _resolve_group_ids(con, list(group_ids_raw))
            if resolved is None:
                return 400, {"detail": "One or more group IDs are invalid"}
            new_groups = resolved
            have_new_groups = True
        elif role_present:
            new_groups = [g["id"] for g in user["groups"] if g["name"] != "Administrators"]
            if role == "admin":
                admin_id = _find_group_id_by_name(con, "Administrators")
                if admin_id is not None:
                    new_groups.append(admin_id)
            have_new_groups = True

        stays_active = is_active if is_active_present else user["is_active"]
        stays_admin = _group_set_is_admin(con, new_groups) if have_new_groups else bool(user["is_admin"])
        if user["is_admin"] and user["is_active"] and not (stays_active and stays_admin):
            if not _other_active_admin(con, user_id):
                detail = "Cannot deactivate the last admin user" if not stays_active else "Cannot remove admin rights from the last admin user"
                return 400, {"detail": detail}

        new_username = user["username"]
        name_changed = False
        if username_present and username != user["username"]:
            if con.execute("SELECT 1 FROM users WHERE lower(username) = lower(?) AND id != ? LIMIT 1", (username, user_id)).fetchone():
                return 400, {"detail": "Username already exists"}
            _drop_pending_tokens(con, user["username"])
            new_username = username
            name_changed = True

        new_email = current_email
        email_final = has_email_now
        if email_present:
            if email == "":
                if has_email_now:
                    if _setting_bool(con, "advanced_auth_enabled", False):
                        return 400, {"detail": "Email is required when advanced authentication is enabled"}
                    email_final = False
            else:
                if con.execute("SELECT 1 FROM users WHERE email IS NOT NULL AND lower(email) = lower(?) AND id != ? LIMIT 1", (email, user_id)).fetchone():
                    return 400, {"detail": "Email already exists"}
                new_email = email
                email_final = True

        new_hash = user.get("password_hash")
        password_changed = False
        if password_present:
            if user["auth_source"] == "ldap":
                return 400, {"detail": "Cannot set password for LDAP users"}
            new_hash = password_hash_create(password)
            _drop_pending_tokens(con, user["username"])
            password_changed = True

        if is_active_present and user["is_active"] and not is_active:
            _drop_pending_tokens(con, user["username"])
            _drop_api_keys_tokens_for_owner(con, user_id)

        final_role = user["role"]
        if have_new_groups:
            final_role = "admin" if _group_set_is_admin(con, new_groups) else "user"
        con.execute(
            "UPDATE users SET username = ?, email = ?, password_hash = ?, role = ?, is_active = ?, updated_at = CURRENT_TIMESTAMP, "
            "password_changed_at = CASE WHEN ? THEN CURRENT_TIMESTAMP ELSE password_changed_at END WHERE id = ?",
            (new_username, new_email if email_final else None, new_hash, final_role,
             1 if (is_active if is_active_present else user["is_active"]) else 0,
             1 if (name_changed or password_changed) else 0, user_id),
        )
        if have_new_groups:
            _replace_user_groups(con, user_id, new_groups)
        con.commit()
        fresh = _load_user_by_id(con, user_id)
        return 200, _user_to_response(fresh)
    finally:
        con.close()


def users_delete(caller: dict, user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        if user["is_admin"] and not _other_admin_for_delete(con, user_id):
            return 400, {"detail": "Cannot delete the last admin user"}
        if caller and caller.get("has_user") and caller.get("user_id") == user_id:
            return 400, {"detail": "Cannot delete your own account"}
        key_ids = [int(r["id"]) for r in con.execute("SELECT id FROM api_keys WHERE user_id = ?", (user_id,)).fetchall()]
        for key_id in key_ids:
            _drop_api_key_tokens(con, key_id)
        con.execute("DELETE FROM api_keys WHERE user_id = ?", (user_id,))
        _drop_pending_tokens(con, user["username"])
        con.execute("DELETE FROM user_groups WHERE user_id = ?", (user_id,))
        con.execute("DELETE FROM users WHERE id = ?", (user_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def users_change_password(authorization: str | None, payload: object) -> tuple[int, object, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    token = _extract_bearer(authorization)
    if not token:
        return 401, {"detail": "Authentication required to change password"}, False
    if token.startswith("bb_"):
        return 401, {"detail": "Could not validate credentials"}, True
    claims = jwt_decode_verify(token)
    if claims is None or _now() >= claims["exp"]:
        return 401, {"detail": "Could not validate credentials"}, True
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1", (claims["jti"],)).fetchone():
            return 401, {"detail": "Could not validate credentials"}, True
        user = _load_user(con, "username", claims["sub"])
        if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
            return 401, {"detail": "Could not validate credentials"}, True
        if not isinstance(payload, dict):
            return 422, {"detail": "Invalid request"}, False
        current_password = payload.get("current_password")
        new_password = payload.get("new_password")
        if not isinstance(current_password, str) or not isinstance(new_password, str) or len(current_password) > 256 or len(new_password) > 256:
            return 422, {"detail": "Invalid request"}, False
        if len(new_password) < 8:
            return 422, {"detail": "String should have at least 8 characters"}, False
        problem = _password_complexity_error(new_password)
        if problem:
            return 422, {"detail": problem}, False
        if user["auth_source"] == "ldap":
            return 400, {"detail": "Cannot change password for LDAP users - passwords are managed by the LDAP server"}, False
        has_hash = con.execute("SELECT password_hash FROM users WHERE id = ?", (user["id"],)).fetchone()["password_hash"]
        if not has_hash:
            return 400, {"detail": "Account has no local password set"}, False
        bucket = user["username"].lower()
        if _rate_limited(con, bucket, "password_change", 5):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False
        if not password_hash_verify(current_password, has_hash):
            _record_rate_limit(con, bucket, "password_change")
            return 400, {"detail": "Current password is incorrect"}, False
        con.execute(
            "UPDATE users SET password_hash = ?, password_changed_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (password_hash_create(new_password), user["id"]),
        )
        _drop_pending_tokens(con, user["username"])
        con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = 'password_change'", (bucket,))
        con.execute(
            "INSERT OR IGNORE INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
            "VALUES (?, 'revoked_jti', ?, ?, CURRENT_TIMESTAMP)",
            (claims["jti"], user["username"], _utc_from_epoch(claims["exp"])),
        )
        con.commit()
        return 200, {"message": "Password changed successfully"}, False
    finally:
        con.close()


# -- Groups -------------------------------------------------------------------

def _load_group(con: sqlite3.Connection, group_id: int) -> dict | None:
    row = con.execute(
        "SELECT id, name, description, permissions, is_system, restrict_printers, restrict_filaments, "
        "filament_rule_mode, filament_rules, created_at, updated_at FROM groups WHERE id = ? LIMIT 1",
        (group_id,),
    ).fetchone()
    if row is None:
        return None
    permissions: list[str] = []
    if row["permissions"]:
        try:
            parsed = json.loads(row["permissions"])
            if isinstance(parsed, list):
                permissions = [p for p in parsed if isinstance(p, str)]
        except json.JSONDecodeError:
            permissions = []
    rules: list = []
    if row["filament_rules"]:
        try:
            parsed_rules = json.loads(row["filament_rules"])
            if isinstance(parsed_rules, list):
                rules = parsed_rules
        except json.JSONDecodeError:
            rules = []
    printers = [int(r[0]) for r in con.execute("SELECT printer_id FROM group_printers WHERE group_id = ? ORDER BY printer_id", (group_id,)).fetchall()]
    locations = [r[0] for r in con.execute("SELECT location FROM group_locations WHERE group_id = ? ORDER BY location", (group_id,)).fetchall()]
    user_count = int(con.execute("SELECT count(*) FROM user_groups WHERE group_id = ?", (group_id,)).fetchone()[0])
    return {
        "id": int(row["id"]),
        "name": row["name"],
        "description": row["description"],
        "permissions": permissions,
        "is_system": bool(row["is_system"]),
        "restrict_printers": bool(row["restrict_printers"]),
        "restrict_filaments": bool(row["restrict_filaments"]),
        "filament_rule_mode": row["filament_rule_mode"] or "block",
        "filament_rules": rules,
        "created_at": row["created_at"],
        "updated_at": row["updated_at"],
        "printer_ids": printers,
        "locations": locations,
        "user_count": user_count,
    }


def _group_to_response(con: sqlite3.Connection, group: dict, include_users: bool = False) -> dict:
    out: dict[str, object] = {
        "id": group["id"],
        "name": group["name"],
        "description": group["description"],
        "permissions": group["permissions"],
        "is_system": group["is_system"],
        "restrict_printers": group["restrict_printers"],
        "printer_ids": group["printer_ids"],
        "locations": group["locations"],
        "restrict_filaments": group["restrict_filaments"],
        "filament_rule_mode": group["filament_rule_mode"],
        "filament_rules": group["filament_rules"],
        "user_count": group["user_count"],
        "created_at": _iso(group["created_at"]),
        "updated_at": _iso(group["updated_at"]),
    }
    if include_users:
        out["users"] = [
            {"id": int(r["id"]), "username": r["username"], "is_active": bool(r["is_active"])}
            for r in con.execute(
                "SELECT u.id, u.username, u.is_active FROM users u JOIN user_groups ug ON ug.user_id = u.id "
                "WHERE ug.group_id = ? ORDER BY u.username",
                (group["id"],),
            ).fetchall()
        ]
    return out


def _clean_filament_rules(rules: object) -> list[dict] | None:
    if rules is None:
        return []
    if not isinstance(rules, list):
        return None
    cleaned: list[dict] = []
    seen: set[tuple[str, str]] = set()
    for item in rules:
        if not isinstance(item, dict):
            return None
        match, value = item.get("match"), item.get("value")
        if match not in ("material", "filament_id") or not isinstance(value, str):
            return None
        value = value.strip()
        if not value or len(value) > 64:
            return None
        if (match, value) in seen:
            continue
        seen.add((match, value))
        cleaned.append({"match": match, "value": value})
    return cleaned


def _clean_locations(locations: list[str]) -> list[str] | None:
    cleaned: set[str] = set()
    for raw in locations:
        loc = raw.strip()
        if not loc:
            continue
        if len(loc) > 100:
            return None
        cleaned.add(loc)
    return sorted(cleaned)


def _replace_group_locations(con: sqlite3.Connection, group_id: int, locations: list[str]) -> None:
    con.execute("DELETE FROM group_locations WHERE group_id = ?", (group_id,))
    for loc in locations:
        con.execute("INSERT OR IGNORE INTO group_locations (group_id, location) VALUES (?, ?)", (group_id, loc))


def groups_permissions() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    catalog = permissions_catalog()
    return 200, {"categories": catalog["categories"], "all_permissions": catalog["all_permissions"]}


def groups_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        ids = [int(r["id"]) for r in con.execute("SELECT id FROM groups ORDER BY name").fetchall()]
        out = []
        for gid in ids:
            group = _load_group(con, gid)
            if group is not None:
                out.append(_group_to_response(con, group))
        return 200, out
    finally:
        con.close()


def groups_get(group_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        return 200, _group_to_response(con, group, include_users=True)
    finally:
        con.close()


def groups_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str) or not name or len(name) > 100:
        return 422, {"detail": "Invalid request"}
    description = payload.get("description")
    if description is not None and (not isinstance(description, str) or len(description) > 500):
        return 422, {"detail": "Invalid request"}
    permissions_raw = payload.get("permissions")
    permissions: list[str] = []
    if permissions_raw is not None:
        if not isinstance(permissions_raw, list) or not all(isinstance(p, str) for p in permissions_raw):
            return 422, {"detail": "Invalid request"}
        permissions = list(permissions_raw)
        invalid = [p for p in permissions if not permission_is_valid(p)]
        if invalid:
            return 400, {"detail": "Invalid permissions: " + ", ".join(invalid)}
    restrict_printers = payload.get("restrict_printers", False)
    restrict_filaments = payload.get("restrict_filaments", False)
    if restrict_printers is None:
        restrict_printers = False
    if restrict_filaments is None:
        restrict_filaments = False
    if not isinstance(restrict_printers, bool) or not isinstance(restrict_filaments, bool):
        return 422, {"detail": "Invalid request"}
    printer_ids_raw = payload.get("printer_ids")
    if printer_ids_raw is not None and (not isinstance(printer_ids_raw, list) or not all(_is_int(v) for v in printer_ids_raw)):
        return 422, {"detail": "Invalid request"}
    locations_raw = payload.get("locations")
    if locations_raw is not None and (not isinstance(locations_raw, list) or not all(isinstance(v, str) for v in locations_raw)):
        return 422, {"detail": "Invalid request"}
    mode = payload.get("filament_rule_mode", "block")
    if mode is None:
        mode = "block"
    if mode not in ("allow", "block"):
        return 422, {"detail": "Invalid request"}
    rules = _clean_filament_rules(payload.get("filament_rules"))
    if rules is None:
        return 422, {"detail": "Invalid request"}
    if restrict_printers and name == "Administrators":
        return 400, {"detail": "Administrators always see every printer"}
    if restrict_filaments and name == "Administrators":
        return 400, {"detail": "Administrators can always use every filament"}
    printer_ids = list(printer_ids_raw) if printer_ids_raw is not None else []
    if printer_ids:
        return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in printer_ids)}
    clean_locs = _clean_locations(locations_raw) if locations_raw is not None else []
    if clean_locs is None:
        return 400, {"detail": "Location names are at most 100 characters"}

    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM groups WHERE name = ? LIMIT 1", (name,)).fetchone():
            return 400, {"detail": "Group name already exists"}
        cur = con.execute(
            "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, restrict_filaments, "
            "filament_rule_mode, filament_rules, created_at, updated_at) VALUES (?, ?, ?, 0, ?, ?, ?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
            (name, description, json.dumps(permissions, separators=(",", ":")), 1 if restrict_printers else 0,
             1 if restrict_filaments else 0, mode, json.dumps(rules, separators=(",", ":"))),
        )
        new_id = int(cur.lastrowid)
        if clean_locs:
            _replace_group_locations(con, new_id, clean_locs)
        con.commit()
        group = _load_group(con, new_id)
        return 201, _group_to_response(con, group)
    finally:
        con.close()


def groups_update(group_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        name = group["name"]
        if payload.get("name") is not None:
            raw_name = payload["name"]
            if not isinstance(raw_name, str) or not raw_name or len(raw_name) > 100:
                return 422, {"detail": "Invalid request"}
            if raw_name != group["name"]:
                if group["is_system"]:
                    return 400, {"detail": "Cannot rename system groups"}
                if con.execute("SELECT 1 FROM groups WHERE name = ? AND id != ? LIMIT 1", (raw_name, group_id)).fetchone():
                    return 400, {"detail": "Group name already exists"}
                name = raw_name
        description = group["description"]
        if payload.get("description") is not None:
            if not isinstance(payload["description"], str) or len(payload["description"]) > 500:
                return 422, {"detail": "Invalid request"}
            description = payload["description"]
        permissions = list(group["permissions"])
        if payload.get("permissions") is not None:
            if group["is_system"]:
                return 400, {"detail": "Cannot modify permissions of system groups"}
            raw_perms = payload["permissions"]
            if not isinstance(raw_perms, list) or not all(isinstance(p, str) for p in raw_perms):
                return 422, {"detail": "Invalid request"}
            invalid = [p for p in raw_perms if not permission_is_valid(p)]
            if invalid:
                return 400, {"detail": "Invalid permissions: " + ", ".join(invalid)}
            permissions = list(raw_perms)
        restrict_printers = group["restrict_printers"]
        restrict_filaments = group["restrict_filaments"]
        if payload.get("restrict_printers") is not None:
            if not isinstance(payload["restrict_printers"], bool):
                return 422, {"detail": "Invalid request"}
            want = payload["restrict_printers"]
            if want and name == "Administrators" and not restrict_printers:
                return 400, {"detail": "Administrators always see every printer"}
            restrict_printers = want
        if payload.get("restrict_filaments") is not None:
            if not isinstance(payload["restrict_filaments"], bool):
                return 422, {"detail": "Invalid request"}
            want = payload["restrict_filaments"]
            if want and name == "Administrators" and not group["restrict_filaments"]:
                return 400, {"detail": "Administrators can always use every filament"}
            restrict_filaments = want
        if payload.get("printer_ids") is not None:
            raw_ids = payload["printer_ids"]
            if not isinstance(raw_ids, list) or not all(_is_int(v) for v in raw_ids):
                return 422, {"detail": "Invalid request"}
            if raw_ids:
                return 400, {"detail": "Invalid printers: " + ", ".join(str(p) for p in raw_ids)}
        locations_update = None
        if payload.get("locations") is not None:
            raw_locs = payload["locations"]
            if not isinstance(raw_locs, list) or not all(isinstance(v, str) for v in raw_locs):
                return 422, {"detail": "Invalid request"}
            clean_locs = _clean_locations(raw_locs)
            if clean_locs is None:
                return 400, {"detail": "Location names are at most 100 characters"}
            locations_update = clean_locs
        mode = group["filament_rule_mode"]
        if payload.get("filament_rule_mode") is not None:
            if payload["filament_rule_mode"] not in ("allow", "block"):
                return 422, {"detail": "Invalid request"}
            mode = payload["filament_rule_mode"]
        rules = group["filament_rules"]
        if payload.get("filament_rules") is not None:
            cleaned_rules = _clean_filament_rules(payload["filament_rules"])
            if cleaned_rules is None:
                return 422, {"detail": "Invalid request"}
            rules = cleaned_rules

        con.execute(
            "UPDATE groups SET name = ?, description = ?, permissions = ?, restrict_printers = ?, restrict_filaments = ?, "
            "filament_rule_mode = ?, filament_rules = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (name, description, json.dumps(permissions, separators=(",", ":")), 1 if restrict_printers else 0,
             1 if restrict_filaments else 0, mode, json.dumps(rules, separators=(",", ":")), group_id),
        )
        if locations_update is not None:
            _replace_group_locations(con, group_id, locations_update)
        con.commit()
        fresh = _load_group(con, group_id)
        return 200, _group_to_response(con, fresh)
    finally:
        con.close()


def groups_delete(group_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        if group["is_system"]:
            return 400, {"detail": "Cannot delete system groups"}
        con.execute("DELETE FROM group_printers WHERE group_id = ?", (group_id,))
        con.execute("DELETE FROM group_locations WHERE group_id = ?", (group_id,))
        con.execute("DELETE FROM user_groups WHERE group_id = ?", (group_id,))
        con.execute("DELETE FROM groups WHERE id = ?", (group_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def groups_add_user(group_id: int, user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        if _load_user_by_id(con, user_id) is None:
            return 404, {"detail": "User not found"}
        if _is_group_member(con, group_id, user_id):
            return 400, {"detail": "User is already in this group"}
        con.execute("INSERT OR IGNORE INTO user_groups (user_id, group_id) VALUES (?, ?)", (user_id, group_id))
        if group["name"] == "Administrators":
            con.execute("UPDATE users SET role = 'admin', updated_at = CURRENT_TIMESTAMP WHERE id = ?", (user_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def groups_remove_user(group_id: int, user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        group = _load_group(con, group_id)
        if group is None:
            return 404, {"detail": "Group not found"}
        user = _load_user_by_id(con, user_id)
        if user is None:
            return 404, {"detail": "User not found"}
        if not _is_group_member(con, group_id, user_id):
            return 400, {"detail": "User is not in this group"}
        if group["name"] == "Administrators" and user["is_active"] and not _other_active_admin(con, user_id):
            return 400, {"detail": "Cannot remove admin rights from the last admin user"}
        con.execute("DELETE FROM user_groups WHERE user_id = ? AND group_id = ?", (user_id, group_id))
        if group["name"] == "Administrators":
            con.execute("UPDATE users SET role = 'user', updated_at = CURRENT_TIMESTAMP WHERE id = ?", (user_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


# -- Permission gate (mirrors upstream RequirePermissionIfAuthEnabled etc.) ----

def _auth_failure(code: int, detail: str, www: bool = False) -> dict:
    return {"allowed": False, "caller": None, "status": code, "detail": detail, "www": www}


def _api_key_permission_failure(key: dict, owner: dict | None, perm: str) -> str:
    flags = permissions_catalog()["api_key_scopes"].get(perm)
    if not flags:
        return "API keys cannot be used for administrative operations"
    missing = [flag for flag in flags if not bool(key.get(flag))]
    if missing:
        return "API key does not have " + " and ".join(f"'{flag}'" for flag in missing) + " permission"
    if owner is not None and not _has_permission(owner, perm):
        return f"API key owner does not have '{perm}' permission"
    return ""


def authorize(authorization: str | None, x_api_key: str | None, permissions: tuple[str, ...] = (),
              require_any: bool = False, require_admin: bool = False) -> dict:
    caller = {
        "auth_enabled": False, "via_api_key": False, "via_jwt": False, "has_user": False,
        "user_id": 0, "username": "", "is_admin": False,
    }
    if not STATE.get("sd_mounted"):
        return _auth_failure(503, STORAGE_NOT_READY)
    con = db_connect()
    try:
        auth_enabled = _is_auth_enabled(con)
        caller["auth_enabled"] = auth_enabled
        if not auth_enabled:
            return {"allowed": True, "caller": caller, "status": 200, "detail": "", "www": False}

        key: dict | None = None
        owner: dict | None = None
        via_key = False
        if x_api_key:
            ks, key, owner = api_key_authenticate(x_api_key)
            if ks == "ok":
                via_key = True
            elif ks == "owner_inactive":
                return _auth_failure(403, "API key owner is deactivated or no longer exists")
        user: dict | None = None
        if not via_key:
            token = _extract_bearer(authorization)
            if not token:
                return _auth_failure(401, "Authentication required", True)
            if token.startswith("bb_"):
                ks, key, owner = api_key_authenticate(token)
                if ks == "ok":
                    via_key = True
                elif ks == "owner_inactive":
                    return _auth_failure(403, "API key owner is deactivated or no longer exists")
                else:
                    return _auth_failure(401, "Invalid API key", True)
            else:
                claims = jwt_decode_verify(token)
                if claims is None or _now() >= claims["exp"]:
                    return _auth_failure(401, "Could not validate credentials", True)
                if con.execute("SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1", (claims["jti"],)).fetchone():
                    return _auth_failure(401, "Could not validate credentials", True)
                user = _load_user(con, "username", claims["sub"])
                if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
                    return _auth_failure(401, "Could not validate credentials", True)

        allowed = {"allowed": True, "caller": caller, "status": 200, "detail": "", "www": False}
        if via_key:
            assert key is not None
            caller["via_api_key"] = True
            if owner is not None:
                caller.update(has_user=True, user_id=owner["id"], username=owner["username"], is_admin=False)
            else:
                caller.update(username=f"api-key:{key['key_prefix']}", is_admin=False)
            if require_admin:
                return _auth_failure(403, "Admin operations require a user role; API keys cannot be admins")
            if permissions:
                last_failure = "API keys cannot be used for unspecified permissions"
                for perm in permissions:
                    failure = _api_key_permission_failure(key, owner, perm)
                    if not failure:
                        if require_any:
                            return allowed
                        continue
                    if not require_any:
                        return _auth_failure(403, failure)
                    last_failure = failure
                if require_any:
                    return _auth_failure(403, last_failure)
            return allowed

        assert user is not None
        caller.update(via_jwt=True, has_user=True, user_id=user["id"], username=user["username"], is_admin=bool(user["is_admin"]))
        if require_admin and not caller["is_admin"]:
            return _auth_failure(403, "Requires admin role")
        if permissions:
            if require_any:
                if any(_has_permission(user, perm) for perm in permissions):
                    return allowed
            elif all(_has_permission(user, perm) for perm in permissions):
                return allowed
            return _auth_failure(403, "Missing required permissions: " + ", ".join(permissions))
        return allowed
    finally:
        con.close()


# ---- QR Code encoder for TOTP provisioning URIs (mirrors bam_qr.cpp) -------
# Byte mode, ECC level M, versions 1..12 (up to 287 bytes). Rendering matches
# upstream qrcode.QRCode(box_size=6, border=2): 6 px per module, 2-module
# quiet zone, 8-bit grayscale PNG; the matrix algorithm is byte-for-byte
# identical to python-qrcode 8.3.1 for the same version and mask.

_QR_VERSION_PARAMS = {
    1: (26, 10, ((1, 16),)),
    2: (44, 16, ((1, 28),)),
    3: (70, 26, ((1, 44),)),
    4: (100, 18, ((2, 32),)),
    5: (134, 24, ((2, 43),)),
    6: (172, 16, ((4, 27),)),
    7: (196, 18, ((4, 31),)),
    8: (242, 22, ((2, 38), (2, 39))),
    9: (292, 22, ((3, 36), (2, 37))),
    10: (346, 26, ((4, 43), (1, 44))),
    11: (404, 30, ((1, 50), (4, 51))),
    12: (466, 22, ((6, 36), (2, 37))),
}
QR_MAX_VERSION = 12


def _qr_gf_mul(x: int, y: int) -> int:
    z = 0
    for i in range(7, -1, -1):
        z = (z << 1) ^ ((z >> 7) * 0x11D)
        z ^= ((y >> i) & 1) * x
    return z


def _qr_rs_divisor(degree: int) -> list[int]:
    result = [0] * (degree - 1) + [1]
    root = 1
    for _ in range(degree):
        for j in range(len(result)):
            result[j] = _qr_gf_mul(result[j], root)
            if j + 1 < len(result):
                result[j] ^= result[j + 1]
        root = _qr_gf_mul(root, 0x02)
    return result


def _qr_rs_remainder(data: list[int], divisor: list[int]) -> list[int]:
    result = [0] * len(divisor)
    for b in data:
        factor = b ^ result[0]
        del result[0]
        result.append(0)
        for i, coef in enumerate(divisor):
            result[i] ^= _qr_gf_mul(coef, factor)
    return result


def _qr_encode_data(payload: bytes, version: int) -> list[int]:
    _total, ec_len, groups = _QR_VERSION_PARAMS[version]
    total_data = sum(count * data_len for count, data_len in groups)
    capacity_bits = total_data * 8
    bits: list[int] = []

    def append_bits(value: int, length: int) -> None:
        for i in range(length - 1, -1, -1):
            bits.append((value >> i) & 1)

    append_bits(0b0100, 4)  # byte mode
    append_bits(len(payload), 8 if version <= 9 else 16)
    for byte in payload:
        append_bits(byte, 8)
    append_bits(0, min(4, capacity_bits - len(bits)))
    while len(bits) % 8:
        bits.append(0)
    codewords: list[int] = []
    for i in range(0, len(bits), 8):
        value = 0
        for bit in bits[i:i + 8]:
            value = (value << 1) | bit
        codewords.append(value)
    pad = 0xEC
    while len(codewords) < total_data:
        codewords.append(pad)
        pad ^= 0xEC ^ 0x11
    divisor = _qr_rs_divisor(ec_len)
    blocks: list[tuple[list[int], list[int]]] = []
    offset = 0
    for count, data_len in groups:
        for _ in range(count):
            block = codewords[offset:offset + data_len]
            offset += data_len
            blocks.append((block, _qr_rs_remainder(block, divisor)))
    result: list[int] = []
    max_data = max(len(block) for block, _ in blocks)
    for i in range(max_data):
        for block, _ in blocks:
            if i < len(block):
                result.append(block[i])
    for i in range(ec_len):
        for _, ecc in blocks:
            result.append(ecc[i])
    return result


def _qr_choose_version(nbytes: int) -> int | None:
    for version in sorted(_QR_VERSION_PARAMS):
        _total, _ec, groups = _QR_VERSION_PARAMS[version]
        total_data = sum(count * data_len for count, data_len in groups)
        overhead_bits = 4 + (8 if version <= 9 else 16)
        if overhead_bits + nbytes * 8 <= total_data * 8:
            return version
    return None


class _QrMatrix:
    def __init__(self, version: int) -> None:
        self.version = version
        self.size = 17 + 4 * version
        self.modules = [[False] * self.size for _ in range(self.size)]
        self.is_function = [[False] * self.size for _ in range(self.size)]

    def set_function(self, x: int, y: int, dark: bool) -> None:
        if 0 <= x < self.size and 0 <= y < self.size:
            self.modules[y][x] = dark
            self.is_function[y][x] = True

    def draw_finder(self, cx: int, cy: int) -> None:
        for dy in range(-4, 5):
            for dx in range(-4, 5):
                dist = max(abs(dx), abs(dy))
                self.set_function(cx + dx, cy + dy, dist != 2 and dist != 4)

    def draw_alignment(self, cx: int, cy: int) -> None:
        for dy in range(-2, 3):
            for dx in range(-2, 3):
                dist = max(abs(dx), abs(dy))
                self.set_function(cx + dx, cy + dy, dist != 1)

    def alignment_positions(self) -> list[int]:
        version = self.version
        if version == 1:
            return []
        num = version // 7 + 2
        step = 26 if version == 32 else ((version * 4 + num * 2 + 1) // (num * 2 - 2)) * 2
        result = [6]
        pos = self.size - 7
        for _ in range(num - 1):
            result.insert(1, pos)
            pos -= step
        return result

    def draw_format_bits(self, mask: int) -> None:
        data = mask  # ECC level M has format indicator bits 00
        rem = data
        for _ in range(10):
            rem = (rem << 1) ^ ((rem >> 9) * 0x537)
        bits = ((data << 10) | rem) ^ 0x5412
        get_bit = lambda i: ((bits >> i) & 1) != 0
        size = self.size
        for i in range(0, 6):
            self.set_function(8, i, get_bit(i))
        self.set_function(8, 7, get_bit(6))
        self.set_function(8, 8, get_bit(7))
        self.set_function(7, 8, get_bit(8))
        for i in range(9, 15):
            self.set_function(14 - i, 8, get_bit(i))
        for i in range(0, 8):
            self.set_function(size - 1 - i, 8, get_bit(i))
        for i in range(8, 15):
            self.set_function(8, size - 15 + i, get_bit(i))
        self.set_function(8, size - 8, True)

    def draw_version_info(self) -> None:
        version = self.version
        if version < 7:
            return
        rem = version
        for _ in range(12):
            rem = (rem << 1) ^ ((rem >> 11) * 0x1F25)
        bits = (version << 12) | rem
        for i in range(18):
            dark = ((bits >> i) & 1) != 0
            a = self.size - 11 + i % 3
            b = i // 3
            self.set_function(a, b, dark)
            self.set_function(b, a, dark)

    def draw_function_patterns(self) -> None:
        for i in range(self.size):
            self.set_function(6, i, i % 2 == 0)
            self.set_function(i, 6, i % 2 == 0)
        self.draw_finder(3, 3)
        self.draw_finder(self.size - 4, 3)
        self.draw_finder(3, self.size - 4)
        positions = self.alignment_positions()
        n = len(positions)
        for i, cy in enumerate(positions):
            for j, cx in enumerate(positions):
                if (i == 0 and j == 0) or (i == 0 and j == n - 1) or (i == n - 1 and j == 0):
                    continue
                self.draw_alignment(cx, cy)
        self.draw_version_info()
        self.draw_format_bits(0)

    def draw_codewords(self, data: list[int]) -> None:
        size = self.size
        total_bits = len(data) * 8
        bit_index = 0
        right = size - 1
        while right >= 1:
            if right == 6:
                right = 5
            for vert in range(size):
                for j in range(2):
                    x = right - j
                    upward = ((right + 1) & 2) == 0
                    y = size - 1 - vert if upward else vert
                    if self.is_function[y][x]:
                        continue
                    dark = False
                    if bit_index < total_bits:
                        dark = ((data[bit_index >> 3] >> (7 - (bit_index & 7))) & 1) != 0
                        bit_index += 1
                    self.modules[y][x] = dark
            right -= 2

    def apply_mask(self, mask: int) -> None:
        for y in range(self.size):
            for x in range(self.size):
                if self.is_function[y][x]:
                    continue
                if mask == 0:
                    invert = (x + y) % 2 == 0
                elif mask == 1:
                    invert = y % 2 == 0
                elif mask == 2:
                    invert = x % 3 == 0
                elif mask == 3:
                    invert = (x + y) % 3 == 0
                elif mask == 4:
                    invert = (x // 3 + y // 2) % 2 == 0
                elif mask == 5:
                    invert = (x * y) % 2 + (x * y) % 3 == 0
                elif mask == 6:
                    invert = ((x * y) % 2 + (x * y) % 3) % 2 == 0
                else:
                    invert = ((x + y) % 2 + (x * y) % 3) % 2 == 0
                if invert:
                    self.modules[y][x] = not self.modules[y][x]

    def penalty(self) -> int:
        size = self.size
        modules = self.modules
        result = 0
        for y in range(size):
            run_color = False
            run_len = 0
            for x in range(size):
                if x == 0 or modules[y][x] != run_color:
                    run_color = modules[y][x]
                    run_len = 1
                else:
                    run_len += 1
                if run_len == 5:
                    result += 3
                elif run_len > 5:
                    result += 1
        for x in range(size):
            run_color = False
            run_len = 0
            for y in range(size):
                if y == 0 or modules[y][x] != run_color:
                    run_color = modules[y][x]
                    run_len = 1
                else:
                    run_len += 1
                if run_len == 5:
                    result += 3
                elif run_len > 5:
                    result += 1
        for y in range(size - 1):
            for x in range(size - 1):
                c = modules[y][x]
                if c == modules[y][x + 1] == modules[y + 1][x] == modules[y + 1][x + 1]:
                    result += 3
        pat_a = [True, False, True, True, True, False, True, False, False, False, False]
        pat_b = [False, False, False, False, True, False, True, True, True, False, True]
        for y in range(size):
            row = modules[y]
            for x in range(size - 10):
                window = row[x:x + 11]
                if window == pat_a or window == pat_b:
                    result += 40
        for x in range(size):
            col = [modules[y][x] for y in range(size)]
            for y in range(size - 10):
                window = col[y:y + 11]
                if window == pat_a or window == pat_b:
                    result += 40
        dark = sum(1 for row in modules for cell in row if cell)
        total = size * size
        k = (abs(dark * 20 - total * 10) + total - 1) // total
        return result + k * 10


def qr_matrix_for_mask(text: str, mask: int, version: int) -> _QrMatrix:
    matrix = _QrMatrix(version)
    matrix.draw_function_patterns()
    matrix.draw_codewords(_qr_encode_data(text.encode("utf-8"), version))
    matrix.apply_mask(mask)
    matrix.draw_format_bits(mask)
    return matrix


def qr_encode_modules(text: str) -> tuple[int, list[list[bool]]] | None:
    """Returns (version, modules) for the lowest-penalty mask, or None when too long."""
    version = _qr_choose_version(len(text.encode("utf-8")))
    if version is None:
        return None
    best_mask: _QrMatrix | None = None
    best_penalty: int | None = None
    for mask in range(8):
        matrix = qr_matrix_for_mask(text, mask, version)
        p = matrix.penalty()
        if best_penalty is None or p < best_penalty:
            best_penalty = p
            best_mask = matrix
    assert best_mask is not None
    return version, best_mask.modules


def qr_png_bytes(modules: list[list[bool]], box: int = 6, border: int = 2) -> bytes:
    """8-bit grayscale PNG (0 = dark, 255 = light), filter 0 rows, zlib IDAT."""
    n = len(modules)
    dim = (n + 2 * border) * box
    white_row = bytes([0]) + bytes([255]) * dim
    rows = [white_row] * (border * box)
    for row in modules:
        seq = bytes([0]) + b"".join(
            (bytes([0]) * box if dark else bytes([255]) * box)
            for dark in ([False] * border + list(row) + [False] * border)
        )
        rows.extend([seq] * box)
    rows.extend([white_row] * (border * box))
    raw = b"".join(rows)

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", dim, dim, 8, 0, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


def _resample_axis(vals: list[float], dst: int) -> list[float]:
    src = len(vals)
    scale = src / dst
    out: list[float] = []
    if scale <= 1.0:
        for d in range(dst):
            c = min(max((d + 0.5) * scale - 0.5, 0.0), src - 1.0)
            i0 = int(c)
            i1 = min(i0 + 1, src - 1)
            t = c - i0
            out.append(vals[i0] * (1.0 - t) + vals[i1] * t)
        return out
    for d in range(dst):
        start, end = d * scale, (d + 1) * scale
        total = 0.0
        for j in range(int(start), min(int(math.ceil(end)), src)):
            overlap = min(end, j + 1.0) - max(start, float(j))
            if overlap > 0:
                total += vals[j] * overlap
        out.append(total / scale)
    return out


def qr_sized_png(text: str, box: int, border: int, target_dim: int) -> bytes | None:
    """QR PNG for archive links: box/border like python-qrcode, resized with the
    same area/bilinear filter as components/bam_auth/bam_qr.cpp (upstream keeps
    natural size for the default query size=200)."""
    encoded = qr_encode_modules(text)
    if not encoded:
        return None
    _, modules = encoded
    if target_dim <= 0:
        return qr_png_bytes(modules, box, border)
    if target_dim == (len(modules) + 2 * border) * box:
        return qr_png_bytes(modules, box, border)
    base: list[list[float]] = []
    white = [255.0] * ((len(modules) + 2 * border) * box)
    for _ in range(border * box):
        base.append(list(white))
    for row in modules:
        line: list[float] = []
        for dark in ([False] * border + list(row) + [False] * border):
            line.extend([0.0 if dark else 255.0] * box)
        for _ in range(box):
            base.append(list(line))
    for _ in range(border * box):
        base.append(list(white))
    horiz = [_resample_axis(row, target_dim) for row in base]
    vertical: list[list[float]] = [[0.0] * target_dim for _ in range(target_dim)]
    for x in range(target_dim):
        col = _resample_axis([horiz[r][x] for r in range(len(horiz))], target_dim)
        for y in range(target_dim):
            vertical[y][x] = col[y]
    pixels: list[bytes] = []
    for y in range(target_dim):
        row = []
        for x in range(target_dim):
            v = int(math.floor(vertical[y][x] + 0.5))
            row.append(max(0, min(255, v)))
        pixels.append(bytes(row))
    dim = target_dim

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + row for row in pixels)
    ihdr = struct.pack(">IIBBBBB", dim, dim, 8, 0, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


# ---- Phase-1d: TOTP 2FA (mirrors components/bam_auth/bam_auth_totp.cpp) ----

TWO_FA_EVENT = "2fa_attempt"
MAX_TWO_FA_ATTEMPTS = 5
_B32_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567"
_BACKUP_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
_ALLOWED_EFFECT_TYPES = frozenset({
    "sparkle", "wood", "marble", "glow", "matte", "silk", "galaxy", "rainbow", "metal", "translucent",
    "gradient", "dual-color", "tri-color", "multicolor",
})


def _b32_encode(data: bytes) -> str:
    out: list[str] = []
    acc = 0
    bits = 0
    for byte in data:
        acc = (acc << 8) | byte
        bits += 8
        while bits >= 5:
            bits -= 5
            out.append(_B32_ALPHABET[(acc >> bits) & 0x1F])
    if bits > 0:
        out.append(_B32_ALPHABET[(acc << (5 - bits)) & 0x1F])
    return "".join(out)


def _b32_decode(text: str) -> bytes | None:
    acc = 0
    bits = 0
    out = bytearray()
    for ch in text:
        if ch in "= -":
            continue
        idx = _B32_ALPHABET.find(ch.upper())
        if idx < 0:
            return None
        acc = (acc << 5) | idx
        bits += 5
        if bits >= 8:
            bits -= 8
            out.append((acc >> bits) & 0xFF)
    return bytes(out) if out else None


def totp_generate_secret() -> str:
    return _b32_encode(secrets.token_bytes(20))


def totp_code_for_counter(secret_b32: str, counter: int) -> str | None:
    if counter < 0:
        return None
    key = _b32_decode(secret_b32)
    if not key:
        return None
    mac = hmac.new(key, struct.pack(">Q", counter), hashlib.sha1).digest()
    offset = mac[19] & 0x0F
    value = ((mac[offset] & 0x7F) << 24) | (mac[offset + 1] << 16) | (mac[offset + 2] << 8) | mac[offset + 3]
    return f"{value % 1_000_000:06d}"


def totp_match_counter(secret_b32: str, code: object, now: int | None = None) -> int | None:
    if not isinstance(code, str) or len(code) != 6 or not code.isdigit():
        return None
    current = (_now() if now is None else now) // 30
    for counter in (current, current - 1, current + 1):
        if counter < 0:
            continue
        expected = totp_code_for_counter(secret_b32, counter)
        if expected is not None and hmac.compare_digest(code, expected):
            return counter
    return None


def _generate_backup_codes() -> tuple[list[str], list[str]]:
    plain = ["".join(secrets.choice(_BACKUP_ALPHABET) for _ in range(8)) for _ in range(10)]
    return plain, [password_hash_create(code) for code in plain]


def _totp_row(con: sqlite3.Connection, user_id: int) -> dict | None:
    row = con.execute(
        "SELECT secret, is_enabled, backup_codes_json, last_totp_counter FROM user_totp WHERE user_id = ?",
        (user_id,),
    ).fetchone()
    if row is None:
        return None
    hashes: list[str] = []
    if row["backup_codes_json"]:
        try:
            parsed = json.loads(row["backup_codes_json"])
            if isinstance(parsed, list):
                hashes = [h for h in parsed if isinstance(h, str)]
        except json.JSONDecodeError:
            hashes = []
    return {
        "secret": row["secret"],
        "enabled": bool(row["is_enabled"]),
        "hashes": hashes,
        "counter": None if row["last_totp_counter"] is None else int(row["last_totp_counter"]),
    }


def _store_totp(con: sqlite3.Connection, user_id: int, row: dict) -> None:
    con.execute(
        "INSERT INTO user_totp (user_id, secret, is_enabled, backup_codes_json, last_totp_counter, created_at, "
        "updated_at) VALUES (?, ?, ?, ?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
        "ON CONFLICT(user_id) DO UPDATE SET secret=excluded.secret, is_enabled=excluded.is_enabled, "
        "backup_codes_json=excluded.backup_codes_json, last_totp_counter=excluded.last_totp_counter, "
        "updated_at=CURRENT_TIMESTAMP",
        (user_id, row["secret"], 1 if row["enabled"] else 0,
         json.dumps(row["hashes"], separators=(",", ":")), row["counter"]),
    )


def _clear_two_fa_events(con: sqlite3.Connection, bucket: str) -> None:
    con.execute("DELETE FROM auth_rate_limit_events WHERE username = ? AND event_type = ?", (bucket, TWO_FA_EVENT))


def _require_jwt_user(authorization: str | None):
    """Returns (user, error(status, detail, www)). JWT only, like upstream."""
    token = _extract_bearer(authorization)
    if not token:
        return None, (401, "Authentication required", True)
    if token.startswith("bb_"):
        return None, (401, "Could not validate credentials", True)
    claims = jwt_decode_verify(token)
    if claims is None or _now() >= claims["exp"]:
        return None, (401, "Could not validate credentials", True)
    con = db_connect()
    try:
        if con.execute(
            "SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'revoked_jti' LIMIT 1",
            (claims["jti"],),
        ).fetchone():
            return None, (401, "Could not validate credentials", True)
        user = _load_user(con, "username", claims["sub"])
        if user is None or not user["is_active"] or not _token_is_fresh(claims["iat"], user):
            return None, (401, "Could not validate credentials", True)
        return user, None
    finally:
        con.close()


def _2fa_err(err: tuple[int, str, bool]) -> tuple[int, dict, bool]:
    return err[0], {"detail": err[1]}, err[2]


def auth_2fa_status(authorization: str | None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    user, err = _require_jwt_user(authorization)
    if err:
        return _2fa_err(err)
    con = db_connect()
    try:
        row = _totp_row(con, user["id"])
        return 200, {
            "totp_enabled": bool(row and row["enabled"]),
            "email_otp_enabled": False,
            "backup_codes_remaining": len(row["hashes"]) if row else 0,
        }, False
    finally:
        con.close()


def auth_2fa_totp_setup(authorization: str | None, payload: object) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    user, err = _require_jwt_user(authorization)
    if err:
        return _2fa_err(err)
    if payload is not None and not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}, False
    supplied = ""
    if isinstance(payload, dict) and payload.get("code") is not None:
        if not isinstance(payload["code"], str) or len(payload["code"]) > 8:
            return 422, {"detail": "Invalid request"}, False
        supplied = payload["code"].strip()
    bucket = user["username"].lower()
    con = db_connect()
    try:
        if not _is_auth_enabled(con):
            return 400, {"detail": "Authentication is not enabled"}, False
        existing = _totp_row(con, user["id"])
        keep_counter: int | None = None
        if existing and existing["enabled"]:
            if _rate_limited(con, bucket, TWO_FA_EVENT, MAX_TWO_FA_ATTEMPTS):
                return 429, {"detail": "Too many failed attempts. Please try again later."}, False
            counter = totp_match_counter(existing["secret"], supplied)
            if counter is None:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 400, {"detail": "Current TOTP code required to replace an active authenticator"}, False
            if existing["counter"] is not None and counter <= existing["counter"]:
                return 400, {"detail": "TOTP code already used"}, False
            _clear_two_fa_events(con, bucket)
            con.commit()
            keep_counter = counter
        secret = totp_generate_secret()
        _store_totp(con, user["id"], {"secret": secret, "enabled": False, "hashes": [], "counter": keep_counter})
        con.commit()
        uri = "otpauth://totp/" + quote("Bambuddy:" + user["username"], safe="") + "?secret=" + secret + "&issuer=Bambuddy"
        qr_b64 = ""
        encoded = qr_encode_modules(uri)
        if encoded is not None:
            qr_b64 = base64.b64encode(qr_png_bytes(encoded[1])).decode("ascii")
        return 200, {"secret": secret, "qr_code_b64": qr_b64, "issuer": "Bambuddy", "otpauth_uri": uri}, False
    finally:
        con.close()


def auth_2fa_totp_enable(authorization: str | None, payload: object) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    user, err = _require_jwt_user(authorization)
    if err:
        return _2fa_err(err)
    if not isinstance(payload, dict) or not isinstance(payload.get("code"), str):
        return 422, {"detail": "Invalid request"}, False
    code = payload["code"].strip()
    if len(code) != 6 or not code.isdigit():
        return 422, {"detail": "TOTP code must be exactly 6 digits"}, False
    bucket = user["username"].lower()
    con = db_connect()
    try:
        if _rate_limited(con, bucket, TWO_FA_EVENT, MAX_TWO_FA_ATTEMPTS):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False
        rec = _totp_row(con, user["id"])
        if rec is None:
            return 400, {"detail": "TOTP setup not initiated. Call /auth/2fa/totp/setup first."}, False
        counter = totp_match_counter(rec["secret"], code)
        if counter is None:
            _record_rate_limit(con, bucket, TWO_FA_EVENT)
            return 400, {"detail": "Invalid TOTP code"}, False
        if rec["counter"] is not None and counter <= rec["counter"]:
            _record_rate_limit(con, bucket, TWO_FA_EVENT)
            return 400, {"detail": "TOTP code already used"}, False
        plain, hashes = _generate_backup_codes()
        _store_totp(con, user["id"], {"secret": rec["secret"], "enabled": True, "hashes": hashes, "counter": counter})
        _clear_two_fa_events(con, bucket)
        con.commit()
        return 200, {
            "message": "TOTP enabled successfully. Store your backup codes in a safe place.",
            "backup_codes": plain,
        }, False
    finally:
        con.close()


def auth_2fa_totp_disable(authorization: str | None, payload: object) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    user, err = _require_jwt_user(authorization)
    if err:
        return _2fa_err(err)
    if not isinstance(payload, dict) or not isinstance(payload.get("code"), str) or len(payload["code"]) > 128:
        return 422, {"detail": "Invalid request"}, False
    code = payload["code"].strip()
    bucket = user["username"].lower()
    con = db_connect()
    try:
        if _rate_limited(con, bucket, TWO_FA_EVENT, MAX_TWO_FA_ATTEMPTS):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False
        rec = _totp_row(con, user["id"])
        if rec is None or not rec["enabled"]:
            return 400, {"detail": "TOTP is not enabled"}, False
        counter = totp_match_counter(rec["secret"], code)
        if counter is not None:
            if rec["counter"] is not None and counter <= rec["counter"]:
                return 400, {"detail": "TOTP code already used"}, False
        else:
            matched = False
            for hashed in rec["hashes"]:
                if password_hash_verify(code, hashed):
                    matched = True
            if not matched:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 400, {"detail": "Invalid code"}, False
        con.execute("DELETE FROM user_totp WHERE user_id = ?", (user["id"],))
        _clear_two_fa_events(con, bucket)
        con.commit()
        return 200, {"message": "TOTP disabled"}, False
    finally:
        con.close()


def auth_2fa_totp_regenerate(authorization: str | None, payload: object) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    user, err = _require_jwt_user(authorization)
    if err:
        return _2fa_err(err)
    if not isinstance(payload, dict) or not isinstance(payload.get("code"), str) or len(payload["code"]) > 128:
        return 422, {"detail": "Invalid request"}, False
    code = payload["code"].strip()
    bucket = user["username"].lower()
    con = db_connect()
    try:
        if _rate_limited(con, bucket, TWO_FA_EVENT, MAX_TWO_FA_ATTEMPTS):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False
        rec = _totp_row(con, user["id"])
        if rec is None or not rec["enabled"]:
            return 400, {"detail": "TOTP is not enabled"}, False
        counter = totp_match_counter(rec["secret"], code)
        if counter is not None:
            if rec["counter"] is not None and counter <= rec["counter"]:
                return 400, {"detail": "TOTP code already used"}, False
            new_counter = counter
        else:
            matched = False
            for hashed in rec["hashes"]:
                if password_hash_verify(code, hashed):
                    matched = True
            if not matched:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 400, {"detail": "Invalid TOTP or backup code"}, False
            new_counter = rec["counter"]
        plain, hashes = _generate_backup_codes()
        _store_totp(con, user["id"], {"secret": rec["secret"], "enabled": True, "hashes": hashes, "counter": new_counter})
        _clear_two_fa_events(con, bucket)
        con.commit()
        return 200, {
            "backup_codes": plain,
            "message": "Backup codes regenerated. Store them safely \u2014 they will not be shown again.",
        }, False
    finally:
        con.close()


def auth_2fa_verify(payload: object, challenge: str | None = None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}, False
    pre_token = payload.get("pre_auth_token")
    code_raw = payload.get("code")
    if not isinstance(pre_token, str) or not pre_token or len(pre_token) > 128 or not isinstance(code_raw, str):
        return 422, {"detail": "Invalid request"}, False
    code = code_raw.strip().upper()
    if not re.fullmatch(r"[A-Z0-9]{6,8}", code):
        return 422, {"detail": "Code must be 6-8 alphanumeric characters"}, False
    method = payload.get("method", "totp")
    if method is None:
        method = "totp"
    if not isinstance(method, str) or method not in ("totp", "email", "backup"):
        return 422, {"detail": "Invalid request"}, False
    challenge = challenge or ""
    con = db_connect()
    try:
        row = con.execute(
            "SELECT username, challenge_id FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'pre_auth' "
            "AND expires_at > datetime('now') LIMIT 1",
            (pre_token,),
        ).fetchone()
        username = None
        if row is not None and row["username"]:
            stored_challenge = row["challenge_id"]
            if stored_challenge is None or stored_challenge == challenge:
                username = row["username"]
        if not username:
            return 401, {"detail": "Invalid or expired pre-auth token"}, False
        bucket = username.lower()
        if _rate_limited(con, bucket, TWO_FA_EVENT, MAX_TWO_FA_ATTEMPTS):
            return 429, {"detail": "Too many failed attempts. Please try again later."}, False
        user = _load_user(con, "username", username)
        if user is None or not user["is_active"]:
            return 401, {"detail": "User not found or inactive"}, False

        def consume_token() -> bool:
            cur = con.execute(
                "DELETE FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'pre_auth' "
                "AND expires_at > datetime('now') AND (challenge_id IS NULL OR challenge_id = ?)",
                (pre_token, challenge),
            )
            con.commit()
            return cur.rowcount == 1

        if method == "email":
            _record_rate_limit(con, bucket, TWO_FA_EVENT)
            return 401, {"detail": "No valid OTP code found. Request a new one."}, False

        if method == "totp":
            rec = _totp_row(con, user["id"])
            if rec is None or not rec["enabled"]:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 400, {"detail": "TOTP is not enabled for this user"}, False
            counter = totp_match_counter(rec["secret"], code)
            if counter is None:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 401, {"detail": "Invalid TOTP code"}, False
            if rec["counter"] is not None and counter <= rec["counter"]:
                return 400, {"detail": "TOTP code already used"}, False
            rec["counter"] = counter
            _store_totp(con, user["id"], rec)
            con.commit()
            if not consume_token():
                return 401, {"detail": "Invalid or expired pre-auth token"}, False
        else:  # backup
            rec = _totp_row(con, user["id"])
            if rec is None or not rec["enabled"]:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 400, {"detail": "TOTP is not enabled for this user"}, False
            matched_index: int | None = None
            for idx, hashed in enumerate(rec["hashes"]):
                if password_hash_verify(code, hashed) and matched_index is None:
                    matched_index = idx
            if matched_index is None:
                _record_rate_limit(con, bucket, TWO_FA_EVENT)
                return 401, {"detail": "Invalid backup code"}, False
            if not consume_token():
                return 401, {"detail": "Invalid or expired pre-auth token"}, False
            rec["hashes"] = [h for i, h in enumerate(rec["hashes"]) if i != matched_index]
            _store_totp(con, user["id"], rec)
            con.commit()

        _clear_two_fa_events(con, bucket)
        con.commit()
        minutes = _session_max_minutes(con)
        access_token = jwt_create(user["username"], _now(), minutes, secrets.token_hex(16))
        return 200, {"access_token": access_token, "token_type": "bearer", "user": _user_to_response(user)}, False
    finally:
        con.close()


def auth_2fa_admin_disable(authorization: str | None, user_id: int, payload: object) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    res = authorize(authorization, None, ("users:update",), require_admin=True)
    if not res["allowed"]:
        return res["status"], {"detail": res["detail"]}, bool(res.get("www"))
    caller = res["caller"]
    if payload is not None and not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}, False
    admin_password = payload.get("admin_password") if isinstance(payload, dict) else None
    if admin_password is not None and not isinstance(admin_password, str):
        return 422, {"detail": "Invalid request"}, False
    con = db_connect()
    try:
        if caller.get("auth_enabled"):
            admin = con.execute("SELECT password_hash FROM users WHERE id = ?", (int(caller["user_id"]),)).fetchone()
            if admin is not None and admin["password_hash"]:
                if not admin_password or not password_hash_verify(admin_password, admin["password_hash"]):
                    return 401, {"detail": "Admin password required"}, False
        target = con.execute("SELECT username FROM users WHERE id = ?", (user_id,)).fetchone()
        if target is None:
            return 404, {"detail": "User not found"}, False
        had_2fa = con.execute("SELECT 1 FROM user_totp WHERE user_id = ? AND is_enabled = 1",
                              (user_id,)).fetchone() is not None
        con.execute("DELETE FROM user_totp WHERE user_id = ?", (user_id,))
        con.execute(
            "UPDATE users SET password_changed_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (user_id,))
        _drop_pending_tokens(con, target["username"])
        con.commit()
    finally:
        con.close()
    ws_close_all(4401)  # no per-user socket list yet: everyone reconnects
    return 200, {"message": "2FA disabled for user", "had_2fa": had_2fa}, False


# ---- Phase-1e: opaque websocket/media tokens (mirrors bam_auth_tokens.cpp) --

WS_TOKEN_TTL_SECONDS = 60 * 60
MEDIA_TOKEN_TTL_SECONDS = 60 * 60
WS_PERMISSION = "websocket:connect"


def _dt_epoch(value: object) -> int | None:
    if not value:
        return None
    try:
        return int(calendar.timegm(time.strptime(str(value)[:19], "%Y-%m-%d %H:%M:%S")))
    except ValueError:
        return None


def _token_outlived_its_session(con: sqlite3.Connection, username: str, created_at: str | None) -> bool:
    if not username:
        return False
    minted = _dt_epoch(created_at)
    if minted is None:
        return True
    row = con.execute("SELECT password_changed_at FROM users WHERE lower(username) = lower(?)", (username,)).fetchone()
    if row is None:
        return True
    changed = _dt_epoch(row["password_changed_at"])
    if row["password_changed_at"] is None:
        return False
    return changed is None or minted < changed


def _api_key_usable_prefix(con: sqlite3.Connection, api_key_id: int) -> str | None:
    row = con.execute("SELECT key_prefix, enabled, expires_at FROM api_keys WHERE id = ?", (api_key_id,)).fetchone()
    if row is None or not row["enabled"]:
        return None
    if row["expires_at"] is not None:
        expires = _dt_epoch(row["expires_at"])
        if expires is not None and expires < _now():
            return None
    return row["key_prefix"]


def _api_key_still_the_minter(current_prefix: str | None, minted_prefix: str | None) -> bool:
    return minted_prefix is None or current_prefix == minted_prefix


def verify_websocket_token_principal(token: str) -> tuple[str, int | None] | None:
    """(username, api_key_id) for a valid token; '' username / None id for API-key tokens."""
    if not isinstance(token, str) or not token:
        return None
    con = db_connect()
    try:
        row = con.execute(
            "SELECT username, api_key_id, nonce, created_at, expires_at FROM auth_ephemeral_tokens "
            "WHERE token = ? AND token_type = 'websocket' LIMIT 1", (token,),
        ).fetchone()
        if row is None:
            return None
        expires = _dt_epoch(row["expires_at"])
        if expires is None or _now() >= expires:
            return None
        if _token_outlived_its_session(con, row["username"] or "", row["created_at"]):
            return None
        if row["api_key_id"] is not None:
            key_id = int(row["api_key_id"])
            if not _api_key_still_the_minter(_api_key_usable_prefix(con, key_id), row["nonce"]):
                return None
            return row["username"] or "", key_id
        return row["username"] or "", None
    finally:
        con.close()


def verify_media_token(token: str) -> str | None:
    """Username the media token was minted for ('' for API-key/auth-off tokens) or None."""
    if not isinstance(token, str) or not token:
        return None
    con = db_connect()
    try:
        row = con.execute(
            "SELECT username, created_at, expires_at FROM auth_ephemeral_tokens "
            "WHERE token = ? AND token_type = 'media' LIMIT 1", (token,),
        ).fetchone()
        if row is None:
            return None
        expires = _dt_epoch(row["expires_at"])
        if expires is None or _now() >= expires:
            return None
        if _token_outlived_its_session(con, row["username"] or "", row["created_at"]):
            return None
        return row["username"] or ""
    finally:
        con.close()


def principal_holds(con: sqlite3.Connection, username: str | None, api_key_id: int | None, perm: str) -> bool:
    if api_key_id is not None:
        key_row = con.execute(f"SELECT {_API_KEY_COLUMNS} FROM api_keys WHERE id = ?", (api_key_id,)).fetchone()
        if key_row is None:
            return False
        key = _api_key_row_to_dict(key_row)
        if not key["enabled"] or _api_key_expired(key):
            return False
        owner = None
        if key["user_id"] is not None:
            owner = _load_user_by_id(con, int(key["user_id"]))
            if owner is None or not owner["is_active"]:
                return False
        return not _api_key_permission_failure(key, owner, perm)
    if username:
        user = _load_user(con, "username", username)
        return bool(user and user["is_active"] and _has_permission(user, perm))
    return False


def principal_may_connect(username: str | None, api_key_id: int | None) -> bool:
    """Whether a WebSocket token's principal still holds websocket:connect."""
    con = db_connect()
    try:
        return principal_holds(con, username, api_key_id, WS_PERMISSION)
    finally:
        con.close()


def _mint_token_response(websocket: bool, authorization: str | None,
                         x_api_key: str | None) -> tuple[int, dict, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    permissions = (WS_PERMISSION,) if websocket else ()
    res = authorize(authorization, x_api_key, permissions)
    if not res["allowed"]:
        return res["status"], {"detail": res["detail"]}, bool(res.get("www"))
    caller = res["caller"]
    username = ""
    api_key_id: int | None = None
    nonce: str | None = None
    created_epoch = _now()
    if caller.get("via_api_key") and websocket:
        key_value = x_api_key if x_api_key else _extract_bearer(authorization)
        ks, key, _owner = api_key_authenticate(key_value or "")
        if ks != "ok" or key is None:
            return 401, {"detail": "Could not validate credentials"}, True
        api_key_id = int(key["id"])
        nonce = key["key_prefix"]
    elif caller.get("via_jwt"):
        claims = jwt_decode_verify(_extract_bearer(authorization) or "")
        if claims is None:
            return 401, {"detail": "Could not validate credentials"}, True
        username = caller["username"]
        created_epoch = int(claims["iat"])  # session_dated: counts from JWT iat second
    token_type = "websocket" if websocket else "media"
    token = secrets.token_urlsafe(24)
    ttl = WS_TOKEN_TTL_SECONDS if websocket else MEDIA_TOKEN_TTL_SECONDS
    con = db_connect()
    try:
        con.execute("DELETE FROM auth_ephemeral_tokens WHERE token_type = ? AND expires_at < ?",
                    (token_type, _utc_from_epoch(_now())))
        con.execute(
            "INSERT INTO auth_ephemeral_tokens (token, token_type, username, api_key_id, nonce, expires_at, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?)",
            (token, token_type, username, api_key_id, nonce, _utc_from_epoch(_now() + ttl),
             _utc_from_epoch(created_epoch)),
        )
        con.commit()
    finally:
        con.close()
    return 200, {"token": token}, False


def auth_ws_token(authorization: str | None, x_api_key: str | None = None) -> tuple[int, dict, bool]:
    return _mint_token_response(True, authorization, x_api_key)


def auth_media_token(authorization: str | None, x_api_key: str | None = None) -> tuple[int, dict, bool]:
    return _mint_token_response(False, authorization, x_api_key)


# ---- Phase-2 domain: printers, locations, spools ---------------------------
# Mirrors components/bam_domain/bam_domain.cpp (subset of upstream
# models/printer.py, spool.py, location.py and their routes).


class _ValidationError(Exception):
    def __init__(self, status: int = 422, detail: str = "Invalid request"):
        super().__init__(detail)
        self.status = status
        self.detail = detail


def _is_integer(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_number(value: object) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _req_str(payload: dict, key: str, max_len: int) -> str:
    value = payload.get(key)
    if not isinstance(value, str) or len(value) > max_len or value == "":
        raise _ValidationError(422)
    return value


def _opt_str(payload: dict, key: str, max_len: int) -> str | None:
    value = payload.get(key)
    if value is None:
        return None
    if not isinstance(value, str) or len(value) > max_len:
        raise _ValidationError(422)
    return value


def _opt_bool(payload: dict, key: str, default: bool | None) -> bool | None:
    value = payload.get(key)
    if value is None:
        return default
    if not isinstance(value, bool):
        raise _ValidationError(422)
    return value


def _opt_int(payload: dict, key: str, default: int | None = None, min_v: int | None = None,
             max_v: int | None = None) -> int | None:
    value = payload.get(key)
    if value is None:
        return default
    if not _is_integer(value):
        raise _ValidationError(422)
    if (min_v is not None and value < min_v) or (max_v is not None and value > max_v):
        raise _ValidationError(422)
    return value


def _opt_num(payload: dict, key: str, default: float | None = None, min_v: float | None = None,
             max_v: float | None = None) -> float | None:
    value = payload.get(key)
    if value is None:
        return default
    if not _is_number(value):
        raise _ValidationError(422)
    f = float(value)
    if (min_v is not None and f < min_v) or (max_v is not None and f > max_v):
        raise _ValidationError(422)
    return f


def _opt_dt(payload: dict, key: str) -> str | None:
    value = payload.get(key)
    if value is None:
        return None
    if not isinstance(value, str):
        raise _ValidationError(422)
    parsed = _parse_dt_input(value)
    if parsed is None:
        raise _ValidationError(422)
    return parsed


# -- Printers -----------------------------------------------------------------

_PRINTER_COLUMNS = (
    "id, name, serial_number, ip_address, access_code, model, location, nozzle_count, is_active, auto_archive, "
    "print_hours_offset, wear_cost_per_hour, dispatch_priority, runtime_seconds, print_count, filament_grams_total, "
    "external_camera_url, external_camera_type, external_camera_enabled, external_camera_snapshot_url, "
    "camera_rotation, camera_light_auto, plate_detection_enabled, plate_capacity, plates_remaining, "
    "plate_changer_show_count, require_plate_clear, created_at, updated_at"
)


def _load_printer(con: sqlite3.Connection, printer_id: int) -> dict | None:
    row = con.execute(f"SELECT {_PRINTER_COLUMNS} FROM printers WHERE id = ?", (printer_id,)).fetchone()
    return None if row is None else dict(row)


def _printer_response(p: dict, include_secret: bool) -> dict:
    out: dict[str, object] = {
        "name": p["name"], "serial_number": p["serial_number"], "ip_address": p["ip_address"],
    }
    if include_secret:
        out["access_code"] = p["access_code"]
    out.update({
        "model": p["model"], "location": p["location"], "auto_archive": bool(p["auto_archive"]),
        "external_camera_url": p["external_camera_url"], "external_camera_type": p["external_camera_type"],
        "external_camera_enabled": bool(p["external_camera_enabled"]),
        "external_camera_snapshot_url": p["external_camera_snapshot_url"],
        "camera_rotation": int(p["camera_rotation"]), "camera_light_auto": bool(p["camera_light_auto"]),
        "wled_config": None, "id": int(p["id"]), "is_active": bool(p["is_active"]),
        "nozzle_count": int(p["nozzle_count"]), "supports_nozzle_flow_type": True,
        "print_hours_offset": float(p["print_hours_offset"]), "wear_cost_per_hour": p["wear_cost_per_hour"],
        "dispatch_priority": p["dispatch_priority"],
        "require_plate_clear": None if p["require_plate_clear"] is None else bool(p["require_plate_clear"]),
        "plate_detection_enabled": bool(p["plate_detection_enabled"]), "plate_detection_roi": None,
        "plate_capacity": p["plate_capacity"], "plates_remaining": p["plates_remaining"],
        "plate_changer_show_count": bool(p["plate_changer_show_count"]),
        "created_at": _iso(p["created_at"]), "updated_at": _iso(p["updated_at"]),
    })
    return out


def printers_list(include_secrets: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute(f"SELECT {_PRINTER_COLUMNS} FROM printers ORDER BY name, id").fetchall()
        return 200, [_printer_response(dict(r), include_secrets) for r in rows]
    finally:
        con.close()


def printers_get(printer_id: int, include_secrets: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        printer = _load_printer(con, printer_id)
        if printer is None:
            return 404, {"detail": "Printer not found"}
        return 200, _printer_response(printer, include_secrets)
    finally:
        con.close()


def printers_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        plate_capacity = _opt_int(payload, "plate_capacity", None, 1, 999)
        plates_remaining = _opt_int(payload, "plates_remaining", None, 0, 999)
        if plate_capacity is not None and plates_remaining is not None and plates_remaining > plate_capacity:
            raise _ValidationError(400, "plates_remaining cannot exceed plate_capacity")
        fields = {
            "name": _req_str(payload, "name", 100),
            "serial_number": _req_str(payload, "serial_number", 50),
            "ip_address": _req_str(payload, "ip_address", 253),
            "access_code": _req_str(payload, "access_code", 20),
            "model": _opt_str(payload, "model", 50),
            "location": _normalize_location_name(payload.get("location")),
            "auto_archive": _opt_bool(payload, "auto_archive", True),
            "external_camera_url": _opt_str(payload, "external_camera_url", 500),
            "external_camera_type": _opt_str(payload, "external_camera_type", 20),
            "external_camera_enabled": _opt_bool(payload, "external_camera_enabled", False),
            "external_camera_snapshot_url": _opt_str(payload, "external_camera_snapshot_url", 500),
            "camera_rotation": _opt_int(payload, "camera_rotation", 0),
            "camera_light_auto": _opt_bool(payload, "camera_light_auto", False),
            "plate_detection_enabled": _opt_bool(payload, "plate_detection_enabled", False),
            "plate_capacity": plate_capacity,
            "plates_remaining": plates_remaining,
            "plate_changer_show_count": _opt_bool(payload, "plate_changer_show_count", True),
            "require_plate_clear": _opt_bool(payload, "require_plate_clear", None),
        }
        con = db_connect()
        try:
            if con.execute("SELECT 1 FROM printers WHERE serial_number = ?", (fields["serial_number"],)).fetchone():
                raise _ValidationError(400, "Printer with this serial number already exists")
            columns = list(fields.keys())
            cur = con.execute(
                f"INSERT INTO printers ({', '.join(columns)}) VALUES ({', '.join('?' for _ in columns)})",
                [fields[c] for c in columns],
            )
            con.commit()
            printer = _load_printer(con, int(cur.lastrowid))
            return 200, _printer_response(printer, True)
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def printers_update(printer_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _load_printer(con, printer_id)
        if row is None:
            return 404, {"detail": "Printer not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            updates: dict[str, object] = {}
            if payload.get("name") is not None:
                updates["name"] = _req_str(payload, "name", 100)
            if payload.get("ip_address") is not None:
                updates["ip_address"] = _req_str(payload, "ip_address", 253)
            if payload.get("access_code") is not None:
                updates["access_code"] = _req_str(payload, "access_code", 20)
            for key, max_len in (("model", 50), ("external_camera_url", 500),
                                 ("external_camera_type", 20), ("external_camera_snapshot_url", 500)):
                if payload.get(key) is not None:
                    updates[key] = _opt_str(payload, key, max_len)
            if "location" in payload:
                # normalize_location_name: null or blank clears the location.
                updates["location"] = _normalize_location_name(payload["location"])
            for key in ("is_active", "auto_archive", "external_camera_enabled", "camera_light_auto",
                        "plate_detection_enabled", "plate_changer_show_count", "require_plate_clear"):
                if payload.get(key) is not None:
                    updates[key] = _opt_bool(payload, key, None)
            if payload.get("print_hours_offset") is not None:
                updates["print_hours_offset"] = _opt_num(payload, "print_hours_offset", 0.0)
            if payload.get("wear_cost_per_hour") is not None:
                updates["wear_cost_per_hour"] = _opt_num(payload, "wear_cost_per_hour", 0.0, 0, 100000)
            if payload.get("dispatch_priority") is not None:
                updates["dispatch_priority"] = _opt_int(payload, "dispatch_priority", 0, 0, 100000)
            if payload.get("camera_rotation") is not None:
                updates["camera_rotation"] = _opt_int(payload, "camera_rotation", 0)
            capacity = row["plate_capacity"]
            remaining = row["plates_remaining"]
            if payload.get("plate_capacity") is not None:
                capacity = _opt_int(payload, "plate_capacity", None, 1, 999)
                updates["plate_capacity"] = capacity
                if payload.get("plates_remaining") is None and (row["plate_capacity"] is None or row["plates_remaining"] is None):
                    remaining = capacity
                    updates["plates_remaining"] = remaining
            if payload.get("plates_remaining") is not None:
                remaining = _opt_int(payload, "plates_remaining", None, 0, 999)
                updates["plates_remaining"] = remaining
            if capacity is not None and remaining is not None and remaining > capacity:
                raise _ValidationError(400, "plates_remaining cannot exceed plate_capacity")
            if updates:
                assignments = ", ".join(f"{k} = ?" for k in updates)
                con.execute(
                    f"UPDATE printers SET {assignments}, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                    [*updates.values(), printer_id],
                )
                con.commit()
                if "plate_capacity" in updates or "plates_remaining" in updates:
                    fresh = _load_printer(con, printer_id)
                    ws_broadcast_printer_plates_changed(printer_id, fresh["plates_remaining"], fresh["plate_capacity"])
            return 200, _printer_response(_load_printer(con, printer_id), True)
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def printers_delete(printer_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _load_printer(con, printer_id) is None:
            return 404, {"detail": "Printer not found"}
        con.execute("DELETE FROM group_printers WHERE printer_id = ?", (printer_id,))
        con.execute("DELETE FROM spool_assignment WHERE printer_id = ?", (printer_id,))
        con.execute("DELETE FROM printers WHERE id = ?", (printer_id,))
        con.commit()
        return 200, {"message": "Printer deleted successfully"}
    finally:
        con.close()


# -- Inventory locations ------------------------------------------------------

def _location_key(name: str) -> str:
    return name.strip().lower()


def _location_response(con: sqlite3.Connection, row: sqlite3.Row | dict) -> dict:
    count = con.execute(
        "SELECT count(*) FROM spool WHERE location_id = ? AND archived_at IS NULL", (row["id"],)
    ).fetchone()[0]
    return {
        "id": int(row["id"]), "name": row["name"], "identifier": row["identifier"],
        "spool_count": int(count), "created_at": _iso(row["created_at"]), "updated_at": _iso(row["updated_at"]),
    }


def locations_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute("SELECT * FROM locations").fetchall()
        rows = sorted(rows, key=lambda r: (r["name"].lower(), r["id"]))
        return 200, [_location_response(con, r) for r in rows]
    finally:
        con.close()


def locations_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        name = _req_str(payload, "name", 255).strip()
        if not name:
            raise _ValidationError(422)
        identifier = _opt_str(payload, "identifier", 100)
        key = _location_key(name)
        con = db_connect()
        try:
            if con.execute("SELECT 1 FROM locations WHERE name_key = ?", (key,)).fetchone():
                return 409, {"detail": "A location with this name already exists"}
            cur = con.execute(
                "INSERT INTO locations (name, name_key, identifier, created_at, updated_at) "
                "VALUES (?, ?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (name, key, identifier if identifier else None),
            )
            con.commit()
            row = con.execute("SELECT * FROM locations WHERE id = ?", (cur.lastrowid,)).fetchone()
            ws_broadcast_inventory_changed()
            return 201, _location_response(con, row)
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def locations_update(location_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute("SELECT * FROM locations WHERE id = ?", (location_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Location not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            new_name = row["name"]
            new_key = row["name_key"]
            if payload.get("name") is not None:
                candidate = _req_str(payload, "name", 255).strip()
                if not candidate:
                    raise _ValidationError(422)
                if candidate != row["name"]:
                    key = _location_key(candidate)
                    other = con.execute("SELECT id FROM locations WHERE name_key = ?", (key,)).fetchone()
                    if other is not None and int(other["id"]) != location_id:
                        return 409, {"detail": "A location with this name already exists"}
                    new_name = candidate
                    new_key = key
            identifier = row["identifier"]
            if payload.get("identifier") is not None:
                identifier = _opt_str(payload, "identifier", 100) or None
            con.execute(
                "UPDATE locations SET name = ?, name_key = ?, identifier = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                (new_name, new_key, identifier, location_id),
            )
            if new_name != row["name"]:
                con.execute(
                    "UPDATE spool SET storage_location = ?, updated_at = CURRENT_TIMESTAMP WHERE location_id = ?",
                    (new_name, location_id),
                )
            con.commit()
            fresh = con.execute("SELECT * FROM locations WHERE id = ?", (location_id,)).fetchone()
            ws_broadcast_inventory_changed()
            return 200, _location_response(con, fresh)
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def locations_delete(location_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM locations WHERE id = ?", (location_id,)).fetchone() is None:
            return 404, {"detail": "Location not found"}
        count = con.execute(
            "SELECT count(*) FROM spool WHERE location_id = ? AND archived_at IS NULL", (location_id,)
        ).fetchone()[0]
        if count > 0:
            return 409, {"detail": "Location has spools assigned and cannot be deleted"}
        con.execute("DELETE FROM locations WHERE id = ?", (location_id,))
        con.commit()
        ws_broadcast_inventory_changed()
        return 200, {"status": "deleted"}
    finally:
        con.close()


# -- Inventory spools ---------------------------------------------------------

_SPOOL_COLUMNS = (
    "id, material, subtype, color_name, rgba, extra_colors, effect_type, brand, label_weight, core_weight, "
    "core_weight_catalog_id, weight_used, weight_used_baseline, weight_locked, last_scale_weight, last_weighed_at, "
    "slicer_filament, slicer_filament_name, nozzle_temp_min, nozzle_temp_max, note, added_full, category, "
    "low_stock_threshold_pct, material_number, cost_per_kg, storage_location, location_id, last_used, last_dried_at, "
    "last_dried_temp, last_dried_hours, encode_time, tag_uid, tray_uuid, data_origin, tag_type, archived_at, "
    "created_at, updated_at"
)
_SPOOL_WRITE_COLUMNS = [c.strip() for c in _SPOOL_COLUMNS.split(",") if c.strip() not in ("id", "created_at", "updated_at")]


def _load_spool(con: sqlite3.Connection, spool_id: int) -> dict | None:
    row = con.execute(f"SELECT {_SPOOL_COLUMNS} FROM spool WHERE id = ?", (spool_id,)).fetchone()
    return None if row is None else dict(row)


def _spool_response(s: dict) -> dict:
    return {
        "material": s["material"], "subtype": s["subtype"] or "", "color_name": s["color_name"] or "",
        "rgba": s["rgba"], "extra_colors": s["extra_colors"] or "", "effect_type": s["effect_type"] or "",
        "brand": s["brand"] or "", "label_weight": int(s["label_weight"]), "core_weight": int(s["core_weight"]),
        "core_weight_catalog_id": s["core_weight_catalog_id"],
        "weight_used": float(s["weight_used"]), "weight_used_baseline": float(s["weight_used_baseline"]),
        "slicer_filament": s["slicer_filament"] or "", "slicer_filament_name": s["slicer_filament_name"] or "",
        "nozzle_temp_min": s["nozzle_temp_min"], "nozzle_temp_max": s["nozzle_temp_max"],
        "note": s["note"] or "", "tag_uid": s["tag_uid"] or "", "tray_uuid": s["tray_uuid"] or "",
        "data_origin": s["data_origin"] or "", "tag_type": s["tag_type"] or "", "cost_per_kg": s["cost_per_kg"],
        "weight_locked": bool(s["weight_locked"]), "last_scale_weight": s["last_scale_weight"],
        "last_weighed_at": _iso(s["last_weighed_at"]), "category": s["category"] or "",
        "low_stock_threshold_pct": s["low_stock_threshold_pct"], "material_number": s["material_number"] or "",
        "storage_location": s["storage_location"] or "", "location_id": s["location_id"], "id": int(s["id"]),
        "added_full": None if s["added_full"] is None else bool(s["added_full"]),
        "last_used": _iso(s["last_used"]), "last_dried_at": _iso(s["last_dried_at"]),
        "last_dried_temp": s["last_dried_temp"], "last_dried_hours": s["last_dried_hours"],
        "encode_time": _iso(s["encode_time"]), "archived_at": _iso(s["archived_at"]),
        "created_at": _iso(s["created_at"]), "updated_at": _iso(s["updated_at"]),
        "k_profiles": [], "suppliers": [],
    }


def _normalize_extra_colors(raw: str) -> str | None:
    tokens: list[str] = []
    for tok in raw.split(","):
        t = tok.strip().lstrip("#").lower()
        if not t:
            continue
        if len(t) not in (6, 8):
            return None
        try:
            int(t, 16)
        except ValueError:
            return None
        tokens.append(t)
    if not tokens:
        return ""
    if len(tokens) > 8:
        return None
    return ",".join(tokens)


def _normalize_effect_type(raw: str) -> str | None:
    t = raw.strip().lower().replace("_", "-").replace(" ", "-")
    if not t:
        return ""
    return t if t in _ALLOWED_EFFECT_TYPES else None


def _resolve_spool_location(con: sqlite3.Connection, payload: dict, values: dict) -> None:
    if "location_id" in payload:
        v = payload["location_id"]
        if v is None:
            values["location_id"] = None
            values["storage_location"] = None
            return
        if not _is_integer(v) or v <= 0:
            raise _ValidationError(422)
        loc = con.execute("SELECT id, name FROM locations WHERE id = ?", (v,)).fetchone()
        if loc is None:
            raise _ValidationError(400, f"Location {v} not found")
        values["location_id"] = int(loc["id"])
        values["storage_location"] = loc["name"]
        return
    if "storage_location" in payload:
        v = payload["storage_location"]
        if v is None:
            values["location_id"] = None
            values["storage_location"] = None
            return
        if not isinstance(v, str):
            raise _ValidationError(422)
        raw = v.strip()
        if not raw:
            values["location_id"] = None
            values["storage_location"] = None
            return
        loc = con.execute("SELECT id, name FROM locations WHERE name_key = ?", (_location_key(raw),)).fetchone()
        if loc is not None:
            values["location_id"] = int(loc["id"])
            values["storage_location"] = loc["name"]
        else:
            values["location_id"] = None
            values["storage_location"] = None


def spools_list(include_archived: bool = False) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        sql = f"SELECT {_SPOOL_COLUMNS} FROM spool "
        if not include_archived:
            sql += "WHERE archived_at IS NULL "
        sql += "ORDER BY material, brand, color_name, id"
        return 200, [_spool_response(dict(r)) for r in con.execute(sql).fetchall()]
    finally:
        con.close()


def spools_get(spool_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        spool = _load_spool(con, spool_id)
        if spool is None:
            return 404, {"detail": "Spool not found"}
        return 200, _spool_response(spool)
    finally:
        con.close()


def _spool_validate_common(payload: dict) -> dict:
    """Validates the shared optional fields and returns column overrides."""
    values: dict[str, object] = {}
    for key, max_len in (("subtype", 50), ("color_name", 100), ("brand", 100), ("slicer_filament", 50),
                         ("slicer_filament_name", 100), ("note", 500), ("category", 50), ("tag_uid", 32),
                         ("tray_uuid", 32), ("data_origin", 20), ("tag_type", 20)):
        if key in payload and payload[key] is not None:
            values[key] = _opt_str(payload, key, max_len) or None
    if payload.get("rgba") is not None:
        rgba = _opt_str(payload, "rgba", 8)
        if rgba:
            if len(rgba) != 8:
                raise _ValidationError(422)
            try:
                int(rgba, 16)
            except ValueError:
                raise _ValidationError(422) from None
            values["rgba"] = rgba
        else:
            values["rgba"] = None
    if payload.get("extra_colors") is not None:
        raw = _opt_str(payload, "extra_colors", 255) or ""
        cleaned = _normalize_extra_colors(raw)
        if cleaned is None:
            raise _ValidationError(422)
        values["extra_colors"] = cleaned or None
    if payload.get("effect_type") is not None:
        raw = _opt_str(payload, "effect_type", 50) or ""
        cleaned = _normalize_effect_type(raw)
        if cleaned is None:
            raise _ValidationError(422)
        values["effect_type"] = cleaned or None
    if payload.get("material_number") is not None:
        values["material_number"] = (_opt_str(payload, "material_number", 64) or "").strip() or None
    if "label_weight" in payload and payload["label_weight"] is not None:
        values["label_weight"] = _opt_int(payload, "label_weight", 1000)
    if "core_weight" in payload and payload["core_weight"] is not None:
        values["core_weight"] = _opt_int(payload, "core_weight", 250)
    if "core_weight_catalog_id" in payload and payload["core_weight_catalog_id"] is not None:
        values["core_weight_catalog_id"] = _opt_int(payload, "core_weight_catalog_id", None)
    if "nozzle_temp_min" in payload and payload["nozzle_temp_min"] is not None:
        values["nozzle_temp_min"] = _opt_int(payload, "nozzle_temp_min", None)
    if "nozzle_temp_max" in payload and payload["nozzle_temp_max"] is not None:
        values["nozzle_temp_max"] = _opt_int(payload, "nozzle_temp_max", None)
    if "low_stock_threshold_pct" in payload and payload["low_stock_threshold_pct"] is not None:
        values["low_stock_threshold_pct"] = _opt_int(payload, "low_stock_threshold_pct", None, 1, 99)
    if "cost_per_kg" in payload and payload["cost_per_kg"] is not None:
        values["cost_per_kg"] = _opt_num(payload, "cost_per_kg", None, 0)
    if "weight_used_baseline" in payload and payload["weight_used_baseline"] is not None:
        values["weight_used_baseline"] = _opt_num(payload, "weight_used_baseline", 0.0)
    if "added_full" in payload and payload["added_full"] is not None:
        values["added_full"] = 1 if _opt_bool(payload, "added_full", None) else 0
    if "weight_locked" in payload and payload["weight_locked"] is not None:
        values["weight_locked"] = 1 if _opt_bool(payload, "weight_locked", None) else 0
    return values


def spools_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        values: dict[str, object] = {c: None for c in _SPOOL_WRITE_COLUMNS}
        values.update({
            "material": _req_str(payload, "material", 50), "label_weight": 1000, "core_weight": 250,
            "weight_used": 0.0, "weight_used_baseline": 0.0, "weight_locked": 0,
        })
        weight_used = _opt_num(payload, "weight_used", 0.0, 0)
        values["weight_used"] = weight_used
        values.update({k: (None if v is None else v) for k, v in _spool_validate_common(payload).items()})
        last_dried = _opt_dt(payload, "last_dried_at")
        if last_dried is not None:
            values["last_dried_at"] = last_dried
        if payload.get("weight_locked") is None and (weight_used or 0) > 0:
            values["weight_locked"] = 1
        con = db_connect()
        try:
            _resolve_spool_location(con, payload, values)
            columns = _SPOOL_WRITE_COLUMNS
            cur = con.execute(
                f"INSERT INTO spool ({', '.join(columns)}) VALUES ({', '.join('?' for _ in columns)})",
                [values[c] for c in columns],
            )
            con.commit()
            ws_broadcast_inventory_changed()
            return 200, _spool_response(_load_spool(con, int(cur.lastrowid)))
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def spools_update(spool_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        existing = _load_spool(con, spool_id)
        if existing is None:
            return 404, {"detail": "Spool not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            values = {c: existing[c] for c in _SPOOL_WRITE_COLUMNS}
            if payload.get("material") is not None:
                values["material"] = _req_str(payload, "material", 50)
            values.update({k: v for k, v in _spool_validate_common(payload).items()})
            if payload.get("weight_used") is not None:
                values["weight_used"] = _opt_num(payload, "weight_used", 0.0, 0)
                if payload.get("weight_locked") is None:
                    values["weight_locked"] = 1
            if payload.get("last_dried_at") is not None:
                last_dried = _opt_dt(payload, "last_dried_at")
                values["last_dried_at"] = last_dried
                values["last_dried_temp"] = None
                values["last_dried_hours"] = None
            _resolve_spool_location(con, payload, values)
            assignments = ", ".join(f"{c} = ?" for c in _SPOOL_WRITE_COLUMNS)
            con.execute(
                f"UPDATE spool SET {assignments}, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                [*[values[c] for c in _SPOOL_WRITE_COLUMNS], spool_id],
            )
            con.commit()
            ws_broadcast_inventory_changed()
            return 200, _spool_response(_load_spool(con, spool_id))
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def spools_delete(spool_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _load_spool(con, spool_id) is None:
            return 404, {"detail": "Spool not found"}
        freed = [(int(r["printer_id"]), int(r["ams_id"]), int(r["tray_id"])) for r in con.execute(
            "SELECT printer_id, ams_id, tray_id FROM spool_assignment WHERE spool_id = ? ORDER BY id", (spool_id,),
        ).fetchall()]
        con.execute("DELETE FROM spool_assignment WHERE spool_id = ?", (spool_id,))
        con.execute("DELETE FROM spool WHERE id = ?", (spool_id,))
        con.commit()
        ws_broadcast_inventory_changed()
        for printer_id, ams_id, tray_id in freed:
            ws_broadcast_spool_assignment_changed(printer_id, ams_id, tray_id)
        return 200, {"status": "deleted"}
    finally:
        con.close()


# ---- Phase 2b: filament catalog, spool lifecycle, AMS assignments -----------

_FILAMENT_COLUMNS = (
    "id, name, type, brand, color, color_hex, cost_per_kg, spool_weight_g, currency, density, print_temp_min, "
    "print_temp_max, bed_temp_min, bed_temp_max, created_at, updated_at"
)
_FILAMENT_DEFAULTS = [
    {"name": "Generic PLA", "type": "PLA", "cost_per_kg": 20.0, "print_temp_min": 190, "print_temp_max": 220,
     "bed_temp_min": 50, "bed_temp_max": 60, "density": 1.24},
    {"name": "Generic PETG", "type": "PETG", "cost_per_kg": 25.0, "print_temp_min": 230, "print_temp_max": 250,
     "bed_temp_min": 70, "bed_temp_max": 80, "density": 1.27},
    {"name": "Generic ABS", "type": "ABS", "cost_per_kg": 22.0, "print_temp_min": 230, "print_temp_max": 260,
     "bed_temp_min": 90, "bed_temp_max": 110, "density": 1.04},
    {"name": "Generic TPU", "type": "TPU", "cost_per_kg": 35.0, "print_temp_min": 220, "print_temp_max": 250,
     "bed_temp_min": 40, "bed_temp_max": 60, "density": 1.21},
    {"name": "Generic ASA", "type": "ASA", "cost_per_kg": 28.0, "print_temp_min": 240, "print_temp_max": 260,
     "bed_temp_min": 90, "bed_temp_max": 110, "density": 1.07},
    {"name": "Bambu PLA Basic", "type": "PLA", "brand": "Bambu Lab", "cost_per_kg": 20.0, "print_temp_min": 190,
     "print_temp_max": 220, "bed_temp_min": 35, "bed_temp_max": 55, "density": 1.24},
    {"name": "Bambu PLA Matte", "type": "PLA", "brand": "Bambu Lab", "cost_per_kg": 25.0, "print_temp_min": 190,
     "print_temp_max": 220, "bed_temp_min": 35, "bed_temp_max": 55, "density": 1.24},
    {"name": "Bambu PETG Basic", "type": "PETG", "brand": "Bambu Lab", "cost_per_kg": 25.0, "print_temp_min": 250,
     "print_temp_max": 270, "bed_temp_min": 70, "bed_temp_max": 80, "density": 1.27},
    {"name": "Bambu ABS", "type": "ABS", "brand": "Bambu Lab", "cost_per_kg": 30.0, "print_temp_min": 260,
     "print_temp_max": 280, "bed_temp_min": 90, "bed_temp_max": 100, "density": 1.04},
]


def _valid_color_hex(value: object) -> bool:
    return isinstance(value, str) and re.fullmatch(r"#[0-9A-Fa-f]{6}", value) is not None


def _load_filament(con: sqlite3.Connection, filament_id: int) -> dict | None:
    row = con.execute(f"SELECT {_FILAMENT_COLUMNS} FROM filaments WHERE id = ?", (filament_id,)).fetchone()
    return None if row is None else dict(row)


def _filament_response(f: dict) -> dict:
    return {
        "name": f["name"], "type": f["type"], "brand": f["brand"], "color": f["color"],
        "color_hex": f["color_hex"], "cost_per_kg": float(f["cost_per_kg"]),
        "spool_weight_g": float(f["spool_weight_g"]), "currency": f["currency"], "density": f["density"],
        "print_temp_min": f["print_temp_min"], "print_temp_max": f["print_temp_max"],
        "bed_temp_min": f["bed_temp_min"], "bed_temp_max": f["bed_temp_max"], "id": int(f["id"]),
        "created_at": _iso(f["created_at"]), "updated_at": _iso(f["updated_at"]),
    }


def filaments_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute(f"SELECT {_FILAMENT_COLUMNS} FROM filaments ORDER BY type, name, id").fetchall()
        return 200, [_filament_response(dict(r)) for r in rows]
    finally:
        con.close()


def filaments_get(filament_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        f = _load_filament(con, filament_id)
        if f is None:
            return 404, {"detail": "Filament not found"}
        return 200, _filament_response(f)
    finally:
        con.close()


def filaments_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        fields: dict[str, object] = {
            "name": _req_str(payload, "name", 100),
            "type": _req_str(payload, "type", 50),
            "brand": _opt_str(payload, "brand", 100),
            "color": _opt_str(payload, "color", 50),
            "color_hex": _opt_str(payload, "color_hex", 7),
            "cost_per_kg": _opt_num(payload, "cost_per_kg", 25.0),
            "spool_weight_g": _opt_num(payload, "spool_weight_g", 1000.0),
            "currency": _opt_str(payload, "currency", 8) if payload.get("currency") is not None else "USD",
            "density": _opt_num(payload, "density", None),
            "print_temp_min": _opt_int(payload, "print_temp_min", None),
            "print_temp_max": _opt_int(payload, "print_temp_max", None),
            "bed_temp_min": _opt_int(payload, "bed_temp_min", None),
            "bed_temp_max": _opt_int(payload, "bed_temp_max", None),
        }
        if not fields["currency"]:
            raise _ValidationError(422)
        if fields["color_hex"] is not None and not _valid_color_hex(fields["color_hex"]):
            raise _ValidationError(422)
        con = db_connect()
        try:
            cols = list(fields.keys())
            cur = con.execute(
                f"INSERT INTO filaments ({', '.join(cols)}) VALUES ({', '.join('?' for _ in cols)})",
                [fields[c] for c in cols],
            )
            con.commit()
            return 200, _filament_response(_load_filament(con, int(cur.lastrowid)))
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def filaments_update(filament_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        existing = _load_filament(con, filament_id)
        if existing is None:
            return 404, {"detail": "Filament not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            f = dict(existing)
            if payload.get("name") is not None:
                f["name"] = _req_str(payload, "name", 100)
            if payload.get("type") is not None:
                f["type"] = _req_str(payload, "type", 50)
            for key, max_len in (("brand", 100), ("color", 50), ("color_hex", 7)):
                if key in payload:
                    if payload[key] is None:
                        f[key] = None
                    elif key == "color_hex":
                        value = _opt_str(payload, key, max_len)
                        if value is None or not _valid_color_hex(value):
                            raise _ValidationError(422)
                        f[key] = value
                    else:
                        f[key] = _opt_str(payload, key, max_len)
            if payload.get("currency") is not None:
                currency = _opt_str(payload, "currency", 8)
                if not currency:
                    raise _ValidationError(422)
                f["currency"] = currency
            if payload.get("cost_per_kg") is not None:
                f["cost_per_kg"] = _opt_num(payload, "cost_per_kg", 25.0)
            if payload.get("spool_weight_g") is not None:
                f["spool_weight_g"] = _opt_num(payload, "spool_weight_g", 1000.0)
            if "density" in payload:
                f["density"] = None if payload["density"] is None else _opt_num(payload, "density", None)
            for key in ("print_temp_min", "print_temp_max", "bed_temp_min", "bed_temp_max"):
                if key in payload:
                    f[key] = None if payload[key] is None else _opt_int(payload, key, None)
            cols = [c for c in _FILAMENT_COLUMNS.split(", ") if c not in ("id", "created_at", "updated_at")]
            con.execute(
                f"UPDATE filaments SET {', '.join(f'{c} = ?' for c in cols)}, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                [*[f[c] for c in cols], filament_id],
            )
            con.commit()
            return 200, _filament_response(_load_filament(con, filament_id))
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def filaments_delete(filament_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _load_filament(con, filament_id) is None:
            return 404, {"detail": "Filament not found"}
        con.execute("DELETE FROM filaments WHERE id = ?", (filament_id,))
        con.commit()
        return 200, {"status": "deleted"}
    finally:
        con.close()


def filaments_by_type(type_substr: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    needle = (type_substr or "").lower()
    con = db_connect()
    try:
        rows = con.execute(f"SELECT {_FILAMENT_COLUMNS} FROM filaments ORDER BY name, id").fetchall()
        return 200, [_filament_response(dict(r)) for r in rows if needle in (r["type"] or "").lower()]
    finally:
        con.close()


def filaments_calculate_cost(filament_id: int, weight_grams: float) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not math.isfinite(weight_grams):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        f = _load_filament(con, filament_id)
        if f is None:
            return 404, {"detail": "Filament not found"}
        cost = round((weight_grams / 1000.0) * float(f["cost_per_kg"]) + 0.0, 2)
        return 200, {"filament_id": int(f["id"]), "filament_name": f["name"], "weight_grams": weight_grams,
                     "cost": cost, "currency": f["currency"]}
    finally:
        con.close()


def filaments_seed_defaults() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    created = 0
    con = db_connect()
    try:
        for d in _FILAMENT_DEFAULTS:
            if con.execute("SELECT 1 FROM filaments WHERE name = ? AND type = ? LIMIT 1", (d["name"], d["type"])).fetchone():
                continue
            cols = list(d.keys())
            con.execute(
                f"INSERT INTO filaments ({', '.join(cols)}) VALUES ({', '.join('?' for _ in cols)})",
                [d[c] for c in cols],
            )
            created += 1
        con.commit()
        return 200, {"created": created, "message": f"Created {created} default filaments"}
    finally:
        con.close()


def spools_archive(spool_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _load_spool(con, spool_id) is None:
            return 404, {"detail": "Spool not found"}
        freed = [(int(r["printer_id"]), int(r["ams_id"]), int(r["tray_id"])) for r in con.execute(
            "SELECT printer_id, ams_id, tray_id FROM spool_assignment WHERE spool_id = ? ORDER BY id", (spool_id,),
        ).fetchall()]
        con.execute("UPDATE spool SET archived_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP WHERE id = ?", (spool_id,))
        con.execute("DELETE FROM spool_assignment WHERE spool_id = ?", (spool_id,))
        con.commit()
        ws_broadcast_inventory_changed()
        for printer_id, ams_id, tray_id in freed:
            ws_broadcast_spool_assignment_changed(printer_id, ams_id, tray_id)
        return 200, _spool_response(_load_spool(con, spool_id))
    finally:
        con.close()


def spools_restore(spool_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _load_spool(con, spool_id) is None:
            return 404, {"detail": "Spool not found"}
        con.execute("UPDATE spool SET archived_at = NULL, updated_at = CURRENT_TIMESTAMP WHERE id = ?", (spool_id,))
        con.commit()
        ws_broadcast_inventory_changed()
        return 200, _spool_response(_load_spool(con, spool_id))
    finally:
        con.close()


def spools_reset_consumed(spool_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _load_spool(con, spool_id) is None:
            return 404, {"detail": "Spool not found"}
        con.execute(
            "UPDATE spool SET weight_used_baseline = weight_used, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (spool_id,),
        )
        con.commit()
        ws_broadcast_inventory_changed()
        return 200, _spool_response(_load_spool(con, spool_id))
    finally:
        con.close()


_ASSIGNMENT_COLUMNS = "id, spool_id, printer_id, ams_id, tray_id, fingerprint_color, fingerprint_type, created_at"


def _assignment_response(con: sqlite3.Connection, row: sqlite3.Row | dict) -> dict:
    printer = con.execute("SELECT name, model FROM printers WHERE id = ?", (row["printer_id"],)).fetchone()
    spool = _load_spool(con, int(row["spool_id"]))
    return {
        "id": int(row["id"]), "spool_id": int(row["spool_id"]), "printer_id": int(row["printer_id"]),
        "printer_name": printer["name"] if printer else None,
        "ams_id": int(row["ams_id"]), "tray_id": int(row["tray_id"]),
        "fingerprint_color": row["fingerprint_color"], "fingerprint_type": row["fingerprint_type"],
        "created_at": _iso(row["created_at"]),
        "spool": _spool_response(spool) if spool else None,
        "configured": False, "pending_config": False, "printer_offline": True,
        "ams_label": None, "printer_model": (printer["model"] if printer else None),
    }


def assignments_list(printer_id: int | None = None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        sql = f"SELECT {_ASSIGNMENT_COLUMNS} FROM spool_assignment "
        params: tuple = ()
        if printer_id is not None:
            sql += "WHERE printer_id = ? "
            params = (printer_id,)
        sql += "ORDER BY id"
        rows = con.execute(sql, params).fetchall()
        return 200, [_assignment_response(con, r) for r in rows]
    finally:
        con.close()


def assignments_create(assigned_by_user_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        spool_id = _opt_int(payload, "spool_id", None)
        printer_id = _opt_int(payload, "printer_id", None)
        ams_id = _opt_int(payload, "ams_id", None)
        tray_id = _opt_int(payload, "tray_id", None)
        if spool_id is None or printer_id is None or ams_id is None or tray_id is None:
            raise _ValidationError(422)
        if spool_id <= 0 or printer_id <= 0:
            raise _ValidationError(422)
        move = _opt_bool(payload, "move", False)
        con = db_connect()
        try:
            if _load_printer(con, printer_id) is None:
                return 404, {"detail": "Printer not found"}
            spool = _load_spool(con, spool_id)
            if spool is None:
                return 404, {"detail": "Spool not found"}
            if spool["archived_at"] is not None:
                return 400, {"detail": "Cannot assign an archived spool"}
            user_value = assigned_by_user_id if assigned_by_user_id and assigned_by_user_id > 0 else None
            vacated: list[tuple[int, int, int]] = []
            try:
                if move:
                    vacated = [(int(r["printer_id"]), int(r["ams_id"]), int(r["tray_id"])) for r in con.execute(
                        "SELECT printer_id, ams_id, tray_id FROM spool_assignment WHERE spool_id = ? ORDER BY id",
                        (spool_id,),
                    ).fetchall() if (int(r["printer_id"]), int(r["ams_id"]), int(r["tray_id"]))
                        != (printer_id, ams_id, tray_id)]
                    con.execute("DELETE FROM spool_assignment WHERE spool_id = ?", (spool_id,))
                con.execute(
                    "INSERT INTO spool_assignment (spool_id, printer_id, ams_id, tray_id, fingerprint_color, "
                    "fingerprint_type, assigned_by_user_id, created_at) VALUES (?, ?, ?, ?, NULL, NULL, ?, CURRENT_TIMESTAMP) "
                    "ON CONFLICT(printer_id, ams_id, tray_id) DO UPDATE SET spool_id = excluded.spool_id, "
                    "fingerprint_color = NULL, fingerprint_type = NULL, assigned_by_user_id = excluded.assigned_by_user_id, "
                    "created_at = CURRENT_TIMESTAMP",
                    (spool_id, printer_id, ams_id, tray_id, user_value),
                )
                con.commit()
            except sqlite3.Error:
                con.rollback()
                return 500, {"detail": "Failed to assign spool"}
            for v_printer, v_ams, v_tray in vacated:
                ws_broadcast_spool_assignment_changed(v_printer, v_ams, v_tray)
            ws_broadcast_spool_assignment_changed(printer_id, ams_id, tray_id)
            row = con.execute(
                f"SELECT {_ASSIGNMENT_COLUMNS} FROM spool_assignment WHERE printer_id = ? AND ams_id = ? AND tray_id = ?",
                (printer_id, ams_id, tray_id),
            ).fetchone()
            return 200, _assignment_response(con, row)
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def assignments_delete(printer_id: int, ams_id: int, tray_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        cur = con.execute(
            "DELETE FROM spool_assignment WHERE printer_id = ? AND ams_id = ? AND tray_id = ?",
            (printer_id, ams_id, tray_id),
        )
        con.commit()
        if cur.rowcount == 0:
            return 404, {"detail": "Assignment not found"}
        ws_broadcast_spool_assignment_changed(printer_id, ams_id, tray_id)
        return 200, {"status": "deleted"}
    finally:
        con.close()


# ---- Phase 2b: printer locations (upstream #2962) ---------------------------

_ICON_RE = re.compile(r"^[a-z0-9-]{1,50}$")
_HEX_COLOR_RE = re.compile(r"^#[0-9a-fA-F]{6}$")
_DUPLICATE_LOCATION = "A location with this name already exists"


def _normalize_location_name(value: object) -> str | None:
    if value is None:
        return None
    if not isinstance(value, str):
        raise _ValidationError(422)
    value = value.strip()
    if not value:
        return None
    if len(value) > 100:
        raise _ValidationError(422)
    return value


def _existing_location_name(value: object) -> str:
    if not isinstance(value, str) or not value.strip():
        raise _ValidationError(422)
    return value.strip()


def _style_field(payload: dict, key: str, pattern: re.Pattern[str]) -> tuple[bool, str | None]:
    if key not in payload:
        return False, None
    value = payload[key]
    if value is None:
        return True, None
    if not isinstance(value, str):
        raise _ValidationError(422)
    if not value.strip():
        return True, None
    if pattern.fullmatch(value) is None:
        raise _ValidationError(422)
    return True, value


def _printer_location_counts(con: sqlite3.Connection) -> dict[str, int]:
    rows = con.execute(
        "SELECT location, count(*) FROM printers WHERE location IS NOT NULL AND trim(location) <> '' "
        "GROUP BY location"
    ).fetchall()
    return {r[0]: int(r[1]) for r in rows}


def _printer_location_name_taken(con: sqlite3.Connection, name: str, ignore: str | None = None) -> bool:
    key = name.casefold()
    rows = [r[0] for r in con.execute("SELECT name FROM printer_locations").fetchall()]
    used = [r[0] for r in con.execute(
        "SELECT DISTINCT location FROM printers WHERE location IS NOT NULL AND trim(location) <> ''"
    ).fetchall()]
    return any(n.casefold() == key and n != ignore for n in (*rows, *used))


def _printer_location_conflicts(con: sqlite3.Connection, name: str) -> bool:
    if con.execute("SELECT 1 FROM printer_locations WHERE name = ?", (name,)).fetchone():
        return False
    if name in _printer_location_counts(con):
        return False
    return _printer_location_name_taken(con, name)


def _natural_sort_key(value: str) -> list[tuple[int, object]]:
    out: list[tuple[int, object]] = []
    for chunk in re.split(r"(\d+)", value):
        if chunk.isdigit():
            out.append((0, int(chunk)))
        else:
            out.append((1, chunk.lower()))
    return out


def _location_grantees(con: sqlite3.Connection, names) -> list[str]:
    out: set[str] = set()
    for name in names:
        for row in con.execute(
            "SELECT DISTINCT g.name FROM group_locations gl JOIN groups g ON g.id = gl.group_id "
            "WHERE gl.location = ?", (name,),
        ).fetchall():
            out.add(row[0])
    return sorted(out)


def _check_location_access_change(con: sqlite3.Connection, caller: dict, grantees: list[str]):
    if not grantees or not _setting_bool(con, "auth_enabled", False):
        return None
    if caller.get("has_user") and caller.get("is_admin"):
        return None
    detail = ("This changes which printers the groups " + ", ".join(grantees)
              + " can access through their locations. Only an admin can do that.")
    return 403, {"detail": detail}


def printer_locations_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        counts = _printer_location_counts(con)
        rows = con.execute("SELECT * FROM printer_locations ORDER BY id").fetchall()
        out: dict[str, dict] = {
            r["name"]: {"id": int(r["id"]), "name": r["name"], "icon": r["icon"], "color": r["color"],
                        "printer_count": counts.get(r["name"], 0)}
            for r in rows
        }
        for name, count in counts.items():
            if name not in out:
                out[name] = {"id": None, "name": name, "icon": None, "color": None, "printer_count": count}
        return 200, sorted(out.values(), key=lambda loc: _natural_sort_key(loc["name"]))
    finally:
        con.close()


def printer_locations_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        name = _normalize_location_name(payload.get("name"))
        if name is None:
            raise _ValidationError(422)
        _, icon = _style_field(payload, "icon", _ICON_RE)
        _, color = _style_field(payload, "color", _HEX_COLOR_RE)
        con = db_connect()
        try:
            if con.execute("SELECT 1 FROM printer_locations WHERE name = ?", (name,)).fetchone() \
                    or _printer_location_conflicts(con, name):
                return 409, {"detail": _DUPLICATE_LOCATION}
            cur = con.execute(
                "INSERT INTO printer_locations (name, icon, color) VALUES (?, ?, ?)", (name, icon, color),
            )
            con.commit()
            row = con.execute("SELECT * FROM printer_locations WHERE id = ?", (int(cur.lastrowid),)).fetchone()
            ws_broadcast_printer_locations_changed()
            return 201, {"id": int(row["id"]), "name": row["name"], "icon": row["icon"], "color": row["color"],
                         "printer_count": _printer_location_counts(con).get(name, 0)}
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def printer_locations_update(caller: dict, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict) or payload.get("name") is None:
            raise _ValidationError(422)
        name = _existing_location_name(payload["name"])
        new_name = None
        if payload.get("new_name") is not None:
            new_name = _normalize_location_name(payload["new_name"])
            if new_name is None:
                raise _ValidationError(422)
        icon_p, icon = _style_field(payload, "icon", _ICON_RE)
        color_p, color = _style_field(payload, "color", _HEX_COLOR_RE)
        con = db_connect()
        try:
            row = con.execute("SELECT * FROM printer_locations WHERE name = ?", (name,)).fetchone()
            counts = _printer_location_counts(con)
            if row is None and name not in counts:
                return 404, {"detail": "Location not found"}
            final_name = name
            if new_name is not None and new_name != name:
                if _printer_location_name_taken(con, new_name, ignore=name):
                    return 409, {"detail": _DUPLICATE_LOCATION}
                err = _check_location_access_change(con, caller, _location_grantees(con, [new_name]))
                if err is not None:
                    return err
                con.execute(
                    "UPDATE printers SET location = ?, updated_at = CURRENT_TIMESTAMP WHERE location = ?",
                    (new_name, name),
                )
                holders = [r[0] for r in con.execute(
                    "SELECT group_id FROM group_locations WHERE location = ?", (name,)).fetchall()]
                if holders:
                    con.execute("DELETE FROM group_locations WHERE location = ?", (name,))
                    for gid in holders:
                        con.execute(
                            "INSERT OR IGNORE INTO group_locations (group_id, location) VALUES (?, ?)",
                            (gid, new_name),
                        )
                final_name = new_name
            if row is None:
                final_icon = icon if icon_p else None
                final_color = color if color_p else None
                cur = con.execute(
                    "INSERT INTO printer_locations (name, icon, color) VALUES (?, ?, ?)",
                    (final_name, final_icon, final_color),
                )
                row_id = int(cur.lastrowid)
            else:
                final_icon = icon if icon_p else row["icon"]
                final_color = color if color_p else row["color"]
                con.execute(
                    "UPDATE printer_locations SET name = ?, icon = ?, color = ?, updated_at = CURRENT_TIMESTAMP "
                    "WHERE id = ?", (final_name, final_icon, final_color, row["id"]),
                )
                row_id = int(row["id"])
            con.commit()
            ws_broadcast_printer_locations_changed()
            return 200, {"id": row_id, "name": final_name, "icon": final_icon, "color": final_color,
                         "printer_count": _printer_location_counts(con).get(final_name, 0)}
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def printer_locations_delete(caller: dict, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        raw_names = payload.get("names")
        if not isinstance(raw_names, list) or not (1 <= len(raw_names) <= 500):
            raise _ValidationError(422)
        names: list[str] = []
        for raw in raw_names:
            name = _existing_location_name(raw)
            if name not in names:
                names.append(name)
        con = db_connect()
        try:
            err = _check_location_access_change(con, caller, _location_grantees(con, names))
            if err is not None:
                return err
            counts = _printer_location_counts(con)
            rows = {r["name"] for r in con.execute("SELECT name FROM printer_locations").fetchall()}
            deleted = sum(1 for name in names if name in rows or name in counts)
            ungrouped = 0
            for name in names:
                cur = con.execute(
                    "UPDATE printers SET location = NULL, updated_at = CURRENT_TIMESTAMP WHERE location = ?",
                    (name,),
                )
                ungrouped += cur.rowcount
                con.execute("DELETE FROM printer_locations WHERE name = ?", (name,))
                con.execute("DELETE FROM group_locations WHERE location = ?", (name,))
            con.commit()
            ws_broadcast_printer_locations_changed()
            return 200, {"deleted": deleted, "printers_ungrouped": ungrouped}
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def printer_locations_assign(caller: dict, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        raw_ids = payload.get("printer_ids")
        if not isinstance(raw_ids, list) or not (1 <= len(raw_ids) <= 1000):
            raise _ValidationError(422)
        ids: list[int] = []
        for raw in raw_ids:
            if not _is_integer(raw):
                raise _ValidationError(422)
            if raw not in ids:
                ids.append(raw)
        location = _normalize_location_name(payload.get("location"))
        con = db_connect()
        try:
            if location is not None and _printer_location_conflicts(con, location):
                return 409, {"detail": _DUPLICATE_LOCATION}
            rows: dict[int, sqlite3.Row] = {}
            missing: list[int] = []
            for pid in ids:
                row = _load_printer(con, pid)
                if row is None:
                    missing.append(pid)
                else:
                    rows[pid] = row
            if missing:
                return 404, {"detail": "Printer not found: " + ", ".join(str(v) for v in sorted(missing))}
            leaving = {row["location"] for row in rows.values() if row["location"] != location}
            if leaving:
                # A granted target counts too: moving printers into it changes access (#1727).
                names = [n for n in leaving if n] + ([location] if location else [])
                err = _check_location_access_change(con, caller, _location_grantees(con, names))
                if err is not None:
                    return err
            moved = 0
            for pid in ids:
                cur = con.execute(
                    "UPDATE printers SET location = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (location, pid),
                )
                moved += cur.rowcount
            con.commit()
            ws_broadcast_printer_locations_changed()
            return 200, {"moved": moved}
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


# ---- Phase 2c: maintenance tracking (mirrors bam_maintenance.cpp) -----------

_MAINT_DEFAULTS = [
    ("Clean Carbon Rods", "Wipe carbon rods with a dry cloth", 100.0, "Sparkles"),
    ("Lubricate Steel Rods", "Apply lubricant to steel rods for smooth motion", 50.0, "Droplet"),
    ("Clean Steel Rods", "Wipe steel rods with a dry cloth", 100.0, "Sparkles"),
    ("Lubricate Linear Rails", "Apply lubricant to linear rails for smooth motion", 50.0, "Droplet"),
    ("Clean Linear Rails", "Wipe linear rails with a dry cloth to remove dust and debris", 100.0, "Sparkles"),
    ("Clean Nozzle/Hotend", "Clean nozzle exterior and perform cold pull if needed", 100.0, "Flame"),
    ("Check Belt Tension", "Verify and adjust belt tension for X/Y axes", 200.0, "Ruler"),
    ("Clean Build Plate", "Deep clean build plate with IPA or soap", 25.0, "Square"),
    ("Check PTFE Tube", "Inspect PTFE tube for wear or discoloration", 500.0, "Cable"),
]
_MAINT_INTERVAL_TYPES = ("hours", "days", "prints", "grams")
_MAINT_NOTES_MAX = 10000
_MAINT_TYPE_COLUMNS = ("id, name, description, default_interval_hours, interval_type, icon, wiki_url, is_system, "
                       "is_deleted, created_at")
_MAINT_ITEM_COLUMNS = ("id, printer_id, maintenance_type_id, custom_interval_hours, custom_interval_type, enabled, "
                       "last_performed_at, last_performed_hours, last_performed_prints, last_performed_grams, "
                       "created_at, updated_at")
_MAINT_LOG_COLUMNS = ("id, printer_id, printer_name, maintenance_type_id, maintenance_type_name, hours_at_maintenance, "
                      "notes, performed_by_id, performed_by_username, performed_at")


def _maint_ensure_defaults(con: sqlite3.Connection) -> None:
    for name, desc, hours, icon in _MAINT_DEFAULTS:
        if con.execute("SELECT 1 FROM maintenance_types WHERE is_system = 1 AND name = ? LIMIT 1", (name,)).fetchone():
            continue
        con.execute(
            "INSERT INTO maintenance_types (name, description, default_interval_hours, interval_type, icon, wiki_url, "
            "is_system, is_deleted) VALUES (?, ?, ?, 'hours', ?, NULL, 1, 0)", (name, desc, hours, icon))


def _maint_type_response(row: sqlite3.Row) -> dict:
    return {
        "name": row["name"], "description": row["description"],
        "default_interval_hours": float(row["default_interval_hours"]),
        "interval_type": row["interval_type"] or "hours", "icon": row["icon"], "wiki_url": row["wiki_url"],
        "id": int(row["id"]), "is_system": bool(row["is_system"]), "created_at": _iso(row["created_at"]),
    }


def _maint_load_type(con: sqlite3.Connection, type_id: int) -> sqlite3.Row | None:
    return con.execute(f"SELECT {_MAINT_TYPE_COLUMNS} FROM maintenance_types WHERE id = ?", (type_id,)).fetchone()


def _maint_load_item(con: sqlite3.Connection, item_id: int) -> sqlite3.Row | None:
    return con.execute(f"SELECT {_MAINT_ITEM_COLUMNS} FROM printer_maintenance WHERE id = ?", (item_id,)).fetchone()


def _maint_item_response(con: sqlite3.Connection, item: sqlite3.Row) -> dict:
    t = _maint_load_type(con, int(item["maintenance_type_id"]))
    return {
        "id": int(item["id"]), "printer_id": int(item["printer_id"]),
        "maintenance_type_id": int(item["maintenance_type_id"]),
        "maintenance_type": _maint_type_response(t) if t is not None else None,
        "custom_interval_hours": item["custom_interval_hours"], "enabled": bool(item["enabled"]),
        "last_performed_at": _iso(item["last_performed_at"]),
        "last_performed_hours": float(item["last_performed_hours"]),
        "created_at": _iso(item["created_at"]), "updated_at": _iso(item["updated_at"]),
    }


def _maint_load_printer(con: sqlite3.Connection, printer_id: int) -> sqlite3.Row | None:
    return con.execute(
        "SELECT id, name, model, runtime_seconds, print_hours_offset, print_count, filament_grams_total, is_active, "
        "created_at FROM printers WHERE id = ?", (printer_id,)).fetchone()


def _maint_total_hours(printer: sqlite3.Row) -> float:
    return float(printer["runtime_seconds"] or 0) / 3600.0 + float(printer["print_hours_offset"] or 0.0)


def _maint_status_values(type_row: sqlite3.Row, item: sqlite3.Row, printer: sqlite3.Row, total_hours: float,
                         now: int, after_reset: bool) -> dict:
    custom_hours = item["custom_interval_hours"]
    interval = float(custom_hours) if custom_hours else float(type_row["default_interval_hours"])
    interval_type = item["custom_interval_type"] or type_row["interval_type"] or "hours"
    hours_since = 0.0 if after_reset else total_hours - float(item["last_performed_hours"])
    sv = {"interval_hours": interval, "interval_type": interval_type, "enabled": bool(item["enabled"]),
          "hours_since": hours_since, "hours_until": 0.0, "days_since": None, "days_until": None,
          "count_since": None, "count_until": None, "is_due": False, "is_warning": False,
          "last_performed_at": item["last_performed_at"]}
    if after_reset:
        sv["hours_until"] = interval if interval_type == "hours" else 0.0
        if interval_type == "days":
            sv["days_since"], sv["days_until"] = 0.0, interval
        elif interval_type in ("prints", "grams"):
            sv["count_since"], sv["count_until"] = 0.0, interval
        return sv
    if interval_type in ("prints", "grams"):
        if interval_type == "prints":
            sv["count_since"] = float((printer["print_count"] or 0) - (item["last_performed_prints"] or 0))
        else:
            sv["count_since"] = float(printer["filament_grams_total"] or 0.0) - float(item["last_performed_grams"] or 0.0)
        sv["count_until"] = interval - sv["count_since"]
        sv["is_due"] = sv["count_until"] <= 0
        sv["is_warning"] = sv["count_until"] <= interval * 0.1 and not sv["is_due"]
    elif interval_type == "days":
        if item["last_performed_at"]:
            performed = _dt_epoch(item["last_performed_at"])
            sv["days_since"] = ((now - performed) / 86400.0) if performed is not None else interval + 1.0
        else:
            sv["days_since"] = interval + 1.0
        sv["days_until"] = interval - sv["days_since"]
        sv["is_due"] = sv["days_until"] <= 0
        sv["is_warning"] = sv["days_until"] <= interval * 0.1 and not sv["is_due"]
    else:
        sv["hours_until"] = interval - hours_since
        sv["is_due"] = sv["hours_until"] <= 0
        sv["is_warning"] = sv["hours_until"] <= interval * 0.1 and not sv["is_due"]
    return sv


def _maint_status_response(printer: sqlite3.Row, item_id: int, type_row: sqlite3.Row, sv: dict,
                           total_hours: float) -> dict:
    return {
        "id": int(item_id), "printer_id": int(printer["id"]), "printer_name": printer["name"],
        "printer_model": printer["model"], "maintenance_type_id": int(type_row["id"]),
        "maintenance_type_name": type_row["name"], "maintenance_type_icon": type_row["icon"],
        "maintenance_type_wiki_url": type_row["wiki_url"], "enabled": bool(sv["enabled"]),
        "interval_hours": sv["interval_hours"], "interval_type": sv["interval_type"],
        "current_hours": total_hours, "hours_since_maintenance": sv["hours_since"],
        "hours_until_due": sv["hours_until"], "days_since_maintenance": sv["days_since"],
        "days_until_due": sv["days_until"], "count_since_maintenance": sv["count_since"],
        "count_until_due": sv["count_until"], "is_due": bool(sv["is_due"]), "is_warning": bool(sv["is_warning"]),
        "last_performed_at": _iso(sv["last_performed_at"]),
    }


def _maint_get_or_create_item(con: sqlite3.Connection, printer: sqlite3.Row, type_row: sqlite3.Row) -> sqlite3.Row:
    row = con.execute("SELECT * FROM printer_maintenance WHERE printer_id = ? AND maintenance_type_id = ?",
                      (printer["id"], type_row["id"])).fetchone()
    if row is not None:
        return row
    con.execute(
        "INSERT INTO printer_maintenance (printer_id, maintenance_type_id, enabled, last_performed_hours, "
        "last_performed_prints, last_performed_grams) VALUES (?, ?, 1, 0.0, ?, ?)",
        (printer["id"], type_row["id"], printer["print_count"] or 0, printer["filament_grams_total"] or 0.0))
    return con.execute("SELECT * FROM printer_maintenance WHERE printer_id = ? AND maintenance_type_id = ?",
                       (printer["id"], type_row["id"])).fetchone()


def _maint_overview(con: sqlite3.Connection, printer: sqlite3.Row) -> dict:
    _maint_ensure_defaults(con)
    total = _maint_total_hours(printer)
    now = _now()
    types = con.execute("SELECT * FROM maintenance_types WHERE is_deleted = 0 ORDER BY id").fetchall()
    existing = {int(r["maintenance_type_id"]): r for r in con.execute(
        "SELECT * FROM printer_maintenance WHERE printer_id = ?", (printer["id"],)).fetchall()}
    items, due_count, warning_count = [], 0, 0
    for type_row in types:
        item = existing.get(int(type_row["id"]))
        if item is None:
            if not type_row["is_system"]:
                continue
            item = _maint_get_or_create_item(con, printer, type_row)
        sv = _maint_status_values(type_row, item, printer, total, now, False)
        if item["enabled"]:
            if sv["is_due"]:
                due_count += 1
            elif sv["is_warning"]:
                warning_count += 1
        items.append(_maint_status_response(printer, int(item["id"]), type_row, sv, total))
    con.commit()
    return {"printer_id": int(printer["id"]), "printer_name": printer["name"], "printer_model": printer["model"],
            "total_print_hours": total, "maintenance_items": items, "due_count": due_count,
            "warning_count": warning_count}


def _maint_active_printers(con: sqlite3.Connection) -> list[sqlite3.Row]:
    ids = [int(r["id"]) for r in con.execute("SELECT id FROM printers WHERE is_active = 1 ORDER BY id").fetchall()]
    return [p for p in (_maint_load_printer(con, i) for i in ids) if p is not None]


def maintenance_types_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        _maint_ensure_defaults(con)
        con.commit()
        rows = con.execute("SELECT * FROM maintenance_types WHERE is_deleted = 0 "
                           "ORDER BY is_system DESC, name").fetchall()
        return 200, [_maint_type_response(r) for r in rows]
    finally:
        con.close()


def maintenance_types_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        name = _req_str(payload, "name", 100)
        description = _opt_str(payload, "description", 100000)
        hours = _opt_num(payload, "default_interval_hours", 100.0)
        if hours < 1.0:
            raise _ValidationError(422)
        interval_type = payload.get("interval_type", "hours")
        if interval_type is None:
            interval_type = "hours"
        if not isinstance(interval_type, str) or interval_type not in _MAINT_INTERVAL_TYPES:
            raise _ValidationError(422)
        icon = _opt_str(payload, "icon", 200)
        wiki_url = _opt_str(payload, "wiki_url", 500)
        con = db_connect()
        try:
            cur = con.execute(
                "INSERT INTO maintenance_types (name, description, default_interval_hours, interval_type, icon, "
                "wiki_url, is_system, is_deleted) VALUES (?, ?, ?, ?, ?, ?, 0, 0)",
                (name, description, hours, interval_type, icon, wiki_url))
            con.commit()
            return 200, _maint_type_response(_maint_load_type(con, int(cur.lastrowid)))
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def maintenance_types_update(type_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _maint_load_type(con, type_id)
        if row is None:
            return 404, {"detail": "Maintenance type not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            data = dict(row)
            if payload.get("name") is not None:
                data["name"] = _req_str(payload, "name", 100)
            if "description" in payload:
                desc = payload["description"]
                if desc is not None and not isinstance(desc, str):
                    raise _ValidationError(422)
                if desc is not None and len(desc) > 100000:
                    raise _ValidationError(422)
                data["description"] = desc
            if payload.get("default_interval_hours") is not None:
                hours = _opt_num(payload, "default_interval_hours", None)
                if hours is None or hours < 1.0:
                    raise _ValidationError(422)
                data["default_interval_hours"] = hours
            if payload.get("interval_type") is not None:
                it = payload["interval_type"]
                if not isinstance(it, str) or it not in _MAINT_INTERVAL_TYPES:
                    raise _ValidationError(422)
                data["interval_type"] = it
            for key in ("icon", "wiki_url"):
                if key in payload:
                    val = payload[key]
                    if val is not None and not isinstance(val, str):
                        raise _ValidationError(422)
                    if val is not None and len(val) > (200 if key == "icon" else 500):
                        raise _ValidationError(422)
                    data[key] = val
            if row["is_system"] and (data["name"] != row["name"] or data["description"] != row["description"]):
                return 400, {"detail": "The name and description of a default maintenance type can't be changed"}
            con.execute(
                "UPDATE maintenance_types SET name = ?, description = ?, default_interval_hours = ?, interval_type = ?, "
                "icon = ?, wiki_url = ? WHERE id = ?",
                (data["name"], data["description"], data["default_interval_hours"], data["interval_type"],
                 data["icon"], data["wiki_url"], type_id))
            con.commit()
            return 200, _maint_type_response(_maint_load_type(con, type_id))
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def maintenance_types_delete(type_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _maint_load_type(con, type_id)
        if row is None:
            return 404, {"detail": "Maintenance type not found"}
        if row["is_system"]:
            con.execute("UPDATE maintenance_types SET is_deleted = 1 WHERE id = ?", (type_id,))
        else:
            con.execute("DELETE FROM maintenance_types WHERE id = ?", (type_id,))
        con.commit()
        return 200, {"status": "deleted"}
    finally:
        con.close()


def maintenance_restore_defaults() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        _maint_ensure_defaults(con)
        cur = con.execute("UPDATE maintenance_types SET is_deleted = 0 WHERE is_system = 1 AND is_deleted = 1")
        con.commit()
        return 200, {"restored": cur.rowcount}
    finally:
        con.close()


def maintenance_printer_overview(printer_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        printer = _maint_load_printer(con, printer_id)
        if printer is None:
            return 404, {"detail": "Printer not found"}
        return 200, _maint_overview(con, printer)
    finally:
        con.close()


def maintenance_overview() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        _maint_ensure_defaults(con)
        con.commit()
        return 200, [_maint_overview(con, p) for p in _maint_active_printers(con)]
    finally:
        con.close()


def maintenance_item_update(item_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        item = _maint_load_item(con, item_id)
        if item is None:
            return 404, {"detail": "Maintenance item not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            data = dict(item)
            if "custom_interval_hours" in payload:
                val = payload["custom_interval_hours"]
                if val is not None:
                    if isinstance(val, bool) or not isinstance(val, (int, float)) or not math.isfinite(val):
                        raise _ValidationError(422)
                    data["custom_interval_hours"] = float(val)
                else:
                    data["custom_interval_hours"] = None
            if "custom_interval_type" in payload:
                val = payload["custom_interval_type"]
                if val is not None and (not isinstance(val, str) or val not in _MAINT_INTERVAL_TYPES):
                    raise _ValidationError(422)
                data["custom_interval_type"] = val
            if payload.get("enabled") is not None:
                data["enabled"] = _opt_bool(payload, "enabled", None)
            con.execute(
                "UPDATE printer_maintenance SET custom_interval_hours = ?, custom_interval_type = ?, enabled = ?, "
                "updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                (data["custom_interval_hours"], data["custom_interval_type"], 1 if data["enabled"] else 0, item_id))
            con.commit()
            return 200, _maint_item_response(con, _maint_load_item(con, item_id))
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def maintenance_assign(printer_id: int, type_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        printer = _maint_load_printer(con, printer_id)
        if printer is None:
            return 404, {"detail": "Printer not found"}
        if _maint_load_type(con, type_id) is None:
            return 404, {"detail": "Maintenance type not found"}
        if con.execute("SELECT 1 FROM printer_maintenance WHERE printer_id = ? AND maintenance_type_id = ?",
                       (printer_id, type_id)).fetchone():
            return 400, {"detail": "Maintenance type already assigned to this printer"}
        cur = con.execute(
            "INSERT INTO printer_maintenance (printer_id, maintenance_type_id, enabled, last_performed_hours, "
            "last_performed_prints, last_performed_grams) VALUES (?, ?, 1, 0.0, ?, ?)",
            (printer_id, type_id, printer["print_count"] or 0, printer["filament_grams_total"] or 0.0))
        con.commit()
        return 200, _maint_item_response(con, _maint_load_item(con, int(cur.lastrowid)))
    finally:
        con.close()


def maintenance_item_remove(item_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        item = _maint_load_item(con, item_id)
        if item is None:
            return 404, {"detail": "Maintenance item not found"}
        type_row = _maint_load_type(con, int(item["maintenance_type_id"]))
        if type_row is not None and type_row["is_system"]:
            return 400, {"detail": "Cannot remove system maintenance types"}
        con.execute("DELETE FROM printer_maintenance WHERE id = ?", (item_id,))
        con.commit()
        return 200, {"status": "removed"}
    finally:
        con.close()


def maintenance_item_perform(item_id: int, payload: object, caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if payload is not None and not isinstance(payload, dict):
            raise _ValidationError(422)
        notes = None
        if isinstance(payload, dict) and payload.get("notes") is not None:
            if not isinstance(payload.get("notes"), str):
                raise _ValidationError(422)
            notes = payload["notes"].strip()
            if len(notes) > _MAINT_NOTES_MAX:
                raise _ValidationError(422)
            notes = notes or None
        con = db_connect()
        try:
            item = _maint_load_item(con, item_id)
            if item is None:
                return 404, {"detail": "Maintenance item not found"}
            type_row = _maint_load_type(con, int(item["maintenance_type_id"]))
            printer = _maint_load_printer(con, int(item["printer_id"]))
            if type_row is None or printer is None:
                return 500, {"detail": "Printer or maintenance type missing"}
            current_hours = _maint_total_hours(printer)
            now = _now()
            now_s = _utc_from_epoch(now)
            cur = con.execute(
                "INSERT INTO maintenance_history (printer_maintenance_id, performed_at, hours_at_maintenance, notes) "
                "VALUES (?, ?, ?, ?)", (item_id, now_s, current_hours, notes))
            history_id = int(cur.lastrowid)
            actor_id = actor_name = None
            if caller and caller.get("auth_enabled"):
                if caller.get("has_user"):
                    actor_id, actor_name = int(caller["user_id"]), caller["username"]
                elif caller.get("via_api_key") and caller.get("username"):
                    name = caller["username"]
                    if name.startswith("api-key:"):
                        name = name[8:]
                    actor_name = ("API key: " + name)[:100]
            con.execute(
                "INSERT INTO maintenance_log_entries (printer_id, printer_name, maintenance_type_id, "
                "maintenance_type_name, hours_at_maintenance, notes, performed_by_id, performed_by_username, "
                "performed_at, history_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (printer["id"], printer["name"], type_row["id"], type_row["name"], current_hours, notes,
                 actor_id, actor_name, now_s, history_id))
            con.execute(
                "UPDATE printer_maintenance SET last_performed_at = ?, last_performed_hours = ?, "
                "last_performed_prints = ?, last_performed_grams = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                (now_s, current_hours, printer["print_count"] or 0, printer["filament_grams_total"] or 0.0, item_id))
            con.commit()
            item = _maint_load_item(con, item_id)
            sv = _maint_status_values(type_row, item, printer, current_hours, now, True)
            return 200, _maint_status_response(printer, item_id, type_row, sv, current_hours)
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def maintenance_item_history(item_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _maint_load_item(con, item_id) is None:
            return 200, []
        rows = con.execute(
            "SELECT id, printer_maintenance_id, performed_at, hours_at_maintenance, notes FROM maintenance_history "
            "WHERE printer_maintenance_id = ? ORDER BY performed_at DESC", (item_id,)).fetchall()
        return 200, [{"id": int(r["id"]), "printer_maintenance_id": int(r["printer_maintenance_id"]),
                      "performed_at": _iso(r["performed_at"]),
                      "hours_at_maintenance": float(r["hours_at_maintenance"]), "notes": r["notes"]} for r in rows]
    finally:
        con.close()


def maintenance_printer_log(printer_id: int, limit: int = 50, offset: int = 0) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if limit < 1 or limit > 500 or offset < 0:
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        if _maint_load_printer(con, printer_id) is None:
            return 404, {"detail": "Printer not found"}
        total = int(con.execute("SELECT count(*) FROM maintenance_log_entries WHERE printer_id = ?",
                                (printer_id,)).fetchone()[0])
        rows = con.execute(
            f"SELECT {_MAINT_LOG_COLUMNS} FROM maintenance_log_entries WHERE printer_id = ? "
            "ORDER BY performed_at DESC, id DESC LIMIT ? OFFSET ?", (printer_id, limit, offset)).fetchall()
        return 200, {"items": [dict(r) | {"performed_at": _iso(r["performed_at"])} for r in rows], "total": total}
    finally:
        con.close()


def maintenance_log_delete_older(older_than_days: int, printer_id: int | None = None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if older_than_days < 1 or older_than_days > 36500:
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        cutoff = _utc_from_epoch(_now() - older_than_days * 86400)
        if printer_id is not None:
            if _maint_load_printer(con, printer_id) is None:
                return 404, {"detail": "Printer not found"}
            where, params = "printer_id = ? AND performed_at < ?", (printer_id, cutoff)
        else:
            where, params = "performed_at < ?", (cutoff,)
        history_ids = [int(r[0]) for r in con.execute(
            f"SELECT history_id FROM maintenance_log_entries WHERE {where} AND history_id IS NOT NULL", params).fetchall()]
        for hid in history_ids:
            con.execute("DELETE FROM maintenance_history WHERE id = ?", (hid,))
        cur = con.execute(f"DELETE FROM maintenance_log_entries WHERE {where}", params)
        con.commit()
        return 200, {"deleted": cur.rowcount}
    finally:
        con.close()


def maintenance_log_delete_entry(entry_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute("SELECT history_id FROM maintenance_log_entries WHERE id = ?", (entry_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Maintenance log entry not found"}
        if row["history_id"] is not None:
            con.execute("DELETE FROM maintenance_history WHERE id = ?", (row["history_id"],))
        con.execute("DELETE FROM maintenance_log_entries WHERE id = ?", (entry_id,))
        con.commit()
        return 200, {"status": "deleted", "id": entry_id}
    finally:
        con.close()


def maintenance_summary() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        _maint_ensure_defaults(con)
        con.commit()
        total_due = total_warning = 0
        issues = []
        for printer in _maint_active_printers(con):
            ov = _maint_overview(con, printer)
            total_due += ov["due_count"]
            total_warning += ov["warning_count"]
            if ov["due_count"] or ov["warning_count"]:
                issues.append({"printer_id": ov["printer_id"], "printer_name": ov["printer_name"],
                               "due_count": ov["due_count"], "warning_count": ov["warning_count"]})
        return 200, {"total_due": total_due, "total_warning": total_warning, "printers_with_issues": issues}
    finally:
        con.close()


def maintenance_printer_set_hours(printer_id: int, total_hours: float) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not math.isfinite(total_hours):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        printer = _maint_load_printer(con, printer_id)
        if printer is None:
            return 404, {"detail": "Printer not found"}
        runtime_hours = float(printer["runtime_seconds"] or 0) / 3600.0
        offset = max(0.0, total_hours - runtime_hours)
        con.execute("UPDATE printers SET print_hours_offset = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (offset, printer_id))
        con.commit()
        return 200, {"printer_id": printer_id, "total_hours": total_hours, "runtime_hours": runtime_hours,
                     "offset_hours": offset}
    finally:
        con.close()


def _maint_csv_safe(value: object) -> object:
    if not isinstance(value, str) or not value:
        return value
    if value[0] in "\t\r\n" or value.lstrip().startswith(("=", "+", "-", "@")):
        return "'" + value
    return value


def maintenance_log_csv(printer_id: int | None = None) -> tuple[int, object, str | None]:
    """Returns (status, bytes_or_error_dict, filename); Excel-friendly UTF-8 BOM CSV."""
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, None
    con = db_connect()
    try:
        scope_label = "all"
        where, params = "", ()
        if printer_id is not None:
            printer = _maint_load_printer(con, printer_id)
            if printer is None:
                return 404, {"detail": "Printer not found"}, None
            scope_label = printer["name"]
            where, params = "WHERE printer_id = ? ", (printer_id,)
        rows = con.execute(
            f"SELECT performed_at, printer_name, maintenance_type_name, performed_by_username, hours_at_maintenance, "
            f"notes FROM maintenance_log_entries {where}ORDER BY performed_at DESC, id DESC", params).fetchall()
    finally:
        con.close()
    buf = io.StringIO()
    buf.write("\ufeff")
    writer = csv.writer(buf)
    writer.writerow(["Performed at (UTC)", "Printer", "Task", "Performed by", "Print hours", "Comment"])
    for r in rows:
        writer.writerow([
            (_iso(r["performed_at"]) or "") + "Z", _maint_csv_safe(r["printer_name"]),
            _maint_csv_safe(r["maintenance_type_name"]), _maint_csv_safe(r["performed_by_username"] or ""),
            round(float(r["hours_at_maintenance"] or 0.0), 1), _maint_csv_safe(r["notes"] or ""),
        ])
    slug = re.sub(r"[^\w-]+", "_", scope_label, flags=re.UNICODE).strip("_") or "printer"
    filename = f"maintenance_log_{slug}_{time.strftime('%Y%m%d_%H%M%S')}.csv"
    return 200, buf.getvalue().encode("utf-8"), filename


# ---- Phase 2c: print archives (mirrors components/bam_archives) ------------

_ARCHIVE_COLUMNS = (
    "id, printer_id, filename, file_path, file_size, content_hash, thumbnail_path, print_name, "
    "print_time_seconds, filament_used_grams, filament_type, filament_color, layer_height, "
    "nozzle_diameter, bed_type, sliced_for_model, status, extra_data, makerworld_url, designer, "
    "external_url, is_favorite, tags, notes, cost, failure_reason, quantity, user_verdict, "
    "user_verdict_source, created_by_id, created_at, deleted_at, photos, timelapse_path, "
    "user_verdict_at, confirm_requested, confirm_token_used_at"
)
_ARCHIVE_MAX_UPLOAD = 16 * 1024 * 1024
_ARCHIVE_STATUSES = ("completed", "failed", "aborted", "cancelled")
_ARCHIVE_VERDICTS = ("good", "reject")
_ARCHIVE_VERDICT_SOURCES = ("dialog", "printer_card", "api")


def build_content_disposition(disposition: str, filename: str) -> str:
    """RFC 6266 header mirroring upstream app.utils.http.build_content_disposition."""
    fallback = filename.encode("ascii", "ignore").decode("ascii").strip(" ._-") or "download"
    fallback = fallback.replace('"', "").replace("\\", "")
    return f"{disposition}; filename=\"{fallback}\"; filename*=UTF-8''{quote(filename)}"


def _archive_clean_text(raw: str) -> str:
    out = "".join(ch for ch in raw if ord(ch) >= 0x20 and ord(ch) != 0x7F)
    return out.strip(" \t")


def _archive_clean_name(raw: str) -> str:
    return _archive_clean_text(raw)[:255]


def _archive_base_filename(filename: str) -> str:
    base = filename.replace("\\", "/").rsplit("/", 1)[-1]
    base = "".join(ch for ch in base if ord(ch) >= 0x20 and ord(ch) != 0x7F)
    base = base.lstrip(" .")[:200]
    return base or "archive.3mf"


def _archive_stem(filename: str) -> str:
    if len(filename) > 4 and filename[-4:].lower() == ".3mf":
        return filename[:-4]
    return filename


def _archive_json_number(value: object) -> float:
    if isinstance(value, bool) or value is None:
        return 0.0
    if isinstance(value, (int, float)):
        number = float(value)
        return number if math.isfinite(number) else 0.0
    if isinstance(value, str):
        match = re.match(r"\s*[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?", value)
        if match:
            try:
                number = float(match.group(0))
            except ValueError:
                return 0.0
            return number if math.isfinite(number) else 0.0
        return 0.0
    if isinstance(value, list) and value:
        return _archive_json_number(value[0])
    return 0.0


def _archive_xml_attr(tag: str, name: str) -> str:
    for prefix in (" ", "\t"):
        needle = prefix + name + '="'
        pos = tag.find(needle)
        if pos >= 0:
            pos += len(needle)
            end = tag.find('"', pos)
            return tag[pos:end] if end >= 0 else ""
    return ""


def _archive_xml_unescape(value: str) -> str:
    for src, dst in (("&amp;", "&"), ("&lt;", "<"), ("&gt;", ">"), ("&quot;", '"'), ("&apos;", "'")):
        value = value.replace(src, dst)
    return value


def _archive_parse_slice_info(xml: str) -> dict:
    out = {"print_time_seconds": 0, "has_time": False, "filament_used_grams": 0.0, "has_grams": False,
           "filament_type": "", "filament_color": "", "bed_type": ""}
    type_list: list[str] = []
    color_list: list[str] = []
    total_seconds = 0.0
    total_grams = 0.0
    any_time = False
    any_grams = False
    pos = 0
    while True:
        pos = xml.find("<plate", pos)
        if pos < 0:
            break
        tag_end = xml.find(">", pos)
        if tag_end < 0:
            break
        plate_end = xml.find("</plate>", tag_end)
        if plate_end < 0:
            plate_end = len(xml)
        plate_weight = 0.0
        has_weight = False
        plate_filament_g = 0.0
        m = tag_end
        while True:
            meta = xml.find("<metadata", m)
            if meta < 0 or meta >= plate_end:
                break
            me = xml.find(">", meta)
            if me < 0 or me > plate_end:
                break
            tag = xml[meta:me + 1]
            key = _archive_xml_attr(tag, "key")
            value = _archive_xml_unescape(_archive_xml_attr(tag, "value"))
            if key == "prediction":
                match = re.match(r"\s*([+-]?\d+)", value)
                secs = int(match.group(1)) if match else 0
                if secs > 0:
                    total_seconds += secs
                    any_time = True
            elif key == "weight":
                try:
                    weight = float(value)
                except ValueError:
                    weight = None
                if weight is not None and math.isfinite(weight) and weight >= 0:
                    plate_weight = weight
                    has_weight = True
            elif key in ("bed_type", "curr_bed_type") and value:
                if not out["bed_type"]:
                    out["bed_type"] = value
            m = me + 1
        f = tag_end
        while True:
            fil = xml.find("<filament", f)
            if fil < 0 or fil >= plate_end:
                break
            fe = xml.find(">", fil)
            if fe < 0 or fe > plate_end:
                break
            tag = xml[fil:fe + 1]
            ftype = _archive_xml_unescape(_archive_xml_attr(tag, "type"))
            fcolor = _archive_xml_unescape(_archive_xml_attr(tag, "color"))
            used_text = _archive_xml_attr(tag, "used_g")
            try:
                used = float(used_text) if used_text else 0.0
            except ValueError:
                used = 0.0
            if math.isfinite(used) and used > 0:
                plate_filament_g += used
            if ftype and ftype not in type_list:
                type_list.append(ftype)
            if fcolor and fcolor not in color_list:
                color_list.append(fcolor)
            f = fe + 1
        if has_weight:
            total_grams += plate_weight
            any_grams = True
        elif plate_filament_g > 0:
            total_grams += plate_filament_g
            any_grams = True
        pos = plate_end + 1
    if any_time:
        out["print_time_seconds"] = int(math.floor(total_seconds + 0.5))
        out["has_time"] = out["print_time_seconds"] > 0
    if any_grams:
        out["filament_used_grams"] = math.floor(total_grams * 100.0 + 0.5) / 100.0
        out["has_grams"] = True
    out["filament_type"] = ",".join(type_list)
    out["filament_color"] = ",".join(color_list)
    return out


def _archive_parse_project_settings(text: str, meta: dict) -> None:
    try:
        root = json.loads(text)
    except (json.JSONDecodeError, ValueError):
        return
    if not isinstance(root, dict):
        return
    model = root.get("printer_model")
    if isinstance(model, str) and model:
        meta["sliced_for_model"] = model
    title = root.get("title")
    if isinstance(title, str) and title:
        meta["print_name"] = _archive_clean_text(title)
    layer = _archive_json_number(root.get("layer_height"))
    if layer > 0:
        meta["layer_height"] = layer
        meta["has_layer"] = True
    nozzle = _archive_json_number(root.get("nozzle_diameter"))
    if nozzle > 0:
        meta["nozzle_diameter"] = nozzle
        meta["has_nozzle"] = True


def _archive_parse_3mf(content: bytes) -> dict | None:
    meta = {"print_name": "", "sliced_for_model": "", "filament_type": "", "filament_color": "",
            "bed_type": "", "print_time_seconds": 0, "filament_used_grams": 0.0, "layer_height": 0.0,
            "nozzle_diameter": 0.0, "has_time": False, "has_grams": False, "has_layer": False,
            "has_nozzle": False, "has_gcode": False, "thumbnail_png": None}
    try:
        zf = zipfile.ZipFile(io.BytesIO(content))
        names = zf.namelist()
    except (zipfile.BadZipFile, OSError, ValueError):
        return None
    if not names:
        return None
    meta["has_gcode"] = any(n.endswith(".gcode") for n in names)

    def read_entry(name: str, max_size: int) -> bytes | None:
        try:
            info = zf.getinfo(name)
        except KeyError:
            return None
        if info.file_size <= 0 or info.file_size > max_size:
            return None
        try:
            data = zf.read(info)
        except Exception:
            return None
        return data if len(data) == info.file_size else None

    raw = read_entry("Metadata/slice_info.config", 4 * 1024 * 1024)
    if raw is not None:
        meta.update(_archive_parse_slice_info(raw.decode("utf-8", errors="replace")))
    raw = read_entry("Metadata/project_settings.config", 4 * 1024 * 1024)
    if raw is not None:
        _archive_parse_project_settings(raw.decode("utf-8", errors="replace"), meta)
    thumb = read_entry("Metadata/plate_1.png", 2 * 1024 * 1024)
    if thumb is None:
        thumb = read_entry("Metadata/thumbnail.png", 2 * 1024 * 1024)
    if thumb is not None and len(thumb) >= 8 and thumb[:4] == b"\x89PNG":
        meta["thumbnail_png"] = thumb
    try:
        zf.close()
    except Exception:
        pass
    return meta


def _archive_photos_list(raw: object) -> list[str] | None:
    if raw is None:
        return None
    try:
        value = json.loads(str(raw))
    except (json.JSONDecodeError, TypeError):
        return None
    if not isinstance(value, list):
        return None
    return [str(v) for v in value]


def _archive_to_json(row: sqlite3.Row) -> dict:
    def nstr(key: str) -> str | None:
        value = row[key]
        return None if value is None else str(value)

    extra: object = None
    if row["extra_data"]:
        try:
            extra = json.loads(row["extra_data"])
        except (json.JSONDecodeError, TypeError):
            extra = None
    return {
        "id": int(row["id"]),
        "printer_id": int(row["printer_id"]) if row["printer_id"] is not None else None,
        "project_id": None, "project_name": None,
        "filename": row["filename"], "file_path": row["file_path"], "file_size": int(row["file_size"]),
        "content_hash": nstr("content_hash"),
        "thumbnail_path": nstr("thumbnail_path"),
        "timelapse_path": nstr("timelapse_path"), "source_3mf_path": None, "f3d_path": None,
        "duplicates": None, "duplicate_count": 0, "duplicate_sequence": 0,
        "original_archive_id": None, "object_count": None,
        "print_name": nstr("print_name"),
        "plate_id": None,
        "print_time_seconds": int(row["print_time_seconds"]) if row["print_time_seconds"] is not None else None,
        "actual_time_seconds": None, "time_accuracy": None, "time_estimate_seconds": None,
        "filament_used_grams": float(row["filament_used_grams"]) if row["filament_used_grams"] is not None else None,
        "filament_type": nstr("filament_type"), "filament_color": nstr("filament_color"),
        "layer_height": float(row["layer_height"]) if row["layer_height"] is not None else None,
        "total_layers": None,
        "nozzle_diameter": float(row["nozzle_diameter"]) if row["nozzle_diameter"] is not None else None,
        "bed_temperature": None,
        "bed_type": nstr("bed_type"),
        "nozzle_temperature": None,
        "sliced_for_model": nstr("sliced_for_model"),
        "status": row["status"] or "completed", "started_at": None, "completed_at": None,
        "extra_data": extra,
        "makerworld_url": nstr("makerworld_url"), "designer": nstr("designer"),
        "external_url": nstr("external_url"),
        "is_favorite": bool(row["is_favorite"]),
        "tags": nstr("tags"), "notes": nstr("notes"),
        "cost": float(row["cost"]) if row["cost"] is not None else None,
        "photos": _archive_photos_list(row["photos"]),
        "failure_reason": nstr("failure_reason"),
        "quantity": int(row["quantity"]) if row["quantity"] is not None else 1,
        "user_verdict": nstr("user_verdict"), "user_verdict_source": nstr("user_verdict_source"),
        "user_verdict_at": _iso(row["user_verdict_at"]) if row["user_verdict_at"] is not None else None,
        "confirm_requested": bool(row["confirm_requested"]) if row["confirm_requested"] is not None else False,
        "clears_plate": False,
        "run_id": None, "latest_run_id": None, "timelapse_count": 0,
        "energy_kwh": None, "energy_cost": None, "wear_cost": None,
        "created_at": _iso(row["created_at"]),
        "created_by_id": int(row["created_by_id"]) if row["created_by_id"] is not None else None,
        "created_by_username": None,
        "run_count": 0, "last_run_at": None,
        "total_filament_actual_grams": None, "successful_run_count": 0, "failed_run_count": 0,
        "total_cost": None, "total_energy_kwh": None, "total_energy_cost": None, "total_wear_cost": None,
    }


def _archive_row(con: sqlite3.Connection, archive_id: int) -> sqlite3.Row | None:
    row = con.execute(f"SELECT {_ARCHIVE_COLUMNS} FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
    if row is None or row["deleted_at"] is not None:
        return None
    return row


def archives_list(has_printer: bool, printer_id: int | None, owner_user_id: int | None,
                  limit: int, offset: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if limit < 1 or limit > 500 or offset < 0:
        return 422, {"detail": "Invalid request"}
    sql = f"SELECT {_ARCHIVE_COLUMNS} FROM print_archives WHERE deleted_at IS NULL"
    args: list[object] = []
    if has_printer:
        sql += " AND printer_id = ?"
        args.append(printer_id)
    if owner_user_id:
        sql += " AND created_by_id = ?"
        args.append(owner_user_id)
    sql += " ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?"
    args.extend([limit, offset])
    con = db_connect()
    try:
        rows = con.execute(sql, args).fetchall()
        return 200, [_archive_to_json(r) for r in rows]
    finally:
        con.close()


def archives_get(archive_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        return 200, _archive_to_json(row)
    finally:
        con.close()


def archives_get_with_alias(archive_id: int) -> tuple[int, object]:
    """GET /archives/{id}: a missing or soft-deleted (merged) id resolves once
    through archive_aliases to the archive it went into (upstream resolve_alias).
    Other endpoints keep using the direct id lookup."""
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    status, body = archives_get(archive_id)
    if status != 404:
        return status, body
    con = db_connect()
    try:
        row = con.execute("SELECT archive_id FROM archive_aliases WHERE merged_archive_id = ?",
                          (archive_id,)).fetchone()
        target = int(row["archive_id"]) if row is not None else None
    finally:
        con.close()
    if target is None:
        return 404, {"detail": "Archive not found"}
    return archives_get(target)


_EXPORT_LABELS = {
    "id": "ID", "run_id": "Print ID", "printer_name": "Printer", "plate_id": "Plate",
    "user_verdict": "Outcome", "duration_seconds": "Duration (s)", "energy_kwh": "Energy (kWh)",
    "print_name": "Print Name", "filename": "Filename", "status": "Status", "quantity": "Items Printed",
    "printer_id": "Printer ID", "project_name": "Project", "filament_type": "Filament Type",
    "filament_color": "Filament Colour", "filament_used_grams": "Filament (g)",
    "print_time_seconds": "Print Time (s)", "layer_height": "Layer Height (mm)",
    "nozzle_diameter": "Nozzle (mm)", "bed_temperature": "Bed Temp (\u00b0C)",
    "nozzle_temperature": "Nozzle Temp (\u00b0C)", "total_layers": "Total Layers", "cost": "Cost",
    "energy_cost": "Energy Cost", "wear_cost": "Wear Cost", "designer": "Designer", "tags": "Tags",
    "notes": "Notes", "failure_reason": "Failure Reason", "started_at": "Started At",
    "completed_at": "Completed At", "created_at": "Created At", "created_by_username": "Started By",
    "queue_item_id": "Queue Item ID",
}
_EXPORT_DEFAULT_FIELDS = [
    "id", "run_id", "print_name", "filename", "status", "quantity", "printer_id", "printer_name",
    "plate_id", "project_name", "filament_type", "filament_color", "filament_used_grams",
    "print_time_seconds", "layer_height", "nozzle_diameter", "bed_temperature", "nozzle_temperature",
    "total_layers", "cost", "designer", "tags", "notes", "failure_reason", "user_verdict",
    "duration_seconds", "started_at", "completed_at", "created_at", "created_by_username",
    "queue_item_id",
]
_EXPORT_FORMULA_PREFIXES = ("=", "+", "-", "@", "\uff1d", "\uff0b", "\uff0d", "\uff20")


def _export_spreadsheet_text(value: object) -> object:
    if not isinstance(value, str) or not value:
        return value
    if value[0] in "\t\r\n" or value.lstrip().startswith(_EXPORT_FORMULA_PREFIXES):
        return "'" + value
    return value


def _export_parse_datetime(raw: str) -> tuple[datetime.datetime | None, bool]:
    s = raw.strip()
    try:
        if len(s) == 10:
            day = datetime.date.fromisoformat(s)
            return datetime.datetime(day.year, day.month, day.day), False
        text = s[:-1] + "+00:00" if s.endswith(("Z", "z")) else s
        value = datetime.datetime.fromisoformat(text)
        if value.tzinfo is not None:
            value = value.astimezone(datetime.timezone.utc).replace(tzinfo=None)
        return value, True
    except (ValueError, OverflowError):
        return None, False


def _export_parse_sql_ts(value: object) -> datetime.datetime | None:
    if value is None:
        return None
    if isinstance(value, datetime.datetime):
        return value.replace(tzinfo=None)
    try:
        return datetime.datetime.fromisoformat(str(value))
    except ValueError:
        return None


def _export_row_values(row: sqlite3.Row) -> dict:
    values: dict[str, object] = {
        "id": row["id"], "run_id": None, "print_name": row["print_name"], "filename": row["filename"],
        "status": row["status"], "quantity": row["quantity"], "printer_id": row["printer_id"],
        "printer_name": row["printer_name"], "plate_id": None, "project_name": None,
        "filament_type": row["filament_type"], "filament_color": row["filament_color"],
        "filament_used_grams": row["filament_used_grams"], "print_time_seconds": row["print_time_seconds"],
        "layer_height": row["layer_height"], "nozzle_diameter": row["nozzle_diameter"],
        "bed_temperature": row["bed_temperature"], "nozzle_temperature": row["nozzle_temperature"],
        "total_layers": row["total_layers"], "cost": row["cost"], "energy_kwh": None, "energy_cost": None,
        "wear_cost": None, "designer": row["designer"], "tags": row["tags"], "notes": row["notes"],
        "failure_reason": row["failure_reason"], "user_verdict": row["user_verdict"],
        "started_at": row["started_at"], "completed_at": row["completed_at"], "created_at": row["created_at"],
        "created_by_username": row["created_by_username"], "queue_item_id": None,
    }
    for key in ("started_at", "completed_at", "created_at"):
        value = values[key]
        if isinstance(value, datetime.datetime):
            values[key] = value.replace(microsecond=0).isoformat()
        elif isinstance(value, str):
            values[key] = value.replace(" ", "T", 1)
    started = _export_parse_sql_ts(row["started_at"])
    completed = _export_parse_sql_ts(row["completed_at"])
    values["duration_seconds"] = (int((completed - started).total_seconds())
                                  if started and completed and completed > started else None)
    return values


def archives_export(format_: str | None, fields_csv: str | None, has_printer: bool, printer_id: int | None,
                    has_project: bool, project_id: int | None, status_filter: str | None,
                    date_from: str | None, date_to: str | None, search: str | None,
                    owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    fmt = "csv" if format_ is None else format_
    if fmt not in ("csv", "xlsx"):
        return 400, {"detail": "Format must be 'csv' or 'xlsx'"}
    fields: list[str] = []
    if fields_csv:
        parsed = [f.strip() for f in fields_csv.split(",") if f.strip()]
        unknown = [f for f in parsed if f not in _EXPORT_LABELS]
        if unknown:
            return 400, {"detail": "Unknown export fields: " + ", ".join(unknown)}
        fields = parsed
    if not fields:
        fields = list(_EXPORT_DEFAULT_FIELDS)
    from_dt: datetime.datetime | None = None
    to_dt: datetime.datetime | None = None
    if date_from:
        from_dt, _ = _export_parse_datetime(date_from)
        if from_dt is None:
            return 400, {"detail": "Invalid date_from format"}
    if date_to:
        to_dt, has_time = _export_parse_datetime(date_to)
        if to_dt is None:
            return 400, {"detail": "Invalid date_to format"}
        if not has_time:
            to_dt = to_dt + datetime.timedelta(days=1) - datetime.timedelta(microseconds=1)
    if fmt == "xlsx":
        return 500, {"detail": "openpyxl is required for Excel export. Install with: pip install openpyxl"}
    sql = ("SELECT a.id, a.print_name, a.filename, a.status, a.quantity, a.printer_id, p.name AS printer_name, "
           "a.filament_type, a.filament_color, a.filament_used_grams, a.print_time_seconds, a.layer_height, "
           "a.nozzle_diameter, a.bed_temperature, a.nozzle_temperature, a.total_layers, a.cost, a.designer, "
           "a.tags, a.notes, a.failure_reason, a.user_verdict, a.started_at, a.completed_at, a.created_at, "
           "u.username AS created_by_username FROM print_archives a "
           "LEFT JOIN printers p ON p.id = a.printer_id LEFT JOIN users u ON u.id = a.created_by_id "
           "WHERE a.deleted_at IS NULL")
    args: list[object] = []
    if owner_user_id is not None and owner_user_id != 0:
        sql += " AND a.created_by_id = ?"
        args.append(owner_user_id)
    if has_project and project_id:
        sql += " AND a.project_id = ?"
        args.append(project_id)
    if has_printer and printer_id:
        sql += " AND a.printer_id = ?"
        args.append(printer_id)
    if search:
        like = f"%{search}%"
        sql += (" AND (LOWER(COALESCE(a.print_name, '')) LIKE LOWER(?) OR "
                "LOWER(COALESCE(a.filename, '')) LIKE LOWER(?) OR LOWER(COALESCE(a.tags, '')) LIKE LOWER(?) OR "
                "LOWER(COALESCE(a.notes, '')) LIKE LOWER(?) OR LOWER(COALESCE(a.designer, '')) LIKE LOWER(?))")
        args.extend([like] * 5)
    tokens: list[str] = []
    if status_filter:
        for part in status_filter.split(","):
            token = part.strip()
            if token and token not in tokens:
                tokens.append(token)
    if tokens:
        sql += " AND a.status IN (" + ",".join("?" for _ in tokens) + ")"
        args.extend(tokens)
    sql += " ORDER BY a.created_at DESC"
    con = db_connect()
    try:
        rows = con.execute(sql, args).fetchall()
    finally:
        con.close()
    out_rows: list[list[object]] = []
    for row in rows:
        if from_dt is not None or to_dt is not None:
            when = _export_parse_sql_ts(row["created_at"])
            if when is None:
                continue
            if from_dt is not None and when < from_dt:
                continue
            if to_dt is not None and when > to_dt:
                continue
        values = _export_row_values(row)
        out_rows.append([_export_spreadsheet_text(values.get(f)) for f in fields])
    output = io.StringIO()
    writer = csv.writer(output)
    writer.writerow([_EXPORT_LABELS[f] for f in fields])
    writer.writerows(out_rows)
    timestamp = time.strftime("%Y%m%d_%H%M%S", time.gmtime())
    return 200, {"bytes": output.getvalue().encode("utf-8"),
                 "filename": f"archives_export_{timestamp}.csv"}


_COMPARE_FIELDS = [
    ("layer_height", "Layer Height", "mm"),
    ("nozzle_diameter", "Nozzle Diameter", "mm"),
    ("bed_temperature", "Bed Temperature", "\u00b0C"),
    ("nozzle_temperature", "Nozzle Temperature", "\u00b0C"),
    ("filament_type", "Filament Type", None),
    ("filament_used_grams", "Filament Used", "g"),
    ("print_time_seconds", "Print Time", "s"),
    ("total_layers", "Total Layers", None),
    ("status", "Status", None),
]
_COMPARE_NUMERIC = {"layer_height", "nozzle_diameter", "bed_temperature", "nozzle_temperature",
                    "filament_used_grams", "print_time_seconds", "total_layers"}


def _compare_format_values(field: str, values: list[object]) -> list[object]:
    out: list[object] = []
    for value in values:
        if value is None:
            out.append(None)
        elif field == "print_time_seconds":
            hours = int(value) // 3600
            minutes = (int(value) % 3600) // 60
            out.append(f"{hours}h {minutes}m" if hours else f"{minutes}m")
        elif isinstance(value, float):
            out.append(round(value, 2))
        else:
            out.append(value)
    return out


def archives_compare(ids: list[int], owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        placeholders = ",".join("?" for _ in ids)
        rows = con.execute(
            "SELECT id, print_name, filename, status, printer_id, filament_type, created_by_id, deleted_at, "
            "layer_height, nozzle_diameter, bed_temperature, nozzle_temperature, filament_used_grams, "
            f"print_time_seconds, total_layers, created_at FROM print_archives WHERE id IN ({placeholders})",
            ids).fetchall()
    finally:
        con.close()
    by_id = {int(r["id"]): r for r in rows}
    if owner_user_id is not None:
        for archive_id in ids:
            row = by_id.get(archive_id)
            if row is None or row["deleted_at"] is not None or row["created_by_id"] != owner_user_id:
                return 404, {"detail": "Archive not found"}
    if len(by_id) != len(ids):
        missing = set(ids) - set(by_id)
        detail = "Archives not found: " + ("set()" if not missing else
                                           "{" + ", ".join(str(x) for x in sorted(missing)) + "}")
        return 400, {"detail": detail}
    ordered = [by_id[i] for i in ids]
    archive_info = [{
        "id": int(a["id"]),
        "print_name": a["print_name"] or a["filename"],
        "status": a["status"],
        "created_at": _iso(a["created_at"]),
        "printer_id": int(a["printer_id"]) if a["printer_id"] is not None else None,
        "project_name": None,
    } for a in ordered]
    comparison: list[dict] = []
    differences: list[dict] = []
    for field, label, unit in _COMPARE_FIELDS:
        raw_values = [a[field] for a in ordered]
        formatted = _compare_format_values(field, raw_values)
        distinct = {str(v) for v in raw_values if v is not None}
        has_diff = len(distinct) > 1 if distinct else False
        item = {"field": field, "label": label, "unit": unit, "values": formatted,
                "raw_values": raw_values, "has_difference": has_diff}
        comparison.append(item)
        if has_diff:
            differences.append(item)
    successful = [a for a in ordered if a["status"] == "completed"]
    failed = [a for a in ordered if a["status"] == "failed"]
    if not successful or not failed:
        correlation: dict = {"has_both_outcomes": False,
                             "message": "Need both successful and failed prints to analyze correlation"}
    else:
        insights: list[dict] = []
        for field, label, _unit in _COMPARE_FIELDS:
            if field == "status":
                continue
            sv = [a[field] for a in successful if a[field] is not None]
            fv = [a[field] for a in failed if a[field] is not None]
            if not sv or not fv:
                continue
            if isinstance(sv[0], (int, float)):
                sa = sum(sv) / len(sv)
                fa = sum(fv) / len(fv)
                if abs(sa - fa) > 0.1 * max(abs(sa), abs(fa), 0.01):
                    direction = "higher" if sa > fa else "lower"
                    insights.append({"field": field, "label": label, "success_avg": round(sa, 2),
                                     "failed_avg": round(fa, 2),
                                     "insight": f"Successful prints had {direction} {label}"})
            else:
                sset = {str(v) for v in sv}
                fset = {str(v) for v in fv}
                if sset != fset:
                    insights.append({"field": field, "label": label,
                                     "success_values": sorted(sset), "failed_values": sorted(fset),
                                     "insight": f"Different {label} used in successful vs failed prints"})
        correlation = {"has_both_outcomes": True, "successful_count": len(successful),
                       "failed_count": len(failed), "insights": insights}
    return 200, {"archives": archive_info, "comparison": comparison, "differences": differences,
                 "success_correlation": correlation}


def archives_last_per_printer(owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if owner_user_id is not None and owner_user_id < 0:
        return 200, []
    sql = (f"SELECT {_ARCHIVE_COLUMNS} FROM print_archives a "
           "WHERE a.deleted_at IS NULL AND a.printer_id IS NOT NULL")
    args: list[object] = []
    if owner_user_id is not None:
        sql += " AND a.created_by_id = ?"
        args.append(owner_user_id)
    sql += (" AND a.id = (SELECT b.id FROM print_archives b WHERE b.deleted_at IS NULL "
            "AND b.printer_id = a.printer_id")
    if owner_user_id is not None:
        sql += " AND b.created_by_id = ?"
        args.append(owner_user_id)
    sql += " ORDER BY COALESCE(b.started_at, b.created_at) DESC, b.id DESC LIMIT 1) ORDER BY a.printer_id ASC"
    con = db_connect()
    try:
        rows = con.execute(sql, args).fetchall()
        return 200, [_archive_to_json(r) for r in rows]
    finally:
        con.close()


def archives_search(q: str, has_printer: bool, printer_id: int | None, has_project: bool, project_id: int | None,
                    status_filter: str | None, owner_user_id: int | None, limit: int,
                    offset: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    fields = ("print_name", "filename", "tags", "notes", "designer", "filament_type")
    pattern = f"%{q}%"
    sql = (f"SELECT {_ARCHIVE_COLUMNS} FROM print_archives WHERE deleted_at IS NULL AND ("
           + " OR ".join(f"LOWER(COALESCE({f}, '')) LIKE LOWER(?)" for f in fields) + ")")
    args: list[object] = [pattern] * len(fields)
    if has_printer:
        sql += " AND printer_id = ?"
        args.append(printer_id)
    if has_project:
        sql += " AND project_id = ?"
        args.append(project_id)
    if status_filter is not None:
        sql += " AND status = ?"
        args.append(status_filter)
    if owner_user_id is not None:
        sql += " AND created_by_id = ?"
        args.append(owner_user_id)
    sql += " ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?"
    args.extend([limit, offset])
    con = db_connect()
    try:
        rows = con.execute(sql, args).fetchall()
        return 200, [_archive_to_json(r) for r in rows]
    finally:
        con.close()


def archives_recalculate_costs() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}

    def default_cost_per_kg() -> float:
        con = db_connect()
        try:
            raw = _setting_get(con, "default_filament_cost")
        finally:
            con.close()
        try:
            return float(raw) if raw else 25.0
        except (TypeError, ValueError):
            return 25.0

    def price_one(grams: float, fallback_per_kg: float) -> float:
        from decimal import Decimal, ROUND_HALF_UP
        cost = Decimal(str(grams / 1000.0 * fallback_per_kg))
        return float(cost.quantize(Decimal("0.01"), rounding=ROUND_HALF_UP))

    default_rate = default_cost_per_kg()
    con = db_connect()
    try:
        mode = _setting_get(con, "spoolman_enabled")
        spoolman_owns = bool(mode) and mode.lower() == "true"
        filaments: dict[str, float] = {}
        for row in con.execute("SELECT type, cost_per_kg FROM filaments").fetchall():
            filaments[str(row["type"])] = float(row["cost_per_kg"] if row["cost_per_kg"] is not None else 25.0)
        archives = con.execute(
            "SELECT id, filament_used_grams, filament_type, cost FROM print_archives").fetchall()
        updated = 0
        preserved = 0
        for a in archives:
            new_cost: float | None = None
            if spoolman_owns and a["cost"] is not None:
                preserved += 1
            elif a["filament_used_grams"] and a["filament_type"]:
                primary = str(a["filament_type"]).split(",")[0].strip()
                rate = filaments.get(primary, default_rate)
                new_cost = price_one(float(a["filament_used_grams"]), rate)
            old_cost = a["cost"]
            if new_cost is not None and (old_cost is None or float(old_cost) != new_cost):
                con.execute("UPDATE print_archives SET cost = ? WHERE id = ?", (new_cost, a["id"]))
                run = con.execute(
                    "SELECT id, status, cost FROM print_log_entries WHERE archive_id = ? AND status != 'running' "
                    "ORDER BY id DESC LIMIT 1", (a["id"],)).fetchone()
                if run is not None and run["status"] == "completed" and (
                        run["cost"] is None or (old_cost is not None and float(run["cost"]) == float(old_cost))):
                    con.execute("UPDATE print_log_entries SET cost = ? WHERE id = ?", (new_cost, run["id"]))
                updated += 1
        con.commit()
    finally:
        con.close()
    message = f"Recalculated costs for {updated} archives"
    if preserved:
        message += f"; kept {preserved} priced from Spoolman"
    return 200, {"message": message, "updated": updated, "preserved": preserved,
                 "usage_repriced": 0, "spoolman_unreachable": 0}


def archives_backfill_hashes() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute("SELECT id, file_path FROM print_archives WHERE content_hash IS NULL "
                           "ORDER BY id").fetchall()
        updated = 0
        errors: list[dict] = []
        for row in rows:
            rel = row["file_path"]
            if not rel:
                errors.append({"id": int(row["id"]), "error": "File not found"})
                continue
            try:
                data = (SIM_DATA / rel).read_bytes()
            except OSError:
                errors.append({"id": int(row["id"]), "error": "File not found"})
                continue
            try:
                digest = hashlib.sha256(data).hexdigest()
                con.execute("UPDATE print_archives SET content_hash = ? WHERE id = ?", (digest, row["id"]))
                updated += 1
            except Exception:
                errors.append({"id": int(row["id"]), "error": "Failed to compute hash"})
        con.commit()
        return 200, {"updated": updated, "errors": errors}
    finally:
        con.close()


def archives_rebuild_search_index() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        count = int(con.execute("SELECT COUNT(*) FROM print_archives").fetchone()[0])
    finally:
        con.close()
    return 200, {"message": f"Search index rebuilt with {count} entries"}


def archives_create(content: bytes, filename: str, has_printer: bool, printer_id: int | None,
                    prefer_filename: bool, created_by_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    base = _archive_base_filename(filename or "")
    if len(base) < 4 or base[-4:].lower() != ".3mf":
        return 400, {"detail": "File must be a .3mf file"}
    meta = _archive_parse_3mf(content)
    if meta is None:
        return 400, {"detail": "Failed to archive file"}
    if prefer_filename or not meta["print_name"]:
        print_name = _archive_clean_name(_archive_stem(base))
    else:
        print_name = _archive_clean_name(meta["print_name"])
    if not print_name:
        print_name = "Untitled"
    suffix = secrets.token_hex(8)
    rel_file = f"archives/archive_{suffix}.3mf"
    thumb = meta["thumbnail_png"]
    rel_thumb = f"archives/archive_{suffix}.png" if thumb else None
    new_id = 0
    con = None
    try:
        storage = SIM_DATA
        (storage / "archives").mkdir(parents=True, exist_ok=True)
        (storage / rel_file).write_bytes(content)
        if thumb:
            (storage / rel_thumb).write_bytes(thumb)
        content_hash = hashlib.sha256(content).hexdigest()
        con = db_connect()
        if has_printer:
            if con.execute("SELECT 1 FROM printers WHERE id = ? LIMIT 1", (printer_id,)).fetchone() is None:
                return 400, {"detail": "Printer not found"}
        cur = con.execute(
            "INSERT INTO print_archives (printer_id, filename, file_path, file_size, content_hash, "
            "thumbnail_path, print_name, print_time_seconds, filament_used_grams, filament_type, "
            "filament_color, layer_height, nozzle_diameter, bed_type, sliced_for_model, status, "
            "is_favorite, quantity, created_by_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'completed', 0, 1, ?)",
            (printer_id if has_printer else None, base, rel_file, len(content), content_hash, rel_thumb,
             print_name,
             meta["print_time_seconds"] if meta["has_time"] else None,
             meta["filament_used_grams"] if meta["has_grams"] else None,
             meta["filament_type"] or None, meta["filament_color"] or None,
             meta["layer_height"] if meta["has_layer"] else None,
             meta["nozzle_diameter"] if meta["has_nozzle"] else None,
             meta["bed_type"] or None, meta["sliced_for_model"] or None,
             created_by_id if created_by_id else None))
        con.commit()
        new_id = int(cur.lastrowid)
    except (OSError, sqlite3.Error):
        return 500, {"detail": "Failed to archive file"}
    finally:
        if con is not None:
            con.close()
    return archives_get(new_id)


def _archive_opt_str(payload: dict, key: str, max_len: int) -> tuple[bool, bool, str | None]:
    if key not in payload:
        return True, False, None
    value = payload[key]
    if value is None:
        return True, True, None
    if not isinstance(value, str) or len(value) > max_len:
        return False, True, None
    return True, True, value


def _archive_opt_num(payload: dict, key: str, low: float, high: float) -> tuple[bool, bool, float | None]:
    if key not in payload:
        return True, False, None
    value = payload[key]
    if value is None:
        return True, True, None
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False, True, None
    number = float(value)
    if not math.isfinite(number) or number < low or number > high:
        return False, True, None
    return True, True, number


def _archive_opt_int(payload: dict, key: str, low: int, high: int) -> tuple[bool, bool, int | None]:
    if key not in payload:
        return True, False, None
    value = payload[key]
    if value is None:
        return True, True, None
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False, True, None
    if isinstance(value, float) and (not math.isfinite(value) or value != math.floor(value)):
        return False, True, None
    number = int(value)
    if number < low or number > high:
        return False, True, None
    return True, True, number


def archives_update(archive_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        data = dict(row)
        checks_str = {"print_name": 4000, "tags": 100000, "notes": 100000, "failure_reason": 100,
                      "external_url": 500, "status": 20, "user_verdict": 10, "user_verdict_source": 16}
        parsed: dict[str, tuple[bool, bool, str | None]] = {}
        for key, max_len in checks_str.items():
            ok, present, value = _archive_opt_str(payload, key, max_len)
            if not ok:
                return 422, {"detail": "Invalid request"}
            parsed[key] = (present, value is None, value)
        cost_ok, cost_p, cost_v = _archive_opt_num(payload, "cost", 0.0, 1000000.0)
        grams_ok, grams_p, grams_v = _archive_opt_num(payload, "filament_used_grams", 0.0, 100000.0)
        qty_ok, qty_p, qty_v = _archive_opt_int(payload, "quantity", 0, 10000)
        printer_ok, printer_p, printer_v = _archive_opt_int(payload, "printer_id", 1, 2147483647)
        project_ok, _project_p, _project_v = _archive_opt_int(payload, "project_id", 1, 2147483647)
        fav_p, fav_v = False, None
        if "is_favorite" in payload and payload["is_favorite"] is not None:
            if not isinstance(payload["is_favorite"], bool):
                return 422, {"detail": "Invalid request"}
            fav_p, fav_v = True, payload["is_favorite"]
        if not (cost_ok and grams_ok and qty_ok and printer_ok and project_ok):
            return 422, {"detail": "Invalid request"}
        if parsed["status"][0] and not parsed["status"][1] and parsed["status"][2] not in _ARCHIVE_STATUSES:
            return 422, {"detail": "Invalid request"}
        if parsed["user_verdict"][0] and not parsed["user_verdict"][1] \
                and parsed["user_verdict"][2] not in _ARCHIVE_VERDICTS:
            return 422, {"detail": "Invalid request"}
        if parsed["user_verdict_source"][0] and not parsed["user_verdict_source"][1] \
                and parsed["user_verdict_source"][2] not in _ARCHIVE_VERDICT_SOURCES:
            return 422, {"detail": "Invalid request"}
        if parsed["print_name"][0]:
            data["print_name"] = None if parsed["print_name"][1] else _archive_clean_name(parsed["print_name"][2] or "")
        if parsed["tags"][0]:
            data["tags"] = None if parsed["tags"][1] else parsed["tags"][2]
        if parsed["notes"][0]:
            data["notes"] = None if parsed["notes"][1] else parsed["notes"][2]
        if parsed["failure_reason"][0]:
            data["failure_reason"] = None if parsed["failure_reason"][1] else parsed["failure_reason"][2]
        if parsed["external_url"][0]:
            value = None if parsed["external_url"][1] else parsed["external_url"][2]
            data["external_url"] = value if value else None
        if parsed["status"][0] and not parsed["status"][1]:
            data["status"] = parsed["status"][2]
        if parsed["user_verdict"][0]:
            data["user_verdict"] = None if parsed["user_verdict"][1] else parsed["user_verdict"][2]
        if parsed["user_verdict_source"][0]:
            data["user_verdict_source"] = None if parsed["user_verdict_source"][1] else parsed["user_verdict_source"][2]
        if cost_p:
            data["cost"] = None if cost_v is None else cost_v
        if grams_p:
            data["filament_used_grams"] = None if grams_v is None else grams_v
        if qty_p and qty_v is not None:
            data["quantity"] = qty_v
        if fav_p:
            data["is_favorite"] = 1 if fav_v else 0
        if printer_p:
            if printer_v is None:
                data["printer_id"] = None
            else:
                if con.execute("SELECT 1 FROM printers WHERE id = ? LIMIT 1", (printer_v,)).fetchone() is None:
                    return 400, {"detail": "Printer not found"}
                data["printer_id"] = printer_v
        con.execute(
            "UPDATE print_archives SET printer_id = ?, print_name = ?, is_favorite = ?, tags = ?, notes = ?, "
            "cost = ?, failure_reason = ?, quantity = ?, external_url = ?, status = ?, user_verdict = ?, "
            "user_verdict_source = ?, filament_used_grams = ? WHERE id = ?",
            (data["printer_id"], data["print_name"], data["is_favorite"], data["tags"], data["notes"],
             data["cost"], data["failure_reason"], data["quantity"], data["external_url"], data["status"],
             data["user_verdict"], data["user_verdict_source"], data["filament_used_grams"], archive_id))
        con.commit()
    finally:
        con.close()
    return archives_get(archive_id)


def _slice_filament_used(fe: ET.Element, used_grams: float) -> bool:
    if used_grams > 0:
        return True
    return any((fe.get(flag) or "").strip().lower() == "true"
               for flag in ("directly_used", "used_for_object", "used_for_support"))


def _signed_path_int(v: str) -> int | None:
    if v and v.lstrip("-").isdigit() and (v[0] != "-" or len(v) > 1) and v.count("-") <= 1:
        return int(v)
    return None


def _read_project_settings(zf: zipfile.ZipFile) -> dict:
    try:
        data = json.loads(zf.read("Metadata/project_settings.config").decode("utf-8"))
    except Exception:
        return {}
    return data if isinstance(data, dict) else {}


def _proj_mixed_slot_ids(project: dict | None) -> set[int]:
    if not isinstance(project, dict):
        return set()
    flags = project.get("filament_is_mixed")
    if not isinstance(flags, list):
        return set()
    return {i + 1 for i, flag in enumerate(flags) if str(flag) == "1"}


def _per_slot(project: dict | None, key: str, slot_id: int) -> str:
    values = project.get(key) if isinstance(project, dict) else None
    if not isinstance(values, list) or not (0 < slot_id <= len(values)):
        return ""
    value = values[slot_id - 1]
    return value if isinstance(value, str) else ""


def _ints(text: str | None) -> list[int] | None:
    try:
        return [int(part) for part in (text or "").split(",")] if (text or "").strip() else None
    except ValueError:
        return None


def _floats(text: str | None) -> list[float] | None:
    try:
        return [float(part) for part in (text or "").split(",")] if (text or "").strip() else None
    except ValueError:
        return None


def _mixed_recipe(project: dict | None, slot_id: int, components: list[int]) -> tuple[list[float], dict | None]:
    ratios = _floats(_per_slot(project, "filament_mixed_sublayer_ratios", slot_id))
    gradient = None
    if _per_slot(project, "filament_mixed_gradient", slot_id) == "1":
        span = _floats(_per_slot(project, "filament_mixed_gradient_range", slot_id))
        if span is not None and len(span) == 2:
            gradient = {"start": span[0], "end": span[1]}
    return (ratios if ratios is not None and len(ratios) == len(components) else []), gradient


def _project_mixed_filaments(project: dict | None, used_slots: set[int] | None = None) -> list[dict]:
    out: list[dict] = []
    for slot_id in sorted(_proj_mixed_slot_ids(project)):
        if used_slots is not None and slot_id not in used_slots:
            continue
        components = _ints(_per_slot(project, "filament_mixed_components", slot_id))
        if not components:
            continue
        ratios, gradient = _mixed_recipe(project, slot_id, components)
        out.append({
            "slot_id": slot_id,
            "type": _per_slot(project, "filament_type", slot_id),
            "color": _per_slot(project, "filament_colour", slot_id),
            "components": components,
            "ratios": ratios,
            "gradient": gradient,
        })
    return out


def _read_slice_info(zf: zipfile.ZipFile):
    try:
        return ET.fromstring(zf.read("Metadata/slice_info.config").decode("utf-8"))
    except Exception:
        return None


def _plate_index(plate) -> int | None:
    for meta in plate.findall("metadata"):
        if meta.get("key") == "index":
            try:
                return int(meta.get("value") or "")
            except ValueError:
                return None
    return None


def _mixed_from_slice(root, project: dict | None, plate_id: int | None = None) -> list[dict]:
    if root is None:
        return []
    plates = root.findall(".//plate")
    if plate_id is not None:
        plates = [plate for plate in plates if _plate_index(plate) == plate_id]
    by_slot: dict[int, dict] = {}
    for plate in plates:
        for entry in plate.findall("mixed_filament"):
            try:
                slot_id = int(entry.get("id") or "")
            except ValueError:
                continue
            components = _ints(entry.get("components"))
            if slot_id in by_slot or not components:
                continue
            ratios, gradient = _mixed_recipe(project, slot_id, components)
            by_slot[slot_id] = {
                "slot_id": slot_id,
                "type": entry.get("type") or "",
                "color": entry.get("color") or "",
                "components": components,
                "ratios": ratios,
                "gradient": gradient,
            }
    return [by_slot[slot] for slot in sorted(by_slot)]


def _mixed_from_zip(zf: zipfile.ZipFile, plate_id: int | None) -> list[dict]:
    root = _read_slice_info(zf)
    if root is None:
        return []
    return _mixed_from_slice(root, _read_project_settings(zf), plate_id)


def _has_layer_height_profile(zf: zipfile.ZipFile) -> bool:
    try:
        return bool(zf.read("Metadata/layer_heights_profile.txt").strip())
    except Exception:
        return False


def _extract_project_filaments(project: dict | None) -> list[dict]:
    if not isinstance(project, dict):
        return []
    types_arr = project.get("filament_type") or []
    colors_arr = project.get("filament_colour") or []
    slot_count = max(len(types_arr) if isinstance(types_arr, list) else 0,
                     len(colors_arr) if isinstance(colors_arr, list) else 0)
    mixed = project.get("filament_is_mixed")
    mixed = mixed if isinstance(mixed, list) else []
    out: list[dict] = []
    for i in range(slot_count):
        if i < len(mixed) and str(mixed[i]) == "1":
            continue
        out.append({
            "slot_id": i + 1,
            "type": types_arr[i] if isinstance(types_arr, list) and i < len(types_arr)
            and isinstance(types_arr[i], str) else "",
            "color": colors_arr[i] if isinstance(colors_arr, list) and i < len(colors_arr)
            and isinstance(colors_arr[i], str) else "",
            "used_grams": 0,
            "used_meters": 0,
        })
    return out


def _expand_to_project_slots(project: dict | None, used: list[dict]) -> list[dict]:
    rows = _extract_project_filaments(project)
    if not rows:
        return used
    by_slot = {f["slot_id"]: f for f in used}
    out: list[dict] = []
    for slot in rows:
        known = by_slot.pop(slot["slot_id"], None)
        if known is not None:
            row = dict(known)
            row["used_in_plate"] = True
            out.append(row)
        else:
            row = dict(slot)
            row["used_in_plate"] = False
            out.append(row)
    for leftover in by_slot.values():
        row = dict(leftover)
        row["used_in_plate"] = True
        out.append(row)
    out.sort(key=lambda f: f["slot_id"])
    return out


def _filament_requirements_from_bytes(content: bytes, plate_id: int | None,
                                      full_slots: bool) -> dict:
    result: dict = {"filaments": [], "mixed_filaments": [], "variable_layer_height": False}
    try:
        zf = zipfile.ZipFile(io.BytesIO(content))
    except Exception:
        return result
    filaments: list[dict] = []
    try:
        names = zf.namelist()
        project = _read_project_settings(zf)
        result["mixed_filaments"] = _mixed_from_zip(zf, plate_id)
        result["variable_layer_height"] = _has_layer_height_profile(zf)

        def row_for(fe) -> dict:
            fid = fe.get("id")
            used_g = fe.get("used_g", "0")
            try:
                used_grams = float(used_g)
            except (ValueError, TypeError):
                used_grams = 0
            if not (_slice_filament_used(fe, used_grams) and fid):
                return None
            slot = int(fid)
            used_m_raw = fe.get("used_m", "0")
            used_m = float(used_m_raw) if used_m_raw else 0
            return {
                "slot_id": slot,
                "type": fe.get("type", ""),
                "color": fe.get("color", ""),
                "used_grams": round(used_grams, 1),
                "used_meters": used_m,
                "tray_info_idx": fe.get("tray_info_idx", ""),
                "used_in_plate": True,
            }

        if "Metadata/slice_info.config" in names:
            root = ET.fromstring(zf.read("Metadata/slice_info.config").decode("utf-8"))
            if plate_id is not None:
                for plate in root.findall(".//plate"):
                    pidx = None
                    for meta in plate.findall("metadata"):
                        if meta.get("key") == "index":
                            try:
                                pidx = int(meta.get("value", "0"))
                            except ValueError:
                                pass
                            break
                    if pidx == plate_id:
                        for fe in plate.findall("filament"):
                            row = row_for(fe)
                            if row is not None:
                                filaments.append(row)
                        break
            else:
                for fe in root.findall(".//filament"):
                    row = row_for(fe)
                    if row is not None:
                        filaments.append(row)
        if full_slots and filaments:
            filaments = _expand_to_project_slots(project, filaments)
        if not filaments:
            project_filaments = _extract_project_filaments(project)
            mixes = result["mixed_filaments"] or _project_mixed_filaments(project, None)
            for row in project_filaments:
                row["used_in_plate"] = True
            result["mixed_filaments"] = mixes
            filaments = project_filaments
        filaments.sort(key=lambda x: x["slot_id"])
        result["filaments"] = filaments
        return result
    except Exception:
        result["filaments"] = filaments
        return result
    finally:
        try:
            zf.close()
        except Exception:
            pass


_PRINTER_COUPLED_EXACT = frozenset({
    "default_acceleration", "independent_support_layer_height", "precise_z_height",
    "travel_acceleration", "enable_wrapping_detection",
})
_PRINTER_COUPLED_SUBSTRINGS = (
    "prime_tower", "_speed", "speed_", "acceleration", "_accel", "jerk", "fan_speed",
    "_temperature", "temperature_",
)
_PRESET_DEFINING = frozenset({"layer_height", "initial_layer_print_height"})
FILAMENT_SETTING_KEYS: dict[str, tuple[bool, float, float, bool]] = {
    "nozzle_temperature": (True, 165, 360, False),
    "nozzle_temperature_initial_layer": (True, 165, 360, False),
    "filament_flow_ratio": (False, 0, 2, True),
    "filament_retraction_length": (False, 0, 20, False),
    "filament_max_volumetric_speed": (False, 0, 200, True),
}
_FILAMENT_DECIMAL = re.compile(r"[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?", re.ASCII)


def _first_settings_id(value: object) -> str | None:
    if isinstance(value, str):
        return value.strip() or None
    if isinstance(value, list):
        for item in value:
            if isinstance(item, str) and item.strip():
                return item.strip()
    return None


def _extract_embedded_presets(project: dict | None) -> dict:
    if not isinstance(project, dict):
        return {"printer": None, "process": None}
    return {"printer": _first_settings_id(project.get("printer_settings_id")),
            "process": _first_settings_id(project.get("print_settings_id"))}


def _extract_build_volume(project: dict | None) -> dict | None:
    if not isinstance(project, dict):
        return None
    xs: list[float] = []
    ys: list[float] = []
    area = project.get("printable_area")
    for corner in area if isinstance(area, list) else []:
        parts = corner.split("x") if isinstance(corner, str) else []
        if len(parts) != 2:
            continue
        try:
            x, y = float(parts[0]), float(parts[1])
        except ValueError:
            continue
        if math.isfinite(x) and math.isfinite(y):
            xs.append(x)
            ys.append(y)
    width = max(xs) - min(xs) if xs else 0.0
    depth = max(ys) - min(ys) if ys else 0.0
    has_area = width > 0 and depth > 0
    height = project.get("printable_height")
    if isinstance(height, list):
        height = height[0] if height else None
    try:
        z = float(str(height))
    except (TypeError, ValueError):
        z = 0.0
    has_height = math.isfinite(z) and z > 0
    if not has_area and not has_height:
        return None
    return {"x": width if has_area else 256.0, "y": depth if has_area else 256.0,
            "z": z if has_height else 256.0}


def _is_printer_coupled(key: str) -> bool:
    if key in _PRINTER_COUPLED_EXACT:
        return True
    lowered = key.lower()
    return any(token in lowered for token in _PRINTER_COUPLED_SUBSTRINGS)


def _split_changed_keys(entry: object) -> list[str]:
    if not isinstance(entry, str):
        return []
    return [part.strip() for part in entry.split(";") if part.strip()]


def _overrides_from_config(config: object) -> list[dict]:
    if not isinstance(config, dict):
        return []
    changed = config.get("different_settings_to_system")
    if not isinstance(changed, list) or not changed:
        return []
    filaments = config.get("filament_settings_id")
    if isinstance(filaments, list) and len(changed) != len(filaments) + 2:
        return []
    out = []
    for key in _split_changed_keys(changed[0]):
        if key not in config:
            continue
        out.append({"key": key, "value": config[key],
                    "printer_coupled": _is_printer_coupled(key),
                    "preset_defining": key in _PRESET_DEFINING})
    out.sort(key=lambda o: o["key"])
    return out


def _filament_number(value: object) -> int | float | None:
    if isinstance(value, bool):
        return None
    if isinstance(value, str):
        text = value.strip()
        if not _FILAMENT_DECIMAL.fullmatch(text):
            return None
        try:
            return int(text)
        except ValueError:
            value = float(text)
    if isinstance(value, int):
        return value
    if isinstance(value, float):
        return value if math.isfinite(value) else None
    return None


def _normalise_filament_setting(key: str, value: object) -> str:
    spec = FILAMENT_SETTING_KEYS[key]
    number = _filament_number(value)
    if number is None:
        raise ValueError("not a number")
    integer, minimum, maximum, min_excl = spec
    if integer:
        if isinstance(number, float) and not number.is_integer():
            raise ValueError("not whole")
        number = int(number)
    too_low = number <= minimum if min_excl else number < minimum
    if too_low or number > maximum:
        raise ValueError("range")
    return str(number)


def _config_slot_entries(config: dict, key: str, slot: int, count: int) -> list[tuple[str | None, object]]:
    values = config.get(key)
    if not isinstance(values, list):
        return []
    names = config.get("filament_extruder_variant")
    if not isinstance(names, list) or len(names) != len(values):
        names = [None] * len(values)

    def vname(name: object) -> str | None:
        return name if isinstance(name, str) and name else None

    if len(values) == count:
        return [(vname(names[slot]), values[slot])]
    owners = config.get("filament_self_index")
    if isinstance(owners, list) and len(owners) == len(values):
        return [(vname(name), value)
                for owner, name, value in zip(owners, names, values) if str(owner) == str(slot + 1)]
    return []


def _file_filament_setting_overrides(config: object) -> list[dict[str, str]]:
    if not isinstance(config, dict):
        return []
    changed = config.get("different_settings_to_system")
    filaments = config.get("filament_settings_id")
    if not isinstance(changed, list) or not isinstance(filaments, list) or len(changed) != len(filaments) + 2:
        return []
    count = len(filaments)
    slots: list[dict[str, str]] = []
    for slot in range(count):
        values: dict[str, str] = {}
        for key in _split_changed_keys(changed[slot + 1]):
            if key not in FILAMENT_SETTING_KEYS:
                continue
            entries = _config_slot_entries(config, key, slot, count)
            if not entries:
                continue
            usable: list[tuple[str | None, str]] = []
            for name, raw in entries:
                if raw == "nil":
                    continue
                try:
                    usable.append((name, _normalise_filament_setting(key, raw)))
                except ValueError:
                    pass
            if usable:
                values[key] = usable[0][1]
        slots.append(values)
    return slots


def _3mf_plates(content: bytes) -> dict:
    """Core plate metadata (mirrors upstream get_archive_plates /
    get_library_file_plates; mixed filaments, presets, design overrides and
    build volume are not parsed). `early_minimal` marks the upstream early
    return when a readable zip carries no plate metadata at all."""
    result: dict = {"valid_zip": False, "has_gcode": False, "early_minimal": False,
                    "has_mixed_filaments": False, "embedded_printer": None,
                    "embedded_process": None, "build_volume": None,
                    "design_overrides": [], "design_filament_setting_overrides": [],
                    "plates": []}
    try:
        zf = zipfile.ZipFile(io.BytesIO(content))
    except (zipfile.BadZipFile, OSError, ValueError):
        return result
    result["valid_zip"] = True
    gcode_files: list[str] = []
    slice_root = None
    try:
        names = zf.namelist()
        project = _read_project_settings(zf)
        result["has_mixed_filaments"] = bool(_proj_mixed_slot_ids(project))
        presets = _extract_embedded_presets(project)
        result["embedded_printer"] = presets["printer"]
        result["embedded_process"] = presets["process"]
        result["build_volume"] = _extract_build_volume(project)
        result["design_overrides"] = _overrides_from_config(project)
        result["design_filament_setting_overrides"] = _file_filament_setting_overrides(project)
        gcode_files = [n for n in names if n.startswith("Metadata/plate_") and n.endswith(".gcode")]
        result["has_gcode"] = bool(gcode_files)
        indices: list[int] = []
        if gcode_files:
            for gf in gcode_files:
                try:
                    indices.append(int(gf[15:-6]))
                except ValueError:
                    pass
        else:
            candidates = [n for n in names if n.startswith("Metadata/plate_") and n.endswith(".json")] + \
                         [n for n in names if n.startswith("Metadata/plate_") and n.endswith(".png")
                          and "_small" not in n and "no_light" not in n]
            plate_re = re.compile(r"^Metadata/plate_(\d+)\.(json|png)$")
            seen: set[int] = set()
            for n in candidates:
                m = plate_re.match(n)
                if not m:
                    continue
                try:
                    idx = int(m.group(1))
                except ValueError:
                    continue
                if idx in seen:
                    continue
                seen.add(idx)
                indices.append(idx)
        if not indices:
            result["early_minimal"] = True
            return result
        indices = sorted(set(indices))

        plate_names: dict[int, str] = {}
        plate_object_ids: dict[int, list[str]] = {}
        object_names: dict[str, str] = {}
        if "Metadata/model_settings.config" in names:
            try:
                root = ET.fromstring(zf.read("Metadata/model_settings.config").decode("utf-8"))
                for obj in root.findall(".//object"):
                    oid = obj.get("id")
                    if not oid:
                        continue
                    for meta in obj.findall("metadata"):
                        if meta.get("key") == "name":
                            nm = meta.get("value")
                            if nm:
                                object_names[oid] = nm
                            break
                for plate in root.findall(".//plate"):
                    pid = None
                    pname = None
                    for meta in plate.findall("metadata"):
                        k = meta.get("key")
                        v = meta.get("value") or ""
                        if k == "plater_id" and v:
                            try:
                                pid = int(v)
                            except ValueError:
                                pass
                        elif k == "plater_name" and v:
                            pname = v.strip()
                    if pid is not None and pname:
                        plate_names[pid] = pname
                    if pid is not None:
                        for inst in plate.findall("model_instance"):
                            for meta in inst.findall("metadata"):
                                if meta.get("key") == "object_id":
                                    oid = meta.get("value")
                                    if oid:
                                        lst = plate_object_ids.setdefault(pid, [])
                                        if oid not in lst:
                                            lst.append(oid)
            except Exception:
                pass

        plate_meta: dict[int, dict] = {}
        if "Metadata/slice_info.config" in names:
            # Decode/parse errors (and bad filament id/used_m conversions below)
            # abort the whole plates payload upstream -> caught by outer except.
            root = ET.fromstring(zf.read("Metadata/slice_info.config").decode("utf-8"))
            slice_root = root
            for plate in root.findall(".//plate"):
                info: dict = {"filaments": [], "prediction": None, "weight": None, "name": None,
                              "objects": [], "bed_type": None}
                idx = None
                for meta in plate.findall("metadata"):
                    k = meta.get("key")
                    v = meta.get("value") or ""
                    if k == "index" and v:
                        try:
                            idx = int(v)
                        except ValueError:
                            pass
                    elif k == "prediction" and v:
                        try:
                            info["prediction"] = int(v)
                        except ValueError:
                            pass
                    elif k == "weight" and v:
                        try:
                            info["weight"] = float(v)
                        except ValueError:
                            pass
                    elif k == "curr_bed_type" and v:
                        info["bed_type"] = v.strip()
                for fe in plate.findall("filament"):
                    fid = fe.get("id")
                    ftype = fe.get("type", "")
                    color = fe.get("color", "")
                    try:
                        used_g = float(fe.get("used_g", "0"))
                    except (ValueError, TypeError):
                        used_g = 0.0
                    if _slice_filament_used(fe, used_g) and fid:
                        slot = int(fid)
                        used_m_raw = fe.get("used_m", "0")
                        used_m = float(used_m_raw) if used_m_raw else 0
                        info["filaments"].append({
                            "slot_id": slot, "type": ftype, "color": color,
                            "tray_info_idx": fe.get("tray_info_idx", "") or "",
                            "used_grams": round(used_g, 1), "used_meters": float(used_m)})
                info["filaments"].sort(key=lambda x: x["slot_id"])
                for oe in plate.findall("object"):
                    oname = oe.get("name")
                    if oname and oname not in info["objects"]:
                        info["objects"].append(oname)
                if idx is not None:
                    if plate_names.get(idx):
                        info["name"] = plate_names[idx]
                    elif info["objects"]:
                        info["name"] = info["objects"][0]
                    plate_meta[idx] = info

        plate_json_objects: dict[int, list[str]] = {}
        for n in names:
            m = re.match(r"^Metadata/plate_(\d+)\.json$", n)
            if not m:
                continue
            try:
                payload = json.loads(zf.read(n).decode("utf-8"))
                found: list[str] = []
                for obj in payload.get("bbox_objects", []):
                    oname = obj.get("name") if isinstance(obj, dict) else None
                    if oname and oname not in found:
                        found.append(oname)
                if found:
                    plate_json_objects[int(m.group(1))] = found
            except Exception:
                continue

        plates = []
        for idx in indices:
            meta = plate_meta.get(idx, {})
            has_thumb = f"Metadata/plate_{idx}.png" in names
            objects = list(meta.get("objects", []))
            if not objects:
                objects = list(plate_json_objects.get(idx, []))
            if not objects and plate_object_ids.get(idx):
                objects = [object_names.get(oid, f"Object {oid}") for oid in plate_object_ids[idx]]
            name = meta.get("name") or plate_names.get(idx) or (objects[0] if objects else None)
            plates.append({
                "index": idx, "name": name, "objects": objects, "object_count": len(objects),
                "has_thumbnail": has_thumb,
                "print_time_seconds": meta.get("prediction"),
                "filament_used_grams": meta.get("weight"),
                "filaments": meta.get("filaments", []),
                "bed_type": meta.get("bed_type"),
                "mixed_filaments": [],
            })
        if not result["has_gcode"]:
            mixes = _project_mixed_filaments(project) if result["has_mixed_filaments"] else []
            for plate in plates:
                plate["mixed_filaments"] = mixes
        else:
            for plate in plates:
                plate["mixed_filaments"] = _mixed_from_slice(slice_root, project, plate["index"])
        result["plates"] = plates
        return result
    except Exception:
        result["plates"] = []
        return result
    finally:
        try:
            zf.close()
        except Exception:
            pass


def _3mf_plate_thumbnail(content: bytes, plate_index: int) -> bytes | None:
    try:
        with zipfile.ZipFile(io.BytesIO(content)) as zf:
            name = f"Metadata/plate_{plate_index}.png"
            if name in zf.namelist():
                info = zf.getinfo(name)
                if info.file_size > 2 * 1024 * 1024:
                    return None
                return zf.read(info)
    except Exception:
        return None
    return None


def _plates_response(kind: str, owner_id: int, filename: str, content: bytes, archive_style: bool) -> dict:
    parsed = _3mf_plates(content)
    if parsed.get("early_minimal"):
        return {"archive_id" if archive_style else "file_id": owner_id, "filename": filename,
                "plates": [], "is_multi_plate": False, "build_volume": parsed["build_volume"]}
    prefix = f"/api/v1/archives/{owner_id}" if archive_style else f"/api/v1/library/files/{owner_id}"
    plates = []
    for p in parsed["plates"]:
        item = {
            "index": p["index"], "name": p["name"], "objects": p["objects"],
            "object_count": p["object_count"], "has_thumbnail": p["has_thumbnail"],
            "thumbnail_url": f"{prefix}/plate-thumbnail/{p['index']}" if p["has_thumbnail"] else None,
            "print_time_seconds": p["print_time_seconds"],
            "filament_used_grams": p["filament_used_grams"],
            "filaments": p["filaments"], "mixed_filaments": p["mixed_filaments"],
        }
        if archive_style:
            item["bed_type"] = p["bed_type"]
        plates.append(item)
    out = {
        "archive_id" if archive_style else "file_id": owner_id,
        "filename": filename,
        "plates": plates,
        "is_multi_plate": len(plates) > 1,
        "has_mixed_filaments": parsed["has_mixed_filaments"],
    }
    if archive_style:
        out["has_gcode"] = parsed["has_gcode"]
    out.update({
        "embedded_printer": parsed["embedded_printer"], "embedded_process": parsed["embedded_process"],
        "design_overrides": parsed["design_overrides"],
        "design_filament_setting_overrides": parsed["design_filament_setting_overrides"],
        "build_volume": parsed["build_volume"],
    })
    return out


def _archive_iso_created(value: object) -> str | None:
    if value is None:
        return None
    return str(value).replace(" ", "T", 1)


def archive_duplicates(archive_id: int, owner_user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        ref = con.execute("SELECT content_hash, print_name FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
        if ref is None:
            return 404, {"detail": "Archive not found"}
        ref_hash, ref_name = ref["content_hash"] or "", ref["print_name"] or ""
        out: list[dict] = []
        seen: set[int] = set()
        owner_sql = " AND created_by_id = ?" if owner_user_id > 0 else ""
        owner_args = [owner_user_id] if owner_user_id > 0 else []

        def add_group(where: str, args: list, match_type: str) -> None:
            rows = con.execute(
                f"SELECT id, print_name, created_at FROM print_archives WHERE {where} AND id != ? "
                f"AND deleted_at IS NULL{owner_sql} ORDER BY created_at DESC LIMIT 10",
                (*args, archive_id, *owner_args)).fetchall()
            for row in rows:
                iid = int(row["id"])
                if iid in seen:
                    continue
                seen.add(iid)
                out.append({"id": iid, "print_name": row["print_name"],
                            "created_at": _archive_iso_created(row["created_at"]), "match_type": match_type})

        if ref_hash:
            add_group("content_hash = ?", [ref_hash], "exact")
        if ref_name:
            if ref_hash:
                add_group("print_name LIKE ? AND content_hash = ?", [ref_name, ref_hash], "similar")
            else:
                add_group("print_name LIKE ?", [ref_name], "similar")
        return 200, {"duplicates": out, "count": len(out)}
    finally:
        con.close()


def archive_similar(archive_id: int, owner_user_id: int, limit: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        ref = con.execute(
            "SELECT content_hash, print_name, filament_type FROM print_archives WHERE id = ?",
            (archive_id,)).fetchone()
        if ref is None:
            return 404, {"detail": "Archive not found"}
        ref_hash, ref_name, ref_filament = (ref["content_hash"] or "", ref["print_name"] or "",
                                            ref["filament_type"] or "")
        out: list[dict] = []
        seen: set[int] = set()
        owner_sql = " AND created_by_id = ?" if owner_user_id > 0 else ""
        owner_args = [owner_user_id] if owner_user_id > 0 else []

        def add_group(col: str, value: str, score: int, reason: str) -> None:
            remaining = limit - len(out) if limit >= 0 else -1
            if limit >= 0 and remaining <= 0:
                return
            rows = con.execute(
                f"SELECT id, print_name, filename, status, created_at FROM print_archives WHERE {col} = ? "
                f"AND id != ? AND deleted_at IS NULL{owner_sql} ORDER BY created_at DESC LIMIT ?",
                (value, archive_id, *owner_args, remaining if remaining >= 0 else -1)).fetchall()
            for row in rows:
                iid = int(row["id"])
                if iid in seen:
                    continue
                seen.add(iid)
                out.append({"archive": {
                    "id": iid, "print_name": row["print_name"] or row["filename"],
                    "status": row["status"], "created_at": _archive_iso_created(row["created_at"]),
                }, "match_reason": reason, "match_score": score})

        if ref_name:
            add_group("print_name", ref_name, 100, "Same print name")
        if ref_hash:
            add_group("content_hash", ref_hash, 95, "Same file content")
        if ref_filament:
            add_group("filament_type", ref_filament, 50, f"Same filament type ({ref_filament})")
        if limit < 0:
            out = out[:limit]
        return 200, out
    finally:
        con.close()


def _archive_capabilities(content: bytes) -> dict:
    result: dict = {"valid_zip": False, "has_model": False, "has_gcode": False,
                    "build_volume": {"x": 256, "y": 256, "z": 256}, "filament_colors": []}
    try:
        zf = zipfile.ZipFile(io.BytesIO(content))
    except Exception:
        return result
    result["valid_zip"] = True
    try:
        names = zf.namelist()
        for n in names:
            if not n.endswith(".model"):
                continue
            try:
                txt = zf.read(n).decode("utf-8")
            except Exception:
                continue
            if "<vertex" in txt or "<mesh" in txt:
                result["has_model"] = True
                break
        result["has_gcode"] = any(n.endswith(".gcode") for n in names)
        project = _read_project_settings(zf)
        bv = _extract_build_volume(project)
        if bv is not None:
            result["build_volume"] = bv
        slice_colors: list[str] = []
        if "Metadata/slice_info.config" in names:
            try:
                root = ET.fromstring(zf.read("Metadata/slice_info.config").decode("utf-8"))
            except Exception:
                root = None
            if root is not None:
                by_tool: dict[int, str] = {}
                for fe in root.findall(".//filament"):
                    fid, color = fe.get("id"), fe.get("color")
                    try:
                        grams = float(fe.get("used_g", "0"))
                    except (ValueError, TypeError):
                        grams = 0.0
                    if fid is not None and color:
                        try:
                            tool = int(fid) - 1
                            if tool >= 0 and grams > 0:
                                by_tool[tool] = color
                        except ValueError:
                            pass
                for mf in root.findall(".//mixed_filament"):
                    try:
                        slot = int(mf.get("id", ""))
                    except ValueError:
                        continue
                    mix_color = mf.get("color")
                    if slot >= 1 and mix_color:
                        by_tool.setdefault(slot - 1, mix_color)
                if by_tool:
                    slice_colors = [by_tool.get(i, "#00AE42") for i in range(max(by_tool) + 1)]
        if slice_colors:
            result["filament_colors"] = slice_colors
        elif isinstance(project, dict):
            raw_colors = project.get("filament_colour", [])
            if isinstance(raw_colors, list):
                result["filament_colors"] = [c for c in raw_colors if isinstance(c, str) and c]
        return result
    finally:
        try:
            zf.close()
        except Exception:
            pass


def archive_no_3mf_warning(owner_user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        sql = ("SELECT extra_data FROM print_archives WHERE created_at >= datetime('now', '-30 days') "
               "AND deleted_at IS NULL AND extra_data IS NOT NULL")
        args: list[object] = []
        if owner_user_id > 0:
            sql += " AND created_by_id = ?"
            args.append(owner_user_id)
        rows = con.execute(sql, args).fetchall()
    finally:
        con.close()
    has_fallback = False
    reasons: set[str] = set()
    for row in rows:
        try:
            extra = json.loads(row["extra_data"])
        except (ValueError, TypeError):
            continue
        if not isinstance(extra, dict) or not extra.get("no_3mf_available"):
            continue
        has_fallback = True
        reason = extra.get("no_3mf_reason")
        if isinstance(reason, str) and reason:
            reasons.add(reason)
    chosen = None
    if has_fallback:
        for candidate in ("ftps_cooloff", "ftp_transfer_failed", "internal_storage", "no_external_storage",
                          "internal_history"):
            if candidate in reasons:
                chosen = candidate
                break
    return 200, {"has_fallback": has_fallback, "reason": chosen}


def create_slicer_download_token(resource_type: str, resource_id: int) -> str:
    """Short-lived (5 min) resource-bound download token (upstream
    create_slicer_download_token; auth_ephemeral_tokens nonce=<type>:<id>)."""
    now = _now()
    token = secrets.token_urlsafe(24)
    con = db_connect()
    try:
        con.execute("DELETE FROM auth_ephemeral_tokens WHERE token_type = 'slicer_download' AND expires_at < ?",
                    (_utc_from_epoch(now),))
        con.execute(
            "INSERT INTO auth_ephemeral_tokens (token, token_type, username, nonce, expires_at, created_at) "
            "VALUES (?, 'slicer_download', NULL, ?, ?, ?)",
            (token, f"{resource_type}:{resource_id}", _utc_from_epoch(now + 300), _utc_from_epoch(now)))
        con.commit()
    finally:
        con.close()
    return token


def verify_slicer_download_token(token: str, resource_type: str, resource_id: int,
                                 single_use: bool = True) -> bool:
    expected = f"{resource_type}:{resource_id}"
    now_s = _utc_from_epoch(_now())
    con = db_connect()
    try:
        if single_use:
            cur = con.execute(
                "DELETE FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'slicer_download' "
                "AND nonce = ? AND expires_at > ?", (token, expected, now_s))
            con.commit()
            return cur.rowcount > 0
        row = con.execute(
            "SELECT 1 FROM auth_ephemeral_tokens WHERE token = ? AND token_type = 'slicer_download' "
            "AND nonce = ? AND expires_at > ? LIMIT 1", (token, expected, now_s)).fetchone()
        return row is not None
    finally:
        con.close()


def _gcode_plate_number(name: str) -> int | None:
    """Plate index encoded in a `...plate_<n>.gcode` member (upstream
    _plate_number_of: zero-padded plate_01.gcode resolves to 1)."""
    marker = "plate_"
    idx = name.rfind(marker)
    if idx < 0 or not name.endswith(".gcode"):
        return None
    digits = name[idx + len(marker):-len(".gcode")]
    if not digits or len(digits) > 9 or not digits.isdigit():
        return None
    return int(digits)


def _gcode_from_3mf(content: bytes, plate: int | None, metadata_only: bool) -> tuple[str, bytes]:
    """Returns (kind, bytes): kind ok / zip_error / no_gcode / plate_missing /
    too_large. Default plate = lowest numbered plate_N.gcode, else first member."""
    try:
        zf = zipfile.ZipFile(io.BytesIO(content))
        infos = zf.infolist()
    except (zipfile.BadZipFile, OSError, ValueError):
        return "zip_error", b""
    candidates = [i for i in infos
                  if i.filename.endswith(".gcode") and (not metadata_only or i.filename.startswith("Metadata/"))]
    if not candidates:
        return "no_gcode", b""
    selected = None
    if plate is not None:
        for info in candidates:
            if _gcode_plate_number(info.filename) == plate:
                selected = info
                break
        if selected is None:
            return "plate_missing", b""
    else:
        numbered = [(num, info) for info in candidates
                    if (num := _gcode_plate_number(info.filename)) is not None]
        if numbered:
            numbered.sort(key=lambda pair: (pair[0], pair[1].filename))
            selected = numbered[0][1]
        else:
            selected = candidates[0]
    if selected.file_size > 16 * 1024 * 1024:
        return "too_large", b""
    try:
        return "ok", zf.read(selected)
    except Exception:
        return "zip_error", b""


def archives_favorite(archive_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        con.execute("UPDATE print_archives SET is_favorite = ? WHERE id = ?",
                    (0 if row["is_favorite"] else 1, archive_id))
        con.commit()
    finally:
        con.close()
    return archives_get(archive_id)


def archives_delete(archive_id: int, purge_stats: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        # #1734: block delete while a related queue item is printing.
        printing = int(con.execute(
            "SELECT COUNT(*) FROM print_queue WHERE archive_id = ? AND status = 'printing'",
            (archive_id,)).fetchone()[0])
        if printing > 0:
            return 409, {"detail": f"Cannot delete archive - {printing} related queue item(s) are currently "
                                   "printing. Stop the print first, then retry."}
        # Both delete paths cascade to related queue rows (soft delete via the
        # helper, hard delete via ON DELETE CASCADE upstream).
        con.execute("DELETE FROM print_queue WHERE archive_id = ?", (archive_id,))
        if purge_stats:
            con.execute("DELETE FROM print_archives WHERE id = ?", (archive_id,))
        else:
            con.execute("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (archive_id,))
        con.commit()
        file_path, thumb_path = row["file_path"], row["thumbnail_path"]
    finally:
        con.close()
    for rel in (file_path, thumb_path):
        if rel:
            try:
                (SIM_DATA / rel).unlink()
            except OSError:
                pass
    return 200, {"status": "deleted", "purged_from_stats": bool(purge_stats)}


# ---- Phase 2c: archive tags + admin purge (mirrors components/bam_archives) --


def _split_archive_tags(raw: object) -> list[str]:
    if not isinstance(raw, str) or not raw:
        return []
    return [tag.strip() for tag in raw.split(",") if tag.strip()]


def _archive_rewrite_tags(raw: str, old_tag: str, new_tag: str | None) -> str | None:
    """Rename/remove one tag token; None when the archive does not carry it.
    Returns "" when removing leaves no tags (stored as NULL)."""
    tokens = [tag.strip() for tag in raw.split(",") if tag.strip()]
    if old_tag not in tokens:
        return None
    if new_tag is None:
        out = [tag for tag in tokens if tag != old_tag]
        return ", ".join(out)
    out: list[str] = []
    for tag in tokens:
        value = new_tag if tag == old_tag else tag
        if value not in out:
            out.append(value)
    return ", ".join(out)


def archive_tags_list(owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        sql = "SELECT tags FROM print_archives WHERE tags IS NOT NULL AND deleted_at IS NULL"
        args: list[object] = []
        if owner_user_id is not None:
            sql += " AND created_by_id = ?"
            args.append(owner_user_id)
        sql += " ORDER BY id"
        counts: dict[str, int] = {}
        for r in con.execute(sql, args).fetchall():
            for tag in _split_archive_tags(r["tags"]):
                counts[tag] = counts.get(tag, 0) + 1
        out = [{"name": name, "count": count} for name, count in counts.items()]
        out.sort(key=lambda item: (-item["count"], item["name"].lower()))
        return 200, out
    finally:
        con.close()


def archive_tag_rename(old_tag: str, new_name: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        affected = 0
        if old_tag != new_name:
            rows = con.execute("SELECT id, tags FROM print_archives WHERE tags IS NOT NULL AND deleted_at IS NULL "
                               "ORDER BY id").fetchall()
            for r in rows:
                joined = _archive_rewrite_tags(r["tags"], old_tag, new_name)
                if joined is None:
                    continue
                con.execute("UPDATE print_archives SET tags = ? WHERE id = ?", (joined, r["id"]))
                affected += 1
            con.commit()
        return 200, {"affected": affected}
    finally:
        con.close()


def archive_tag_delete(tag_name: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        affected = 0
        if tag_name:
            rows = con.execute("SELECT id, tags FROM print_archives WHERE tags IS NOT NULL AND deleted_at IS NULL "
                               "ORDER BY id").fetchall()
            for r in rows:
                joined = _archive_rewrite_tags(r["tags"], tag_name, None)
                if joined is None:
                    continue
                con.execute("UPDATE print_archives SET tags = ? WHERE id = ?", (joined or None, r["id"]))
                affected += 1
            con.commit()
        return 200, {"affected": affected}
    finally:
        con.close()


def _archive_purge_clause(purge_stats: bool) -> str:
    last = "COALESCE(completed_at, started_at, created_at)"
    clause = f"{last} < datetime('now', ?) AND COALESCE(is_favorite, 0) = 0"
    if not purge_stats:
        clause += " AND deleted_at IS NULL"
    return clause


def archive_purge_preview(older_than_days: int, purge_stats: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if older_than_days < 1 or older_than_days > 3650:
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        modifier = f"-{older_than_days} days"
        clause = _archive_purge_clause(purge_stats)
        row = con.execute(f"SELECT COUNT(*), COALESCE(SUM(file_size), 0) FROM print_archives WHERE {clause}",
                          (modifier,)).fetchone()
        samples = [r[0] for r in con.execute(
            f"SELECT filename FROM print_archives WHERE {clause} "
            "ORDER BY COALESCE(completed_at, started_at, created_at), id LIMIT 5", (modifier,)).fetchall()]
        kept_clause = "COALESCE(completed_at, started_at, created_at) < datetime('now', ?) " \
                      "AND COALESCE(is_favorite, 0) <> 0" + ("" if purge_stats else " AND deleted_at IS NULL")
        kept = int(con.execute(f"SELECT COUNT(*) FROM print_archives WHERE {kept_clause}", (modifier,)).fetchone()[0])
        return 200, {
            "count": int(row[0]),
            "total_bytes": int(row[1]),
            "sample_filenames": samples,
            "older_than_days": older_than_days,
            "favorites_kept": kept,
        }
    finally:
        con.close()


def archive_purge_execute(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    days = payload.get("older_than_days")
    if not _q_is_int(days) or not (1 <= int(days) <= 3650):
        return 422, {"detail": "Invalid request"}
    purge_stats = payload.get("purge_stats", False)
    if not isinstance(purge_stats, bool):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        modifier = f"-{int(days)} days"
        clause = _archive_purge_clause(purge_stats)
        ids = [int(r[0]) for r in con.execute(
            f"SELECT id FROM print_archives WHERE {clause} ORDER BY id", (modifier,)).fetchall()]
        deleted = 0
        paths: list[tuple[object, object]] = []
        for aid in ids:
            printing = int(con.execute(
                "SELECT COUNT(*) FROM print_queue WHERE archive_id = ? AND status = 'printing'",
                (aid,)).fetchone()[0])
            if printing > 0:
                continue
            row = con.execute("SELECT file_path, thumbnail_path FROM print_archives WHERE id = ?", (aid,)).fetchone()
            if row is None:
                continue
            con.execute("DELETE FROM print_queue WHERE archive_id = ?", (aid,))
            if purge_stats:
                con.execute("DELETE FROM print_archives WHERE id = ?", (aid,))
            else:
                con.execute("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (aid,))
            deleted += 1
            paths.append((row["file_path"], row["thumbnail_path"]))
        con.commit()
    finally:
        con.close()
    for file_path, thumb_path in paths:
        for rel in (file_path, thumb_path):
            if rel:
                try:
                    (SIM_DATA / rel).unlink()
                except OSError:
                    pass
    return 200, {"deleted": deleted, "purge_stats": purge_stats}


def archive_purge_settings_get() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        enabled_raw = _setting_get(con, "archive_auto_purge_enabled")
        days_raw = _setting_get(con, "archive_auto_purge_days")
        stats_raw = _setting_get(con, "archive_auto_purge_stats")
        enabled = (enabled_raw or "false").lower() == "true"
        try:
            days = int(days_raw) if days_raw is not None else 365
        except (TypeError, ValueError):
            days = 365
        days = max(7, min(3650, days))
        purge_stats = (stats_raw or "false").lower() == "true"
        return 200, {"enabled": enabled, "days": days, "purge_stats": purge_stats}
    finally:
        con.close()


def archive_purge_settings_put(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    enabled = payload.get("enabled", False)
    if not isinstance(enabled, bool):
        return 422, {"detail": "Invalid request"}
    days = payload.get("days", 365)
    if not _q_is_int(days) or not (7 <= int(days) <= 3650):
        return 422, {"detail": "Invalid request"}
    purge_stats = payload.get("purge_stats", False)
    if not isinstance(purge_stats, bool):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        for key, value in (("archive_auto_purge_enabled", "true" if enabled else "false"),
                           ("archive_auto_purge_days", str(int(days))),
                           ("archive_auto_purge_stats", "true" if purge_stats else "false")):
            con.execute("INSERT INTO settings (key, value, created_at, updated_at) "
                        "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
                        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP",
                        (key, value))
        con.commit()
        return 200, {"enabled": enabled, "days": int(days), "purge_stats": purge_stats}
    finally:
        con.close()


# ---- Phase 2c: archive project page (3D/3dmodel.model metadata + images) ----

_PROJECT_PAGE_FIELDS = {
    "Title": "title", "Description": "description", "Designer": "designer",
    "DesignerUserId": "designer_user_id", "License": "license", "Copyright": "copyright",
    "CreationDate": "creation_date", "ModificationDate": "modification_date", "Origin": "origin",
    "ProfileTitle": "profile_title", "ProfileDescription": "profile_description",
    "ProfileCover": "profile_cover", "ProfileUserId": "profile_user_id",
    "ProfileUserName": "profile_user_name", "DesignModelId": "design_model_id",
    "DesignProfileId": "design_profile_id", "DesignRegion": "design_region",
}
_PROJECT_PAGE_UPDATE_FIELDS = {
    "title": "Title", "description": "Description", "designer": "Designer", "license": "License",
    "copyright": "Copyright", "profile_title": "ProfileTitle",
    "profile_description": "ProfileDescription",
}
_PROJECT_PAGE_META_RE = re.compile(r'<metadata\s+name="([^"]+)"[^>]*>([^<]*)</metadata>')
_PROJECT_IMAGE_TYPES = {"png": "image/png", "jpg": "image/jpeg", "jpeg": "image/jpeg",
                        "webp": "image/webp", "gif": "image/gif"}


def _project_model_without_meshes(zf: zipfile.ZipFile) -> str:
    out = bytearray()
    pending = b""
    in_mesh = False
    with zf.open("3D/3dmodel.model") as fh:
        while True:
            chunk = fh.read(1024 * 1024)
            if not chunk:
                break
            data = pending + chunk
            pos = 0
            while True:
                if in_mesh:
                    end = data.find(b"</mesh>", pos)
                    if end == -1:
                        pending = data[max(pos, len(data) - len(b"</mesh>") + 1):]
                        break
                    pos = end + len(b"</mesh>")
                    in_mesh = False
                else:
                    start = data.find(b"<mesh", pos)
                    if start == -1:
                        keep = max(pos, len(data) - len(b"<mesh") + 1)
                        out += data[pos:keep]
                        pending = data[keep:]
                        break
                    out += data[pos:start]
                    pos = start + len(b"<mesh")
                    in_mesh = True
    if not in_mesh:
        out += pending
    return bytes(out).decode("utf-8", errors="ignore")


def project_page_parse(content: bytes, archive_id: int) -> dict:
    result: dict = {key: None for key in _PROJECT_PAGE_FIELDS.values()}
    result.update(model_pictures=[], profile_pictures=[], thumbnails=[])
    try:
        with zipfile.ZipFile(io.BytesIO(content), "r") as zf:
            names = zf.namelist()
            if "3D/3dmodel.model" in names:
                model = _project_model_without_meshes(zf)
                for xml_name, raw in _PROJECT_PAGE_META_RE.findall(model):
                    key = _PROJECT_PAGE_FIELDS.get(xml_name)
                    if key is None:
                        continue
                    decoded = raw.strip()
                    prev = None
                    while prev != decoded:
                        prev = decoded
                        decoded = html.unescape(decoded)
                    decoded = decoded.replace("\xa0", " ")
                    result[key] = decoded if decoded else None
            for name in names:
                if name.startswith("Auxiliaries/Model Pictures/"):
                    filename = name.split("/")[-1]
                    if filename:
                        result["model_pictures"].append({
                            "name": filename, "path": name,
                            "url": f"/api/v1/archives/{archive_id}/project-image/{quote(name, safe='')}",
                        })
                elif name.startswith("Auxiliaries/Profile Pictures/"):
                    filename = name.split("/")[-1]
                    if filename:
                        result["profile_pictures"].append({
                            "name": filename, "path": name,
                            "url": f"/api/v1/archives/{archive_id}/project-image/{quote(name, safe='')}",
                        })
                elif name.startswith("Auxiliaries/.thumbnails/"):
                    filename = name.split("/")[-1]
                    if filename:
                        result["thumbnails"].append({
                            "name": filename, "path": name,
                            "url": f"/api/v1/archives/{archive_id}/project-image/{quote(name, safe='')}",
                        })
    except Exception:
        pass
    return result


def _project_archive_file(archive_id: int) -> tuple[int, Path | None, str]:
    if not STATE.get("sd_mounted"):
        return 503, None, "Archive storage not ready"
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
    finally:
        con.close()
    if row is None:
        return 404, None, "Archive not found"
    rel = row["file_path"]
    path = SIM_DATA / rel if rel else None
    if path is None or not path.is_file():
        return 404, None, "Archive file not found"
    return 200, path, ""


def project_page_get(archive_id: int) -> tuple[int, object]:
    status, path, detail = _project_archive_file(archive_id)
    if status != 200 or path is None:
        return status, {"detail": detail}
    return 200, project_page_parse(path.read_bytes(), archive_id)


def project_page_update(archive_id: int, payload: dict) -> tuple[int, object]:
    status, path, detail = _project_archive_file(archive_id)
    if status != 200 or path is None:
        return status, {"detail": detail}
    model_path = "3D/3dmodel.model"
    tmp = path.with_name(path.name + ".tmp")
    try:
        with zipfile.ZipFile(io.BytesIO(path.read_bytes()), "r") as zf:
            names = zf.namelist()
            if model_path not in names:
                return 500, {"detail": "Failed to update project page"}
            entries = [(item, zf.read(item)) for item in names]
        content = dict(entries)[model_path].decode("utf-8")
        for field, xml_name in _PROJECT_PAGE_UPDATE_FIELDS.items():
            if field in payload and payload[field] is not None:
                escaped = html.escape(payload[field])
                pattern = rf'(<metadata\s+name="{xml_name}"[^>]*>)[^<]*(</metadata>)'
                content = re.sub(pattern, lambda m: m.group(1) + escaped + m.group(2), content)
        updated = content.encode("utf-8")
        with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as zw:
            for item, data in entries:
                zw.writestr(item, updated if item == model_path else data)
        tmp.replace(path)
    except Exception:
        try:
            tmp.unlink(missing_ok=True)
        except OSError:
            pass
        return 500, {"detail": "Failed to update project page"}
    return 200, project_page_parse(path.read_bytes(), archive_id)


def project_page_image(archive_id: int, image_path: str) -> tuple[int, object]:
    status, path, detail = _project_archive_file(archive_id)
    if status != 200 or path is None:
        return status, {"detail": detail}
    try:
        with zipfile.ZipFile(io.BytesIO(path.read_bytes()), "r") as zf:
            if image_path not in zf.namelist():
                return 404, {"detail": "Image not found in 3MF file"}
            data = zf.read(image_path)
    except Exception:
        return 404, {"detail": "Image not found in 3MF file"}
    ext = image_path.lower().rsplit(".", 1)[-1] if "." in image_path else ""
    return 200, {"bytes": data, "content_type": _PROJECT_IMAGE_TYPES.get(ext, "application/octet-stream")}


_PHOTO_DIR_NAME = "photos"
_PHOTO_TYPES = {".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png", ".webp": "image/webp"}


def _photo_dir(archive_id: int) -> Path:
    return SIM_DATA / "archives" / str(archive_id) / _PHOTO_DIR_NAME


def archive_upload_photo(archive_id: int, content: bytes, filename: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    base = (filename or "").replace("\\", "/").rsplit("/", 1)[-1]
    dot = base.rfind(".")
    ext = base[dot:].lower() if dot >= 0 else ""
    if ext not in _PHOTO_TYPES:
        return 400, {"detail": "File must be an image (.jpg, .jpeg, .png, .webp)"}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        photos = _archive_photos_list(row["photos"]) or []
        photos.append(secrets.token_hex(4) + ext)
        directory = _photo_dir(archive_id)
        directory.mkdir(parents=True, exist_ok=True)
        (directory / photos[-1]).write_bytes(content)
        con.execute("UPDATE print_archives SET photos = ? WHERE id = ?",
                    (json.dumps(photos, separators=(",", ":")), archive_id))
        con.commit()
    finally:
        con.close()
    return 200, {"status": "uploaded", "filename": photos[-1], "photos": photos}


def archive_get_photo(archive_id: int, filename: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        photos = _archive_photos_list(row["photos"]) if row is not None else None
    finally:
        con.close()
    if row is None or photos is None or filename not in photos:
        return 404, {"detail": "Photo not found"}
    path = _photo_dir(archive_id) / filename
    try:
        data = path.read_bytes()
    except OSError:
        return 404, {"detail": "Photo not found"}
    dot = filename.rfind(".")
    ext = filename[dot:].lower() if dot >= 0 else ""
    return 200, {"bytes": data, "content_type": _PHOTO_TYPES.get(ext, "image/jpeg")}


def archive_delete_photo(archive_id: int, filename: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        photos = _archive_photos_list(row["photos"]) or []
        if filename not in photos:
            return 404, {"detail": "Photo not found"}
        photos = [p for p in photos if p != filename]
        path = _photo_dir(archive_id) / filename
        if path.is_file():
            path.unlink()
        value = json.dumps(photos, separators=(",", ":")) if photos else None
        con.execute("UPDATE print_archives SET photos = ? WHERE id = ?", (value, archive_id))
        con.commit()
    finally:
        con.close()
    return 200, {"status": "deleted", "photos": photos if photos else None}


def _timelapse_dir(archive_id: int) -> Path:
    return SIM_DATA / "archives" / str(archive_id) / "timelapse"


def _timelapse_safe_name(raw: str) -> str:
    base = (raw or "").replace("\\", "/").rsplit("/", 1)[-1]
    out = "".join(ch for ch in base if ord(ch) >= 0x20 and ord(ch) != 0x7F).lstrip(" .")
    if len(out) > 200:
        out = out[:200]
    return out or "timelapse.mp4"


def _timelapse_content_type(stored: str) -> str:
    low = stored.lower()
    if low.endswith(".avi"):
        return "video/x-msvideo"
    if low.endswith(".mkv"):
        return "video/x-matroska"
    return "video/mp4"


def archive_timelapse_upload(archive_id: int, content: bytes, filename: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not (filename or "").endswith((".mp4", ".avi", ".mkv")):
        return 400, {"detail": "File must be a video file (.mp4, .avi, .mkv)"}
    safe = _timelapse_safe_name(filename)
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        old = row["timelapse_path"]
        rel = f"archives/{archive_id}/timelapse/{safe}"
        directory = _timelapse_dir(archive_id)
        directory.mkdir(parents=True, exist_ok=True)
        (SIM_DATA / rel).write_bytes(content)
        con.execute("UPDATE print_archives SET timelapse_path = ? WHERE id = ?", (rel, archive_id))
        con.commit()
        if old and old != rel:
            old_path = SIM_DATA / old
            if old_path.is_file():
                old_path.unlink()
    finally:
        con.close()
    return 200, {"status": "attached", "filename": safe}


def archive_timelapse_meta(archive_id: int) -> tuple[int, dict | Path]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
    finally:
        con.close()
    if row is None or not row["timelapse_path"]:
        return 404, {"detail": "Timelapse not found"}
    rel = row["timelapse_path"]
    path = SIM_DATA / rel
    if not path.is_file():
        return 404, {"detail": "Timelapse file not found"}
    return 200, {"rel": rel, "path": path, "stored": rel.rsplit("/", 1)[-1],
                 "mtime": int(path.stat().st_mtime), "print_name": row["print_name"]}


def archive_timelapse_delete(archive_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        rel = row["timelapse_path"]
        if not rel:
            return 404, {"detail": "No timelapse attached to this archive"}
        path = SIM_DATA / rel
        if path.is_file():
            path.unlink()
        con.execute("UPDATE print_archives SET timelapse_path = NULL WHERE id = ?", (archive_id,))
        con.commit()
    finally:
        con.close()
    return 200, {"status": "deleted"}


_PRINT_LOG_FAILURE_REASONS = frozenset({
    "", "adhesionFailure", "spaghettiDetached", "layerShift", "cloggedNozzle", "filamentRunout",
    "warping", "stringing", "underExtrusion", "powerFailure", "userCancelled",
    "noStatusUpdate", "killSwitch", "other",
})
_PRINT_LOG_STATUSES = frozenset({"completed", "failed", "stopped", "cancelled", "skipped"})
_PRINT_LOG_SORT_COLUMNS = {
    "date": "COALESCE(started_at, created_at)", "print_name": "print_name",
    "printer": "printer_name", "user": "created_by_username", "status": "status",
    "duration": "duration_seconds", "completed_at": "completed_at", "filament": "filament_type",
    "filament_used": "filament_used_grams", "cost": "cost", "energy": "energy_kwh",
    "energy_cost": "energy_cost", "wear_cost": "wear_cost",
}
_PRINT_LOG_ROW_COLUMNS = (
    "id, archive_id, queue_item_id, print_name, plate_id, printer_name, printer_id, status, started_at, "
    "completed_at, duration_seconds, filament_type, filament_color, filament_used_grams, cost, energy_kwh, "
    "energy_cost, wear_cost, failure_reason, user_verdict, user_verdict_source, confirm_requested, "
    "duration_unmeasured, quantity, notes, photos, timelapse_path, thumbnail_path, created_by_id, "
    "created_by_username, created_at"
)


def print_log_entry_json(row: sqlite3.Row) -> dict:
    photos: list[str] | None = None
    if row["photos"] is not None:
        try:
            parsed = json.loads(row["photos"])
            if isinstance(parsed, list):
                photos = [str(p) for p in parsed]
        except (json.JSONDecodeError, TypeError):
            photos = None
    return {
        "id": int(row["id"]),
        "archive_id": int(row["archive_id"]) if row["archive_id"] is not None else None,
        "queue_item_id": int(row["queue_item_id"]) if row["queue_item_id"] is not None else None,
        "print_name": row["print_name"],
        "plate_id": int(row["plate_id"]) if row["plate_id"] is not None else None,
        "printer_name": row["printer_name"],
        "printer_id": int(row["printer_id"]) if row["printer_id"] is not None else None,
        "status": row["status"],
        "started_at": _iso(row["started_at"]),
        "completed_at": _iso(row["completed_at"]),
        "duration_seconds": int(row["duration_seconds"]) if row["duration_seconds"] is not None else None,
        "filament_type": row["filament_type"],
        "filament_color": row["filament_color"],
        "filament_used_grams": (float(row["filament_used_grams"])
                                if row["filament_used_grams"] is not None else None),
        "cost": float(row["cost"]) if row["cost"] is not None else None,
        "energy_kwh": float(row["energy_kwh"]) if row["energy_kwh"] is not None else None,
        "energy_cost": float(row["energy_cost"]) if row["energy_cost"] is not None else None,
        "wear_cost": float(row["wear_cost"]) if row["wear_cost"] is not None else None,
        "failure_reason": row["failure_reason"],
        "user_verdict": row["user_verdict"],
        "user_verdict_source": row["user_verdict_source"],
        "confirm_requested": bool(row["confirm_requested"]) if row["confirm_requested"] is not None else None,
        "duration_unmeasured": (bool(row["duration_unmeasured"])
                                if row["duration_unmeasured"] is not None else None),
        "quantity": int(row["quantity"]) if row["quantity"] is not None else None,
        "notes": row["notes"],
        "photos": photos,
        "timelapse_path": row["timelapse_path"],
        "thumbnail_path": row["thumbnail_path"],
        "created_by_id": int(row["created_by_id"]) if row["created_by_id"] is not None else None,
        "created_by_username": row["created_by_username"],
        "created_at": _iso(row["created_at"]),
    }


def _print_log_mirror_latest(con: sqlite3.Connection, archive_id: int) -> None:
    archive = con.execute("SELECT * FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
    if archive is None:
        return
    if con.execute("SELECT 1 FROM print_log_entries WHERE archive_id = ? AND status = 'running' LIMIT 1",
                   (archive_id,)).fetchone() is not None:
        return
    latest = con.execute(
        f"SELECT {_PRINT_LOG_ROW_COLUMNS} FROM print_log_entries WHERE archive_id = ? AND status != 'running' "
        "ORDER BY started_at DESC, id DESC LIMIT 1", (archive_id,)).fetchone()
    if latest is None:
        return
    updates = {name: latest[name] for name in ("status", "started_at", "completed_at", "failure_reason")}
    printer_id = latest["printer_id"]
    if printer_id is not None and printer_id != archive["printer_id"]:
        if con.execute("SELECT 1 FROM printers WHERE id = ?", (printer_id,)).fetchone() is not None:
            updates["printer_id"] = printer_id
    owns_verdict = latest["user_verdict"] is not None or latest["confirm_requested"] is not None
    if owns_verdict and (latest["user_verdict"] != archive["user_verdict"]
                         or latest["user_verdict_source"] is not None):
        updates["user_verdict"] = latest["user_verdict"]
        updates["user_verdict_source"] = latest["user_verdict_source"]
    assignments = ", ".join(f"{k} = ?" for k in updates)
    con.execute(f"UPDATE print_archives SET {assignments} WHERE id = ?", (*updates.values(), archive_id))


def print_log_list(search: str | None, has_printer: bool, printer_id: int | None,
                   created_by_username: str | None, status_filter: str | None,
                   date_from: datetime.datetime | None, date_to: datetime.datetime | None,
                   limit: int, offset: int, sort_by: str, sort_dir: str,
                   owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if sort_by not in _PRINT_LOG_SORT_COLUMNS:
        return 400, {"detail": f"Cannot sort by {sort_by!r}"}
    where = ["status != 'running'"]
    args: list[object] = []
    if owner_user_id is not None:
        where.append("created_by_id = ?")
        args.append(owner_user_id)
    if has_printer:
        where.append("printer_id = ?")
        args.append(printer_id)
    if created_by_username:
        where.append("created_by_username = ?")
        args.append(created_by_username)
    if status_filter:
        where.append("status = ?")
        args.append(status_filter)
    if search:
        where.append("(LOWER(COALESCE(print_name, '')) LIKE LOWER(?) OR "
                     "LOWER(COALESCE(notes, '')) LIKE LOWER(?))")
        args.extend([f"%{search}%", f"%{search}%"])
    if date_from is not None:
        where.append("created_at >= ?")
        args.append(date_from.strftime("%Y-%m-%d %H:%M:%S"))
    if date_to is not None:
        where.append("created_at <= ?")
        args.append(date_to.strftime("%Y-%m-%d %H:%M:%S"))
    clause = " AND ".join(where)
    column = _PRINT_LOG_SORT_COLUMNS[sort_by]
    order = f"({column} IS NULL) ASC, {column} {sort_dir.upper()}, id DESC"
    con = db_connect()
    try:
        total = int(con.execute(f"SELECT COUNT(*) FROM print_log_entries WHERE {clause}", args).fetchone()[0])
        rows = con.execute(
            f"SELECT {_PRINT_LOG_ROW_COLUMNS} FROM print_log_entries WHERE {clause} "
            f"ORDER BY {order} LIMIT ? OFFSET ?", [*args, limit, offset]).fetchall()
        archive_ids = sorted({int(r["archive_id"]) for r in rows if r["archive_id"] is not None})
        deleted: list[int] = []
        if archive_ids:
            marks = ",".join("?" for _ in archive_ids)
            deleted = sorted(int(r["id"]) for r in con.execute(
                f"SELECT id FROM print_archives WHERE id IN ({marks}) AND deleted_at IS NOT NULL",
                archive_ids).fetchall())
        items = [print_log_entry_json(r) for r in rows]
    finally:
        con.close()
    return 200, {"items": items, "total": total, "deleted_archive_ids": deleted}


def print_log_patch(entry_id: int, payload: dict, can_modify_all: bool,
                    user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"SELECT {_PRINT_LOG_ROW_COLUMNS} FROM print_log_entries "
                          "WHERE id = ? AND status != 'running'", (entry_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Print log entry not found"}
        if not can_modify_all and (row["created_by_id"] is None or row["created_by_id"] != user_id):
            return 403, {"detail": "You can only update your own print log entries"}
        updates: dict[str, object] = {}
        if "failure_reason" in payload:
            value = payload["failure_reason"]
            reason = value or ""
            if reason not in _PRINT_LOG_FAILURE_REASONS:
                return 400, {"detail": f"Unknown failure_reason: {reason!r}"}
            updates["failure_reason"] = reason or None
        if "status" in payload and payload["status"] is not None:
            value = payload["status"]
            if value not in _PRINT_LOG_STATUSES:
                return 400, {"detail": f"Unknown status: {value!r}"}
            updates["status"] = value
        if "notes" in payload:
            value = payload["notes"]
            updates["notes"] = (value or "").strip() or None
        if updates:
            assignments = ", ".join(f"{k} = ?" for k in updates)
            con.execute(f"UPDATE print_log_entries SET {assignments} WHERE id = ?",
                        (*updates.values(), entry_id))
        if row["archive_id"] is not None:
            _print_log_mirror_latest(con, int(row["archive_id"]))
        con.commit()
        updated = con.execute(f"SELECT {_PRINT_LOG_ROW_COLUMNS} FROM print_log_entries WHERE id = ?",
                              (entry_id,)).fetchone()
    finally:
        con.close()
    return 200, print_log_entry_json(updated)


def print_log_delete(entry_id: int, can_modify_all: bool, user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute("SELECT created_by_id FROM print_log_entries WHERE id = ? AND status != 'running'",
                          (entry_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Print log entry not found"}
        if not can_modify_all and (row["created_by_id"] is None or row["created_by_id"] != user_id):
            return 403, {"detail": "You can only delete your own print log entries"}
        con.execute("DELETE FROM print_log_entries WHERE id = ?", (entry_id,))
        con.commit()
    finally:
        con.close()
    return 200, {"status": "deleted", "id": entry_id}


def print_log_clear() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        cur = con.execute("DELETE FROM print_log_entries WHERE status != 'running'")
        deleted = int(cur.rowcount)
        con.commit()
    finally:
        con.close()
    return 200, {"deleted": deleted}


def print_log_thumbnail(entry_id: int, read_all: bool, user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute("SELECT thumbnail_path, created_by_id FROM print_log_entries "
                          "WHERE id = ? AND status != 'running'", (entry_id,)).fetchone()
        if row is None or not row["thumbnail_path"]:
            return 404, {"detail": "Thumbnail not found"}
        if not read_all and (user_id is None or row["created_by_id"] != user_id):
            return 404, {"detail": "Thumbnail not found"}
        path = SIM_DATA / row["thumbnail_path"]
        try:
            data = path.read_bytes()
        except OSError:
            con.execute("UPDATE print_log_entries SET thumbnail_path = NULL WHERE id = ?", (entry_id,))
            con.commit()
            return 404, {"detail": "Thumbnail file not found"}
    finally:
        con.close()
    return 200, {"bytes": data, "content_type": "image/png"}


def archive_run_timelapse(archive_id: int, run_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        archive = _archive_row(con, archive_id)
        run = con.execute("SELECT archive_id, timelapse_path, status FROM print_log_entries WHERE id = ?",
                          (run_id,)).fetchone()
    finally:
        con.close()
    if archive is None or run is None or run["status"] == "running" or run["archive_id"] != archive_id:
        return 404, {"detail": "Run not found"}
    rel = run["timelapse_path"]
    if not rel:
        return 404, {"detail": "Timelapse not found"}
    parts = str(rel).replace("\\", "/").split("/")
    if str(rel).startswith("/") or "\\" in str(rel) or ".." in parts:
        return 404, {"detail": "Timelapse file not found"}
    path = SIM_DATA / rel
    try:
        data = path.read_bytes()
        mtime = int(path.stat().st_mtime)
    except OSError:
        return 404, {"detail": "Timelapse file not found"}
    low = str(rel).lower()
    suffix = next((s for s in (".mp4", ".avi", ".mkv") if low.endswith(s)), ".mp4")
    if low.endswith(".avi"):
        ctype = "video/x-msvideo"
    elif low.endswith(".mkv"):
        ctype = "video/x-matroska"
    else:
        ctype = "video/mp4"
    return 200, {"bytes": data, "content_type": ctype, "mtime": mtime,
                 "filename": f"{archive['print_name'] or 'timelapse'}{suffix}"}


def _parse_date_only(raw: str) -> datetime.datetime | None:
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", raw):
        return None
    try:
        d = datetime.date.fromisoformat(raw)
    except ValueError:
        return None
    return datetime.datetime(d.year, d.month, d.day)


def failure_analysis(days: int | None, date_from: str | None, date_to: str | None,
                     printer_id: int | None, project_id: int | None,
                     created_by_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
    non_date = ["status != 'running'"]
    non_args: list[object] = []
    if printer_id:
        non_date.append("printer_id = ?")
        non_args.append(printer_id)
    con = db_connect()
    try:
        if project_id:
            archive_ids = [int(r["id"]) for r in con.execute(
                "SELECT id FROM print_archives WHERE project_id = ? AND deleted_at IS NULL",
                (project_id,)).fetchall()]
            if archive_ids:
                non_date.append("archive_id IN (" + ",".join("?" for _ in archive_ids) + ")")
                non_args.extend(archive_ids)
            else:
                non_date.append("1 = 0")
        if created_by_id is not None:
            if created_by_id == -1:
                non_date.append("created_by_id IS NULL")
            else:
                non_date.append("created_by_id = ?")
                non_args.append(created_by_id)
        base = list(non_date)
        base_args = list(non_args)
        if date_from or date_to:
            if date_from:
                dt_from = _parse_date_only(date_from)
                if dt_from is None:
                    return 422, {"detail": "Invalid request"}
                base.append("created_at >= ?")
                base_args.append(dt_from.strftime("%Y-%m-%d %H:%M:%S"))
            if date_to:
                dt_to = _parse_date_only(date_to)
                if dt_to is None:
                    return 422, {"detail": "Invalid request"}
                end = dt_to + datetime.timedelta(days=1) - datetime.timedelta(seconds=1)
                base.append("created_at <= ?")
                base_args.append(end.strftime("%Y-%m-%d %H:%M:%S"))
            range_start = dt_from if date_from else now - datetime.timedelta(days=365)
            range_end = end if date_to else now
            effective_days = max((range_end - range_start).days, 1)
        else:
            effective_days = days if days is not None else 30
            cutoff = now - datetime.timedelta(days=effective_days)
            base.append("created_at >= ?")
            base_args.append(cutoff.strftime("%Y-%m-%d %H:%M:%S"))
        where = " AND ".join(base)

        def count(extra: str = "", extra_args: list[object] | None = None) -> int:
            clause = where + ((" AND " + extra) if extra else "")
            return int(con.execute(f"SELECT COUNT(*) FROM print_log_entries WHERE {clause}",
                                   [*base_args, *(extra_args or [])]).fetchone()[0])

        total_prints = count()
        successful = count("status = 'completed'")
        failed = count("status IN ('failed', 'aborted')")
        rejected = count("status = 'completed' AND user_verdict = 'reject'")
        outcome = successful + failed
        failure_rate = (failed / outcome * 100) if outcome > 0 else 0
        yield_rate = ((successful - rejected) / outcome * 100) if outcome > 0 else 0

        def grouped(select_expr: str, extra: str, extra_args: list[object] | None = None,
                    label_unknown: bool = True) -> dict[str, int]:
            clause = where + (" AND " + extra if extra else "")
            rows = con.execute(
                f"SELECT {select_expr}, COUNT(*) AS c FROM print_log_entries WHERE {clause} "
                f"GROUP BY {select_expr} ORDER BY c DESC", [*base_args, *(extra_args or [])]).fetchall()
            out: dict[str, int] = {}
            for r in rows:
                key = r[0]
                if label_unknown:
                    name = key if key else "Unknown"
                else:
                    name = key
                out[name] = int(r["c"])
            return out

        rejects_by_reason = grouped("failure_reason", "status = 'completed' AND user_verdict = 'reject'")
        failures_by_reason = grouped("failure_reason", "status IN ('failed', 'aborted')")
        failures_by_filament = grouped("filament_type", "status IN ('failed', 'aborted')")
        failures_by_printer_id = grouped("printer_id", "status IN ('failed', 'aborted') AND printer_id IS NOT NULL",
                                         label_unknown=False)
        names: dict[int, str] = {}
        for r in con.execute("SELECT id, name FROM printers").fetchall():
            names[int(r["id"])] = r["name"]
        for pid in failures_by_printer_id:
            if int(pid) not in names:
                row = con.execute("SELECT printer_name FROM print_log_entries WHERE printer_id = ? "
                                  "AND printer_name IS NOT NULL ORDER BY id DESC LIMIT 1", (int(pid),)).fetchone()
                if row is not None:
                    names[int(pid)] = row["printer_name"]
        failures_by_printer = {names.get(int(pid), f"Printer {pid}"): cnt
                               for pid, cnt in failures_by_printer_id.items()}
        failures_by_hour = {str(h): 0 for h in range(24)}
        clause = where + " AND status IN ('failed', 'aborted') AND started_at IS NOT NULL"
        for r in con.execute(f"SELECT started_at FROM print_log_entries WHERE {clause}", base_args).fetchall():
            try:
                hour = int(str(r["started_at"])[11:13])
            except ValueError:
                continue
            if 0 <= hour < 24:
                failures_by_hour[str(hour)] += 1
        recent_rows = con.execute(
            "SELECT archive_id, print_name, failure_reason, filament_type, printer_id, created_at "
            f"FROM print_log_entries WHERE {where} AND status IN ('failed', 'aborted') "
            "ORDER BY created_at DESC LIMIT 10", base_args).fetchall()
        recent_failures = [{
            "id": int(r["archive_id"]) if r["archive_id"] is not None else None,
            "print_name": r["print_name"], "failure_reason": r["failure_reason"],
            "filament_type": r["filament_type"],
            "printer_id": int(r["printer_id"]) if r["printer_id"] is not None else None,
            "created_at": _iso(r["created_at"]),
        } for r in recent_rows]
        trend: list[dict] = []
        num_weeks = max(effective_days // 7, 1)
        non_where = " AND ".join(non_date)
        for i in range(num_weeks):
            week_end = now - datetime.timedelta(weeks=i)
            week_start = week_end - datetime.timedelta(weeks=1)
            week_clause = (non_where + " AND created_at >= ? AND created_at < ?")
            week_args = [*non_args, week_start.strftime("%Y-%m-%d %H:%M:%S"),
                         week_end.strftime("%Y-%m-%d %H:%M:%S")]
            w_total = int(con.execute(f"SELECT COUNT(*) FROM print_log_entries WHERE {week_clause}",
                                      week_args).fetchone()[0])
            w_succ = int(con.execute(
                f"SELECT COUNT(*) FROM print_log_entries WHERE {week_clause} AND status = 'completed'",
                week_args).fetchone()[0])
            w_fail = int(con.execute(
                f"SELECT COUNT(*) FROM print_log_entries WHERE {week_clause} "
                "AND status IN ('failed', 'aborted')", week_args).fetchone()[0])
            w_outcome = w_succ + w_fail
            w_rate = (w_fail / w_outcome * 100) if w_outcome > 0 else 0
            trend.append({"week_start": week_start.date().isoformat(), "total_prints": w_total,
                          "failed_prints": w_fail, "failure_rate": round(w_rate, 1)})
    finally:
        con.close()
    trend.reverse()
    return 200, {
        "period_days": effective_days, "total_prints": total_prints,
        "failed_prints": failed, "failure_rate": round(failure_rate, 1),
        "rejected_prints": rejected, "yield_rate": round(yield_rate, 1),
        "rejects_by_reason": rejects_by_reason, "failures_by_reason": failures_by_reason,
        "failures_by_filament": failures_by_filament,
        "failures_by_printer": failures_by_printer, "failures_by_hour": failures_by_hour,
        "recent_failures": recent_failures, "trend": trend,
    }


def archives_stats(date_from: str | None, date_to: str | None, has_created_by: bool,
                   created_by_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    where = ["status != 'running'"]
    args: list[object] = []
    if date_from:
        dt = _parse_date_only(date_from)
        if dt is None:
            return 422, {"detail": "Invalid request"}
        where.append("created_at >= ?")
        args.append(dt.strftime("%Y-%m-%d 00:00:00"))
    if date_to:
        dt = _parse_date_only(date_to)
        if dt is None:
            return 422, {"detail": "Invalid request"}
        end = dt + datetime.timedelta(days=1) - datetime.timedelta(seconds=1)
        where.append("created_at <= ?")
        args.append(end.strftime("%Y-%m-%d %H:%M:%S"))
    if has_created_by:
        if created_by_id == -1:
            where.append("created_by_id IS NULL")
        else:
            where.append("created_by_id = ?")
            args.append(created_by_id)
    clause = " AND ".join(where)
    con = db_connect()
    try:
        def count(extra: str = "") -> int:
            q = f"SELECT COUNT(*) FROM print_log_entries WHERE {clause}" + (f" AND {extra}" if extra else "")
            return int(con.execute(q, args).fetchone()[0])
        total_prints = count()
        successful = count("status = 'completed'")
        failed = count("status IN ('failed', 'aborted')")
        cancelled = count("status IN ('stopped', 'cancelled', 'skipped')")
        time_rows = con.execute(f"SELECT duration_seconds, started_at, completed_at FROM print_log_entries "
                                f"WHERE {clause}", args).fetchall()
        total_seconds = 0
        for r in time_rows:
            if r["duration_seconds"] is not None:
                total_seconds += int(r["duration_seconds"])
            elif r["started_at"] and r["completed_at"]:
                st_dt = _export_parse_sql_ts(r["started_at"])
                co_dt = _export_parse_sql_ts(r["completed_at"])
                if st_dt and co_dt:
                    elapsed = (co_dt - st_dt).total_seconds()
                    if elapsed > 0:
                        total_seconds += int(elapsed)
        total_time = total_seconds / 3600
        total_filament = float(con.execute(
            f"SELECT COALESCE(SUM(filament_used_grams), 0) FROM print_log_entries WHERE {clause}",
            args).fetchone()[0] or 0)
        total_cost = float(con.execute(
            f"SELECT COALESCE(SUM(cost), 0) FROM print_log_entries WHERE {clause}", args).fetchone()[0] or 0)
        total_wear = float(con.execute(
            f"SELECT COALESCE(SUM(wear_cost), 0) FROM print_log_entries WHERE {clause}",
            args).fetchone()[0] or 0)
        prints_by_filament: dict[str, int] = {}
        for r in con.execute(f"SELECT filament_type FROM print_log_entries WHERE {clause} "
                             "AND filament_type IS NOT NULL", args).fetchall():
            for ftype in str(r["filament_type"]).split(","):
                ftype = ftype.strip()
                if ftype:
                    prints_by_filament[ftype] = prints_by_filament.get(ftype, 0) + 1
        prints_by_printer: dict[str, int] = {}
        for r in con.execute(f"SELECT printer_id, COUNT(*) AS c FROM print_log_entries WHERE {clause} "
                             "GROUP BY printer_id", args).fetchall():
            prints_by_printer[str(r["printer_id"])] = int(r["c"])
        printer_names: dict[str, str] = {}
        for r in con.execute(
                f"SELECT printer_id, printer_name FROM print_log_entries WHERE {clause} "
                "AND printer_id IS NOT NULL AND printer_name IS NOT NULL AND id IN ("
                f"SELECT MAX(id) FROM print_log_entries WHERE {clause} AND printer_id IS NOT NULL "
                "AND printer_name IS NOT NULL GROUP BY printer_id)", [*args, *args]).fetchall():
            printer_names[str(r["printer_id"])] = r["printer_name"]
        acc_where = (clause.replace("created_at", "e.created_at")
                     .replace("created_by_id", "e.created_by_id")
                     .replace("status != 'running'", "e.status != 'running'"))
        accuracy_rows = con.execute(
            "SELECT e.duration_seconds, e.started_at, e.completed_at, e.printer_id, e.plate_id, "
            "a.print_time_seconds, e.duration_unmeasured FROM print_log_entries e "
            f"JOIN print_archives a ON a.id = e.archive_id WHERE e.status = 'completed' AND "
            f"(e.duration_unmeasured IS NULL OR e.duration_unmeasured != 1) AND {acc_where}", args).fetchall()
        accs: list[float] = []
        per_printer: dict[str, list[float]] = {}
        for r in accuracy_rows:
            estimate = r["print_time_seconds"]
            actual = r["duration_seconds"]
            if not actual and r["started_at"] and r["completed_at"]:
                st_dt = _export_parse_sql_ts(r["started_at"])
                co_dt = _export_parse_sql_ts(r["completed_at"])
                elapsed = (co_dt - st_dt).total_seconds() if st_dt and co_dt else 0
                actual = int(elapsed) if elapsed > 0 else None
            if not actual or not estimate:
                continue
            accuracy = (estimate / actual) * 100
            if accuracy < 50.0 or accuracy > 200.0:
                continue
            accs.append(accuracy)
            key = str(r["printer_id"]) if r["printer_id"] else "unknown"
            per_printer.setdefault(key, []).append(accuracy)
        avg_acc = round(sum(accs) / len(accs), 1) if accs else None
        acc_by_printer = {k: round(sum(v) / len(v), 1) for k, v in per_printer.items()}
        mode = _setting_get(con, "energy_tracking_mode") or "total"
        if mode == "total":
            energy_kwh = 0.0
            energy_cost = 0.0
        else:
            energy_kwh = float(con.execute(
                f"SELECT COALESCE(SUM(energy_kwh), 0) FROM print_log_entries WHERE {clause}",
                args).fetchone()[0] or 0)
            energy_cost = float(con.execute(
                f"SELECT COALESCE(SUM(energy_cost), 0) FROM print_log_entries WHERE {clause}",
                args).fetchone()[0] or 0)
    finally:
        con.close()
    return 200, {
        "total_prints": total_prints, "successful_prints": successful, "failed_prints": failed,
        "cancelled_prints": cancelled, "total_print_time_hours": round(total_time, 1),
        "total_filament_grams": round(total_filament, 1), "total_cost": round(total_cost, 2),
        "prints_by_filament_type": prints_by_filament, "prints_by_printer": prints_by_printer,
        "printer_names": printer_names, "average_time_accuracy": avg_acc,
        "time_accuracy_by_printer": acc_by_printer if acc_by_printer else None,
        "total_energy_kwh": round(energy_kwh, 3), "total_energy_cost": round(energy_cost, 3),
        "total_wear_cost": round(total_wear, 2), "energy_data_warming_up": False,
    }


def archives_stats_export(format_: str | None, days: int, has_printer: bool, printer_id: int | None,
                          has_project: bool, project_id: int | None, has_created_by: bool,
                          created_by_id: int | None) -> tuple[int, object]:
    fmt = "csv" if format_ is None else format_
    if fmt not in ("csv", "xlsx"):
        return 400, {"detail": "Format must be 'csv' or 'xlsx'"}
    status, analysis = failure_analysis(days, None, None, printer_id if has_printer else None,
                                        project_id if has_project else None,
                                        created_by_id if has_created_by else None)
    if status != 200:
        return status, analysis
    if fmt == "xlsx":
        return 500, {"detail": "openpyxl is required for Excel export. Install with: pip install openpyxl"}
    rows: list[list[object]] = [
        ["Metric", "Value"],
        ["Period (days)", analysis["period_days"]],
        ["Total Prints", analysis["total_prints"]],
        ["Failed Prints", analysis["failed_prints"]],
        ["Failure Rate (%)", analysis["failure_rate"]],
        [""],
        ["Failures by Reason", ""],
    ]
    for reason, count in analysis["failures_by_reason"].items():
        rows.append([reason, count])
    rows.append([""])
    rows.append(["Failures by Filament", ""])
    for filament, count in analysis["failures_by_filament"].items():
        rows.append([filament, count])
    rows.append([""])
    rows.append(["Failures by Printer", ""])
    for printer, count in analysis["failures_by_printer"].items():
        rows.append([printer, count])
    rows.append([""])
    rows.append(["Weekly Trend", ""])
    rows.append(["Week", "Total", "Failed", "Rate (%)"])
    for week in analysis["trend"]:
        rows.append([week["week_start"], week["total_prints"], week["failed_prints"],
                     week["failure_rate"]])
    output = io.StringIO()
    writer = csv.writer(output)
    writer.writerows([[_export_spreadsheet_text(v) for v in row] for row in rows])
    timestamp = time.strftime("%Y%m%d_%H%M%S", time.gmtime())
    return 200, {"bytes": output.getvalue().encode("utf-8"),
                 "filename": f"stats_export_{timestamp}.csv"}


def archives_slim(date_from: str | None, date_to: str | None, has_created_by: bool,
                  created_by_id: int | None, limit: int, offset: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if limit > 50000:
        return 422, {"detail": "Invalid request"}
    where = ["e.status != 'running'"]
    args: list[object] = []
    if date_from:
        try:
            if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", date_from):
                raise ValueError
            d = datetime.date.fromisoformat(date_from)
        except ValueError:
            return 422, {"detail": "Invalid request"}
        where.append("e.created_at >= ?")
        args.append(f"{d.isoformat()} 00:00:00")
    if date_to:
        try:
            if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", date_to):
                raise ValueError
            d = datetime.date.fromisoformat(date_to)
        except ValueError:
            return 422, {"detail": "Invalid request"}
        where.append("e.created_at <= ?")
        args.append(f"{d.isoformat()} 23:59:59")
    if has_created_by:
        where.append("e.created_by_id = ?")
        args.append(created_by_id)
    sql = ("SELECT e.printer_id, e.print_name, a.print_time_seconds, e.started_at, e.completed_at, "
           "e.duration_seconds, e.filament_used_grams, e.filament_type, e.filament_color, e.status, e.cost, "
           "e.energy_kwh, e.energy_cost, e.wear_cost, e.created_at FROM print_log_entries e "
           "LEFT JOIN print_archives a ON a.id = e.archive_id WHERE " + " AND ".join(where) +
           " ORDER BY e.created_at DESC LIMIT ? OFFSET ?")
    con = db_connect()
    try:
        rows = con.execute(sql, [*args, -1 if limit < 0 else limit, 0 if offset < 0 else offset]).fetchall()
    finally:
        con.close()
    out: list[dict] = []
    for r in rows:
        actual = r["duration_seconds"]
        if actual is None:
            st_dt = _export_parse_sql_ts(r["started_at"])
            co_dt = _export_parse_sql_ts(r["completed_at"])
            actual = int((co_dt - st_dt).total_seconds()) if st_dt and co_dt and co_dt > st_dt else None
        out.append({
            "printer_id": int(r["printer_id"]) if r["printer_id"] is not None else None,
            "print_name": r["print_name"],
            "print_time_seconds": (int(r["print_time_seconds"])
                                   if r["print_time_seconds"] is not None else None),
            "actual_time_seconds": int(actual) if actual is not None else None,
            "filament_used_grams": (float(r["filament_used_grams"])
                                    if r["filament_used_grams"] is not None else None),
            "filament_type": r["filament_type"],
            "filament_color": r["filament_color"],
            "status": r["status"],
            "started_at": _iso(r["started_at"]),
            "completed_at": _iso(r["completed_at"]),
            "cost": float(r["cost"]) if r["cost"] is not None else None,
            "energy_kwh": float(r["energy_kwh"]) if r["energy_kwh"] is not None else None,
            "energy_cost": float(r["energy_cost"]) if r["energy_cost"] is not None else None,
            "wear_cost": float(r["wear_cost"]) if r["wear_cost"] is not None else None,
            "quantity": 1,
            "created_at": _iso(r["created_at"]),
        })
    return 200, out


def archives_prints(date_from: str, date_to: str, has_printer: bool, printer_id: int | None,
                    limit: int, offset: int, owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if limit < 1 or limit > 1000 or offset < 0:
        return 422, {"detail": "Invalid request"}
    try:
        if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", date_from) or not re.fullmatch(r"\d{4}-\d{2}-\d{2}", date_to):
            raise ValueError
        d_from = datetime.date.fromisoformat(date_from)
        d_to = datetime.date.fromisoformat(date_to)
    except ValueError:
        return 422, {"detail": "Invalid request"}
    start = f"{d_from.isoformat()} 00:00:00"
    end = f"{d_to.isoformat()} 23:59:59"
    cols = ", ".join(f"e.{c.strip()}" for c in _PRINT_LOG_ROW_COLUMNS.split(","))
    where = ("e.status != 'running' AND a.deleted_at IS NULL AND "
             "COALESCE(e.completed_at, e.created_at) >= ? AND COALESCE(e.completed_at, e.created_at) <= ?")
    args: list[object] = [start, end]
    if owner_user_id is not None and owner_user_id != 0:
        where += " AND a.created_by_id = ?"
        args.append(owner_user_id)
    if has_printer:
        where += " AND e.printer_id = ?"
        args.append(printer_id)
    con = db_connect()
    try:
        total = int(con.execute(f"SELECT COUNT(*) FROM print_log_entries e JOIN print_archives a "
                                f"ON a.id = e.archive_id WHERE {where}", args).fetchone()[0])
        rows = con.execute(
            f"SELECT {cols} FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
            f"WHERE {where} ORDER BY e.id ASC LIMIT ? OFFSET ?", [*args, limit, offset]).fetchall()
    finally:
        con.close()
    return 200, {"items": [print_log_entry_json(r) for r in rows], "total": total, "deleted_archive_ids": []}


def _merge_digest(rel: str | None) -> str | None:
    if not rel:
        return None
    path = SIM_DATA / rel
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except OSError:
        return None


def archive_merge_groups() -> list[dict]:
    con = db_connect()
    try:
        rows = con.execute(
            "SELECT id, content_hash, created_by_id, project_id, print_name, filename, created_at, "
            "source_3mf_path, f3d_path, status, completed_at, photos, timelapse_path "
            "FROM print_archives WHERE deleted_at IS NULL AND content_hash IS NOT NULL ORDER BY id").fetchall()
        by_key: dict[tuple, list[sqlite3.Row]] = {}
        for r in rows:
            by_key.setdefault((r["content_hash"], r["created_by_id"], r["project_id"]), []).append(r)
        groups: list[dict] = []
        for members in by_key.values():
            if len(members) < 2:
                continue
            members.sort(key=lambda r: int(r["id"]))
            skipped = None
            for m in members:
                mid = int(m["id"])
                busy = (
                    (m["status"] == "printing")
                    or (m["completed_at"] is not None and con.execute(
                        "SELECT ? >= datetime('now', '-30 minutes')", (m["completed_at"],)).fetchone()[0])
                    or con.execute(
                        "SELECT 1 FROM print_log_entries WHERE archive_id = ? AND (status = 'running' OR "
                        "(completed_at IS NOT NULL AND completed_at >= datetime('now', '-30 minutes'))) LIMIT 1",
                        (mid,)).fetchone() is not None
                    or con.execute(
                        "SELECT 1 FROM print_queue WHERE archive_id = ? AND status IN ('pending', 'printing') LIMIT 1",
                        (mid,)).fetchone() is not None
                )
                if busy:
                    skipped = "busy"
                    break
            if skipped is None:
                for col in ("source_3mf_path", "f3d_path"):
                    digests = {_merge_digest(m[col]) for m in members if m[col]}
                    digests.discard(None)
                    if len(digests) > 1:
                        skipped = "conflicting_files"
                        break
            run_counts: dict[int, int] = {}
            for m in members:
                run_counts[int(m["id"])] = int(con.execute(
                    "SELECT COUNT(*) FROM print_log_entries WHERE archive_id = ? AND status != 'running'",
                    (m["id"],)).fetchone()[0])
            groups.append({"members": [dict(m) for m in members], "skipped": skipped, "run_counts": run_counts})
    finally:
        con.close()
    groups.sort(key=lambda g: int(g["members"][0]["id"]))
    return groups


def _merge_brief(member: dict, run_count: int) -> dict:
    return {"id": int(member["id"]), "print_name": member["print_name"],
            "filename": member["filename"], "created_at": _iso(member["created_at"]),
            "run_count": run_count}


def archive_merge_preview() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    groups = archive_merge_groups()
    return 200, {"groups": [{
        "survivor": _merge_brief(g["members"][0], g["run_counts"][int(g["members"][0]["id"])]),
        "merged": [_merge_brief(m, g["run_counts"][int(m["id"])]) for m in g["members"][1:]],
        "skipped": g["skipped"],
    } for g in groups]}


def archive_merge_count() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    return 200, {"groups": len(archive_merge_groups())}


def archive_merge(survivor_ids: list[int]) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    groups = {int(g["members"][0]["id"]): g for g in archive_merge_groups()}
    merged_done: list[dict] = []
    skipped: list[dict] = []
    seen: set[int] = set()
    for survivor_id in survivor_ids:
        if survivor_id in seen:
            continue
        seen.add(survivor_id)
        group = groups.get(survivor_id)
        if group is None:
            skipped.append({"survivor_id": survivor_id, "reason": "not_a_group"})
            continue
        if group["skipped"] is not None:
            skipped.append({"survivor_id": survivor_id, "reason": group["skipped"]})
            continue
        merged_ids = [int(m["id"]) for m in group["members"][1:]]
        con = db_connect()
        try:
            marks = ",".join("?" for _ in merged_ids)
            con.execute(f"UPDATE print_log_entries SET archive_id = ? WHERE archive_id IN ({marks})",
                        [survivor_id, *merged_ids])
            con.execute(f"UPDATE print_queue SET archive_id = ? WHERE archive_id IN ({marks})",
                        [survivor_id, *merged_ids])
            con.execute(f"UPDATE library_folders SET archive_id = ? WHERE archive_id IN ({marks})",
                        [survivor_id, *merged_ids])
            srow = con.execute("SELECT photos, timelapse_path, source_3mf_path, f3d_path FROM print_archives "
                               "WHERE id = ?", (survivor_id,)).fetchone()
            photos = _archive_photos_list(srow["photos"]) or []
            timelapse = srow["timelapse_path"]
            source = srow["source_3mf_path"]
            f3d = srow["f3d_path"]
            for mid in merged_ids:
                mrow = con.execute("SELECT photos, timelapse_path, source_3mf_path, f3d_path FROM print_archives "
                                   "WHERE id = ?", (mid,)).fetchone()
                for name in _archive_photos_list(mrow["photos"]) or []:
                    src_path = _photo_dir(mid) / name
                    dst_path = _photo_dir(survivor_id) / name
                    if src_path.is_file():
                        dst_path.parent.mkdir(parents=True, exist_ok=True)
                        try:
                            src_path.replace(dst_path)
                        except OSError:
                            pass
                    if name not in photos:
                        photos.append(name)
                if not timelapse and mrow["timelapse_path"]:
                    timelapse = mrow["timelapse_path"]
                if not source and mrow["source_3mf_path"]:
                    source = mrow["source_3mf_path"]
                if not f3d and mrow["f3d_path"]:
                    f3d = mrow["f3d_path"]
            con.execute("UPDATE print_archives SET photos = ?, timelapse_path = ?, source_3mf_path = ?, f3d_path = ? "
                        "WHERE id = ?", (json.dumps(photos, separators=(",", ":")) if photos else None,
                                         timelapse, source, f3d, survivor_id))
            con.execute(f"UPDATE archive_aliases SET archive_id = ? WHERE archive_id IN ({marks})",
                        [survivor_id, *merged_ids])
            for mid in merged_ids:
                con.execute("INSERT OR REPLACE INTO archive_aliases (merged_archive_id, archive_id) VALUES (?, ?)",
                            (mid, survivor_id))
            con.execute(f"UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP, photos = NULL, "
                        f"timelapse_path = NULL WHERE id IN ({marks})", merged_ids)
            con.commit()
        finally:
            con.close()
        merged_done.append({"survivor_id": survivor_id, "merged_ids": merged_ids})
    return 200, {"merged": merged_done, "skipped": skipped}


_CONFIRM_LABELS = {"good": "Good part", "reject": "Rejected"}
_CONFIRM_SOURCE_PHRASES = {
    "dialog": "in the app",
    "link": "with a one-tap link",
    "plate_clear": "automatically when the print plate was cleared",
    "printer_card": "from the printer card",
    "api": "through the API",
    "reaction": "with a reaction in chat",
}
_CONFIRM_UNATTENDED_AGENTS = (
    "bot", "crawler", "spider", "facebookexternalhit", "whatsapp", "skypeuripreview",
    "bingpreview", "safelinks", "urldefense", "proofpoint", "mimecast", "barracuda", "forcepoint",
)


def _confirm_now() -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime())


def _confirm_when(raw: str | None) -> str | None:
    if not raw:
        return None
    text = str(raw).strip()
    if not text:
        return None
    try:
        dt = datetime.datetime.fromisoformat(text.replace("Z", "+00:00"))
    except ValueError:
        return None
    if dt.tzinfo is not None:
        dt = dt.astimezone(datetime.timezone.utc)
    return dt.strftime("%Y-%m-%d %H:%M UTC")


def _confirm_page(glyph: str, heading: str, body: str) -> str:
    return (
        "<!doctype html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<title>Bambuddy</title></head>"
        "<body style='font-family: system-ui, sans-serif; background:#1a1d21; color:#fff; display:flex;"
        " align-items:center; justify-content:center; min-height:90vh; margin:0'>"
        "<div style='text-align:center; padding:0 1.5rem; max-width:32rem'>"
        f"<div style='font-size:3rem'>{glyph}</div><h2>{heading}</h2>{body}</div></body></html>"
    )


def _confirm_archive_row(con: sqlite3.Connection, archive_id: int) -> dict | None:
    row = con.execute(
        "SELECT id, print_name, filename, user_verdict, user_verdict_source, user_verdict_at, "
        "confirm_token, confirm_token_used_at FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
    return None if row is None else dict(row)


def _confirm_run_row(con: sqlite3.Connection, run_id: int) -> dict | None:
    row = con.execute(
        "SELECT id, archive_id, status, user_verdict, user_verdict_source, user_verdict_at, "
        "confirm_token, confirm_token_used_at FROM print_log_entries WHERE id = ?", (run_id,)).fetchone()
    return None if row is None else dict(row)


def _confirm_latest_run(con: sqlite3.Connection, archive_id: int) -> dict | None:
    row = con.execute(
        "SELECT id, archive_id, status, user_verdict, user_verdict_source, user_verdict_at, "
        "confirm_token, confirm_token_used_at FROM print_log_entries "
        "WHERE archive_id = ? AND status != 'running' ORDER BY started_at DESC, id DESC LIMIT 1",
        (archive_id,)).fetchone()
    return None if row is None else dict(row)


def _confirm_token_holder(con: sqlite3.Connection, token: str) -> tuple[dict, dict | None] | None:
    if not token:
        return None
    row = con.execute(
        "SELECT id FROM print_log_entries WHERE confirm_token = ? AND status != 'running' LIMIT 1",
        (token,)).fetchone()
    if row is not None:
        run = _confirm_run_row(con, int(row["id"]))
        if run is None or run["archive_id"] is None:
            return None
        archive = _confirm_archive_row(con, int(run["archive_id"]))
        return None if archive is None else (archive, run)
    row = con.execute("SELECT id FROM print_archives WHERE confirm_token = ? LIMIT 1", (token,)).fetchone()
    if row is None:
        return None
    archive = _confirm_archive_row(con, int(row["id"]))
    return None if archive is None else (archive, None)


def _confirm_already_answered_page(con: sqlite3.Connection, archive: dict, run: dict | None) -> str:
    name = html.escape(archive["print_name"] or archive["filename"] or "")
    answered = run if run is not None else archive
    used_at = answered["user_verdict_at"] or answered["confirm_token_used_at"]
    when = _confirm_when(used_at)
    how = _CONFIRM_SOURCE_PHRASES.get(answered["user_verdict_source"] or "")
    label = _CONFIRM_LABELS.get(answered["user_verdict"] or "")
    if label:
        recorded = f"Recorded as <strong>{label}</strong>"
        if how:
            recorded += f" {how}"
        if when:
            recorded += f" on {when}"
        recorded += "."
    else:
        recorded = "This prompt was already answered and the verdict has since been cleared."
    external = _setting_get(con, "external_url")
    base = external.rstrip("/") if external else os.environ.get("APP_URL", "http://localhost:5173").rstrip("/")
    run_param = f"&run={run['id']}" if run is not None else ""
    link = html.escape(f"{base}/archives?confirm={archive['id']}{run_param}")
    glyph = "&#10003;" if answered["user_verdict"] == "good" else (
        "&#10007;" if answered["user_verdict"] else "&#8505;")
    return _confirm_page(
        glyph, "Already answered",
        f"<p style='color:#9ca3af'>{name}</p>"
        f"<p style='color:#9ca3af'>{recorded}</p>"
        f"<p><a style='color:#00ae42' href='{link}'>Open this print in Bambuddy</a> to change it.</p>")


def _confirm_prompt_page(archive: dict, verdict: str, tap: bool, unattended: bool) -> str:
    name = html.escape(archive["print_name"] or archive["filename"] or "")
    label = html.escape(_CONFIRM_LABELS.get(verdict, verdict))
    form = (
        "<form method='post' id='confirm-form'>"
        "<button type='submit' style='font: inherit; font-size:1.1rem; padding:0.9rem 2rem;"
        " border:0; border-radius:0.5rem; background:#00ae42; color:#fff'>Yes, record it</button>"
        "</form>")
    script = ("<script>document.getElementById('confirm-form').submit();</script>"
              if tap and not unattended else "")
    return _confirm_page(
        "&#63;", "Confirm this outcome",
        f"<p style='color:#9ca3af'>{name}</p>"
        f"<p style='color:#9ca3af'>Record this print as <strong>{label}</strong>?</p>"
        f"{form}{script}")


def archive_confirm(token: str, verdict: str, is_post: bool, tap: bool, unattended: bool) -> tuple[int, object, bool]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}, False
    if verdict not in ("good", "reject"):
        return 400, {"detail": "Verdict must be 'good' or 'reject'"}, False
    con = db_connect()
    try:
        holder = _confirm_token_holder(con, token)
        if holder is None:
            return 404, {"detail": "Confirmation link is invalid or was already used"}, False
        archive, run = holder
        used_holder = run if run is not None else archive
        if used_holder["confirm_token_used_at"] is not None:
            return 200, _confirm_already_answered_page(con, archive, run), True
        if not is_post:
            return 200, _confirm_prompt_page(archive, verdict, tap, unattended), True
        # Record the verdict on the run it answers; mirror to the archive when
        # that run is the latest finished one (or there is no run at all).
        latest = _confirm_latest_run(con, int(archive["id"]))
        target = run if run is not None else latest
        now = _confirm_now()
        if target is not None:
            con.execute(
                "UPDATE print_log_entries SET user_verdict = ?, user_verdict_source = 'link', "
                "user_verdict_at = ?, confirm_token_used_at = CASE WHEN confirm_token IS NOT NULL AND "
                "confirm_token != '' AND confirm_token_used_at IS NULL THEN ? ELSE confirm_token_used_at END "
                "WHERE id = ?", (verdict, now, now, int(target["id"])))
            if latest is None or int(latest["id"]) == int(target["id"]):
                con.execute(
                    "UPDATE print_archives SET user_verdict = ?, user_verdict_source = 'link', "
                    "user_verdict_at = ?, confirm_token_used_at = CASE WHEN confirm_token IS NOT NULL AND "
                    "confirm_token != '' AND confirm_token_used_at IS NULL THEN ? ELSE confirm_token_used_at END "
                    "WHERE id = ?", (verdict, now, now, int(archive["id"])))
        else:
            con.execute(
                "UPDATE print_archives SET user_verdict = ?, user_verdict_source = 'link', "
                "user_verdict_at = ?, confirm_token_used_at = CASE WHEN confirm_token IS NOT NULL AND "
                "confirm_token != '' AND confirm_token_used_at IS NULL THEN ? ELSE confirm_token_used_at END "
                "WHERE id = ?", (verdict, now, now, int(archive["id"])))
        con.commit()
        label = "Good part" if verdict == "good" else "Rejected"
        name = html.escape(archive["print_name"] or archive["filename"] or "")
        glyph = "&#10003;" if verdict == "good" else "&#10007;"
        return 200, _confirm_page(
            glyph, label,
            f"<p style='color:#9ca3af'>{name}</p>"
            "<p style='color:#9ca3af'>Saved &mdash; you can close this page.</p>"), True
    finally:
        con.close()


def archives_runs(archive_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        arow = _archive_row(con, archive_id)
        if arow is None:
            return 404, {"detail": "Archive not found"}
        archive_photos = set(_archive_photos_list(arow["photos"]) or [])
        rows = con.execute(
            "SELECT id, archive_id, queue_item_id, print_name, plate_id, printer_name, printer_id, status, "
            "started_at, completed_at, duration_seconds, filament_type, filament_color, filament_used_grams, "
            "cost, energy_kwh, energy_cost, wear_cost, failure_reason, user_verdict, user_verdict_source, "
            "confirm_requested, duration_unmeasured, quantity, notes, photos, timelapse_path, thumbnail_path, "
            "created_by_id, created_by_username, created_at FROM print_log_entries WHERE archive_id = ? "
            "AND status != 'running' ORDER BY started_at DESC, id DESC", (archive_id,)).fetchall()
    finally:
        con.close()
    items: list[dict] = []
    for r in rows:
        photos: list[str] | None = None
        if r["photos"] is not None:
            try:
                parsed = json.loads(r["photos"])
                if isinstance(parsed, list):
                    photos = [p for p in parsed if p in archive_photos]
            except (json.JSONDecodeError, TypeError):
                photos = None
        items.append({
            "id": int(r["id"]),
            "archive_id": int(r["archive_id"]) if r["archive_id"] is not None else None,
            "queue_item_id": int(r["queue_item_id"]) if r["queue_item_id"] is not None else None,
            "print_name": r["print_name"],
            "plate_id": int(r["plate_id"]) if r["plate_id"] is not None else None,
            "printer_name": r["printer_name"],
            "printer_id": int(r["printer_id"]) if r["printer_id"] is not None else None,
            "status": r["status"],
            "started_at": _iso(r["started_at"]),
            "completed_at": _iso(r["completed_at"]),
            "duration_seconds": int(r["duration_seconds"]) if r["duration_seconds"] is not None else None,
            "filament_type": r["filament_type"],
            "filament_color": r["filament_color"],
            "filament_used_grams": (float(r["filament_used_grams"])
                                    if r["filament_used_grams"] is not None else None),
            "cost": float(r["cost"]) if r["cost"] is not None else None,
            "energy_kwh": float(r["energy_kwh"]) if r["energy_kwh"] is not None else None,
            "energy_cost": float(r["energy_cost"]) if r["energy_cost"] is not None else None,
            "wear_cost": float(r["wear_cost"]) if r["wear_cost"] is not None else None,
            "failure_reason": r["failure_reason"],
            "user_verdict": r["user_verdict"],
            "user_verdict_source": r["user_verdict_source"],
            "confirm_requested": (bool(r["confirm_requested"])
                                  if r["confirm_requested"] is not None else None),
            "duration_unmeasured": (bool(r["duration_unmeasured"])
                                    if r["duration_unmeasured"] is not None else None),
            "quantity": int(r["quantity"]) if r["quantity"] is not None else None,
            "notes": r["notes"],
            "photos": photos,
            "timelapse_path": r["timelapse_path"],
            "estimate_seconds": None,
            "estimate_grams": None,
            "thumbnail_path": r["thumbnail_path"],
            "created_by_id": int(r["created_by_id"]) if r["created_by_id"] is not None else None,
            "created_by_username": r["created_by_username"],
            "created_at": _iso(r["created_at"]),
        })
    if len(items) == 1:
        items[0]["estimate_seconds"] = (int(arow["print_time_seconds"])
                                        if arow["print_time_seconds"] is not None else None)
        items[0]["estimate_grams"] = (float(arow["filament_used_grams"])
                                      if arow["filament_used_grams"] is not None else None)
    return 200, {"items": items, "total": len(items), "deleted_archive_ids": []}


def _3mf_plate_preview(content: bytes) -> tuple[int, object]:
    try:
        with zipfile.ZipFile(io.BytesIO(content), "r") as zf:
            names = zf.namelist()
            plate_num = 1
            if "Metadata/slice_info.config" in names:
                try:
                    root = ET.fromstring(zf.read("Metadata/slice_info.config").decode("utf-8"))
                    elem = root.find(".//plate/metadata[@key='index']")
                    if elem is not None:
                        plate_num = int(elem.get("value", "1"))
                except Exception:
                    pass
            for path in (f"Metadata/plate_{plate_num}.png", "Metadata/plate_1.png",
                         "Metadata/thumbnail.png"):
                if path in names:
                    return 200, zf.read(path)
            for name in names:
                if (name.startswith("Metadata/plate_") and name.endswith(".png")
                        and "_small" not in name):
                    return 200, zf.read(name)
            return 404, {"detail": "No plate preview found in 3MF file"}
    except zipfile.BadZipFile:
        return 400, {"detail": "Invalid 3MF file"}
    except Exception as exc:
        return 500, {"detail": f"Error extracting plate preview: {exc}"}


def archives_read_file(archive_id: int, thumbnail: bool = False) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _archive_row(con, archive_id)
        if row is None:
            return 404, {"detail": "Archive not found"}
        rel = row["thumbnail_path"] if thumbnail else row["file_path"]
        filename = "thumbnail.png" if thumbnail else row["filename"]
    finally:
        con.close()
    if not rel:
        return 404, {"detail": "Thumbnail not found" if thumbnail else "File not found"}
    try:
        data = (SIM_DATA / rel).read_bytes()
        mtime = int((SIM_DATA / rel).stat().st_mtime)
    except OSError:
        return 404, {"detail": "Thumbnail file not found" if thumbnail else "File not found"}
    return 200, {
        "bytes": data, "filename": filename, "mtime": mtime,
        "content_type": "image/png" if thumbnail else "application/vnd.ms-package.3dmanufacturing-3dmodel+xml",
    }


# ---- Phase 2c: library core (mirrors components/bam_library) ---------------

_LIB_COLUMNS = (
    "f.id, f.folder_id, f.project_id, f.is_external, f.filename, f.file_path, f.file_type, f.file_size, "
    "f.file_hash, f.thumbnail_path, f.file_metadata, f.print_count, f.last_printed_at, f.notes, f.clears_plate, "
    "f.external_url, f.source_url, f.created_by_id, f.deleted_at, f.created_at, f.updated_at, "
    "f.variant_group_id, f.variant_position, f.variant_target_model, f.photos"
)
_LIB_INVALID_ZIP = (
    "This .3mf file isn't a valid ZIP container. 3MF files are ZIP archives - either the file is corrupted or "
    "it's raw gcode renamed to .3mf. Re-export from your slicer using its 'Export Plate Sliced File' action."
)
_LIB_RESERVED = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8",
                 "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"}
_FOLDER_COLUMNS = ("id, name, parent_id, project_id, archive_id, is_external, shared, created_by_id, "
                   "created_at, updated_at")


def _lib_valid_filename(name: object) -> tuple[bool, str]:
    reason = "Filename contains characters not allowed on printer SD cards"
    if not isinstance(name, str) or not name or len(name) > 255:
        return False, "Filename is required and must be at most 255 characters"
    if name in (".", ".."):
        return False, reason
    for ch in name:
        if ord(ch) < 0x20 or ord(ch) == 0x7F or ch in '<>:"/\\|?*':
            return False, reason
    if name.endswith(".") or name.endswith(" "):
        return False, reason
    stem = name.split(".", 1)[0].upper()
    if stem in _LIB_RESERVED:
        return False, reason
    return True, ""


def _lib_metadata(meta: dict) -> dict | None:
    out: dict = {}
    if meta.get("has_time"):
        out["print_time_seconds"] = int(meta["print_time_seconds"])
    if meta.get("has_grams"):
        out["filament_used_grams"] = float(meta["filament_used_grams"])
    if meta.get("filament_type"):
        out["filament_type"] = meta["filament_type"]
    if meta.get("filament_color"):
        out["filament_color"] = meta["filament_color"]
    if meta.get("has_layer"):
        out["layer_height"] = float(meta["layer_height"])
    if meta.get("has_nozzle"):
        out["nozzle_diameter"] = float(meta["nozzle_diameter"])
    if meta.get("bed_type"):
        out["bed_type"] = meta["bed_type"]
    if meta.get("sliced_for_model"):
        out["sliced_for_model"] = meta["sliced_for_model"]
    return out or None


# actor: auth_enabled, has_user, user_id, read_all, update_all, update_own, delete_all, delete_own, clear_plate
def _lib_uid(actor: dict | None) -> int:
    if not actor or not actor.get("auth_enabled") or not actor.get("has_user"):
        return 0
    uid = int(actor.get("user_id") or 0)
    return uid if uid > 0 else 0


def _lib_sees_all(actor: dict | None) -> bool:
    return actor is None or not actor.get("auth_enabled") or bool(actor.get("read_all"))


def _lib_actor_owns(actor: dict | None, creator: object) -> bool:
    uid = _lib_uid(actor)
    return uid > 0 and creator is not None and creator == uid


def _lib_photos_list(raw: object) -> list[str] | None:
    if not raw:
        return None
    try:
        parsed = json.loads(str(raw))
    except (json.JSONDecodeError, TypeError):
        return None
    if not isinstance(parsed, list):
        return None
    return [str(v) for v in parsed]


def _lib_photo_dir(file_id: int) -> Path:
    return SIM_DATA / "library" / "photos" / str(file_id)


def library_upload_photo(file_id: int, content: bytes, filename: str, caller: dict,
                         is_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        if not is_all:
            uid = int(caller.get("user_id") or 0) if caller.get("has_user") else 0
            if uid <= 0 or row["created_by_id"] is None or int(row["created_by_id"]) != uid:
                return 403, {"detail": "You can only update your own files"}
        base = (filename or "").replace("\\", "/").rsplit("/", 1)[-1]
        dot = base.rfind(".")
        ext = base[dot:].lower() if dot >= 0 else ""
        if ext not in _PHOTO_TYPES:
            return 400, {"detail": "File must be an image (.jpg, .jpeg, .png, .webp)"}
        if len(content) > 10 * 1024 * 1024:
            return 413, {"detail": "Photo too large (max 10 MB)"}
        photos = _lib_photos_list(row["photos"]) or []
        photos.append(secrets.token_hex(4) + ext)
        directory = _lib_photo_dir(file_id)
        directory.mkdir(parents=True, exist_ok=True)
        (directory / photos[-1]).write_bytes(content)
        con.execute("UPDATE library_files SET photos = ? WHERE id = ?",
                    (json.dumps(photos, separators=(",", ":")), file_id))
        con.commit()
        return 200, {"status": "uploaded", "filename": photos[-1], "photos": photos}
    finally:
        con.close()


def library_get_photo(file_id: int, filename: str) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        photos = _lib_photos_list(row["photos"]) if row is not None else None
    finally:
        con.close()
    if row is None:
        return 404, {"detail": "File not found"}
    if not photos or filename not in photos:
        return 404, {"detail": "Photo not found"}
    path = _lib_photo_dir(file_id) / filename
    try:
        data = path.read_bytes()
    except OSError:
        return 404, {"detail": "Photo not found"}
    dot = filename.rfind(".")
    ext = filename[dot:].lower() if dot >= 0 else ""
    return 200, {"bytes": data, "content_type": _PHOTO_TYPES.get(ext, "image/jpeg")}


def library_delete_photo(file_id: int, filename: str, caller: dict, is_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        if not is_all:
            uid = int(caller.get("user_id") or 0) if caller.get("has_user") else 0
            if uid <= 0 or row["created_by_id"] is None or int(row["created_by_id"]) != uid:
                return 403, {"detail": "You can only update your own files"}
        photos = _lib_photos_list(row["photos"]) or []
        if filename not in photos:
            return 404, {"detail": "Photo not found"}
        remaining = [p for p in photos if p != filename]
        path = _lib_photo_dir(file_id) / filename
        if path.is_file():
            path.unlink()
        value = json.dumps(remaining, separators=(",", ":")) if remaining else None
        con.execute("UPDATE library_files SET photos = ? WHERE id = ?", (value, file_id))
        con.commit()
        return 200, {"status": "deleted", "photos": remaining}
    finally:
        con.close()


_CLIENT_THUMBNAIL_TYPES = {"step", "stp", "pdf", "csv", "xlsx", "ods"}
_CLIENT_THUMBNAIL_MAX_BYTES = 2 * 1024 * 1024
_CLIENT_THUMBNAIL_MAX_EDGE = 2048


def _png_dimensions(content: bytes) -> tuple[int, int] | None:
    if len(content) < 24 or content[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    if content[12:16] != b"IHDR":
        return None
    width = int.from_bytes(content[16:20], "big")
    height = int.from_bytes(content[20:24], "big")
    if width <= 0 or height <= 0:
        return None
    return width, height


def library_upload_preview_thumbnail(file_id: int, content: bytes, caller: dict,
                                      is_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        if not is_all:
            uid = int(caller.get("user_id") or 0) if caller.get("has_user") else 0
            if uid <= 0 or row["created_by_id"] is None or int(row["created_by_id"]) != uid:
                return 403, {"detail": "You can only update your own files"}
        if (row["file_type"] or "3mf") not in _CLIENT_THUMBNAIL_TYPES:
            return 400, {"detail": "File type does not accept client-rendered thumbnails"}
        if row["thumbnail_path"]:
            return 200, {"updated": False}
        if len(content) > _CLIENT_THUMBNAIL_MAX_BYTES:
            return 413, {"detail": "Thumbnail too large"}
        dims = _png_dimensions(content)
        if dims is not None:
            if max(dims) > _CLIENT_THUMBNAIL_MAX_EDGE:
                return 400, {"detail": "Thumbnail image dimensions too large"}
        elif content.startswith(b"\xff\xd8") or content.startswith(b"GIF8") \
                or (len(content) >= 12 and content[:4] == b"RIFF" and content[8:12] == b"WEBP") \
                or content.startswith(b"BM"):
            return 400, {"detail": "Thumbnail must be a PNG image"}
        else:
            return 400, {"detail": "Invalid thumbnail image"}
        directory = SIM_DATA / "library" / "thumbnails"
        directory.mkdir(parents=True, exist_ok=True)
        filename = secrets.token_hex(16) + ".png"
        path = directory / filename
        path.write_bytes(content)
        rel = f"library/thumbnails/{filename}"
        cur = con.execute("UPDATE library_files SET thumbnail_path = ? WHERE id = ? AND thumbnail_path IS NULL",
                          (rel, file_id))
        if cur.rowcount == 0:
            path.unlink(missing_ok=True)
            return 200, {"updated": False}
        con.commit()
        return 200, {"updated": True}
    finally:
        con.close()


def _lib_row(con: sqlite3.Connection, file_id: int) -> sqlite3.Row | None:
    return con.execute(
        f"SELECT {_LIB_COLUMNS}, u.username AS u_username, fo.name AS folder_name FROM library_files f "
        "LEFT JOIN users u ON u.id = f.created_by_id LEFT JOIN library_folders fo ON fo.id = f.folder_id "
        "WHERE f.id = ? AND f.deleted_at IS NULL",
        (file_id,)).fetchone()


def _lib_parse_meta(row: sqlite3.Row) -> dict | None:
    raw = row["file_metadata"]
    if not raw:
        return None
    try:
        parsed = json.loads(raw)
    except (json.JSONDecodeError, TypeError):
        return None
    return parsed if isinstance(parsed, dict) else None


def _lib_meta_summary(meta: dict | None) -> dict:
    meta = meta or {}

    def num(key: str):
        v = meta.get(key)
        return v if isinstance(v, (int, float)) and not isinstance(v, bool) else None

    return {
        "print_name": meta.get("print_name") if isinstance(meta.get("print_name"), str) else None,
        "print_time_seconds": num("print_time_seconds"),
        "filament_used_grams": num("filament_used_grams"),
        "sliced_for_model": meta.get("sliced_for_model")
        if isinstance(meta.get("sliced_for_model"), str) else None,
    }


def _lib_to_json_full(con: sqlite3.Connection, row: sqlite3.Row) -> dict:
    meta = _lib_parse_meta(row)
    dups = None
    dup_count = 0
    if row["file_hash"]:
        dup_rows = con.execute(
            "SELECT id, filename, folder_id, created_at FROM library_files WHERE file_hash = ? AND id <> ? "
            "AND deleted_at IS NULL ORDER BY id", (row["file_hash"], row["id"])).fetchall()
        dup_count = len(dup_rows)
        if dup_rows:
            dups = [{"id": int(d["id"]), "filename": d["filename"],
                     "folder_id": int(d["folder_id"]) if d["folder_id"] is not None else None,
                     "folder_name": None, "created_at": _iso(d["created_at"])} for d in dup_rows]
    out = {
        "id": int(row["id"]),
        "folder_id": int(row["folder_id"]) if row["folder_id"] is not None else None,
        "folder_name": row["folder_name"] if row["folder_id"] is not None else None,
        "project_id": int(row["project_id"]) if row["project_id"] is not None else None,
        "project_name": None,
        "is_external": bool(row["is_external"]),
        "filename": row["filename"],
        "file_path": row["file_path"],
        "file_type": row["file_type"] or "3mf",
        "file_size": int(row["file_size"]),
        "file_hash": row["file_hash"],
        "thumbnail_path": row["thumbnail_path"],
        "metadata": meta,
        "print_count": int(row["print_count"]),
        "last_printed_at": _iso(row["last_printed_at"]),
        "notes": row["notes"],
        "external_url": row["external_url"],
        "clears_plate": bool(row["clears_plate"]),
        "photos": _lib_photos_list(row["photos"]) or [],
        "source_url": None,
        "duplicates": dups,
        "duplicate_count": dup_count,
        "created_by_id": int(row["created_by_id"]) if row["created_by_id"] is not None else None,
        "created_by_username": row["u_username"],
        "created_at": _iso(row["created_at"]),
        "updated_at": _iso(row["updated_at"]),
    }
    out.update(_lib_meta_summary(meta))
    return out


def _lib_to_json_list(con: sqlite3.Connection, row: sqlite3.Row, *, with_members: bool = False,
                      variant_count: int = 0, variant_name: str | None = None,
                      variant_editable: bool = False, variant_elsewhere: bool = False) -> dict:
    meta = _lib_parse_meta(row)
    dup_count = 0
    if row["file_hash"]:
        dup_count = int(con.execute(
            "SELECT COUNT(*) FROM library_files WHERE file_hash = ? AND id <> ? AND deleted_at IS NULL",
            (row["file_hash"], row["id"])).fetchone()[0])
    out = {
        "id": int(row["id"]),
        "folder_id": int(row["folder_id"]) if row["folder_id"] is not None else None,
        "is_external": bool(row["is_external"]),
        "filename": row["filename"],
        "file_type": row["file_type"] or "3mf",
        "file_size": int(row["file_size"]),
        "thumbnail_path": row["thumbnail_path"],
        "print_count": int(row["print_count"]),
        "duplicate_count": dup_count,
        "created_by_id": int(row["created_by_id"]) if row["created_by_id"] is not None else None,
        "created_by_username": row["u_username"],
        "created_at": _iso(row["created_at"]),
        "fs_modified_at": None,
    }
    out.update(_lib_meta_summary(meta))
    gid = row["variant_group_id"]
    in_group = gid is not None
    out.update({
        "tags": [{"id": int(t["id"]), "name": t["name"]} for t in con.execute(
            "SELECT t.id, t.name FROM library_file_tags ft JOIN library_tags t ON t.id = ft.tag_id "
            "WHERE ft.file_id = ? ORDER BY t.id", (row["id"],)).fetchall()],
        "variant_group_id": int(gid) if in_group else None,
        "variant_count": int(variant_count) if in_group else 0,
        "variant_group_name": variant_name if (with_members and in_group) else None,
        "variant_position": int(row["variant_position"] or 0) if (with_members and in_group) else None,
        "variant_group_editable": bool(variant_editable) if (with_members and in_group) else None,
        "variant_elsewhere": bool(variant_elsewhere),
        "folder_name": row["folder_name"] if row["folder_id"] is not None else None,
        "external_url": row["external_url"], "clears_plate": bool(row["clears_plate"]),
        "has_notes": bool(row["notes"]), "photo_count": len(_lib_photos_list(row["photos"]) or []),
    })
    return out


def library_files_list(has_folder: bool, folder_id: int | None, include_root: bool, internal_only: bool,
                       external_only: bool, owner_user_id: int | None,
                       tag_ids: list[int] | None = None, with_variant_members: bool = False,
                       actor: dict | None = None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if internal_only and external_only:
        return 400, {"detail": "internal_only and external_only are mutually exclusive"}
    sql = (f"SELECT {_LIB_COLUMNS}, u.username AS u_username, fo.name AS folder_name FROM library_files f "
           "LEFT JOIN users u ON u.id = f.created_by_id LEFT JOIN library_folders fo ON fo.id = f.folder_id "
           "WHERE f.deleted_at IS NULL")
    args: list[object] = []
    if tag_ids:
        # Cross-cutting: bypasses folder/root/internal/external scoping and
        # requires ALL listed tags (AND semantics).
        for idx, tid in enumerate(tag_ids):
            sql += (f" AND EXISTS (SELECT 1 FROM library_file_tags ft{idx} WHERE ft{idx}.file_id = f.id "
                    f"AND ft{idx}.tag_id = ?)")
            args.append(int(tid))
    else:
        if has_folder:
            sql += " AND f.folder_id = ?"
            args.append(folder_id)
        elif include_root:
            sql += " AND f.folder_id IS NULL"
        if internal_only:
            sql += " AND f.is_external = 0"
        if external_only:
            sql += " AND 1 = 0"
    if owner_user_id:
        sql += " AND f.created_by_id = ?"
        args.append(owner_user_id)
    sql += " ORDER BY f.created_at DESC, f.id DESC"
    con = db_connect()
    try:
        rows = list(con.execute(sql, args).fetchall())
        see_all = _lib_sees_all(actor)
        group_ids = {int(r["variant_group_id"]) for r in rows if r["variant_group_id"] is not None}
        elsewhere_ids: set[int] = set()
        base = (f"SELECT {_LIB_COLUMNS}, u.username AS u_username, fo.name AS folder_name FROM library_files f "
                "LEFT JOIN users u ON u.id = f.created_by_id LEFT JOIN library_folders fo ON fo.id = f.folder_id ")
        # Variant members the filters left out (#3628): appended after the
        # listing in group/position order, flagged variant_elsewhere.
        if with_variant_members and group_ids:
            marks = ",".join("?" * len(group_ids))
            extra_sql = (base + f"WHERE f.deleted_at IS NULL AND f.variant_group_id IN ({marks})")
            extra_args: list[object] = sorted(group_ids)
            if owner_user_id:
                extra_sql += " AND f.created_by_id = ?"
                extra_args.append(owner_user_id)
            if internal_only:
                extra_sql += " AND f.is_external = 0"
            elif external_only:
                extra_sql += " AND f.is_external = 1"
            extra_sql += " ORDER BY f.variant_group_id, f.variant_position, f.id"
            shown_ids = {int(r["id"]) for r in rows}
            for r in con.execute(extra_sql, extra_args).fetchall():
                if int(r["id"]) not in shown_ids:
                    rows.append(r)
                    elsewhere_ids.add(int(r["id"]))
                    group_ids.add(int(r["variant_group_id"]))
        variant_counts: dict[int, int] = {}
        masked_names: dict[int, str | None] = {}
        editable_groups: set[int] = set()
        if group_ids:
            marks = ",".join("?" * len(group_ids))
            ordered = sorted(group_ids)
            # Sizes across the whole group, restricted to members the caller may see.
            count_sql = (f"SELECT variant_group_id, COUNT(*) FROM library_files WHERE deleted_at IS NULL "
                         f"AND variant_group_id IN ({marks})")
            count_args: list[object] = list(ordered)
            if owner_user_id:
                count_sql += " AND created_by_id = ?"
                count_args.append(owner_user_id)
            count_sql += " GROUP BY variant_group_id"
            variant_counts = {int(r[0]): int(r[1]) for r in con.execute(count_sql, count_args).fetchall()}
            if with_variant_members:
                for g in con.execute(
                        f"SELECT id, name, created_by_id FROM file_variant_groups WHERE id IN ({marks}) "
                        "ORDER BY id", ordered).fetchall():
                    gid = int(g["id"])
                    masked_names[gid] = _variant_name_visible(con, g, actor, see_all)
                auth_on = actor is not None and bool(actor.get("auth_enabled"))
                update_all = (not auth_on) or bool(actor.get("update_all"))
                uid = _lib_uid(actor)
                if update_all:
                    editable_groups = set(group_ids)
                elif uid > 0 and actor.get("update_own"):
                    for r in con.execute(
                            "SELECT variant_group_id, COUNT(*), SUM(CASE WHEN created_by_id = ? THEN 1 ELSE 0 END) "
                            f"FROM library_files WHERE deleted_at IS NULL AND variant_group_id IN ({marks}) "
                            "GROUP BY variant_group_id", [uid, *ordered]).fetchall():
                        if int(r[2] or 0) > 0 and int(r[2] or 0) == int(r[1]):
                            editable_groups.add(int(r[0]))
        out = []
        for r in rows:
            gid = int(r["variant_group_id"]) if r["variant_group_id"] is not None else None
            out.append(_lib_to_json_list(
                con, r, with_members=with_variant_members,
                variant_count=variant_counts.get(gid, 0) if gid is not None else 0,
                variant_name=masked_names.get(gid) if gid is not None else None,
                variant_editable=(gid in editable_groups) if gid is not None else False,
                variant_elsewhere=int(r["id"]) in elsewhere_ids))
        return 200, out
    finally:
        con.close()


def library_file_get(file_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        return 200, _lib_to_json_full(con, row)
    finally:
        con.close()


def _folder_row(con: sqlite3.Connection, folder_id: int) -> sqlite3.Row | None:
    return con.execute(f"SELECT {_FOLDER_COLUMNS} FROM library_folders WHERE id = ?", (folder_id,)).fetchone()


def _all_folders(con: sqlite3.Connection) -> list[sqlite3.Row]:
    return con.execute(f"SELECT {_FOLDER_COLUMNS} FROM library_folders ORDER BY name, id").fetchall()


def _folder_visibility(con: sqlite3.Connection, actor: dict | None) -> set[int] | None:
    """None when every folder is visible; otherwise the read_own visible id set."""
    if _lib_sees_all(actor):
        return None
    uid = _lib_uid(actor)
    if uid <= 0:
        return set()
    rows = _all_folders(con)
    by_id = {int(f["id"]): f for f in rows}
    reachable: set[int] = set()
    for f in rows:
        if (f["created_by_id"] is not None and f["created_by_id"] == uid) or f["shared"]:
            reachable.add(int(f["id"]))
            continue
        hit = con.execute(
            "SELECT 1 FROM library_files WHERE folder_id = ? AND deleted_at IS NULL AND created_by_id = ? LIMIT 1",
            (f["id"], uid)).fetchone()
        if hit is not None:
            reachable.add(int(f["id"]))
    visible = set(reachable)
    for fid in reachable:
        cur = by_id[fid]["parent_id"]
        guard = 0
        while cur is not None and cur in by_id and guard < 1000:
            visible.add(int(cur))
            cur = by_id[cur]["parent_id"]
            guard += 1
    return visible


def _folder_is_visible(con: sqlite3.Connection, folder_id: int, actor: dict | None) -> bool:
    vis = _folder_visibility(con, actor)
    return vis is None or folder_id in vis


def _folder_can_write(folder: sqlite3.Row | dict, actor: dict | None) -> bool:
    return _lib_sees_all(actor) or _lib_actor_owns(actor, folder["created_by_id"]) or bool(folder["shared"])


def _folder_can_rename(folder: sqlite3.Row | dict, actor: dict | None) -> bool:
    if actor is None or not actor.get("auth_enabled") or actor.get("update_all"):
        return True
    return bool(actor.get("update_own")) and _lib_actor_owns(actor, folder["created_by_id"])


def _writable_check(con: sqlite3.Connection, folder_id: int, actor: dict | None) -> tuple[int, dict] | None:
    """(404 Folder not found) / (403 ...) response or None when writable."""
    if not _folder_is_visible(con, folder_id, actor):
        return 404, {"detail": "Folder not found"}
    folder = _folder_row(con, folder_id)
    if folder is None:
        return 404, {"detail": "Folder not found"}
    if not _folder_can_write(folder, actor):
        return 403, {"detail": "You can only add to your own folders and folders shared with everyone"}
    return None


def _archive_link(con: sqlite3.Connection, archive_id: int | None, actor: dict | None) -> tuple[int | None, str | None]:
    if not archive_id:
        return None, None
    row = con.execute("SELECT print_name, filename, created_by_id, deleted_at FROM print_archives WHERE id = ?",
                      (archive_id,)).fetchone()
    if row is None or row["deleted_at"] is not None:
        return None, None
    if not _lib_sees_all(actor) and not _lib_actor_owns(actor, row["created_by_id"]):
        return None, None
    return int(archive_id), (row["print_name"] or row["filename"] or "")


def _folder_delete_blocker(con: sqlite3.Connection, folder: sqlite3.Row, actor: dict | None) -> str | None:
    if actor is None or not actor.get("auth_enabled") or actor.get("delete_all"):
        return None
    if not actor.get("delete_own"):
        return "Deleting folders requires library:delete_own or library:delete_all"
    if folder["is_external"]:
        return "External folders can only be deleted by users with library:delete_all"
    if folder["project_id"] is not None or folder["archive_id"] is not None:
        return "Folders linked to a project or archive can only be deleted by users with library:delete_all"
    rows = _all_folders(con)
    by_id = {int(f["id"]): f for f in rows}
    children: dict[int, list[int]] = {}
    for f in rows:
        if f["parent_id"] is not None:
            children.setdefault(int(f["parent_id"]), []).append(int(f["id"]))
    fid = int(folder["id"])
    if folder["created_by_id"] is None:
        if children.get(fid):
            return "Only empty folders can be deleted without library:delete_all"
        if con.execute("SELECT 1 FROM library_files WHERE folder_id = ? LIMIT 1", (fid,)).fetchone() is not None:
            return "Only empty folders can be deleted without library:delete_all (the folder may contain trashed files)"
        return None
    if not _lib_actor_owns(actor, folder["created_by_id"]):
        return "Only the folder's owner can delete it without library:delete_all"
    uid = _lib_uid(actor)
    subtree: list[int] = []
    stack = [fid]
    seen: set[int] = set()
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen.add(cur)
        subtree.append(cur)
        stack.extend(children.get(cur, []))
    for cur in subtree:
        if cur != fid:
            sub = by_id.get(cur)
            if sub is None:
                continue
            if not _lib_actor_owns(actor, sub["created_by_id"]):
                return "The folder contains folders of other users; deleting it requires library:delete_all"
            if sub["is_external"] or sub["project_id"] is not None or sub["archive_id"] is not None:
                return "The folder contains external or linked folders; deleting it requires library:delete_all"
        foreign = con.execute(
            "SELECT 1 FROM library_files WHERE folder_id = ? AND (created_by_id IS NULL OR created_by_id <> ?) LIMIT 1",
            (cur, uid)).fetchone()
        if foreign is not None:
            return ("The folder contains files of other users (the folder may contain trashed files); "
                    "deleting it requires library:delete_all")
    return None


def _folder_file_stats(con: sqlite3.Connection, folder_id: int, owner_filter: int) -> tuple[int, str | None]:
    if owner_filter > 0:
        row = con.execute(
            "SELECT COUNT(*), MAX(updated_at) FROM library_files WHERE folder_id = ? AND deleted_at IS NULL "
            "AND created_by_id = ?", (folder_id, owner_filter)).fetchone()
    else:
        row = con.execute(
            "SELECT COUNT(*), MAX(updated_at) FROM library_files WHERE folder_id = ? AND deleted_at IS NULL",
            (folder_id,)).fetchone()
    return int(row[0] or 0), (row[1] if row[1] is not None else None)


def _folder_common_json(con: sqlite3.Connection, folder: sqlite3.Row, actor: dict | None,
                        latest_override: str | None = None) -> dict:
    owner_filter = 0 if _lib_sees_all(actor) else _lib_uid(actor)
    file_count, latest_file = _folder_file_stats(con, int(folder["id"]), owner_filter)
    latest = folder["updated_at"]
    if latest_file is not None and latest_file > latest:
        latest = latest_file
    if latest_override is not None:
        latest = latest_override
    link_id, link_name = _archive_link(con, folder["archive_id"], actor)
    return {
        "id": int(folder["id"]),
        "name": folder["name"],
        "parent_id": int(folder["parent_id"]) if folder["parent_id"] is not None else None,
        "project_id": int(folder["project_id"]) if folder["project_id"] is not None else None,
        "archive_id": link_id,
        "project_name": None,
        "archive_name": link_name,
        "is_external": bool(folder["is_external"]),
        "external_path": None,
        "external_readonly": False,
        "file_count": file_count,
        "latest_activity_at": _iso(latest) if latest else None,
        "created_by_id": int(folder["created_by_id"]) if folder["created_by_id"] is not None else None,
        "shared": bool(folder["shared"]),
        "can_write": _folder_can_write(folder, actor),
        "can_rename": _folder_can_rename(folder, actor),
        "can_delete": _folder_delete_blocker(con, folder, actor) is None,
    }


def _folder_response(con: sqlite3.Connection, folder: sqlite3.Row, actor: dict | None) -> dict:
    out = _folder_common_json(con, folder, actor)
    out["external_show_hidden"] = False
    out["created_at"] = _iso(folder["created_at"])
    out["updated_at"] = _iso(folder["updated_at"])
    return out


def library_folders_tree(actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        visible = _folder_visibility(con, actor)
        rows = [f for f in _all_folders(con) if visible is None or int(f["id"]) in visible]
        owner_filter = 0 if _lib_sees_all(actor) else _lib_uid(actor)
        nodes: dict[int, dict] = {}
        order: list[int] = []
        for f in rows:
            fid = int(f["id"])
            file_count, latest_file = _folder_file_stats(con, fid, owner_filter)
            latest = f["updated_at"]
            if latest_file is not None and latest_file > latest:
                latest = latest_file
            nodes[fid] = {"row": f, "children": [], "latest": latest, "file_count": file_count}
            order.append(fid)
        roots: list[int] = []
        for fid in order:
            parent = nodes[fid]["row"]["parent_id"]
            if parent is None:
                roots.append(fid)
            elif int(parent) in nodes:
                nodes[int(parent)]["children"].append(fid)

        def bubble(fid: int) -> str:
            latest = nodes[fid]["latest"]
            for child in nodes[fid]["children"]:
                child_latest = bubble(child)
                if child_latest > latest:
                    latest = child_latest
            nodes[fid]["latest"] = latest
            return latest

        for root in roots:
            bubble(root)

        def build(fid: int) -> dict:
            node = nodes[fid]
            row = node["row"]
            out = _folder_common_json(con, row, actor, latest_override=node["latest"])
            out["file_count"] = node["file_count"]
            out["children"] = [build(c) for c in node["children"]]
            return out

        return 200, [build(r) for r in roots]
    finally:
        con.close()


def library_folder_get(folder_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        folder = _folder_row(con, folder_id)
        if folder is None or not _folder_is_visible(con, folder_id, actor):
            return 404, {"detail": "Folder not found"}
        return 200, _folder_response(con, folder, actor)
    finally:
        con.close()


def library_folders_by_project(project_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        visible = _folder_visibility(con, actor)
        rows = con.execute(f"SELECT {_FOLDER_COLUMNS} FROM library_folders WHERE project_id = ? "
                           "ORDER BY name, id", (project_id,)).fetchall()
        out = []
        for f in rows:
            if visible is not None and int(f["id"]) not in visible:
                continue
            out.append(_folder_response(con, f, actor))
        return 200, out
    finally:
        con.close()


def library_folders_by_archive(archive_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _archive_link(con, archive_id, actor)[0] is None:
            return 200, []
        visible = _folder_visibility(con, actor)
        rows = con.execute(f"SELECT {_FOLDER_COLUMNS} FROM library_folders WHERE archive_id = ? "
                           "ORDER BY name, id", (archive_id,)).fetchall()
        out = []
        for f in rows:
            if visible is not None and int(f["id"]) not in visible:
                continue
            out.append(_folder_response(con, f, actor))
        return 200, out
    finally:
        con.close()


def library_folder_readme(folder_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        folder = _folder_row(con, folder_id)
        if folder is None or not _folder_is_visible(con, folder_id, actor):
            return 404, {"detail": "Folder not found"}
        sql = ("SELECT filename, file_path FROM library_files WHERE folder_id = ? AND deleted_at IS NULL "
               "AND lower(filename) LIKE '%.md'")
        args: list[object] = [folder_id]
        if not _lib_sees_all(actor):
            uid = _lib_uid(actor)
            if uid <= 0:
                return 404, {"detail": "No markdown description in folder"}
            sql += " AND created_by_id = ?"
            args.append(uid)
        sql += " ORDER BY id"
        rows = con.execute(sql, args).fetchall()
    finally:
        con.close()
    if not rows:
        return 404, {"detail": "No markdown description in folder"}

    def sort_key(row: sqlite3.Row) -> tuple[int, str]:
        lower = row["filename"].lower()
        stem = os.path.splitext(lower)[0]
        try:
            rank = ("readme", "description").index(stem)
        except ValueError:
            rank = 2
        return rank, lower

    pick = sorted(rows, key=sort_key)[0]
    path = SIM_DATA / (pick["file_path"] or "")
    if not path.is_file():
        return 404, {"detail": "Markdown file missing on disk"}
    try:
        raw = path.read_bytes()
    except OSError:
        return 500, {"detail": "Could not read markdown file"}
    truncated = len(raw) > 512 * 1024
    if truncated:
        raw = raw[:512 * 1024]
    content = raw.decode("utf-8", errors="replace")
    return 200, {"filename": pick["filename"], "content": content, "truncated": truncated}


def library_folder_create(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str) or not name or len(name) > 255:
        return 422, {"detail": "Invalid request"}
    vals: dict[str, int | None] = {}
    for key in ("parent_id", "project_id", "archive_id"):
        good, val = _q_opt_int(payload, key)
        if not good:
            return 422, {"detail": "Invalid request"}
        vals[key] = val
    con = db_connect()
    try:
        parent_id = vals["parent_id"]
        if parent_id is not None:
            check = _writable_check(con, parent_id, actor)
            if check is not None:
                return check
        if vals["project_id"] is not None:
            return 404, {"detail": "Project not found"}
        archive_id = None
        if vals["archive_id"] is not None:
            link_id, _name = _archive_link(con, vals["archive_id"], actor)
            if not link_id:
                return 404, {"detail": "Archive not found"}
            archive_id = link_id
        uid = _lib_uid(actor)
        shared = 1 if uid == 0 else 0
        cur = con.execute(
            "INSERT INTO library_folders (name, parent_id, archive_id, created_by_id, shared) "
            "VALUES (?, ?, ?, ?, ?)",
            (name, parent_id, archive_id, uid or None, shared))
        con.commit()
        folder = _folder_row(con, int(cur.lastrowid))
        return 200, _folder_response(con, folder, actor)
    finally:
        con.close()


def library_folder_update(folder_id: int, payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        folder = _folder_row(con, folder_id)
        if folder is None:
            return 404, {"detail": "Folder not found"}
        can_modify_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        if not can_modify_all:
            if not _folder_is_visible(con, folder_id, actor):
                return 404, {"detail": "Folder not found"}
            if not _folder_can_rename(folder, actor):
                return 403, {"detail": "Only the folder's owner can change it"}
            if payload.get("project_id") is not None or payload.get("archive_id") is not None:
                return 403, {"detail": "Linking folders requires library:update_all"}
            if payload.get("shared") is not None:
                return 403, {"detail": "Sharing folders requires library:update_all"}
            parent_val = payload.get("parent_id")
            if parent_val is not None:
                if not _q_is_int(parent_val):
                    return 422, {"detail": "Invalid request"}
                if int(parent_val) > 0:
                    check = _writable_check(con, int(parent_val), actor)
                    if check is not None:
                        return check
        data = dict(folder)
        if "name" in payload and payload["name"] is not None:
            value = payload["name"]
            if not isinstance(value, str) or not value or len(value) > 255:
                return 422, {"detail": "Invalid request"}
            data["name"] = value
        if "shared" in payload and payload["shared"] is not None:
            if not isinstance(payload["shared"], bool):
                return 422, {"detail": "Invalid request"}
            data["shared"] = 1 if payload["shared"] else 0
        if "parent_id" in payload and payload["parent_id"] is not None:
            if not _q_is_int(payload["parent_id"]):
                return 422, {"detail": "Invalid request"}
            v = int(payload["parent_id"])
            if v == folder_id:
                return 400, {"detail": "Folder cannot be its own parent"}
            if v > 0:
                if _folder_row(con, v) is None:
                    return 404, {"detail": "Parent folder not found"}
                cur = v
                guard = 0
                while cur is not None and guard < 1000:
                    if cur == folder_id:
                        return 400, {"detail": "Cannot move folder into its own subtree"}
                    cf = _folder_row(con, cur)
                    cur = cf["parent_id"] if cf is not None else None
                    guard += 1
                data["parent_id"] = v
            else:
                data["parent_id"] = None
        if "project_id" in payload and payload["project_id"] is not None:
            if not _q_is_int(payload["project_id"]):
                return 422, {"detail": "Invalid request"}
            if int(payload["project_id"]) != 0:
                return 404, {"detail": "Project not found"}
        if "archive_id" in payload and payload["archive_id"] is not None:
            if not _q_is_int(payload["archive_id"]):
                return 422, {"detail": "Invalid request"}
            v = int(payload["archive_id"])
            if v == 0:
                data["archive_id"] = None
            else:
                link_id, _name = _archive_link(con, v, actor)
                if not link_id:
                    return 404, {"detail": "Archive not found"}
                data["archive_id"] = v
        con.execute(
            "UPDATE library_folders SET name = ?, parent_id = ?, archive_id = ?, shared = ?, "
            "updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (data["name"], data["parent_id"], data["archive_id"], data["shared"], folder_id))
        con.commit()
        folder = _folder_row(con, folder_id)
        if folder is None:
            return 404, {"detail": "Folder not found"}
        return 200, _folder_response(con, folder, actor)
    finally:
        con.close()


def _delete_folder_tree_con(con: sqlite3.Connection, folder_id: int) -> None:
    """Delete a folder subtree: files on disk + rows (incl. trashed), queue
    references released, tag associations dropped, then folders themselves."""
    rows = _all_folders(con)
    children: dict[int, list[int]] = {}
    for f in rows:
        if f["parent_id"] is not None:
            children.setdefault(int(f["parent_id"]), []).append(int(f["id"]))
    folder_ids: list[int] = []
    stack = [folder_id]
    while stack:
        cur = stack.pop()
        if cur in folder_ids:
            continue
        folder_ids.append(cur)
        stack.extend(children.get(cur, []))
    doomed = []
    for fid in folder_ids:
        doomed.extend(con.execute(
            "SELECT id, filename, file_path, thumbnail_path FROM library_files WHERE folder_id = ?",
            (fid,)).fetchall())
    for d in doomed:
        for rel in (d["file_path"], d["thumbnail_path"]):
            if rel:
                try:
                    (SIM_DATA / rel).unlink()
                except OSError:
                    pass
        _release_file_queue_refs(con, int(d["id"]), d["filename"])
        con.execute("DELETE FROM library_file_tags WHERE file_id = ?", (d["id"],))
    for fid in folder_ids:
        con.execute("DELETE FROM library_files WHERE folder_id = ?", (fid,))
    for fid in folder_ids:
        con.execute("DELETE FROM library_folders WHERE id = ?", (fid,))


def library_folder_delete(folder_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        folder = _folder_row(con, folder_id)
        if folder is None:
            return 404, {"detail": "Folder not found"}
        can_modify_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("delete_all"))
        if not can_modify_all:
            if not _folder_is_visible(con, folder_id, actor):
                return 404, {"detail": "Folder not found"}
            blocker = _folder_delete_blocker(con, folder, actor)
            if blocker:
                return 403, {"detail": blocker}
        _delete_folder_tree_con(con, folder_id)
        con.commit()
        return 200, {"status": "success", "message": "Folder deleted"}
    finally:
        con.close()


_IMAGE_UPLOAD_EXTS = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp", ".tiff", ".tif"}


def _lib_gcode_thumbnail(content: bytes) -> bytes | None:
    try:
        text = content[:50000].decode("utf-8", "ignore")
    except Exception:
        return None
    in_thumb = False
    lines: list[str] = []
    result: bytes | None = None
    best_size = 0
    current_size = 0
    for raw_line in text.split("\n"):
        line = raw_line.strip()
        if line.startswith("; thumbnail begin"):
            in_thumb = True
            lines = []
            match = re.search(r"(\d+)x(\d+)", line)
            current_size = int(match.group(1)) if match else 0
            continue
        if line.startswith("; thumbnail end"):
            if in_thumb and lines:
                try:
                    decoded = base64.b64decode("".join(lines))
                    if result is None or (0 < current_size <= 300 and current_size >= best_size):
                        result = decoded
                        best_size = current_size if current_size <= 300 else 0
                except Exception:
                    pass
            in_thumb = False
            lines = []
            continue
        if in_thumb and line.startswith(";"):
            part = line[1:].strip()
            if part:
                lines.append(part)
    return result


def library_file_create(content: bytes, filename: str, clears_plate: bool, folder_id: int | None,
                        actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    base = (filename or "").replace("\\", "/").rsplit("/", 1)[-1]
    good, reason = _lib_valid_filename(base)
    if not good:
        return 400, {"detail": reason}
    if clears_plate and actor and actor.get("auth_enabled") and not actor.get("clear_plate"):
        return 403, {"detail": "Setting clears_plate requires printers:clear_plate"}
    lower = base.lower()
    is_3mf = lower.endswith(".3mf")
    dot = lower.rfind(".")
    ext = lower[dot:] if dot >= 0 else ""
    metadata: dict | None = None
    meta_text: str | None = None
    file_type = "unknown"
    thumb: bytes | None = None
    suffix = secrets.token_hex(8)
    if is_3mf:
        if len(content) < 4 or content[:4] != b"PK\x03\x04":
            return 400, {"detail": _LIB_INVALID_ZIP}
        meta = _archive_parse_3mf(content)
        if meta is None:
            return 400, {"detail": _LIB_INVALID_ZIP}
        metadata = _lib_metadata(meta)
        meta_text = json.dumps(metadata, ensure_ascii=False, separators=(",", ":")) if metadata else None
        file_type = "gcode.3mf" if meta.get("has_gcode") else "3mf"
        rel_file = f"library/library_{suffix}.3mf"
        thumb = meta.get("thumbnail_png")
        rel_thumb = f"library/library_{suffix}.png" if thumb else None
    else:
        file_type = ext[1:] if ext else "unknown"
        rel_file = f"library/library_{suffix}{ext}"
        rel_thumb = None
        if ext == ".gcode":
            thumb = _lib_gcode_thumbnail(content)
            if thumb:
                rel_thumb = f"library/library_{suffix}.png"
        elif ext in _IMAGE_UPLOAD_EXTS and len(content) < 500000:
            thumb = content
            rel_thumb = f"library/thumbnails/{secrets.token_hex(16)}{ext}"
    con = None
    try:
        storage = SIM_DATA
        (storage / "library").mkdir(parents=True, exist_ok=True)
        (storage / rel_file).write_bytes(content)
        if thumb and rel_thumb:
            (storage / rel_thumb).parent.mkdir(parents=True, exist_ok=True)
            (storage / rel_thumb).write_bytes(thumb)
        file_hash = hashlib.sha256(content).hexdigest()
        con = db_connect()
        if folder_id:
            check = _writable_check(con, folder_id, actor)
            if check is not None:
                return check
        dup = con.execute(
            "SELECT id FROM library_files WHERE file_hash = ? AND deleted_at IS NULL ORDER BY id LIMIT 1",
            (file_hash,)).fetchone()
        duplicate_of = int(dup["id"]) if dup is not None else None
        cur = con.execute(
            "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, file_hash, "
            "thumbnail_path, file_metadata, print_count, notes, clears_plate, created_by_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, 0, NULL, ?, ?)",
            (folder_id or None, base, rel_file, file_type, len(content), file_hash, rel_thumb, meta_text,
             1 if clears_plate else 0, _lib_uid(actor) or None))
        con.commit()
        new_id = int(cur.lastrowid)
        row = _lib_row(con, new_id)
        return 200, {
            "id": new_id, "filename": row["filename"], "file_type": file_type, "file_size": int(row["file_size"]),
            "thumbnail_path": row["thumbnail_path"], "duplicate_of": duplicate_of,
            "metadata": _lib_parse_meta(row),
        }
    except (OSError, sqlite3.Error):
        return 500, {"detail": "Upload failed"}
    finally:
        if con is not None:
            con.close()


# ---- Phase 2c: projects (mirrors upstream models/project.py + routes/projects.py) ----

_PROJECT_COLUMNS = ("id, name, description, color, status, url, cover_image_filename, target_count, "
                    "target_parts_count, target_sets, notes, attachments, tags, due_date, priority, budget, "
                    "is_template, template_source_id, parent_id, created_at, updated_at")
_PROJECT_PRIORITIES = ("low", "normal", "high", "urgent")
_PROJECT_STATUSES = ("active", "completed", "archived")
_PROJECT_FAILURE_STATUSES = ("failed", "aborted", "cancelled", "stopped")


def _project_row(con: sqlite3.Connection, project_id: int) -> sqlite3.Row | None:
    return con.execute(f"SELECT {_PROJECT_COLUMNS} FROM projects WHERE id = ?", (project_id,)).fetchone()


def _project_validate_url(raw: object) -> tuple[bool, object]:
    if raw is None:
        return True, None
    if not isinstance(raw, str):
        return False, None
    trimmed = raw.strip()
    if not trimmed:
        return True, None
    lowered = trimmed.lower()
    if not (lowered.startswith("http://") or lowered.startswith("https://")):
        return False, None
    return True, trimmed


def _project_totals_for(con: sqlite3.Connection, project_id: int) -> dict[str, float]:
    row = con.execute(
        "SELECT COUNT(e.id) AS total_runs, "
        "COALESCE(SUM(a.quantity), 0) AS total_items, "
        "COALESCE(SUM(CASE WHEN e.status = 'completed' AND (e.user_verdict IS NULL OR e.user_verdict != 'reject') "
        "THEN a.quantity ELSE 0 END), 0) AS completed_items, "
        "COALESCE(SUM(CASE WHEN e.status IN ('failed','aborted','cancelled','stopped') THEN 1 ELSE 0 END), 0) "
        "AS failed_runs, "
        "COALESCE(SUM(e.duration_seconds), 0) AS total_time_seconds, "
        "COALESCE(SUM(e.filament_used_grams), 0) AS total_filament_grams, "
        "COALESCE(SUM(e.cost), 0) AS filament_cost, "
        "COALESCE(SUM(e.energy_kwh), 0) AS energy_kwh, "
        "COALESCE(SUM(e.energy_cost), 0) AS energy_cost, "
        "COALESCE(SUM(e.wear_cost), 0) AS wear_cost "
        "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
        "WHERE a.project_id = ? AND a.deleted_at IS NULL",
        (project_id,)).fetchone()
    qrow = con.execute(
        "SELECT COALESCE(SUM(CASE WHEN status = 'pending' THEN 1 ELSE 0 END), 0) AS queued, "
        "COALESCE(SUM(CASE WHEN status = 'printing' THEN 1 ELSE 0 END), 0) AS in_progress "
        "FROM print_queue WHERE project_id = ?", (project_id,)).fetchone()
    brow = con.execute(
        "SELECT COUNT(*) AS total, "
        "COALESCE(SUM(CASE WHEN quantity_acquired >= quantity_needed THEN 1 ELSE 0 END), 0) AS completed, "
        "COALESCE(SUM(CASE WHEN unit_price IS NOT NULL THEN unit_price * quantity_needed ELSE 0 END), 0) AS cost "
        "FROM project_bom_items WHERE project_id = ?", (project_id,)).fetchone()
    return {
        "total_runs": int(row["total_runs"] or 0),
        "total_items": int(row["total_items"] or 0),
        "completed_items": int(row["completed_items"] or 0),
        "failed_runs": int(row["failed_runs"] or 0),
        "total_time_seconds": float(row["total_time_seconds"] or 0),
        "total_filament_grams": float(row["total_filament_grams"] or 0),
        "filament_cost": float(row["filament_cost"] or 0),
        "energy_kwh": float(row["energy_kwh"] or 0),
        "energy_cost": float(row["energy_cost"] or 0),
        "wear_cost": float(row["wear_cost"] or 0),
        "queued_prints": int(qrow["queued"] or 0),
        "in_progress_prints": int(qrow["in_progress"] or 0),
        "bom_total_items": int(brow["total"] or 0),
        "bom_completed_items": int(brow["completed"] or 0),
        "bom_cost": float(brow["cost"] or 0),
    }


_PROJECT_TOTAL_KEYS = ("total_runs", "total_items", "completed_items", "failed_runs", "total_time_seconds",
                       "total_filament_grams", "filament_cost", "energy_kwh", "energy_cost", "wear_cost",
                       "queued_prints", "in_progress_prints", "bom_total_items", "bom_completed_items", "bom_cost")


def _project_add_totals(a: dict, b: dict) -> dict:
    return {k: a.get(k, 0) + b.get(k, 0) for k in _PROJECT_TOTAL_KEYS}


def _project_stats_from_totals(totals: dict, target_count: int | None, target_parts_count: int | None) -> dict:
    progress_percent = None
    remaining_prints = None
    if target_count and target_count > 0:
        progress_percent = round((totals["total_runs"] / target_count) * 100, 1)
        remaining_prints = max(0, target_count - totals["total_runs"])
    parts_progress_percent = None
    remaining_parts = None
    if target_parts_count and target_parts_count > 0:
        parts_progress_percent = round((totals["completed_items"] / target_parts_count) * 100, 1)
        remaining_parts = max(0, target_parts_count - totals["completed_items"])
    return {
        "total_archives": int(totals["total_runs"]),
        "total_items": int(totals["total_items"]),
        "completed_prints": int(totals["completed_items"]),
        "failed_prints": int(totals["failed_runs"]),
        "queued_prints": int(totals["queued_prints"]),
        "in_progress_prints": int(totals["in_progress_prints"]),
        "total_print_time_hours": round(totals["total_time_seconds"] / 3600, 2),
        "total_filament_grams": round(totals["total_filament_grams"], 2),
        "progress_percent": progress_percent,
        "parts_progress_percent": parts_progress_percent,
        "estimated_cost": round(totals["filament_cost"], 2),
        "total_energy_kwh": round(totals["energy_kwh"], 3),
        "total_energy_cost": round(totals["energy_cost"], 3),
        "total_wear_cost": round(totals["wear_cost"], 3),
        "remaining_prints": remaining_prints,
        "remaining_parts": remaining_parts,
        "bom_total_items": int(totals["bom_total_items"]),
        "bom_completed_items": int(totals["bom_completed_items"]),
        "bom_cost": round(totals["bom_cost"], 2),
    }


def _project_descendants_from(children: dict[int, list[int]], root_id: int) -> list[int]:
    found: list[int] = []
    seen = {root_id}
    stack = [root_id]
    while stack:
        for child in children.get(stack.pop(), ()):  # type: ignore[arg-type]
            if child in seen:
                continue
            seen.add(child)
            found.append(child)
            stack.append(child)
    return found


def _project_subtree(con: sqlite3.Connection, root_id: int):
    rows = con.execute(
        "SELECT id, parent_id, name, color, status, target_count, target_parts_count FROM projects").fetchall()
    by_id = {int(r["id"]): r for r in rows}
    children: dict[int, list[int]] = {}
    for r in rows:
        if r["parent_id"] is not None:
            children.setdefault(int(r["parent_id"]), []).append(int(r["id"]))
    descendants = _project_descendants_from(children, root_id)
    if not descendants:
        return 0, None, []
    ids = [root_id, *descendants]
    totals = {pid: _project_totals_for(con, pid) for pid in ids}

    def branch(node_id: int):
        branch_ids = [node_id, *_project_descendants_from(children, node_id)]
        summed = {k: 0 for k in _PROJECT_TOTAL_KEYS}
        for pid in branch_ids:
            summed = _project_add_totals(summed, totals.get(pid, {k: 0 for k in _PROJECT_TOTAL_KEYS}))
        return summed, branch_ids

    def summed_target(branch_ids: list[int], attr: str) -> int | None:
        total = sum(int(by_id[pid][attr] or 0) for pid in branch_ids if pid in by_id)
        return total or None

    root_totals, _ = branch(root_id)
    rollup = _project_stats_from_totals(
        root_totals, summed_target(ids, "target_count"), summed_target(ids, "target_parts_count"))
    previews = []
    for child_id in sorted(children.get(root_id, ()), key=lambda cid: by_id[cid]["name"]):
        child = by_id[child_id]
        child_totals, child_ids = branch(child_id)
        cstats = _project_stats_from_totals(
            child_totals, summed_target(child_ids, "target_count"), summed_target(child_ids, "target_parts_count"))
        previews.append({
            "id": child_id,
            "name": child["name"],
            "color": child["color"],
            "status": child["status"],
            "progress_percent": cstats["progress_percent"],
            "descendant_count": len(child_ids) - 1,
            "total_archives": cstats["total_archives"],
            "completed_prints": cstats["completed_prints"],
            "total_print_time_hours": cstats["total_print_time_hours"],
            "total_filament_grams": cstats["total_filament_grams"],
            "total_cost": round(cstats["estimated_cost"] + cstats["total_energy_cost"]
                                + cstats["total_wear_cost"] + cstats["bom_cost"], 2),
        })
    return len(descendants), rollup, previews


def _project_previews(con: sqlite3.Connection, project_id: int, actor: dict | None) -> list[dict]:
    if actor is None or not actor.get("auth_enabled") or actor.get("archives_read_all"):
        scope_sql, args = "", [project_id]
    elif actor.get("archives_read_own") and int(actor.get("user_id") or 0) > 0:
        scope_sql, args = " AND created_by_id = ?", [project_id, int(actor["user_id"])]
    else:
        return []
    rows = con.execute(
        "SELECT id, print_name, thumbnail_path, status, filament_type, filament_color FROM print_archives "
        "WHERE project_id = ? AND deleted_at IS NULL" + scope_sql +
        " ORDER BY created_at DESC, id DESC LIMIT 6", args).fetchall()
    return [{
        "id": int(r["id"]), "print_name": r["print_name"], "thumbnail_path": r["thumbnail_path"],
        "status": r["status"], "filament_type": r["filament_type"], "filament_color": r["filament_color"],
    } for r in rows]


def _project_due(stored: object) -> str | None:
    return _iso(stored) if stored is not None else None


def _project_attachments(raw: object) -> object:
    if raw is None:
        return None
    if isinstance(raw, list):
        return raw
    try:
        parsed = json.loads(str(raw))
    except (json.JSONDecodeError, TypeError):
        return None
    return parsed if isinstance(parsed, list) else None


def _project_list_item(con: sqlite3.Connection, row: sqlite3.Row, actor: dict | None) -> dict:
    pid = int(row["id"])
    q = con.execute(
        "SELECT COUNT(e.id) AS archive_count, COALESCE(SUM(a.quantity), 0) AS total_items, "
        "COALESCE(SUM(CASE WHEN e.status = 'completed' AND (e.user_verdict IS NULL OR e.user_verdict != 'reject') "
        "THEN a.quantity ELSE 0 END), 0) AS completed_count, "
        "COALESCE(SUM(CASE WHEN e.status IN ('failed','aborted','cancelled','stopped') THEN 1 ELSE 0 END), 0) "
        "AS failed_count "
        "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
        "WHERE a.project_id = ? AND a.deleted_at IS NULL", (pid,)).fetchone()
    archive_count = int(q["archive_count"] or 0)
    total_items = int(q["total_items"] or 0)
    completed_count = int(q["completed_count"] or 0)
    failed_count = int(q["failed_count"] or 0)
    queue_count = int(con.execute(
        "SELECT COUNT(*) FROM print_queue WHERE project_id = ? AND status IN ('pending', 'printing')",
        (pid,)).fetchone()[0])
    progress = None
    if row["target_count"] and row["target_count"] > 0:
        progress = round((archive_count / row["target_count"]) * 100, 1)
    child_count = int(con.execute("SELECT COUNT(*) FROM projects WHERE parent_id = ?", (pid,)).fetchone()[0])
    return {
        "id": pid,
        "name": row["name"],
        "description": row["description"],
        "color": row["color"],
        "status": row["status"],
        "target_count": row["target_count"],
        "target_parts_count": row["target_parts_count"],
        "target_sets": row["target_sets"],
        "budget": row["budget"],
        "tags": row["tags"],
        "due_date": _project_due(row["due_date"]),
        "priority": row["priority"],
        "created_at": _iso(row["created_at"]),
        "archive_count": archive_count,
        "total_items": total_items,
        "completed_count": completed_count,
        "failed_count": failed_count,
        "queue_count": queue_count,
        "progress_percent": progress,
        "parent_id": int(row["parent_id"]) if row["parent_id"] is not None else None,
        "child_count": child_count,
        "archives": _project_previews(con, pid, actor),
        "url": row["url"],
        "cover_image_filename": row["cover_image_filename"],
    }


def _project_full_response(con: sqlite3.Connection, row: sqlite3.Row) -> dict:
    pid = int(row["id"])
    parent_name = None
    if row["parent_id"] is not None:
        prow = con.execute("SELECT name FROM projects WHERE id = ?", (row["parent_id"],)).fetchone()
        if prow is not None:
            parent_name = prow["name"]
    stats = _project_stats_from_totals(
        _project_totals_for(con, pid), row["target_count"], row["target_parts_count"])
    descendant_count, rollup_stats, children = _project_subtree(con, pid)
    return {
        "id": pid,
        "name": row["name"],
        "description": row["description"],
        "color": row["color"],
        "status": row["status"],
        "target_count": row["target_count"],
        "target_parts_count": row["target_parts_count"],
        "target_sets": row["target_sets"],
        "notes": row["notes"],
        "attachments": _project_attachments(row["attachments"]),
        "tags": row["tags"],
        "due_date": _project_due(row["due_date"]),
        "priority": row["priority"],
        "budget": row["budget"],
        "is_template": bool(row["is_template"]),
        "template_source_id": int(row["template_source_id"]) if row["template_source_id"] is not None else None,
        "parent_id": int(row["parent_id"]) if row["parent_id"] is not None else None,
        "parent_name": parent_name,
        "children": children,
        "descendant_count": descendant_count,
        "created_at": _iso(row["created_at"]),
        "updated_at": _iso(row["updated_at"]),
        "stats": stats,
        "rollup_stats": rollup_stats,
        "url": row["url"],
        "cover_image_filename": row["cover_image_filename"],
    }


def projects_list(status_filter: str | None, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if status_filter:
            rows = con.execute(
                f"SELECT {_PROJECT_COLUMNS} FROM projects WHERE status = ? ORDER BY updated_at DESC, id DESC",
                (status_filter,)).fetchall()
        else:
            rows = con.execute(
                f"SELECT {_PROJECT_COLUMNS} FROM projects ORDER BY updated_at DESC, id DESC").fetchall()
        return 200, [_project_list_item(con, row, actor) for row in rows]
    finally:
        con.close()


def projects_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str):
        return 422, {"detail": "Invalid request"}
    vals: dict[str, object] = {
        "description": None, "color": None, "target_count": None, "target_parts_count": None,
        "target_sets": None, "notes": None, "tags": None, "due_date": None, "priority": "normal",
        "budget": None, "parent_id": None, "url": None,
    }
    for key in ("description", "color", "notes", "tags"):
        if key in payload:
            v = payload[key]
            if v is not None and not isinstance(v, str):
                return 422, {"detail": "Invalid request"}
            vals[key] = v
    for key in ("target_count", "target_parts_count", "target_sets", "parent_id"):
        if key in payload:
            v = payload[key]
            if v is not None and not _is_int(v):
                return 422, {"detail": "Invalid request"}
            vals[key] = v
    if "budget" in payload and payload["budget"] is not None:
        v = payload["budget"]
        if isinstance(v, bool) or not isinstance(v, (int, float)):
            return 422, {"detail": "Invalid request"}
        vals["budget"] = float(v)
    if "due_date" in payload and payload["due_date"] is not None:
        parsed = _parse_dt_input(payload["due_date"])
        if parsed is None:
            return 422, {"detail": "Invalid request"}
        vals["due_date"] = parsed
    if "priority" in payload:
        if not isinstance(payload["priority"], str):
            return 422, {"detail": "Invalid request"}
        vals["priority"] = payload["priority"]
    if vals["priority"] not in _PROJECT_PRIORITIES:
        return 400, {"detail": "Invalid priority"}
    if "url" in payload:
        good, clean_url = _project_validate_url(payload["url"])
        if not good:
            return 422, {"detail": "Invalid request"}
        vals["url"] = clean_url
    parent_id = vals["parent_id"] or None
    vals["parent_id"] = parent_id
    con = db_connect()
    try:
        if parent_id is not None:
            parent = _project_row(con, int(parent_id))
            if parent is None:
                return 400, {"detail": "Parent project not found"}
        cur = con.execute(
            "INSERT INTO projects (name, description, color, status, url, target_count, target_parts_count, "
            "target_sets, notes, tags, due_date, priority, budget, parent_id) "
            "VALUES (?, ?, ?, 'active', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (name, vals["description"], vals["color"], vals["url"], vals["target_count"],
             vals["target_parts_count"], vals["target_sets"], vals["notes"], vals["tags"], vals["due_date"],
             vals["priority"], vals["budget"], vals["parent_id"]))
        con.commit()
        row = _project_row(con, int(cur.lastrowid))
        if row is None:
            return 500, {"detail": "Project creation failed"}
        return 200, _project_full_response(con, row)
    finally:
        con.close()


def projects_get(project_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _project_row(con, project_id)
        if row is None:
            return 404, {"detail": "Project not found"}
        return 200, _project_full_response(con, row)
    finally:
        con.close()


def projects_update(project_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    # Pydantic-style field validation happens before the row lookup.
    checks: dict[str, object] = {}
    for key in ("name",):
        if key in payload:
            v = payload[key]
            if v is not None and not isinstance(v, str):
                return 422, {"detail": "Invalid request"}
            checks[key] = v
    for key in ("description", "color", "status", "notes", "priority"):
        if key in payload:
            v = payload[key]
            if v is not None and not isinstance(v, str):
                return 422, {"detail": "Invalid request"}
            checks[key] = v
    for key in ("target_count", "target_parts_count", "target_sets", "parent_id"):
        if key in payload:
            v = payload[key]
            if v is not None and not _is_int(v):
                return 422, {"detail": "Invalid request"}
            checks[key] = v
    if "budget" in payload:
        v = payload["budget"]
        if v is not None and (isinstance(v, bool) or not isinstance(v, (int, float))):
            return 422, {"detail": "Invalid request"}
        checks["budget"] = None if v is None else float(v)
    if "tags" in payload:
        v = payload["tags"]
        if v is not None and not isinstance(v, str):
            return 422, {"detail": "Invalid request"}
        checks["tags"] = v
    if "due_date" in payload:
        v = payload["due_date"]
        if v is not None:
            parsed = _parse_dt_input(v)
            if parsed is None:
                return 422, {"detail": "Invalid request"}
            checks["due_date"] = parsed
        else:
            checks["due_date"] = None
    if "url" in payload:
        good, clean_url = _project_validate_url(payload["url"])
        if not good:
            return 422, {"detail": "Invalid request"}
        checks["url"] = clean_url
    con = db_connect()
    try:
        row = _project_row(con, project_id)
        if row is None:
            return 404, {"detail": "Project not found"}
        sets: list[str] = []
        args: list[object] = []
        if "name" in checks and checks["name"] is not None:
            sets.append("name = ?"); args.append(checks["name"])
        if "description" in checks and checks["description"] is not None:
            sets.append("description = ?"); args.append(checks["description"])
        if "color" in checks and checks["color"] is not None:
            sets.append("color = ?"); args.append(checks["color"])
        if "status" in checks and checks["status"] is not None:
            if checks["status"] not in _PROJECT_STATUSES:
                return 400, {"detail": "Invalid status"}
            sets.append("status = ?"); args.append(checks["status"])
        if "target_count" in checks and checks["target_count"] is not None:
            sets.append("target_count = ?"); args.append(checks["target_count"])
        if "target_parts_count" in checks and checks["target_parts_count"] is not None:
            sets.append("target_parts_count = ?"); args.append(checks["target_parts_count"])
        if "target_sets" in payload:
            sets.append("target_sets = ?"); args.append(checks.get("target_sets"))
        if "notes" in checks and checks["notes"] is not None:
            sets.append("notes = ?"); args.append(checks["notes"])
        if "tags" in payload:
            sets.append("tags = ?"); args.append(checks.get("tags"))
        if "due_date" in payload:
            sets.append("due_date = ?"); args.append(checks.get("due_date"))
        if "priority" in checks and checks["priority"] is not None:
            if checks["priority"] not in _PROJECT_PRIORITIES:
                return 400, {"detail": "Invalid priority"}
            sets.append("priority = ?"); args.append(checks["priority"])
        if "budget" in payload:
            sets.append("budget = ?"); args.append(checks.get("budget"))
        if "url" in payload:
            sets.append("url = ?"); args.append(checks.get("url"))
        if "parent_id" in payload and checks.get("parent_id") is not None:
            new_parent = int(checks["parent_id"])
            if new_parent == project_id:
                return 400, {"detail": "Project cannot be its own parent"}
            if new_parent != 0:
                if _project_row(con, new_parent) is None:
                    return 400, {"detail": "Parent project not found"}
                children: dict[int, list[int]] = {}
                for r in con.execute("SELECT id, parent_id FROM projects WHERE parent_id IS NOT NULL"):
                    children.setdefault(int(r["parent_id"]), []).append(int(r["id"]))
                if new_parent in _project_descendants_from(children, project_id):
                    return 400, {"detail": "Project cannot be moved under one of its own sub-projects"}
                sets.append("parent_id = ?"); args.append(new_parent)
            else:
                sets.append("parent_id = NULL")
        if sets:
            sets.append("updated_at = CURRENT_TIMESTAMP")
            con.execute("UPDATE projects SET " + ", ".join(sets) + " WHERE id = ?", (*args, project_id))
            con.commit()
        fresh = _project_row(con, project_id)
        if fresh is None:
            return 404, {"detail": "Project not found"}
        return 200, _project_full_response(con, fresh)
    finally:
        con.close()


def projects_delete(project_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _project_row(con, project_id)
        if row is None:
            return 404, {"detail": "Project not found"}
        parent_id = row["parent_id"]
        con.execute("UPDATE projects SET parent_id = ? WHERE parent_id = ?", (parent_id, project_id))
        con.execute("DELETE FROM project_bom_items WHERE project_id = ?", (project_id,))
        con.execute("UPDATE print_archives SET project_id = NULL WHERE project_id = ?", (project_id,))
        con.execute("UPDATE print_queue SET project_id = NULL WHERE project_id = ?", (project_id,))
        con.execute("UPDATE library_folders SET project_id = NULL WHERE project_id = ?", (project_id,))
        con.execute("DELETE FROM projects WHERE id = ?", (project_id,))
        con.commit()
        return 200, {"message": "Project deleted"}
    finally:
        con.close()


_PROJECT_COVER_EXTS = (".jpg", ".jpeg", ".png", ".gif", ".webp")
_PROJECT_COVER_TYPES = {".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png",
                        ".gif": "image/gif", ".webp": "image/webp"}
_PROJECT_COVER_EXT_ERROR = "Cover image must be one of ['.gif', '.jpeg', '.jpg', '.png', '.webp']"


def _project_caller_has_perm(caller: dict | None, perm: str) -> bool:
    if not caller or not caller.get("auth_enabled"):
        return True
    if not caller.get("has_user"):
        return True  # legacy API key without an owner reaches all rows
    uid = int(caller.get("user_id") or 0)
    if uid <= 0:
        return False
    con = db_connect()
    try:
        user = _load_user_by_id(con, uid)
    finally:
        con.close()
    return user is not None and _has_permission(user, perm)


def _project_row_scope(caller: dict | None, all_perm: str, own_perm: str) -> tuple[str, int]:
    """'all' / 'own' (with user id) / 'none', matching owned_row_clauses."""
    if not caller or not caller.get("auth_enabled"):
        return "all", 0
    if not caller.get("has_user"):
        return "all", 0
    uid = int(caller.get("user_id") or 0)
    if _project_caller_has_perm(caller, all_perm):
        return "all", uid
    if _project_caller_has_perm(caller, own_perm):
        return "own", uid
    return "none", uid


def _project_visible_archive_names(con: sqlite3.Connection, archive_ids: list[object],
                                   caller: dict | None) -> dict[int, object]:
    ids = sorted({int(i) for i in archive_ids if i})
    if not ids:
        return {}
    mode, uid = _project_row_scope(caller, "archives:read_all", "archives:read_own")
    if mode == "none":
        return {}
    placeholders = ",".join("?" for _ in ids)
    sql = (f"SELECT id, print_name FROM print_archives WHERE deleted_at IS NULL AND id IN ({placeholders})")
    args: list[object] = list(ids)
    if mode == "own":
        sql += " AND created_by_id = ?"
        args.append(uid)
    rows = con.execute(sql, args).fetchall()
    return {int(r["id"]): r["print_name"] for r in rows}


def _project_editable_ids(con: sqlite3.Connection, table: str, ids: list[int], caller: dict | None,
                          all_perm: str, own_perm: str) -> list[int]:
    unique: list[int] = []
    seen: set[int] = set()
    for i in ids:
        if i not in seen:
            seen.add(i)
            unique.append(int(i))
    if not unique:
        return []
    mode, uid = _project_row_scope(caller, all_perm, own_perm)
    if mode == "none":
        return []
    placeholders = ",".join("?" for _ in unique)
    sql = f"SELECT id FROM {table} WHERE id IN ({placeholders})"
    args: list[object] = list(unique)
    if mode == "own":
        sql += " AND created_by_id = ?"
        args.append(uid)
    return [int(r["id"]) for r in con.execute(sql, args).fetchall()]


def _project_bom_row(con: sqlite3.Connection, item_id: int, project_id: int) -> sqlite3.Row | None:
    return con.execute("SELECT * FROM project_bom_items WHERE id = ? AND project_id = ?",
                       (item_id, project_id)).fetchone()


def _project_bom_response(row: sqlite3.Row, visible_names: dict[int, object]) -> dict:
    archive_id = int(row["archive_id"]) if row["archive_id"] is not None else None
    if archive_id is not None and archive_id not in visible_names:
        archive_id = None
    return {
        "id": int(row["id"]),
        "project_id": int(row["project_id"]),
        "name": row["name"],
        "quantity_needed": int(row["quantity_needed"]),
        "quantity_acquired": int(row["quantity_acquired"]),
        "unit_price": row["unit_price"],
        "sourcing_url": row["sourcing_url"],
        "archive_id": archive_id,
        "archive_name": visible_names.get(archive_id) if archive_id is not None else None,
        "stl_filename": row["stl_filename"],
        "remarks": row["remarks"],
        "sort_order": int(row["sort_order"]),
        "is_complete": bool(int(row["quantity_acquired"]) >= int(row["quantity_needed"])),
        "created_at": _iso(row["created_at"]),
        "updated_at": _iso(row["updated_at"]),
    }


def projects_bom_list(project_id: int, caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        rows = con.execute("SELECT * FROM project_bom_items WHERE project_id = ? ORDER BY sort_order, id",
                           (project_id,)).fetchall()
        names = _project_visible_archive_names(con, [r["archive_id"] for r in rows], caller)
        return 200, [_project_bom_response(r, names) for r in rows]
    finally:
        con.close()


def projects_bom_create(project_id: int, payload: object, caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str):
        return 422, {"detail": "Invalid request"}
    quantity_needed = 1
    if "quantity_needed" in payload:
        v = payload["quantity_needed"]
        if not _is_int(v):
            return 422, {"detail": "Invalid request"}
        quantity_needed = int(v)
    unit_price = None
    if "unit_price" in payload and payload["unit_price"] is not None:
        v = payload["unit_price"]
        if isinstance(v, bool) or not isinstance(v, (int, float)):
            return 422, {"detail": "Invalid request"}
        unit_price = float(v)
    strings: dict[str, object] = {"sourcing_url": None, "stl_filename": None, "remarks": None}
    for key in strings:
        if key in payload:
            v = payload[key]
            if v is not None and not isinstance(v, str):
                return 422, {"detail": "Invalid request"}
            strings[key] = v
    archive_id = None
    if "archive_id" in payload and payload["archive_id"] is not None:
        v = payload["archive_id"]
        if not _is_int(v):
            return 422, {"detail": "Invalid request"}
        archive_id = int(v) or None
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        if archive_id is not None:
            names = _project_visible_archive_names(con, [archive_id], caller)
            if archive_id not in names:
                return 400, {"detail": "Archive not found"}
        max_order = int(con.execute(
            "SELECT COALESCE(MAX(sort_order), 0) FROM project_bom_items WHERE project_id = ?",
            (project_id,)).fetchone()[0])
        cur = con.execute(
            "INSERT INTO project_bom_items (project_id, name, quantity_needed, unit_price, sourcing_url, "
            "archive_id, stl_filename, remarks, sort_order) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (project_id, name, quantity_needed, unit_price, strings["sourcing_url"], archive_id,
             strings["stl_filename"], strings["remarks"], max_order + 1))
        con.commit()
        row = _project_bom_row(con, int(cur.lastrowid), project_id)
        names = _project_visible_archive_names(con, [archive_id], caller)
        return 200, _project_bom_response(row, names)
    finally:
        con.close()


def projects_bom_update(project_id: int, item_id: int, payload: object,
                        caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    # Pydantic field validation precedes the row lookup.
    checks: dict[str, object] = {}
    if "name" in payload and payload["name"] is not None:
        if not isinstance(payload["name"], str):
            return 422, {"detail": "Invalid request"}
        checks["name"] = payload["name"]
    for key in ("quantity_needed", "quantity_acquired"):
        if key in payload and payload[key] is not None:
            if not _is_int(payload[key]):
                return 422, {"detail": "Invalid request"}
            checks[key] = int(payload[key])
    if "unit_price" in payload and payload["unit_price"] is not None:
        v = payload["unit_price"]
        if isinstance(v, bool) or not isinstance(v, (int, float)):
            return 422, {"detail": "Invalid request"}
        checks["unit_price"] = float(v)
    for key in ("sourcing_url", "stl_filename", "remarks"):
        if key in payload and payload[key] is not None:
            if not isinstance(payload[key], str):
                return 422, {"detail": "Invalid request"}
            checks[key] = payload[key]
    if "archive_id" in payload and payload["archive_id"] is not None:
        if not _is_int(payload["archive_id"]):
            return 422, {"detail": "Invalid request"}
        checks["archive_id"] = int(payload["archive_id"])
    con = db_connect()
    try:
        row = _project_bom_row(con, item_id, project_id)
        if row is None:
            return 404, {"detail": "BOM item not found"}
        sets: list[str] = []
        args: list[object] = []
        if "name" in checks:
            sets.append("name = ?"); args.append(checks["name"])
        if "quantity_needed" in checks:
            sets.append("quantity_needed = ?"); args.append(checks["quantity_needed"])
        if "quantity_acquired" in checks:
            sets.append("quantity_acquired = ?"); args.append(checks["quantity_acquired"])
        if "unit_price" in checks:
            sets.append("unit_price = ?"); args.append(checks["unit_price"] if checks["unit_price"] != 0 else None)
        for key in ("sourcing_url", "stl_filename", "remarks"):
            if key in checks:
                sets.append(f"{key} = ?"); args.append(checks[key] if checks[key] else None)
        if "archive_id" in checks:
            aid = int(checks["archive_id"])
            if aid != 0:
                names = _project_visible_archive_names(con, [aid], caller)
                if aid not in names:
                    return 400, {"detail": "Archive not found"}
                sets.append("archive_id = ?"); args.append(aid)
            else:
                sets.append("archive_id = NULL")
        if sets:
            sets.append("updated_at = CURRENT_TIMESTAMP")
            con.execute("UPDATE project_bom_items SET " + ", ".join(sets) + " WHERE id = ?",
                        (*args, item_id))
            con.commit()
        fresh = _project_bom_row(con, item_id, project_id)
        names = _project_visible_archive_names(con, [fresh["archive_id"]], caller)
        return 200, _project_bom_response(fresh, names)
    finally:
        con.close()


def projects_bom_delete(project_id: int, item_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _project_bom_row(con, item_id, project_id) is None:
            return 404, {"detail": "BOM item not found"}
        con.execute("DELETE FROM project_bom_items WHERE id = ? AND project_id = ?", (item_id, project_id))
        con.commit()
        return 200, {"status": "success", "message": "BOM item deleted"}
    finally:
        con.close()


def _project_copy_insert(con: sqlite3.Connection, src: sqlite3.Row, new_name: str, is_template: bool,
                         template_source_id: int) -> int:
    cur = con.execute(
        "INSERT INTO projects (name, description, color, status, target_count, target_parts_count, target_sets, "
        "notes, tags, priority, budget, url, is_template, template_source_id) "
        "VALUES (?, ?, ?, 'active', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        (new_name, src["description"], src["color"], src["target_count"], src["target_parts_count"],
         src["target_sets"], src["notes"], src["tags"], src["priority"], src["budget"], src["url"],
         1 if is_template else 0, template_source_id))
    new_id = int(cur.lastrowid)
    for item in con.execute(
            "SELECT name, quantity_needed, unit_price, sourcing_url, stl_filename, remarks, sort_order "
            "FROM project_bom_items WHERE project_id = ? ORDER BY id", (int(src["id"]),)).fetchall():
        con.execute(
            "INSERT INTO project_bom_items (project_id, name, quantity_needed, quantity_acquired, unit_price, "
            "sourcing_url, stl_filename, remarks, sort_order) VALUES (?, ?, ?, 0, ?, ?, ?, ?, ?)",
            (new_id, item["name"], item["quantity_needed"], item["unit_price"], item["sourcing_url"],
             item["stl_filename"], item["remarks"], item["sort_order"]))
    return new_id


def projects_templates_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute(
            f"SELECT {_PROJECT_COLUMNS} FROM projects WHERE is_template = 1 ORDER BY name").fetchall()
        out = []
        for row in rows:
            archive_count = int(con.execute(
                "SELECT COUNT(*) FROM print_archives WHERE project_id = ? AND deleted_at IS NULL",
                (int(row["id"]),)).fetchone()[0])
            out.append({
                "id": int(row["id"]), "name": row["name"], "description": row["description"],
                "color": row["color"], "status": row["status"], "target_count": row["target_count"],
                "target_parts_count": row["target_parts_count"], "target_sets": row["target_sets"],
                "budget": row["budget"], "tags": row["tags"], "due_date": _project_due(row["due_date"]),
                "priority": row["priority"], "created_at": _iso(row["created_at"]),
                "archive_count": archive_count, "total_items": 0, "completed_count": 0, "failed_count": 0,
                "queue_count": 0, "progress_percent": None, "parent_id": None, "child_count": 0,
                "archives": [], "url": row["url"], "cover_image_filename": row["cover_image_filename"],
            })
        return 200, out
    finally:
        con.close()


def projects_from_template(template_id: int, name_arg: str | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        tpl = _project_row(con, template_id)
        if tpl is None:
            return 404, {"detail": "Template not found"}
        if not bool(tpl["is_template"]):
            return 400, {"detail": "Project is not a template"}
        new_name = name_arg if name_arg else tpl["name"].replace(" (Template)", "")
        new_id = _project_copy_insert(con, tpl, new_name, False, int(tpl["id"]))
        con.commit()
        row = _project_row(con, new_id)
        return 200, _project_full_response(con, row)
    finally:
        con.close()


def projects_create_template(project_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        src = _project_row(con, project_id)
        if src is None:
            return 404, {"detail": "Project not found"}
        new_id = _project_copy_insert(con, src, f"{src['name']} (Template)", True, int(src["id"]))
        con.commit()
        row = _project_row(con, new_id)
        return 200, _project_full_response(con, row)
    finally:
        con.close()


def _project_parse_id_list(payload: object, key: str) -> tuple[list[int] | None, tuple[int, object] | None]:
    if not isinstance(payload, dict) or key not in payload or not isinstance(payload[key], list):
        return None, (422, {"detail": "Invalid request"})
    ids: list[int] = []
    for v in payload[key]:
        if not _is_int(v):
            return None, (422, {"detail": "Invalid request"})
        ids.append(int(v))
    return ids, None


def projects_add_archives(project_id: int, payload: object, caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    ids, err = _project_parse_id_list(payload, "archive_ids")
    if err is not None:
        return err
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        editable = _project_editable_ids(con, "print_archives", ids or [], caller,
                                         "archives:update_all", "archives:update_own")
        for aid in editable:
            con.execute("UPDATE print_archives SET project_id = ? WHERE id = ?", (project_id, aid))
        con.commit()
        return 200, {"message": f"Added {len(editable)} archives to project", "count": len(editable)}
    finally:
        con.close()


def projects_remove_archives(project_id: int, payload: object, caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    ids, err = _project_parse_id_list(payload, "archive_ids")
    if err is not None:
        return err
    con = db_connect()
    try:
        editable = _project_editable_ids(con, "print_archives", ids or [], caller,
                                         "archives:update_all", "archives:update_own")
        matched: list[int] = []
        for aid in editable:
            row = con.execute("SELECT project_id FROM print_archives WHERE id = ?", (aid,)).fetchone()
            if row is not None and row["project_id"] is not None and int(row["project_id"]) == project_id:
                matched.append(aid)
        for aid in matched:
            con.execute("UPDATE print_archives SET project_id = NULL WHERE id = ?", (aid,))
        con.commit()
        return 200, {"message": f"Removed {len(matched)} archives from project", "count": len(matched)}
    finally:
        con.close()


def projects_add_queue(project_id: int, payload: object, caller: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    ids, err = _project_parse_id_list(payload, "queue_item_ids")
    if err is not None:
        return err
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        editable = _project_editable_ids(con, "print_queue", ids or [], caller,
                                         "queue:update_all", "queue:update_own")
        for qid in editable:
            con.execute("UPDATE print_queue SET project_id = ? WHERE id = ?", (project_id, qid))
        con.commit()
        return 200, {"message": f"Added {len(editable)} queue items to project", "count": len(editable)}
    finally:
        con.close()


def _project_cover_dir(project_id: int) -> Path:
    return SIM_DATA / "projects" / str(project_id) / "attachments"


def projects_upload_cover(project_id: int, content: bytes, filename: str | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _project_row(con, project_id)
        if row is None:
            return 404, {"detail": "Project not found"}
        original = filename or "cover"
        dot = original.rfind(".")
        ext = original[dot:].lower() if dot >= 0 else ""
        if ext not in _PROJECT_COVER_EXTS:
            return 400, {"detail": _PROJECT_COVER_EXT_ERROR}
        directory = _project_cover_dir(project_id)
        if row["cover_image_filename"]:
            try:
                (directory / str(row["cover_image_filename"])).unlink()
            except OSError:
                pass
        try:
            directory.mkdir(parents=True, exist_ok=True)
            new_name = f"cover_{secrets.token_hex(16)}{ext}"
            (directory / new_name).write_bytes(content)
        except OSError:
            return 500, {"detail": "Failed to save cover image"}
        con.execute("UPDATE projects SET cover_image_filename = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (new_name, project_id))
        con.commit()
        return 200, {"status": "success", "filename": new_name, "size": len(content)}
    finally:
        con.close()


def projects_get_cover(project_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _project_row(con, project_id)
        if row is None:
            return 404, {"detail": "Project not found"}
        fname = row["cover_image_filename"]
        if not fname:
            return 404, {"detail": "No cover image set"}
        path = _project_cover_dir(project_id) / str(fname)
        if not path.is_file():
            con.execute("UPDATE projects SET cover_image_filename = NULL, updated_at = CURRENT_TIMESTAMP "
                        "WHERE id = ?", (project_id,))
            con.commit()
            return 404, {"detail": "Cover image file not found"}
        try:
            data = path.read_bytes()
        except OSError:
            return 404, {"detail": "Cover image file not found"}
        dot = str(fname).rfind(".")
        ext = str(fname)[dot:].lower() if dot >= 0 else ""
        return 200, {"bytes": data, "content_type": _PROJECT_COVER_TYPES.get(ext, "application/octet-stream")}
    finally:
        con.close()


def projects_delete_cover(project_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _project_row(con, project_id)
        if row is None:
            return 404, {"detail": "Project not found"}
        if row["cover_image_filename"]:
            try:
                (_project_cover_dir(project_id) / str(row["cover_image_filename"])).unlink()
            except OSError:
                pass
            con.execute("UPDATE projects SET cover_image_filename = NULL, updated_at = CURRENT_TIMESTAMP "
                        "WHERE id = ?", (project_id,))
            con.commit()
        return 200, {"status": "success"}
    finally:
        con.close()


# ---- project archives/queue lists, file progress, timeline --------------------

def _project_full_actor(caller: dict | None) -> dict:
    if not caller or not caller.get("auth_enabled"):
        return {"auth_enabled": False, "user_id": 0, "archives_mode": "all", "queue_mode": "all"}
    ar_mode, uid = _project_row_scope(caller, "archives:read_all", "archives:read_own")
    q_mode, _ = _project_row_scope(caller, "queue:read_all", "queue:read_own")
    return {"auth_enabled": True, "user_id": uid, "archives_mode": ar_mode, "queue_mode": q_mode}


def projects_archives_list(project_id: int, limit: int, offset: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        mode = (actor or {}).get("archives_mode", "all")
        if mode == "none":
            return 200, []
        sql = ("SELECT * FROM print_archives WHERE project_id = ? AND deleted_at IS NULL")
        args: list[object] = [project_id]
        if mode == "own":
            sql += " AND created_by_id = ?"
            args.append(int((actor or {}).get("user_id") or 0))
        sql += " ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?"
        args.extend([limit, offset])
        rows = con.execute(sql, args).fetchall()
        return 200, [_archive_to_json(r) for r in rows]
    finally:
        con.close()


def projects_queue_list(project_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        mode = (actor or {}).get("queue_mode", "all")
        if mode == "none":
            return 200, []
        sql = "SELECT id FROM print_queue WHERE project_id = ?"
        args: list[object] = [project_id]
        if mode == "own":
            sql += " AND created_by_id = ?"
            args.append(int((actor or {}).get("user_id") or 0))
        sql += " ORDER BY position, id"
        ids = [int(r["id"]) for r in con.execute(sql, args).fetchall()]
    finally:
        con.close()
    out = []
    for qid in ids:
        st, body = queue_get(qid)
        if st == 200:
            out.append(body)
    return 200, out


def projects_file_progress(project_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if _project_row(con, project_id) is None:
            return 404, {"detail": "Project not found"}
        file_rows = con.execute(
            "SELECT f.id, f.file_hash, f.filename FROM library_files f "
            "JOIN library_folders fo ON fo.id = f.folder_id "
            "WHERE fo.project_id = ? AND f.deleted_at IS NULL ORDER BY f.id",
            (project_id,)).fetchall()
        if not file_rows:
            return 200, []
        by_id = {int(r["id"]) for r in file_rows}
        by_hash: dict[str, int] = {}
        by_name: dict[str, int] = {}
        for r in sorted(file_rows, key=lambda x: int(x["id"])):
            fid = int(r["id"])
            if r["file_hash"] and r["file_hash"] not in by_hash:
                by_hash[str(r["file_hash"])] = fid
            if r["filename"] not in by_name:
                by_name[str(r["filename"])] = fid

        def resolve(file_ids, hashes, filename):
            for cid in file_ids:
                if cid is not None and int(cid) in by_id:
                    return int(cid)
            for h in hashes:
                if h and str(h) in by_hash:
                    return by_hash[str(h)]
            if filename and str(filename) in by_name:
                return by_name[str(filename)]
            return None

        counts: dict[int, dict[str, int]] = {}

        def add(fid, **deltas):
            if fid is None:
                return
            entry = counts.setdefault(fid, {"completed_count": 0, "failed_count": 0,
                                            "rejected_count": 0, "queued_count": 0,
                                            "printing_count": 0})
            for k, v in deltas.items():
                entry[k] += v

        runs = con.execute(
            "SELECT a.library_file_id, a.content_hash, a.filename, "
            "COALESCE(SUM(CASE WHEN e.status = 'completed' AND (e.user_verdict IS NULL OR "
            "e.user_verdict != 'reject') THEN 1 ELSE 0 END), 0) AS completed, "
            "COALESCE(SUM(CASE WHEN e.status IN ('failed','aborted','cancelled','stopped') THEN 1 ELSE 0 END), 0) "
            "AS failed, "
            "COALESCE(SUM(CASE WHEN e.status = 'completed' AND e.user_verdict = 'reject' THEN 1 ELSE 0 END), 0) "
            "AS rejected "
            "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
            "WHERE a.project_id = ? AND a.deleted_at IS NULL "
            "AND (e.status = 'completed' OR e.status IN ('failed','aborted','cancelled','stopped')) "
            "GROUP BY a.library_file_id, a.content_hash, a.filename", (project_id,)).fetchall()
        for r in runs:
            add(resolve([r["library_file_id"]], [r["content_hash"]], r["filename"]),
                completed_count=int(r["completed"]), failed_count=int(r["failed"]),
                rejected_count=int(r["rejected"]))
        qmode = (actor or {}).get("queue_mode", "all")
        if qmode != "none":
            placeholders = ",".join("?" for _ in file_rows)
            sql = (
                "SELECT q.library_file_id AS item_file_id, lf.file_hash AS item_hash, "
                "lf.filename AS item_filename, a.library_file_id AS archive_file_id, "
                "a.content_hash AS archive_hash, a.filename AS archive_filename, "
                "COALESCE(SUM(CASE WHEN q.status = 'pending' THEN 1 ELSE 0 END), 0) AS queued, "
                "COALESCE(SUM(CASE WHEN q.status = 'printing' THEN 1 ELSE 0 END), 0) AS printing "
                "FROM print_queue q "
                "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
                "LEFT JOIN print_archives a ON a.id = q.archive_id "
                "WHERE q.status IN ('pending', 'printing') "
                "AND (q.project_id = ? OR q.library_file_id IN (" + placeholders + "))")
            args: list[object] = [project_id, *by_id]
            if qmode == "own":
                sql += " AND q.created_by_id = ?"
                args.append(int((actor or {}).get("user_id") or 0))
            sql += (" GROUP BY q.library_file_id, lf.file_hash, lf.filename, a.library_file_id, "
                    "a.content_hash, a.filename")
            for r in con.execute(sql, args).fetchall():
                add(resolve([r["item_file_id"], r["archive_file_id"]],
                            [r["item_hash"], r["archive_hash"]],
                            r["item_filename"] or r["archive_filename"]),
                    queued_count=int(r["queued"]), printing_count=int(r["printing"]))
        out = []
        for fid in sorted(counts):
            entry = counts[fid]
            if any(entry.values()):
                out.append({"file_id": fid, **entry})
        return 200, out
    finally:
        con.close()


def _project_queue_item_name(con: sqlite3.Connection, item: sqlite3.Row) -> str | None:
    if item["archive_id"]:
        a = con.execute("SELECT print_name, filename, deleted_at FROM print_archives WHERE id = ?",
                        (item["archive_id"],)).fetchone()
        if a is not None and a["deleted_at"] is None:
            name = a["print_name"] or a["filename"]
            if name:
                return str(name)
    if item["library_file_id"]:
        lf = con.execute("SELECT filename, file_metadata FROM library_files WHERE id = ?",
                         (item["library_file_id"],)).fetchone()
        if lf is not None:
            meta = None
            if lf["file_metadata"]:
                try:
                    meta = json.loads(str(lf["file_metadata"]))
                except (json.JSONDecodeError, TypeError):
                    meta = None
            if isinstance(meta, dict) and meta.get("print_name"):
                return str(meta["print_name"])
            return str(lf["filename"])
    v = con.execute(
        "SELECT lf.filename FROM print_queue_variants v JOIN library_files lf ON lf.id = v.library_file_id "
        "WHERE v.queue_item_id = ? ORDER BY v.position, v.id LIMIT 1", (item["id"],)).fetchone()
    if v is not None:
        return str(v["filename"])
    return None


def projects_timeline(project_id: int, limit: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        project = _project_row(con, project_id)
        if project is None:
            return 404, {"detail": "Project not found"}
        events: list[tuple[str, dict]] = []
        created_raw = str(project["created_at"] or "")
        events.append((created_raw, {
            "event_type": "project_created", "timestamp": _iso(project["created_at"]),
            "title": "Project created",
            "description": f"Project '{project['name']}' was created", "metadata": None}))
        amode = (actor or {}).get("archives_mode", "all")
        if amode != "none":
            run_sql = (
                "SELECT e.archive_id, e.print_name, e.status, e.completed_at, e.created_at, "
                "e.duration_seconds, e.filament_used_grams, a.print_name AS archive_name "
                "FROM print_log_entries e JOIN print_archives a ON a.id = e.archive_id "
                "WHERE a.project_id = ? AND a.deleted_at IS NULL AND e.status IN ('completed', 'failed') "
                "AND (e.user_verdict IS NULL OR e.user_verdict != 'reject')")
            run_args: list[object] = [project_id]
            if amode == "own":
                run_sql += " AND a.created_by_id = ?"
                run_args.append(int((actor or {}).get("user_id") or 0))
            run_sql += " ORDER BY COALESCE(e.completed_at, e.created_at) DESC, e.id DESC LIMIT ?"
            run_args.append(limit)
            for r in con.execute(run_sql, run_args).fetchall():
                when = r["completed_at"] or r["created_at"]
                name = r["print_name"] or r["archive_name"]
                if r["status"] == "completed":
                    events.append((str(when or ""), {
                        "event_type": "print_completed", "timestamp": _iso(when),
                        "title": "Print completed", "description": name,
                        "metadata": {"archive_id": int(r["archive_id"]),
                                     "print_time_hours": round(float(r["duration_seconds"] or 0) / 3600, 2),
                                     "filament_grams": round(float(r["filament_used_grams"] or 0), 1)}}))
                else:
                    events.append((str(when or ""), {
                        "event_type": "print_failed", "timestamp": _iso(when),
                        "title": "Print failed", "description": name,
                        "metadata": {"archive_id": int(r["archive_id"])}}))
            legacy_sql = (
                "SELECT a.id, a.print_name, a.status, a.completed_at, a.created_at, a.print_time_seconds, "
                "a.filament_used_grams FROM print_archives a "
                "WHERE a.project_id = ? AND a.deleted_at IS NULL "
                "AND NOT EXISTS (SELECT 1 FROM print_log_entries e WHERE e.archive_id = a.id)")
            legacy_args: list[object] = [project_id]
            if amode == "own":
                legacy_sql += " AND a.created_by_id = ?"
                legacy_args.append(int((actor or {}).get("user_id") or 0))
            legacy_sql += " ORDER BY a.created_at DESC LIMIT ?"
            legacy_args.append(limit)
            for r in con.execute(legacy_sql, legacy_args).fetchall():
                when = r["completed_at"] or r["created_at"]
                if r["status"] == "completed":
                    events.append((str(when or ""), {
                        "event_type": "print_completed", "timestamp": _iso(when),
                        "title": "Print completed", "description": r["print_name"],
                        "metadata": {"archive_id": int(r["id"]),
                                     "print_time_hours": round(float(r["print_time_seconds"] or 0) / 3600, 2),
                                     "filament_grams": round(float(r["filament_used_grams"] or 0), 1)}}))
                elif r["status"] == "failed":
                    events.append((str(when or ""), {
                        "event_type": "print_failed", "timestamp": _iso(when),
                        "title": "Print failed", "description": r["print_name"],
                        "metadata": {"archive_id": int(r["id"])}}))
        qmode = (actor or {}).get("queue_mode", "all")
        if qmode != "none":
            q_sql = ("SELECT id, archive_id, library_file_id, status, started_at, created_at "
                     "FROM print_queue WHERE project_id = ?")
            q_args: list[object] = [project_id]
            if qmode == "own":
                q_sql += " AND created_by_id = ?"
                q_args.append(int((actor or {}).get("user_id") or 0))
            q_sql += " ORDER BY created_at DESC, id DESC LIMIT ?"
            q_args.append(limit)
            for r in con.execute(q_sql, q_args).fetchall():
                name = _project_queue_item_name(con, r)
                if r["status"] == "printing":
                    when = r["started_at"] or r["created_at"]
                    events.append((str(when or ""), {
                        "event_type": "print_started", "timestamp": _iso(when),
                        "title": "Print started", "description": name,
                        "metadata": {"queue_item_id": int(r["id"])}}))
                elif r["status"] == "pending":
                    when = r["created_at"]
                    events.append((str(when or ""), {
                        "event_type": "queued", "timestamp": _iso(when),
                        "title": "Added to queue", "description": name,
                        "metadata": {"queue_item_id": int(r["id"])}}))
        events.sort(key=lambda item: item[0], reverse=True)
        sliced = events[:limit] if limit >= 0 else events[:limit]
        return 200, [e[1] for e in sliced]
    finally:
        con.close()

def _lib_find_writable_folder(con: sqlite3.Connection, name: str, parent_id: int | None,
                                  actor: dict | None) -> int | None:
    if parent_id is None:
        rows = con.execute(
            f"SELECT {_FOLDER_COLUMNS} FROM library_folders WHERE name = ? AND parent_id IS NULL ORDER BY id",
            (name,)).fetchall()
    else:
        rows = con.execute(
            f"SELECT {_FOLDER_COLUMNS} FROM library_folders WHERE name = ? AND parent_id = ? ORDER BY id",
            (name, parent_id)).fetchall()
    for row in rows:
        if _folder_can_write(row, actor):
            return int(row["id"])
    return None


def _lib_create_folder_row(con: sqlite3.Connection, name: str, parent_id: int | None,
                           actor: dict | None) -> int:
    uid = _lib_uid(actor)
    shared = 1 if (actor is None or uid <= 0) else 0
    cur = con.execute(
        "INSERT INTO library_folders (name, parent_id, created_by_id, shared) VALUES (?, ?, ?, ?)",
        (name, parent_id, uid if uid > 0 else None, shared))
    con.commit()
    return int(cur.lastrowid)


def library_extract_zip(content: bytes, filename: str, folder_id: int | None, preserve_structure: bool,
                        create_folder_from_zip: bool, generate_stl_thumbnails: bool, clears_plate: bool,
                        actor: dict | None) -> tuple[int, object]:
    del generate_stl_thumbnails  # STL rendering stays host-only on the P4
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    base_name = (filename or "").replace("\\", "/").rsplit("/", 1)[-1]
    if not base_name.lower().endswith(".zip"):
        return 400, {"detail": "Only ZIP files are supported"}
    con = db_connect()
    try:
        if folder_id is not None:
            check = _writable_check(con, folder_id, actor)
            if check is not None:
                return check
            flags = con.execute(
                "SELECT is_external, external_readonly FROM library_folders WHERE id = ?",
                (folder_id,)).fetchone()
            if flags is not None and flags["is_external"]:
                if flags["external_readonly"]:
                    return 403, {"detail": "Cannot extract ZIP to a read-only external folder"}
                return 400, {"detail": "Cannot extract ZIP directly into an external folder. "
                                       "Extract the ZIP on the external mount and run 'Scan External Folder' instead."}
    finally:
        con.close()
    try:
        zf = zipfile.ZipFile(io.BytesIO(content))
    except zipfile.BadZipFile:
        return 400, {"detail": "Invalid or corrupted ZIP file"}
    except Exception as exc:  # noqa: BLE001
        return 500, {"detail": f"ZIP extraction failed: {exc}"}
    files: list[dict] = []
    errors: list[dict] = []
    folders_created = 0
    folder_cache: dict[str, int] = {}
    try:
        zip_folder_id: int | None = folder_id
        if create_folder_from_zip and base_name:
            zip_folder_name = base_name[:-4]
            con = db_connect()
            try:
                existing = _lib_find_writable_folder(con, zip_folder_name, folder_id, actor)
                if existing is not None:
                    zip_folder_id = existing
                else:
                    zip_folder_id = _lib_create_folder_row(con, zip_folder_name, folder_id, actor)
                    folders_created += 1
            finally:
                con.close()
        file_list = [
            name for name in zf.namelist()
            if not name.endswith("/")
            and not name.startswith("__MACOSX")
            and not name.rsplit("/", 1)[-1].startswith(".")
        ]
        for zip_path in file_list:
            try:
                target_folder_id = zip_folder_id
                if preserve_structure:
                    dir_path = zip_path.rsplit("/", 1)[0] if "/" in zip_path else ""
                    if dir_path:
                        current_parent = zip_folder_id
                        current_path = ""
                        for part in dir_path.split("/"):
                            if not part:
                                continue
                            current_path = f"{current_path}/{part}" if current_path else part
                            if current_path in folder_cache:
                                current_parent = folder_cache[current_path]
                            else:
                                con = db_connect()
                                try:
                                    found = _lib_find_writable_folder(con, part, current_parent, actor)
                                    if found is not None:
                                        current_parent = found
                                    else:
                                        current_parent = _lib_create_folder_row(
                                            con, part, current_parent, actor)
                                        folders_created += 1
                                finally:
                                    con.close()
                                folder_cache[current_path] = current_parent
                        target_folder_id = current_parent
                file_name = zip_path.rsplit("/", 1)[-1]
                data = zf.read(zip_path)
                st, body = library_file_create(data, file_name, clears_plate, target_folder_id, actor)
                if st == 200 and isinstance(body, dict):
                    files.append({"filename": file_name, "file_id": int(body["id"]),
                                  "folder_id": target_folder_id})
                else:
                    detail = body.get("detail", "Extraction failed") if isinstance(body, dict) else "Extraction failed"
                    errors.append({"filename": file_name, "error": str(detail)})
            except Exception as exc:  # noqa: BLE001
                errors.append({"filename": zip_path.rsplit("/", 1)[-1], "error": str(exc)})
    finally:
        try:
            zf.close()
        except Exception:
            pass
    return 200, {"extracted": len(files), "folders_created": folders_created,
                 "files": files, "errors": errors}


def library_file_update(file_id: int, payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        can_modify_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        if not can_modify_all and not _lib_actor_owns(actor, row["created_by_id"]):
            return 403, {"detail": "You can only update your own files"}
        data = dict(row)
        if "filename" in payload and payload["filename"] is not None:
            value = payload["filename"]
            if not isinstance(value, str) or not value or len(value) > 255:
                return 422, {"detail": "Invalid request"}
            good, reason = _lib_valid_filename(value)
            if not good:
                return 400, {"detail": reason}
            data["filename"] = value
        if "folder_id" in payload and payload["folder_id"] is not None:
            if not _q_is_int(payload["folder_id"]):
                return 422, {"detail": "Invalid request"}
            v = int(payload["folder_id"])
            if v <= 0:
                data["folder_id"] = None
            else:
                check = _writable_check(con, v, actor)
                if check is not None:
                    return check
                data["folder_id"] = v
        if "project_id" in payload and payload["project_id"] is not None:
            if not _q_is_int(payload["project_id"]):
                return 422, {"detail": "Invalid request"}
            if int(payload["project_id"]) != 0:
                return 404, {"detail": "Project not found"}
        if "notes" in payload and payload["notes"] is not None:
            value = payload["notes"]
            if not isinstance(value, str) or len(value) > 100000:
                return 422, {"detail": "Invalid request"}
            data["notes"] = value or None
        if "external_url" in payload and payload["external_url"] is not None:
            value = payload["external_url"]
            if not isinstance(value, str) or len(value) > 500:
                return 422, {"detail": "Invalid request"}
            value = value.strip()
            if value and not (value.lower().startswith("http://") or value.lower().startswith("https://")):
                return 422, {"detail": "Invalid request"}
            data["external_url"] = value or None
        if "clears_plate" in payload and payload["clears_plate"] is not None:
            if not isinstance(payload["clears_plate"], bool):
                return 422, {"detail": "Invalid request"}
            value = payload["clears_plate"]
            if value and not row["clears_plate"] and actor and actor.get("auth_enabled") \
                    and not actor.get("clear_plate"):
                return 403, {"detail": "Setting clears_plate requires printers:clear_plate"}
            data["clears_plate"] = 1 if value else 0
        con.execute(
            "UPDATE library_files SET folder_id = ?, filename = ?, notes = ?, external_url = ?, clears_plate = ?, "
            "updated_at = CURRENT_TIMESTAMP WHERE id = ?",
            (data["folder_id"], data["filename"], data["notes"], data["external_url"], data["clears_plate"], file_id))
        con.commit()
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        return 200, _lib_to_json_full(con, row)
    finally:
        con.close()


def library_file_delete(file_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        can_modify_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("delete_all"))
        if not can_modify_all and not _lib_actor_owns(actor, row["created_by_id"]):
            return 403, {"detail": "You can only delete your own files"}
        con.execute("UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP "
                    "WHERE id = ?", (file_id,))
        con.commit()
        return 200, {"status": "success", "message": "File moved to trash", "trashed": True}
    finally:
        con.close()


def library_file_read(file_id: int, thumbnail: bool = False) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _lib_row(con, file_id)
        if row is None:
            return 404, {"detail": "File not found"}
        rel = row["thumbnail_path"] if thumbnail else row["file_path"]
        filename = "thumbnail.png" if thumbnail else row["filename"]
    finally:
        con.close()
    if not rel:
        return 404, {"detail": "Thumbnail not found"}
    try:
        data = (SIM_DATA / rel).read_bytes()
    except OSError:
        return 404, {"detail": "Thumbnail not found" if thumbnail else "File not found on disk"}
    return 200, {"bytes": data, "filename": filename,
                 "content_type": "image/png" if thumbnail else "application/octet-stream"}


# ---- Phase 2c: library trash + admin purge (mirrors components/bam_library) --


def _release_file_queue_refs(con: sqlite3.Connection, file_id: int, filename: str) -> None:
    """Pending/skipped queue rows on a hard-deleted file are cancelled (with the
    file name in error_message); every remaining row loses the library link."""
    msg = f"'{filename}' was deleted from the library"
    con.execute(
        "UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP, error_message = ? "
        "WHERE library_file_id = ? AND archive_id IS NULL AND status IN ('pending', 'skipped')",
        (msg, file_id))
    con.execute("UPDATE print_queue SET library_file_id = NULL WHERE library_file_id = ?", (file_id,))


def _trash_can_all(actor: dict | None) -> bool:
    return actor is None or not actor.get("auth_enabled") or bool(actor.get("delete_all"))


def _trash_allowed(actor: dict | None, row: sqlite3.Row) -> bool:
    if _trash_can_all(actor):
        return True
    uid = _lib_uid(actor)
    return uid > 0 and row["created_by_id"] is not None and row["created_by_id"] == uid


def _trash_int_setting(con: sqlite3.Connection, key: str, default: int, low: int, high: int) -> int:
    raw = _setting_get(con, key)
    if raw is None:
        return default
    try:
        return max(low, min(high, int(raw)))
    except (TypeError, ValueError):
        return default


def _trash_row(con: sqlite3.Connection, file_id: int) -> sqlite3.Row | None:
    return con.execute(
        "SELECT id, filename, file_path, thumbnail_path, file_size, folder_id, created_by_id, deleted_at "
        "FROM library_files WHERE id = ? AND deleted_at IS NOT NULL", (file_id,)).fetchone()


def _hard_delete_row(con: sqlite3.Connection, row: sqlite3.Row) -> None:
    for rel in (row["file_path"], row["thumbnail_path"]):
        if rel:
            try:
                (SIM_DATA / rel).unlink()
            except OSError:
                pass
    _release_file_queue_refs(con, int(row["id"]), row["filename"])
    con.execute("DELETE FROM library_file_tags WHERE file_id = ?", (row["id"],))
    con.execute("DELETE FROM library_files WHERE id = ?", (row["id"],))


def library_trash_list(actor: dict | None, limit: int, offset: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if limit < 1 or limit > 500 or offset < 0:
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        can_all = _trash_can_all(actor)
        scope_sql = "" if can_all else " AND f.created_by_id = ?"
        scope_args: list[object] = [] if can_all else [_lib_uid(actor)]
        retention = _trash_int_setting(con, "library_trash_retention_days", 30, 1, 365)
        total = int(con.execute(
            f"SELECT COUNT(*) FROM library_files f WHERE f.deleted_at IS NOT NULL{scope_sql}",
            scope_args).fetchone()[0])
        rows = con.execute(
            "SELECT f.id, f.filename, f.file_size, f.thumbnail_path, f.folder_id, fo.name AS folder_name, "
            "f.created_by_id, u.username, f.deleted_at FROM library_files f "
            "LEFT JOIN library_folders fo ON fo.id = f.folder_id LEFT JOIN users u ON u.id = f.created_by_id "
            f"WHERE f.deleted_at IS NOT NULL{scope_sql} ORDER BY f.deleted_at DESC, f.id DESC LIMIT ? OFFSET ?",
            [*scope_args, limit, offset]).fetchall()
        items = []
        for r in rows:
            deleted = r["deleted_at"]
            base = _parse_dt_input(str(deleted)) if isinstance(deleted, str) else None
            auto_purge = None
            if base:
                epoch = calendar.timegm(time.strptime(base, "%Y-%m-%d %H:%M:%S")) + retention * 86400
                auto_purge = _iso(time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(epoch)))
            items.append({
                "id": int(r["id"]), "filename": r["filename"], "file_size": int(r["file_size"]),
                "thumbnail_path": r["thumbnail_path"],
                "folder_id": int(r["folder_id"]) if r["folder_id"] is not None else None,
                "folder_name": r["folder_name"] if r["folder_id"] is not None else None,
                "created_by_id": int(r["created_by_id"]) if r["created_by_id"] is not None else None,
                "created_by_username": r["username"], "deleted_at": _iso(deleted),
                "auto_purge_at": auto_purge,
            })
        return 200, {"items": items, "total": total, "retention_days": retention}
    finally:
        con.close()


def library_trash_restore(file_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _trash_row(con, file_id)
        if row is None:
            return 404, {"detail": "Trashed file not found"}
        if not _trash_allowed(actor, row):
            return 403, {"detail": "You can only manage your own trashed files"}
        con.execute("UPDATE library_files SET deleted_at = NULL, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (file_id,))
        con.commit()
        return 200, {"status": "success", "id": file_id}
    finally:
        con.close()


def library_trash_hard_delete(file_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _trash_row(con, file_id)
        if row is None:
            return 404, {"detail": "Trashed file not found"}
        if not _trash_allowed(actor, row):
            return 403, {"detail": "You can only manage your own trashed files"}
        _hard_delete_row(con, row)
        con.commit()
        return 200, {"status": "success"}
    finally:
        con.close()


def library_trash_empty(actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        can_all = _trash_can_all(actor)
        sql = ("SELECT id, filename, file_path, thumbnail_path, created_by_id FROM library_files "
               "WHERE deleted_at IS NOT NULL")
        args: list[object] = []
        if not can_all:
            sql += " AND created_by_id = ?"
            args.append(_lib_uid(actor))
        sql += " ORDER BY deleted_at, id"
        rows = con.execute(sql, args).fetchall()
        for r in rows:
            _hard_delete_row(con, r)
        con.commit()
        return 200, {"deleted": len(rows)}
    finally:
        con.close()


def library_trash_settings() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        out = {
            "retention_days": _trash_int_setting(con, "library_trash_retention_days", 30, 1, 365),
            "auto_purge_enabled": _setting_bool(con, "library_auto_purge_enabled", False),
            "auto_purge_days": _trash_int_setting(con, "library_auto_purge_days", 90, 7, 3650),
            "auto_purge_include_never_printed": _setting_bool(con, "library_auto_purge_include_never_printed", True),
        }
        return 200, out
    finally:
        con.close()


def library_trash_settings_put(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    retention = payload.get("retention_days")
    if not _q_is_int(retention) or not (1 <= int(retention) <= 365):
        return 422, {"detail": "Invalid request"}
    enabled = payload.get("auto_purge_enabled", False)
    if not isinstance(enabled, bool):
        return 422, {"detail": "Invalid request"}
    days = payload.get("auto_purge_days", 90)
    if not _q_is_int(days) or not (7 <= int(days) <= 3650):
        return 422, {"detail": "Invalid request"}
    include_never = payload.get("auto_purge_include_never_printed", True)
    if not isinstance(include_never, bool):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        _set_setting(con, "library_trash_retention_days", str(int(retention)))
        _set_setting(con, "library_auto_purge_enabled", "true" if enabled else "false")
        _set_setting(con, "library_auto_purge_days", str(int(days)))
        _set_setting(con, "library_auto_purge_include_never_printed", "true" if include_never else "false")
        con.commit()
    finally:
        con.close()
    return 200, {"retention_days": int(retention), "auto_purge_enabled": enabled,
                 "auto_purge_days": int(days), "auto_purge_include_never_printed": include_never}


def _purge_clause(include_never: bool) -> tuple[str, list[str]]:
    clause = ("deleted_at IS NULL AND is_external = 0 AND ((last_printed_at IS NOT NULL AND "
              "last_printed_at < datetime('now', ?))")
    args = ["modifier"]
    if include_never:
        clause += " OR (last_printed_at IS NULL AND created_at < datetime('now', ?))"
        args.append("modifier")
    clause += ")"
    return clause, args


def library_purge_preview(older_than_days: int, include_never: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if older_than_days < 1 or older_than_days > 3650:
        return 422, {"detail": "Invalid request"}
    modifier = f"-{older_than_days} days"
    clause, clause_args = _purge_clause(include_never)
    args = [modifier for _ in clause_args]
    con = db_connect()
    try:
        count, total = con.execute(
            f"SELECT COUNT(*), COALESCE(SUM(file_size), 0) FROM library_files WHERE {clause}", args).fetchone()
        samples = [r[0] for r in con.execute(
            f"SELECT filename FROM library_files WHERE {clause} ORDER BY created_at, id LIMIT 5", args).fetchall()]
        return 200, {"count": int(count or 0), "total_bytes": int(total or 0), "sample_filenames": samples,
                     "older_than_days": older_than_days, "include_never_printed": include_never}
    finally:
        con.close()


def library_purge_execute(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    days = payload.get("older_than_days")
    if not _q_is_int(days) or not (1 <= int(days) <= 3650):
        return 422, {"detail": "Invalid request"}
    include_never = payload.get("include_never_printed", True)
    if not isinstance(include_never, bool):
        return 422, {"detail": "Invalid request"}
    modifier = f"-{int(days)} days"
    clause, clause_args = _purge_clause(include_never)
    args = [modifier for _ in clause_args]
    con = db_connect()
    try:
        cur = con.execute(f"UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP WHERE {clause}", args)
        con.commit()
        return 200, {"moved_to_trash": int(cur.rowcount or 0)}
    finally:
        con.close()


# ---- Phase 2c: library tags (mirrors components/bam_library) -----------------


def _tag_name_from_body(payload: object) -> str | None:
    if not isinstance(payload, dict):
        return None
    name = payload.get("name")
    if not isinstance(name, str) or not name or len(name) > 64:
        return None
    trimmed = name.strip()
    return trimmed or None


def _tag_to_json(row: sqlite3.Row) -> dict:
    return {"id": int(row["id"]), "name": row["name"], "file_count": int(row["file_count"] or 0),
            "created_at": _iso(row["created_at"]), "updated_at": _iso(row["updated_at"])}


def library_tags_list(actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        own_only = actor is not None and actor.get("auth_enabled") and not actor.get("read_all")
        uid = _lib_uid(actor)
        sql = ("SELECT t.id, t.name, (SELECT COUNT(DISTINCT f.id) FROM library_file_tags ft "
               "JOIN library_files f ON f.id = ft.file_id WHERE ft.tag_id = t.id AND f.deleted_at IS NULL")
        args: list[object] = []
        if own_only:
            sql += " AND f.created_by_id = ?"
            args.append(uid)
        sql += ") AS file_count, t.created_at, t.updated_at FROM library_tags t ORDER BY lower(t.name), t.id"
        return 200, [_tag_to_json(r) for r in con.execute(sql, args).fetchall()]
    finally:
        con.close()


def library_tag_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    name = _tag_name_from_body(payload)
    if name is None:
        return 422, {"detail": "Invalid request"}
    key = name.strip().lower()
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM library_tags WHERE name_key = ?", (key,)).fetchone() is not None:
            return 409, {"detail": "Tag with this name already exists"}
        cur = con.execute("INSERT INTO library_tags (name, name_key) VALUES (?, ?)", (name, key))
        con.commit()
        row = con.execute("SELECT id, name, 0 AS file_count, created_at, updated_at FROM library_tags WHERE id = ?",
                          (int(cur.lastrowid),)).fetchone()
        return 201, _tag_to_json(row)
    finally:
        con.close()


def library_tag_update(tag_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    name = _tag_name_from_body(payload)
    if name is None:
        return 422, {"detail": "Invalid request"}
    key = name.strip().lower()
    con = db_connect()
    try:
        row = con.execute("SELECT name_key FROM library_tags WHERE id = ?", (tag_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Tag not found"}
        if key != row["name_key"]:
            dup = con.execute("SELECT 1 FROM library_tags WHERE name_key = ? AND id <> ?",
                              (key, tag_id)).fetchone()
            if dup is not None:
                return 409, {"detail": "Tag with this name already exists"}
        con.execute("UPDATE library_tags SET name = ?, name_key = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (name, key, tag_id))
        con.commit()
        out = con.execute(
            "SELECT t.id, t.name, (SELECT COUNT(*) FROM library_file_tags ft WHERE ft.tag_id = t.id) AS file_count, "
            "t.created_at, t.updated_at FROM library_tags t WHERE t.id = ?", (tag_id,)).fetchone()
        return 200, _tag_to_json(out)
    finally:
        con.close()


def library_tag_delete(tag_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM library_tags WHERE id = ?", (tag_id,)).fetchone() is None:
            return 404, {"detail": "Tag not found"}
        con.execute("DELETE FROM library_file_tags WHERE tag_id = ?", (tag_id,))
        con.execute("DELETE FROM library_tags WHERE id = ?", (tag_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def library_tags_bulk_assign(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    files = payload.get("file_ids")
    if not isinstance(files, list) or len(files) < 1 or not all(_q_is_int(v) for v in files):
        return 422, {"detail": "Invalid request"}
    tags_in = payload.get("tag_ids", [])
    if tags_in is None:
        tags_in = []
    if not isinstance(tags_in, list) or not all(_q_is_int(v) for v in tags_in):
        return 422, {"detail": "Invalid request"}
    action = payload.get("action", "add")
    if action is None:
        action = "add"
    if not isinstance(action, str) or action not in ("add", "remove", "replace"):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        uid = _lib_uid(actor)
        file_ids = [int(v) for v in files]
        marks = ",".join("?" * len(file_ids))
        sql = f"SELECT id FROM library_files WHERE deleted_at IS NULL AND id IN ({marks})"
        args: list[object] = list(file_ids)
        if not can_all:
            sql += " AND created_by_id = ?"
            args.append(uid)
        scope = [int(r["id"]) for r in con.execute(sql, args).fetchall()]
        if not scope:
            return 200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}
        tag_ids_in = sorted({int(v) for v in tags_in})
        valid_tags: list[int] = []
        if tag_ids_in:
            tmarks = ",".join("?" * len(tag_ids_in))
            valid_tags = [int(r["id"]) for r in con.execute(
                f"SELECT id FROM library_tags WHERE id IN ({tmarks}) ORDER BY id", tag_ids_in).fetchall()]
        added = 0
        removed = 0
        files_updated = 0
        if action == "add":
            if valid_tags:
                files_updated = len(scope)
                for fid in scope:
                    for tid in valid_tags:
                        cur = con.execute("INSERT OR IGNORE INTO library_file_tags (file_id, tag_id) VALUES (?, ?)",
                                          (fid, tid))
                        if cur.rowcount and cur.rowcount > 0:
                            added += cur.rowcount
        elif action == "remove":
            if valid_tags:
                files_updated = len(scope)
                for fid in scope:
                    for tid in valid_tags:
                        cur = con.execute("DELETE FROM library_file_tags WHERE file_id = ? AND tag_id = ?",
                                          (fid, tid))
                        if cur.rowcount and cur.rowcount > 0:
                            removed += cur.rowcount
        else:
            files_updated = len(scope)
            for fid in scope:
                cur = con.execute("DELETE FROM library_file_tags WHERE file_id = ?", (fid,))
                if cur.rowcount and cur.rowcount > 0:
                    removed += cur.rowcount
                for tid in valid_tags:
                    cur = con.execute("INSERT OR IGNORE INTO library_file_tags (file_id, tag_id) VALUES (?, ?)",
                                      (fid, tid))
                    if cur.rowcount and cur.rowcount > 0:
                        added += cur.rowcount
        con.commit()
        return 200, {"files_updated": files_updated, "associations_added": added,
                     "associations_removed": removed}
    finally:
        con.close()


# ---- Phase 2c: library variant groups (mirrors components/bam_library) -----


def _variant_is_sliced(row: sqlite3.Row) -> bool:
    return (row["file_type"] or "3mf") in ("gcode.3mf", "gcode")


def _variant_resolve_model(row: sqlite3.Row, explicit: str | None = None) -> str:
    if explicit:
        raw: object = explicit
    elif row["variant_target_model"]:
        raw = row["variant_target_model"]
    else:
        meta = _lib_parse_meta(row)
        raw = (meta or {}).get("sliced_for_model")
    return _queue_normalize_model(raw)


def _variant_shown(row: sqlite3.Row, actor: dict | None, see_all: bool) -> str:
    if see_all or actor is None or not actor.get("auth_enabled"):
        return row["filename"]
    uid = _lib_uid(actor)
    if uid > 0 and row["created_by_id"] is not None and int(row["created_by_id"]) == uid:
        return row["filename"]
    return "another file"


def _variant_load_file(con: sqlite3.Connection, file_id: int, actor: dict | None, can_all: bool):
    row = _lib_row(con, file_id)
    if row is None:
        return None
    if actor is not None and actor.get("auth_enabled") and not can_all:
        uid = _lib_uid(actor)
        if uid <= 0 or row["created_by_id"] is None or int(row["created_by_id"]) != uid:
            return None
    return row


def _variant_fetch_group(con: sqlite3.Connection, group_id: int) -> sqlite3.Row | None:
    return con.execute("SELECT id, name, created_by_id FROM file_variant_groups WHERE id = ?", (group_id,)).fetchone()


def _variant_load_members(con: sqlite3.Connection, group_id: int, actor: dict | None,
                          see_all: bool) -> list[sqlite3.Row]:
    own_only = actor is not None and actor.get("auth_enabled") and not see_all
    uid = _lib_uid(actor)
    if own_only and uid <= 0:
        return []
    sql = (f"SELECT {_LIB_COLUMNS}, u.username AS u_username, fo.name AS folder_name FROM library_files f "
           "LEFT JOIN users u ON u.id = f.created_by_id LEFT JOIN library_folders fo ON fo.id = f.folder_id "
           "WHERE f.deleted_at IS NULL AND f.variant_group_id = ?")
    args: list[object] = [group_id]
    if own_only:
        sql += " AND f.created_by_id = ?"
        args.append(uid)
    sql += " ORDER BY f.variant_position, f.id"
    return con.execute(sql, args).fetchall()


def _variant_name_visible(con: sqlite3.Connection, group: sqlite3.Row, actor: dict | None,
                          see_all: bool) -> str | None:
    if see_all or actor is None or not actor.get("auth_enabled"):
        return group["name"]
    uid = _lib_uid(actor)
    if uid <= 0:
        return None
    if group["created_by_id"] is not None and int(group["created_by_id"]) == uid:
        return group["name"]
    hit = con.execute(
        "SELECT 1 FROM library_files WHERE variant_group_id = ? AND deleted_at IS NULL AND created_by_id = ? "
        "AND filename = ? LIMIT 1", (group["id"], uid, group["name"])).fetchone()
    return group["name"] if hit is not None else None


def _variant_group_response(con: sqlite3.Connection, group_id: int, actor: dict | None,
                            require_members: bool = True) -> tuple[int, object]:
    group = _variant_fetch_group(con, group_id)
    if group is None:
        return 404, {"detail": "Variant group not found"}
    see_all = _lib_sees_all(actor)
    members = _variant_load_members(con, group_id, actor, see_all)
    if require_members and not members:
        return 404, {"detail": "Variant group not found"}
    name = _variant_name_visible(con, group, actor, see_all)
    if name is None:
        name = members[0]["filename"] if members else ""
    return 200, {
        "id": int(group["id"]),
        "name": name,
        "members": [{
            "library_file_id": int(f["id"]),
            "filename": f["filename"],
            "target_model": _variant_resolve_model(f),
            "position": int(f["variant_position"] or 0),
            "clears_plate": bool(f["clears_plate"]),
        } for f in members],
    }


def _variant_authorize_change(con: sqlite3.Connection, group_id: int,
                              actor: dict | None) -> tuple[int, object] | None:
    group = _variant_fetch_group(con, group_id)
    if group is None:
        return 404, {"detail": "Variant group not found"}
    can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
    if can_all:
        return None
    visible = _variant_load_members(con, group_id, actor, bool(actor.get("read_all")))
    if not visible:
        return 404, {"detail": "Variant group not found"}
    uid = _lib_uid(actor)
    foreign = con.execute(
        "SELECT 1 FROM library_files WHERE variant_group_id = ? AND deleted_at IS NULL "
        "AND (created_by_id IS NULL OR created_by_id <> ?) LIMIT 1", (group_id, uid)).fetchone()
    if foreign is not None:
        return 403, {"detail": "You may not change this variant group"}
    return None


def _variant_parse_name(payload: dict) -> tuple[bool, str | None]:
    if "name" not in payload or payload["name"] is None:
        return True, None
    value = payload["name"]
    if not isinstance(value, str) or len(value) > 255:
        return False, None
    return True, value


def _variant_parse_member_spec(payload: object) -> tuple[bool, int, str | None]:
    if not isinstance(payload, dict):
        return False, 0, None
    fid = payload.get("library_file_id")
    if not _q_is_int(fid):
        return False, 0, None
    target_model = payload.get("target_model")
    if target_model is not None and (not isinstance(target_model, str) or len(target_model) > 50):
        return False, 0, None
    return True, int(fid), target_model


def library_variant_group_create(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    members = payload.get("members")
    if not isinstance(members, list) or len(members) < 2:
        return 422, {"detail": "Invalid request"}
    specs: list[tuple[int, str | None]] = []
    for m in members:
        ok, fid, target_model = _variant_parse_member_spec(m)
        if not ok:
            return 422, {"detail": "Invalid request"}
        specs.append((fid, target_model))
    ok, name_val = _variant_parse_name(payload)
    if not ok:
        return 422, {"detail": "Invalid request"}
    file_ids = [s[0] for s in specs]
    if len(set(file_ids)) != len(file_ids):
        return 400, {"detail": "The same file cannot appear twice in a variant group"}
    con = db_connect()
    try:
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        see_all = _lib_sees_all(actor)
        files: list[sqlite3.Row] = []
        for fid, _target_model in specs:
            row = _variant_load_file(con, fid, actor, can_all)
            if row is None:
                return 404, {"detail": f"Library file not found: {fid}"}
            files.append(row)
        for f in files:
            if f["variant_group_id"] is not None:
                return 409, {"detail": f"{_variant_shown(f, actor, see_all)} already belongs to a variant group"}
        models: dict[str, str] = {}
        persist: list[tuple[int, str]] = []
        for f, (_fid, target_model) in zip(files, specs):
            shown = _variant_shown(f, actor, see_all)
            if not _variant_is_sliced(f):
                return 400, {"detail": f"{shown} is not a sliced file \u2014 only sliced output can be a print variant"}
            explicit = bool(target_model)
            model = _variant_resolve_model(f, target_model if explicit else None)
            if not model:
                return 400, {"detail": f"{shown} does not say which printer it was sliced for \u2014 set its "
                                      "target model explicitly"}
            if model in models:
                return 400, {"detail": f"{shown} and {models[model]} are both sliced for {model} \u2014 "
                                      "variants must target different printers"}
            models[model] = shown
            if explicit:
                persist.append((int(f["id"]), model))
        if not name_val:
            name = "Variant group"
            for f in files:
                if _variant_shown(f, actor, see_all) == f["filename"]:
                    name = f["filename"]
                    break
        else:
            name = name_val
        cur = con.execute("INSERT INTO file_variant_groups (name, created_by_id) VALUES (?, ?)",
                          (name, _lib_uid(actor) or None))
        gid = int(cur.lastrowid)
        for fid2, model in persist:
            con.execute("UPDATE library_files SET variant_target_model = ? WHERE id = ?", (model, fid2))
        for pos, (fid, _target_model) in enumerate(specs):
            con.execute("UPDATE library_files SET variant_group_id = ?, variant_position = ? WHERE id = ?",
                        (gid, pos, fid))
        con.commit()
        status, body = _variant_group_response(con, gid, actor, require_members=False)
        return (201 if status == 200 else status), body
    finally:
        con.close()


def library_variant_group_by_file(file_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _variant_load_file(con, file_id, actor, _lib_sees_all(actor))
        if row is None:
            return 404, {"detail": "Library file not found"}
        if row["variant_group_id"] is None:
            return 404, {"detail": "File is not part of a variant group"}
        return _variant_group_response(con, int(row["variant_group_id"]), actor, require_members=False)
    finally:
        con.close()


def library_variant_group_get(group_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        return _variant_group_response(con, group_id, actor, require_members=True)
    finally:
        con.close()


def library_variant_group_update(group_id: int, payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    ok, name_val = _variant_parse_name(payload)
    if not ok:
        return 422, {"detail": "Invalid request"}
    has_members = False
    member_ids: list[int] = []
    if "member_file_ids" in payload and payload["member_file_ids"] is not None:
        raw = payload["member_file_ids"]
        if not isinstance(raw, list) or not all(_q_is_int(v) for v in raw):
            return 422, {"detail": "Invalid request"}
        member_ids = [int(v) for v in raw]
        has_members = True
    con = db_connect()
    try:
        denied = _variant_authorize_change(con, group_id, actor)
        if denied is not None:
            return denied
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        if has_members:
            current = {int(r["id"]) for r in con.execute(
                "SELECT id FROM library_files WHERE variant_group_id = ? AND deleted_at IS NULL",
                (group_id,)).fetchall()}
            if set(member_ids) != current:
                return 400, {"detail": "member_file_ids must list exactly the group's current members"}
            loaded: set[int] = set()
            for fid in member_ids:
                if _variant_load_file(con, fid, actor, can_all) is not None:
                    loaded.add(fid)
            if len(loaded) != len(member_ids):
                return 404, {"detail": "Library file not found"}
        if name_val is not None:
            con.execute("UPDATE file_variant_groups SET name = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                        (name_val, group_id))
        if has_members:
            for pos, fid in enumerate(member_ids):
                con.execute("UPDATE library_files SET variant_position = ? WHERE id = ?", (pos, fid))
        con.commit()
        return _variant_group_response(con, group_id, actor, require_members=False)
    finally:
        con.close()


def library_variant_group_add_member(group_id: int, payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    ok, fid, target_model = _variant_parse_member_spec(payload)
    if not ok:
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        denied = _variant_authorize_change(con, group_id, actor)
        if denied is not None:
            return denied
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        see_all = _lib_sees_all(actor)
        row = _variant_load_file(con, fid, actor, can_all)
        if row is None:
            return 404, {"detail": "Library file not found"}
        added = _variant_shown(row, actor, see_all)
        if row["variant_group_id"] is not None and int(row["variant_group_id"]) == group_id:
            return 409, {"detail": f"{added} is already in this group"}
        if row["variant_group_id"] is not None:
            return 409, {"detail": f"{added} already belongs to a variant group"}
        if not _variant_is_sliced(row):
            return 400, {"detail": f"{added} is not a sliced file \u2014 only sliced output can be a print variant"}
        explicit = bool(target_model)
        model = _variant_resolve_model(row, target_model if explicit else None)
        if not model:
            return 400, {"detail": f"{added} does not say which printer it was sliced for \u2014 set its "
                                  "target model explicitly"}
        existing = _variant_load_members(con, group_id, None, True)
        for other in existing:
            if _variant_resolve_model(other) == model:
                return 400, {"detail": f"{added} and {_variant_shown(other, actor, see_all)} are both sliced for "
                                      f"{model} \u2014 variants must target different printers"}
        if explicit:
            con.execute("UPDATE library_files SET variant_target_model = ?, variant_group_id = ?, "
                        "variant_position = ? WHERE id = ?", (model, group_id, len(existing), fid))
        else:
            con.execute("UPDATE library_files SET variant_group_id = ?, variant_position = ? WHERE id = ?",
                        (group_id, len(existing), fid))
        con.commit()
        return _variant_group_response(con, group_id, actor, require_members=False)
    finally:
        con.close()


def library_variant_group_remove_member(group_id: int, file_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        denied = _variant_authorize_change(con, group_id, actor)
        if denied is not None:
            return denied
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        row = _variant_load_file(con, file_id, actor, can_all)
        if row is None or row["variant_group_id"] is None or int(row["variant_group_id"]) != group_id:
            return 404, {"detail": "Variant group not found"}
        con.execute("UPDATE library_files SET variant_group_id = NULL, variant_position = 0 WHERE id = ?", (file_id,))
        live = int(con.execute("SELECT COUNT(*) FROM library_files WHERE variant_group_id = ? AND deleted_at IS NULL",
                               (group_id,)).fetchone()[0])
        if live < 2:
            con.execute("UPDATE library_files SET variant_group_id = NULL, variant_position = 0 "
                        "WHERE variant_group_id = ?", (group_id,))
            con.execute("DELETE FROM file_variant_groups WHERE id = ?", (group_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


def library_variant_group_delete(group_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        denied = _variant_authorize_change(con, group_id, actor)
        if denied is not None:
            return denied
        con.execute("UPDATE library_files SET variant_group_id = NULL, variant_position = 0 "
                    "WHERE variant_group_id = ?", (group_id,))
        con.execute("DELETE FROM file_variant_groups WHERE id = ?", (group_id,))
        con.commit()
        return 204, None
    finally:
        con.close()


# ---- Phase 2c: library stats + bulk operations (mirrors components/bam_library) --


def library_stats(actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        own_only = not _lib_sees_all(actor)
        uid = _lib_uid(actor)
        where = "f.deleted_at IS NULL"
        args: list[object] = []
        if own_only:
            if uid > 0:
                where += " AND f.created_by_id = ?"
                args.append(uid)
            else:
                where += " AND 1 = 0"
        row = con.execute(
            f"SELECT COUNT(*), COALESCE(SUM(f.file_size), 0), COALESCE(SUM(f.print_count), 0) "
            f"FROM library_files f WHERE {where}", args).fetchone()
        total_files, total_size, total_prints = int(row[0]), int(row[1]), int(row[2])
        files_by_type = {r[0]: int(r[1]) for r in con.execute(
            f"SELECT f.file_type, COUNT(*) FROM library_files f WHERE {where} GROUP BY f.file_type", args).fetchall()}
        if _lib_sees_all(actor):
            total_folders = int(con.execute("SELECT COUNT(*) FROM library_folders").fetchone()[0])
        else:
            visible = _folder_visibility(con, actor)
            total_folders = len(visible) if visible is not None else \
                int(con.execute("SELECT COUNT(*) FROM library_folders").fetchone()[0])
        lib_dir = SIM_DATA / "library"
        try:
            du = shutil.disk_usage(lib_dir if lib_dir.exists() else SIM_DATA)
            disk_free, disk_total = int(du.free), int(du.total)
            # Match the firmware (esp_vfs_fat_info total - free): on POSIX
            # shutil's `used` excludes reserved blocks and breaks total-free.
            disk_used = max(0, disk_total - disk_free)
        except OSError:
            disk_free = disk_total = disk_used = 0
        return 200, {
            "total_files": total_files,
            "total_folders": total_folders,
            "total_size_bytes": total_size,
            "files_by_type": files_by_type,
            "total_prints": total_prints,
            "disk_free_bytes": disk_free,
            "disk_total_bytes": disk_total,
            "disk_used_bytes": disk_used,
        }
    finally:
        con.close()


def library_files_move(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    file_ids_raw = payload.get("file_ids")
    if not isinstance(file_ids_raw, list) or not all(_q_is_int(v) for v in file_ids_raw):
        return 422, {"detail": "Invalid request"}
    folder_id_raw = payload.get("folder_id")
    if folder_id_raw is not None and not _q_is_int(folder_id_raw):
        return 422, {"detail": "Invalid request"}
    folder_id = int(folder_id_raw) if folder_id_raw is not None else None
    con = db_connect()
    try:
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("update_all"))
        if folder_id is not None:
            if can_all:
                if _folder_row(con, folder_id) is None:
                    return 404, {"detail": "Folder not found"}
            else:
                check = _writable_check(con, folder_id, actor)
                if check is not None:
                    return check
        moved = 0
        skipped = 0
        reasons: list[dict] = []
        for raw_id in file_ids_raw:
            fid = int(raw_id)
            row = _lib_row(con, fid)
            if row is None:
                continue
            if not can_all and not _lib_actor_owns(actor, row["created_by_id"]):
                skipped += 1
                reasons.append({"file_id": fid, "code": "not_owner", "reason": "not the file owner"})
                continue
            con.execute("UPDATE library_files SET folder_id = ?, updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                        (folder_id, fid))
            moved += 1
        con.commit()
        return 200, {"status": "success", "moved": moved, "skipped": skipped, "skipped_reasons": reasons}
    finally:
        con.close()


def library_bulk_delete(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    file_ids_raw = payload.get("file_ids", [])
    folder_ids_raw = payload.get("folder_ids", [])
    if not isinstance(file_ids_raw, list) or not all(_q_is_int(v) for v in file_ids_raw):
        return 422, {"detail": "Invalid request"}
    if not isinstance(folder_ids_raw, list) or not all(_q_is_int(v) for v in folder_ids_raw):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        can_all = actor is None or not actor.get("auth_enabled") or bool(actor.get("delete_all"))
        deleted_files = 0
        for raw_id in file_ids_raw:
            fid = int(raw_id)
            row = _lib_row(con, fid)
            if row is None:
                continue
            if not can_all and not _lib_actor_owns(actor, row["created_by_id"]):
                continue
            con.execute("UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP, updated_at = CURRENT_TIMESTAMP "
                        "WHERE id = ?", (fid,))
            deleted_files += 1
        deleted_folders = 0
        for raw_fid in folder_ids_raw:
            fid = int(raw_fid)
            folder = _folder_row(con, fid)
            if folder is None:
                continue
            if not can_all:
                if not _folder_is_visible(con, fid, actor):
                    continue
                if _folder_delete_blocker(con, folder, actor):
                    continue
            deleted_files += int(con.execute(
                "SELECT COUNT(*) FROM library_files WHERE folder_id = ? AND deleted_at IS NULL",
                (fid,)).fetchone()[0])
            _delete_folder_tree_con(con, fid)
            deleted_folders += 1
        con.commit()
        return 200, {"deleted_files": deleted_files, "deleted_folders": deleted_folders}
    finally:
        con.close()


# ---- Phase 2c: library add-to-queue (mirrors components/bam_queue) ---------


def _queue_setting_bool(con: sqlite3.Connection, key: str, default: bool) -> bool:
    raw = _setting_get(con, key)
    return (raw.lower() == "true") if raw is not None else default


def _queue_setting_tristate(con: sqlite3.Connection, key: str, default: str) -> str:
    raw = _setting_get(con, key)
    if raw is None:
        return default
    low = raw.strip().lower()
    if low in ("on", "off", "auto"):
        return low
    if low in ("true", "1"):
        return "on"
    if low in ("false", "0"):
        return "off"
    return default


def _queue_used_filament_types(content: bytes, plate_id: int | None) -> list[str]:
    """Upstream _extract_filament_types_from_3mf: sorted unique used types for
    the given plate (first <metadata key="index">) or across all plates."""
    try:
        with zipfile.ZipFile(io.BytesIO(content)) as zf:
            names = zf.namelist()
            if "Metadata/slice_info.config" not in names:
                return []
            root = ET.fromstring(zf.read("Metadata/slice_info.config").decode("utf-8"))
    except Exception:
        return []
    types: set[str] = set()

    def fed(fe: ET.Element) -> bool:
        try:
            grams = float(fe.get("used_g", "0") or "0")
        except ValueError:
            grams = 0.0
        if grams > 0:
            return True
        return any((fe.get(flag) or "").strip().lower() == "true"
                   for flag in ("directly_used", "used_for_object", "used_for_support"))

    if plate_id is not None:
        for plate in root.findall(".//plate"):
            index = None
            for meta in plate.findall("metadata"):
                if meta.get("key") == "index":
                    try:
                        index = int(meta.get("value", "0"))
                    except (ValueError, TypeError):
                        pass
                    break
            if index == plate_id:
                for fe in plate.findall("filament"):
                    ftype = fe.get("type") or ""
                    if ftype and fed(fe):
                        types.add(ftype)
                break
    else:
        for fe in root.findall(".//filament"):
            ftype = fe.get("type") or ""
            if ftype and fed(fe):
                types.add(ftype)
    return sorted(types)


def _queue_default_multi_plate_id(names: list[str]) -> int | None:
    plates = [int(m.group(1)) for n in names if (m := re.fullmatch(r"Metadata/plate_(\d+)\.gcode", n))]
    return min(plates) if len(plates) >= 2 else None


def library_add_to_queue(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    file_ids_raw = payload.get("file_ids")
    if (not isinstance(file_ids_raw, list) or len(file_ids_raw) < 1
            or not all(_q_is_int(v) for v in file_ids_raw)):
        return 422, {"detail": "Invalid request"}
    printer_raw = payload.get("printer_id")
    if printer_raw is not None and not _q_is_int(printer_raw):
        return 422, {"detail": "Invalid request"}
    tm_raw = payload.get("target_model")
    if tm_raw is not None and not isinstance(tm_raw, str):
        return 422, {"detail": "Invalid request"}
    target_model_norm = _queue_normalize_model(tm_raw) if tm_raw else ""
    if printer_raw is not None and target_model_norm:
        return 400, {"detail": "Cannot specify both printer_id and target_model"}
    con = db_connect()
    try:
        printer_model = ""
        canonical_model = ""
        if printer_raw is not None:
            printer_row = con.execute("SELECT id, model FROM printers WHERE id = ?", (int(printer_raw),)).fetchone()
            if printer_row is None:
                return 400, {"detail": "Printer not found"}
            printer_model = printer_row["model"] or ""
        elif target_model_norm:
            row = con.execute("SELECT model FROM printers WHERE lower(model) = lower(?) AND is_active = 1 "
                              "ORDER BY id LIMIT 1", (target_model_norm,)).fetchone()
            if row is None:
                return 400, {"detail": f"No active printers for model: {target_model_norm}"}
            canonical_model = row["model"] or ""
        review_required = _queue_review_required(actor)
        confirm_outcome = _queue_setting_bool(con, "default_confirm_outcome", False)
        bed_levelling = _queue_setting_tristate(con, "default_bed_levelling", "auto")
        flow_cali = _queue_setting_tristate(con, "default_flow_cali", "auto")
        nozzle_offset_cali = _queue_setting_tristate(con, "default_nozzle_offset_cali", "auto")
        vibration_cali = _queue_setting_bool(con, "default_vibration_cali", True)
        layer_inspect = _queue_setting_bool(con, "default_layer_inspect", False)
        timelapse = _queue_setting_bool(con, "default_timelapse", False)
        max_position = int(con.execute("SELECT COALESCE(MAX(position), 0) FROM print_queue").fetchone()[0])
        created_by = _queue_actor_user(actor) or None
        added: list[dict] = []
        errors: list[dict] = []
        for raw_id in file_ids_raw:
            fid = int(raw_id)
            lib = con.execute("SELECT * FROM library_files WHERE id = ?", (fid,)).fetchone()
            visible = lib is not None and lib["deleted_at"] is None
            if visible and actor is not None and actor.get("auth_enabled") and not actor.get("can_library_read_all"):
                uid = _queue_actor_user(actor)
                visible = (uid > 0 and lib["created_by_id"] is not None
                           and int(lib["created_by_id"]) == uid)
            if not visible:
                errors.append({"file_id": fid, "filename": "(not found)", "error": "File not found"})
                continue
            filename = lib["filename"] or ""
            lower_name = filename.lower()
            is_3mf = lower_name.endswith(".3mf")
            is_sliced_name = lower_name.endswith(".gcode") or ".gcode." in lower_name
            if not is_3mf and not is_sliced_name:
                errors.append({"file_id": fid, "filename": filename,
                               "error": "Not a sliced file. Only .gcode or .gcode.3mf files can be printed."})
                continue
            disk_path = SIM_DATA / (lib["file_path"] or "")
            if not disk_path.is_file():
                errors.append({"file_id": fid, "filename": filename, "error": "File not found on disk"})
                continue
            try:
                content = disk_path.read_bytes()
            except OSError:
                content = None
            meta = _lib_parse_meta(lib) or {}
            names: list[str] = []
            zip_ok = False
            if content:
                try:
                    with zipfile.ZipFile(io.BytesIO(content)) as zf:
                        names = zf.namelist()
                    zip_ok = bool(names)
                except Exception:
                    zip_ok = False
            has_gcode = any(n.endswith(".gcode") for n in names)
            if is_3mf:
                if zip_ok and not has_gcode:
                    errors.append({"file_id": fid, "filename": filename,
                                   "error": f"{filename} isn't sliced yet. Slice it first, then print the sliced file."})
                    continue
                if not has_gcode and not is_sliced_name:
                    errors.append({"file_id": fid, "filename": filename,
                                   "error": "Not a sliced file. Only .gcode or .gcode.3mf files can be printed."})
                    continue
            sliced_for = meta.get("sliced_for_model") if isinstance(meta.get("sliced_for_model"), str) else None
            gate_model = printer_model if printer_raw is not None else target_model_norm
            mismatch = _queue_gcode_mismatch(sliced_for, gate_model)
            if mismatch:
                errors.append({"file_id": fid, "filename": filename, "error": mismatch})
                continue
            item_target_model = None
            if printer_raw is None:
                if target_model_norm:
                    item_target_model = canonical_model
                else:
                    raw_inferred = lib["variant_target_model"] if lib["variant_target_model"] else sliced_for
                    inferred = _queue_normalize_model(raw_inferred) if raw_inferred else ""
                    if inferred:
                        r = con.execute("SELECT model FROM printers WHERE lower(model) = lower(?) "
                                        "AND is_active = 1 ORDER BY id LIMIT 1", (inferred,)).fetchone()
                        item_target_model = (r["model"] or "") if r is not None else None
            printed_plate = _queue_default_multi_plate_id(names) if is_3mf and zip_ok else None
            required_types = None
            if item_target_model and content:
                types = _queue_used_filament_types(content, printed_plate)
                if types:
                    required_types = json.dumps(types, separators=(",", ":"))
            position = max_position + 1
            cur = con.execute(
                "INSERT INTO print_queue (printer_id, target_model, required_filament_types, plate_id, "
                "library_file_id, project_id, position, status, confirm_outcome, clears_plate, created_by_id, "
                "manual_start, bed_levelling, flow_cali, nozzle_offset_cali, vibration_cali, layer_inspect, timelapse) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, 'pending', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                (int(printer_raw) if printer_raw is not None else None, item_target_model, required_types,
                 printed_plate, fid, lib["project_id"] if lib["project_id"] else None, position,
                 1 if confirm_outcome else 0, 1 if lib["clears_plate"] else 0, created_by,
                 1 if review_required else 0, bed_levelling, flow_cali, nozzle_offset_cali,
                 1 if vibration_cali else 0, 1 if layer_inspect else 0, 1 if timelapse else 0))
            max_position = position
            added.append({"file_id": fid, "filename": filename, "queue_item_id": int(cur.lastrowid)})
        if not added and errors:
            con.rollback()
            return 400, {"detail": {"message": "No files could be added to the queue.", "errors": errors}}
        con.commit()
        return 200, {"added": added, "errors": errors}
    finally:
        con.close()


# ---- Phase 2c: print queue (mirrors components/bam_queue) ------------------

_QUEUE_MODEL_MAP = {
    "BL-P001": "X1C", "BL-P002": "X1", "C13": "X1E", "C11": "P1P", "C12": "P1S", "P1P": "P1P", "P1S": "P1S",
    "N7": "P2S", "P2S": "P2S", "N6": "X2D", "N9": "A2L", "A11": "A1", "A12": "A1 Mini", "N1": "A1 Mini",
    "N2S": "A1", "A04": "A1 Mini", "O1D": "H2D", "O1E": "H2D Pro", "O2D": "H2D Pro", "O1C": "H2C",
    "O1C2": "H2C", "O1S": "H2S", "N10": "H3C", "Bambu Lab X1 Carbon": "X1C", "Bambu Lab X1": "X1",
    "Bambu Lab X1E": "X1E", "Bambu Lab P1S": "P1S", "Bambu Lab P1P": "P1P", "Bambu Lab P2S": "P2S",
    "Bambu Lab A1": "A1", "Bambu Lab A1 Mini": "A1 Mini", "Bambu Lab A1 mini": "A1 Mini",
    "Bambu Lab A1M": "A1 Mini", "Bambu Lab H2D": "H2D", "Bambu Lab H2D Pro": "H2D Pro",
    "Bambu Lab H2C": "H2C", "Bambu Lab H2S": "H2S", "Bambu Lab X2D": "X2D", "Bambu Lab A2L": "A2L",
    "Bambu Lab H3C": "H3C", "Bambu Lab P3C": "P3C",
}
_QUEUE_GCODE_FAMILY = ("X1", "X1C", "X1E", "P1P", "P1S")
_QUEUE_SCHED_RE = re.compile(
    r"^(\d{4})-(\d{2})-(\d{2})[T ](\d{2}):(\d{2}):(\d{2})(?:\.\d+)?(Z|z|[+-]\d{2}:\d{2})?$")
_QUEUE_SELECT = (
    "SELECT q.*, a.id AS a_id, a.filename AS a_filename, a.print_name AS a_print_name, "
    "a.thumbnail_path AS a_thumbnail_path, a.deleted_at AS a_deleted_at, "
    "a.print_time_seconds AS a_print_time_seconds, a.filament_used_grams AS a_filament_used_grams, "
    "a.filament_type AS a_filament_type, a.filament_color AS a_filament_color, "
    "a.layer_height AS a_layer_height, a.nozzle_diameter AS a_nozzle_diameter, "
    "a.sliced_for_model AS a_sliced_for_model, a.bed_type AS a_bed_type, "
    "p.name AS p_name, u.username AS u_username, "
    "lf.id AS lf_id, lf.filename AS lf_filename, lf.thumbnail_path AS lf_thumbnail_path, "
    "lf.file_metadata AS lf_metadata, b.name AS batch_name "
    "FROM print_queue q LEFT JOIN print_archives a ON a.id = q.archive_id "
    "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
    "LEFT JOIN printers p ON p.id = q.printer_id LEFT JOIN users u ON u.id = q.created_by_id "
    "LEFT JOIN print_batches b ON b.id = q.batch_id"
)


def _queue_normalize_model(raw: object) -> str:
    if not isinstance(raw, str):
        return ""
    s = raw.strip()
    if not s:
        return ""
    if s in _QUEUE_MODEL_MAP:
        return _QUEUE_MODEL_MAP[s]
    if s.lower().startswith("bambu lab "):
        s = s[10:].strip()
    return s


def _queue_gcode_key(raw: str) -> str:
    resolved = _queue_normalize_model(raw)
    key = "".join(ch.upper() for ch in resolved if ch not in " -")
    return {"X1CARBON": "X1C", "A1M": "A1MINI"}.get(key, key)


def _queue_gcode_mismatch(sliced_for: object, target: object) -> str | None:
    if not sliced_for or not target:
        return None
    a, b = _queue_gcode_key(str(sliced_for)), _queue_gcode_key(str(target))
    if a == b or (a in _QUEUE_GCODE_FAMILY and b in _QUEUE_GCODE_FAMILY):
        return None
    return f"File was sliced for {sliced_for} and cannot be dispatched to {target} printers"


def _queue_iso_z(value: object) -> str | None:
    if value is None or value == "":
        return None
    s = str(value).replace(" ", "T", 1)
    if not s.endswith("Z"):
        s += "Z"
    return s


def _queue_parse_scheduled(raw: object) -> str | None:
    if not isinstance(raw, str):
        return None
    match = _QUEUE_SCHED_RE.match(raw.strip())
    if not match:
        return None
    year, month, day, hour, minute, second = (int(match.group(i)) for i in range(1, 7))
    if not (1970 <= year <= 2200 and 1 <= month <= 12 and 1 <= day <= 31 and hour <= 23
            and minute <= 59 and second <= 60):
        return None
    tz = match.group(7)
    offset = 0
    if tz and tz not in ("Z", "z"):
        sign = 1 if tz[0] == "+" else -1
        oh, om = int(tz[1:3]), int(tz[4:6])
        if oh > 23 or om > 59:
            return None
        offset = sign * (oh * 3600 + om * 60)
    try:
        epoch = calendar.timegm((year, month, day, hour, minute, second, 0, 0, 0)) - offset
        return time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(epoch))
    except (ValueError, OverflowError):
        return None


def _q_is_int(value: object) -> bool:
    if isinstance(value, bool):
        return False
    if isinstance(value, int):
        return True
    return isinstance(value, float) and math.isfinite(value) and value == math.floor(value)


def _q_opt_int(payload: dict, key: str) -> tuple[bool, int | None]:
    if key not in payload or payload[key] is None:
        return True, None
    if not _q_is_int(payload[key]):
        return False, None
    return True, int(payload[key])


def _q_tristate(value: object) -> str | None:
    if isinstance(value, bool):
        return "on" if value else "off"
    if _q_is_int(value):
        v = int(value)
        return "off" if v == 0 else ("on" if v == 1 else "auto")
    if isinstance(value, str):
        low = value.strip().lower()
        if low in ("true", "1"):
            return "on"
        if low in ("false", "0"):
            return "off"
        if low in ("off", "on", "auto"):
            return low
    return None


def _q_int_list(value: object) -> tuple[bool, str | None]:
    """Validates ams_mapping; returns compact JSON or None for an empty list."""
    if not isinstance(value, list) or len(value) > 128:
        return False, None
    out: list[int] = []
    for el in value:
        if not _q_is_int(el) or abs(int(el)) > 1000000:
            return False, None
        out.append(int(el))
    if not out:
        return True, None
    return True, json.dumps(out, separators=(",", ":"))


def _q_overrides(value: object) -> tuple[bool, str | None, list[str]]:
    if not isinstance(value, list) or len(value) > 64:
        return False, None, []
    types: list[str] = []
    for el in value:
        if not isinstance(el, dict):
            return False, None, []
        slot = el.get("slot_id")
        if slot is not None and (not _q_is_int(slot) or int(slot) < 1):
            return False, None, []
        ftype = el.get("type")
        if ftype is not None:
            if not isinstance(ftype, str):
                return False, None, []
            if ftype:
                types.append(ftype)
        if el.get("color") is not None and not isinstance(el["color"], str):
            return False, None, []
    if not value:
        return True, None, []
    return True, json.dumps(value, separators=(",", ":"), ensure_ascii=False), types


def _queue_actor_user(actor: dict | None) -> int:
    if not actor or not actor.get("auth_enabled") or not actor.get("has_user"):
        return 0
    uid = int(actor.get("user_id") or 0)
    return uid if uid > 0 else 0


def _queue_review_required(actor: dict | None) -> bool:
    return bool(actor and actor.get("auth_enabled") and not actor.get("can_start_unreviewed")
                and not actor.get("can_queue_update_all"))


def _queue_actor_owns(actor: dict | None, row: sqlite3.Row | dict) -> bool:
    uid = _queue_actor_user(actor)
    return uid > 0 and row["created_by_id"] is not None and row["created_by_id"] == uid


def _q_json_value(raw: object, expect: type):
    if not raw:
        return None
    try:
        parsed = json.loads(str(raw))
    except (json.JSONDecodeError, TypeError):
        return None
    return parsed if isinstance(parsed, expect) else None


def _queue_row_json(row: sqlite3.Row) -> dict:
    live_archive = row["archive_id"] is not None and row["a_id"] is not None and row["a_deleted_at"] is None
    archive_deleted = row["archive_id"] is not None and row["a_id"] is not None and row["a_deleted_at"] is not None

    def nstr(col: str) -> str | None:
        value = row[col]
        return None if value is None else str(value)

    out: dict = {
        "id": int(row["id"]),
        "printer_id": int(row["printer_id"]) if row["printer_id"] is not None else None,
        "target_model": nstr("target_model"),
        "target_location": nstr("target_location"),
        "required_filament_types": _q_json_value(row["required_filament_types"], list),
        "filament_overrides": _q_json_value(row["filament_overrides"], list),
        "waiting_reason": nstr("waiting_reason"),
        "gate_failed_models": [],
        "archive_id": int(row["archive_id"]) if row["archive_id"] is not None else None,
        "library_file_id": int(row["library_file_id"]) if row["library_file_id"] is not None else None,
        "cost_center_id": None,
        "cost_center_name": None,
        "estimated_cost": None,
        "position": int(row["position"]),
        "scheduled_time": _queue_iso_z(row["scheduled_time"]),
        "require_previous_success": bool(row["require_previous_success"]),
        "auto_off_after": bool(row["auto_off_after"]),
        "manual_start": bool(row["manual_start"]),
        "filament_short": bool(row["filament_short"]),
        "skip_filament_check": bool(row["skip_filament_check"]),
        "ams_mapping": _q_json_value(row["ams_mapping"], list),
        "plate_id": int(row["plate_id"]) if row["plate_id"] is not None else None,
        "bed_levelling": row["bed_levelling"] or "auto",
        "flow_cali": row["flow_cali"] or "auto",
        "vibration_cali": bool(row["vibration_cali"]),
        "layer_inspect": bool(row["layer_inspect"]),
        "timelapse": bool(row["timelapse"]),
        "use_ams": bool(row["use_ams"]),
        "nozzle_offset_cali": row["nozzle_offset_cali"] or "auto",
        "confirm_outcome": bool(row["confirm_outcome"]),
        "clears_plate": bool(row["clears_plate"]),
        "preheat_override": row["preheat_override"] or "inherit",
        "preheat_chamber_target_override": (int(row["preheat_chamber_target_override"])
                                            if row["preheat_chamber_target_override"] is not None else None),
        "preheat_note": _q_json_value(row["preheat_note"], dict),
        "label": nstr("label"),
        "status": row["status"] or "pending",
        "started_at": _queue_iso_z(row["started_at"]),
        "completed_at": _queue_iso_z(row["completed_at"]),
        "error_message": nstr("error_message"),
        "created_at": _queue_iso_z(row["created_at"]),
        "archive_deleted": bool(archive_deleted),
        "archive_name": None,
        "archive_thumbnail": None,
        "library_file_name": None,
        "library_file_thumbnail": None,
        "printer_name": nstr("p_name"),
        "print_time_seconds": None,
        "filament_used_grams": None,
        "filament_type": None,
        "filament_color": None,
        "layer_height": None,
        "nozzle_diameter": None,
        "sliced_for_model": None,
        "bed_type": None,
        "archive_has_slicer_ams_mapping": False,
        "slicer_ams_mapping": None,
        "created_by_id": int(row["created_by_id"]) if row["created_by_id"] is not None else None,
        "created_by_username": nstr("u_username"),
        "batch_id": int(row["batch_id"]) if row["batch_id"] is not None else None,
        "batch_name": nstr("batch_name"),
        "variants": _queue_variants_json(int(row["id"])),
        "been_jumped": bool(row["been_jumped"]),
        "gcode_injection": bool(row["gcode_injection"]),
        "cleanup_library_after_dispatch": False,
        "nozzle_mapping": None,
        "nozzle_rack_choice": None,
        "color_substitutions": None,
    }
    if live_archive:
        print_name = row["a_print_name"]
        out["archive_name"] = print_name if print_name else (row["a_filename"] or "")
        out["archive_thumbnail"] = row["a_thumbnail_path"]
        out["print_time_seconds"] = (int(row["a_print_time_seconds"])
                                     if row["a_print_time_seconds"] is not None else None)
        out["filament_used_grams"] = (float(row["a_filament_used_grams"])
                                      if row["a_filament_used_grams"] is not None else None)
        out["filament_type"] = row["a_filament_type"] or None
        out["filament_color"] = row["a_filament_color"] or None
        out["layer_height"] = float(row["a_layer_height"]) if row["a_layer_height"] is not None else None
        out["nozzle_diameter"] = float(row["a_nozzle_diameter"]) if row["a_nozzle_diameter"] is not None else None
        out["sliced_for_model"] = row["a_sliced_for_model"] or None
        out["bed_type"] = row["a_bed_type"] or None
    lf_meta = None
    if row["library_file_id"] is not None and row["lf_id"] is not None:
        if row["lf_metadata"]:
            try:
                parsed = json.loads(row["lf_metadata"])
                if isinstance(parsed, dict):
                    lf_meta = parsed
            except (json.JSONDecodeError, TypeError):
                lf_meta = None
        lpn = lf_meta.get("print_name") if lf_meta else None
        out["library_file_name"] = lpn if isinstance(lpn, str) and lpn else (row["lf_filename"] or "")
        out["library_file_thumbnail"] = row["lf_thumbnail_path"]
    if not live_archive and lf_meta is not None:
        pt = lf_meta.get("print_time_seconds")
        fg = lf_meta.get("filament_used_grams")
        ft = lf_meta.get("filament_type")
        fc = lf_meta.get("filament_color")
        lh = lf_meta.get("layer_height")
        nd = lf_meta.get("nozzle_diameter")
        sf = lf_meta.get("sliced_for_model")
        bt = lf_meta.get("bed_type")
        out["print_time_seconds"] = int(pt) if isinstance(pt, (int, float)) and not isinstance(pt, bool) else None
        out["filament_used_grams"] = float(fg) if isinstance(fg, (int, float)) and not isinstance(fg, bool) else None
        out["filament_type"] = ft if isinstance(ft, str) and ft else None
        out["filament_color"] = fc if isinstance(fc, str) and fc else None
        out["layer_height"] = float(lh) if isinstance(lh, (int, float)) and not isinstance(lh, bool) else None
        out["nozzle_diameter"] = nd if isinstance(nd, (int, float)) and not isinstance(nd, bool) else None
        out["sliced_for_model"] = sf if isinstance(sf, str) and sf else None
        out["bed_type"] = bt if isinstance(bt, str) and bt else None
    if out["print_time_seconds"] is None and row["print_time_seconds"] is not None:
        out["print_time_seconds"] = int(row["print_time_seconds"])
    return out


def queue_get(item_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Queue item not found"}
        return 200, _queue_row_json(row)
    finally:
        con.close()


def queue_list(has_printer: bool, printer_id: int | None, target_model: str | None,
               status_csv: str | None, owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    sql = _QUEUE_SELECT + " WHERE 1=1"
    args: list[object] = []
    statuses: list[str] = []
    if status_csv is not None:
        statuses = [part.strip() for part in status_csv.split(",") if part.strip()]
        if not statuses:
            return 200, []
    if has_printer:
        if printer_id == -1:
            sql += " AND q.printer_id IS NULL"
        else:
            effective = target_model or ""
            if not effective:
                con = db_connect()
                try:
                    row = con.execute("SELECT model FROM printers WHERE id = ?", (printer_id,)).fetchone()
                    effective = row["model"] if row is not None and row["model"] else ""
                finally:
                    con.close()
            if effective:
                sql += (" AND (q.printer_id = ? OR (q.printer_id IS NULL AND q.target_model IS NOT NULL "
                        "AND lower(q.target_model) = lower(?)))")
                args.extend([printer_id, effective])
            else:
                sql += " AND q.printer_id = ?"
                args.append(printer_id)
    elif target_model:
        sql += " AND q.target_model IS NOT NULL AND lower(q.target_model) = lower(?)"
        args.append(target_model)
    if statuses:
        sql += " AND q.status IN (" + ",".join("?" * len(statuses)) + ")"
        args.extend(statuses)
    if owner_user_id:
        sql += " AND q.created_by_id = ?"
        args.append(owner_user_id)
    sql += " ORDER BY q.position, q.id"
    con = db_connect()
    try:
        rows = con.execute(sql, args).fetchall()
        return 200, [_queue_row_json(r) for r in rows]
    finally:
        con.close()


_QUEUE_HISTORY_STATUSES = ("completed", "failed", "skipped", "cancelled")


def _queue_history_where(has_printer: bool, printer_id: int | None, status: str | None,
                         location: str | None, label: str | None,
                         owner_user_id: int | None) -> tuple[str, list]:
    if status is None or status == "":
        statuses = list(_QUEUE_HISTORY_STATUSES)
    elif status in _QUEUE_HISTORY_STATUSES:
        statuses = [status]
    else:
        statuses = []
    if not statuses:
        return " WHERE 0=1", []
    where = " WHERE q.status IN (" + ",".join("?" * len(statuses)) + ")"
    args: list = list(statuses)
    if owner_user_id is not None:
        where += " AND q.created_by_id = ?"
        args.append(owner_user_id)
    if has_printer:
        if printer_id == -1:
            where += " AND q.printer_id IS NULL"
        else:
            where += " AND q.printer_id = ?"
            args.append(printer_id)
    if location:
        where += (" AND (q.target_location = ? OR ((q.target_location IS NULL OR q.target_location = '') "
                  "AND q.printer_id IN (SELECT id FROM printers WHERE location = ?)))")
        args.extend([location, location])
    if label and label.strip():
        needle = label.strip()
        escaped = needle.replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_")
        where += " AND lower(coalesce(q.label, '')) LIKE ? ESCAPE '\\'"
        args.append("%" + escaped.lower() + "%")
    return where, args


def queue_history(has_printer: bool, printer_id: int | None, status: str | None,
                  location: str | None, label: str | None, sort_by: str, reverse: bool,
                  limit: int, offset: int, owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    where, args = _queue_history_where(has_printer, printer_id, status, location, label, owner_user_id)
    if sort_by == "name":
        archive_name = ("CASE WHEN a.deleted_at IS NULL THEN "
                        "COALESCE(NULLIF(a.print_name, ''), a.filename) ELSE NULL END")
        name_expr = f"lower(coalesce(nullif({archive_name}, ''), lf.filename, ''))"
        direction = "DESC" if reverse else "ASC"
        order = f"{name_expr} {direction}, q.id {'ASC' if reverse else 'DESC'}"
    elif sort_by == "printer":
        direction = "DESC" if reverse else "ASC"
        order = f"lower(coalesce(p.name, '')) {direction}, q.id {'ASC' if reverse else 'DESC'}"
    else:
        direction = "ASC" if reverse else "DESC"
        order = f"coalesce(q.completed_at, q.created_at) {direction}, q.id {direction}"
    con = db_connect()
    try:
        total = int(con.execute("SELECT COUNT(*) AS c FROM print_queue q" + where, args).fetchone()["c"])
        rows = con.execute(f"{_QUEUE_SELECT}{where} ORDER BY {order} LIMIT ? OFFSET ?",
                           [*args, limit, offset]).fetchall()
        loc_where = " WHERE q.status IN (?,?,?,?)"
        loc_args: list = list(_QUEUE_HISTORY_STATUSES)
        if owner_user_id is not None:
            loc_where += " AND q.created_by_id = ?"
            loc_args.append(owner_user_id)
        loc_where += " AND q.target_location IS NOT NULL AND q.target_location != ''"
        loc_rows = con.execute("SELECT DISTINCT q.target_location FROM print_queue q" + loc_where,
                               loc_args).fetchall()
        locations = sorted(str(r["target_location"]) for r in loc_rows if r["target_location"])
        return 200, {"items": [_queue_row_json(r) for r in rows], "total": total, "locations": locations}
    finally:
        con.close()


def queue_history_clear(has_printer: bool, printer_id: int | None, status: str | None,
                        location: str | None, label: str | None,
                        owner_user_id: int | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    where, args = _queue_history_where(has_printer, printer_id, status, location, label, owner_user_id)
    con = db_connect()
    try:
        cur = con.execute("DELETE FROM print_queue WHERE id IN "
                          "(SELECT q.id FROM print_queue q" + where + ")", args)
        cleared = max(int(cur.rowcount), 0)
        con.commit()
    finally:
        con.close()
    return 200, {"cleared": cleared, "kept": 0}


_TODO_KIND_ORDER = (
    "plate_clear", "plate_changer_empty", "no_sd_card", "sensor_interlock",
    "power_on_failed", "last_print_failed", "restore_file", "load_filament", "start_staged",
)


def _todo_model_key(raw: object) -> str | None:
    if not isinstance(raw, str) or not raw.strip():
        return None
    return _queue_normalize_model(raw).lower() or None


def _todo_library_display(metadata_raw: object, filename: object) -> str | None:
    if metadata_raw:
        try:
            parsed = json.loads(str(metadata_raw))
        except (json.JSONDecodeError, TypeError):
            parsed = None
        if isinstance(parsed, dict):
            pn = parsed.get("print_name")
            if isinstance(pn, str) and pn:
                return pn
    if isinstance(filename, str) and filename:
        return filename
    return None


def queue_todo(owner_user_id: int | None, auth_enabled: bool, can_update_all: bool,
               can_update_own: bool, can_start_unreviewed: bool, actor_user_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        sql = (
            "SELECT q.id, q.printer_id, q.target_model, q.target_location, q.manual_start, "
            "q.created_by_id, q.archive_id, q.library_file_id, q.scheduled_time, "
            "a.id AS a_id, a.print_name AS a_print_name, a.filename AS a_filename, "
            "a.deleted_at AS a_deleted_at, lf.id AS lf_id, lf.filename AS lf_filename, "
            "lf.file_metadata AS lf_metadata, lf.deleted_at AS lf_deleted_at "
            "FROM print_queue q LEFT JOIN print_archives a ON a.id = q.archive_id "
            "LEFT JOIN library_files lf ON lf.id = q.library_file_id "
            "WHERE q.status = 'pending'")
        args: list = []
        if owner_user_id is not None:
            sql += " AND q.created_by_id = ?"
            args.append(owner_user_id)
        sql += " ORDER BY q.position, q.id"
        rows = con.execute(sql, args).fetchall()
        printers = con.execute(
            "SELECT id, name, model, location, is_active, plate_capacity, plates_remaining "
            "FROM printers ORDER BY id").fetchall()
    finally:
        con.close()
    printer_names = {int(r["id"]): (r["name"] or "") for r in printers}
    printer_models = {int(r["id"]): (r["model"] or None) for r in printers}
    plate_changer_empty = {}
    for r in printers:
        cap = r["plate_capacity"]
        remaining = r["plates_remaining"]
        if cap is not None and (remaining is None or int(remaining) <= 0):
            plate_changer_empty[int(r["id"])] = int(cap)
    now = datetime.datetime.now(datetime.timezone.utc)

    def scheduled_later(raw: object) -> bool:
        if raw is None or raw == "":
            return False
        text = str(raw).strip()
        try:
            parsed = datetime.datetime.fromisoformat(text.replace("Z", "+00:00"))
        except ValueError:
            return False
        if parsed.tzinfo is None:
            parsed = parsed.replace(tzinfo=datetime.timezone.utc)
        return parsed > now

    def display_name(row: sqlite3.Row) -> str:
        if row["a_id"] is not None and row["a_deleted_at"] is None:
            name = row["a_print_name"] if row["a_print_name"] else row["a_filename"]
            if name:
                return str(name)
        if row["lf_id"] is not None:
            lib_name = _todo_library_display(row["lf_metadata"], row["lf_filename"])
            if lib_name:
                return lib_name
        file_id = row["archive_id"] if row["archive_id"] is not None else row["library_file_id"]
        return f"File #{file_id}" if file_id is not None else f"#{row['id']}"

    def can_start_for(created_by_id: object) -> bool:
        if not auth_enabled:
            return True
        if can_update_all:
            return True
        if not (can_update_own and can_start_unreviewed):
            return False
        return created_by_id is None or (actor_user_id > 0 and int(created_by_id) == actor_user_id)

    jobs: list[dict] = []
    for row in rows:
        if scheduled_later(row["scheduled_time"]):
            continue
        pinned = int(row["printer_id"]) if row["printer_id"] is not None else None
        target_model = row["target_model"]
        if pinned is not None:
            if pinned not in printer_names:
                continue
            printer_ids = frozenset({pinned})
            model_key = None
            model_label = None
        else:
            model_key = _todo_model_key(target_model)
            model_label = target_model if isinstance(target_model, str) and target_model else None
            ids = set()
            if model_key is not None:
                for pr in printers:
                    if not pr["is_active"]:
                        continue
                    if _todo_model_key(pr["model"]) != model_key:
                        continue
                    if row["target_location"] and pr["location"] != row["target_location"]:
                        continue
                    ids.add(int(pr["id"]))
            printer_ids = frozenset(ids)
        trashed = None
        if row["lf_id"] is not None and row["lf_deleted_at"] is not None:
            trashed = row["lf_filename"] or ""
        manual_start = bool(row["manual_start"])
        jobs.append({
            "id": int(row["id"]),
            "name": display_name(row),
            "printer_ids": printer_ids,
            "pinned_id": pinned,
            "model_key": model_key,
            "model_label": model_label,
            "manual_start": manual_start,
            "can_start": manual_start and can_start_for(row["created_by_id"]),
            "trashed_file": trashed,
        })
    index_of = {job["id"]: i for i, job in enumerate(jobs)}
    groups: dict[tuple, dict] = {}

    def group_for(printer_id: int | None, model_key: str | None, model_label: str | None, index: int) -> dict:
        key = ("p", printer_id) if printer_id is not None else ("m", model_key)
        group = groups.get(key)
        if group is None:
            group = groups[key] = {
                "printer_id": printer_id,
                "printer_name": printer_names.get(printer_id, "") if printer_id is not None else (model_label or ""),
                "target_model": None if printer_id is not None else model_label,
                "printer_model": printer_models.get(printer_id) if printer_id is not None else model_label,
                "_first": index,
                "entries": {},
            }
        else:
            group["_first"] = min(group["_first"], index)
        return group

    def add_entry(group: dict, kind: str, subkey: object, job: dict, detail: str | None = None) -> None:
        key = (kind, subkey)
        entry = group["entries"].get(key)
        if entry is None:
            entry = group["entries"][key] = {
                "kind": kind, "jobs": [], "detail": detail, "printers": [], "plate_capacity": None,
            }
        if all(j["id"] != job["id"] for j in entry["jobs"]):
            entry["jobs"].append({
                "id": job["id"],
                "name": job["name"],
                "can_start": kind == "start_staged" and job["can_start"],
            })

    for pid, capacity in plate_changer_empty.items():
        waiting = [job for job in jobs if pid in job["printer_ids"] and job["trashed_file"] is None]
        if not waiting:
            continue
        group = group_for(pid, None, None, index_of[waiting[0]["id"]])
        for job in waiting:
            add_entry(group, "plate_changer_empty", (), job)
        group["entries"][("plate_changer_empty", ())]["plate_capacity"] = capacity

    for job in jobs:
        index = index_of[job["id"]]
        if job["trashed_file"] is not None:
            if job["pinned_id"] is None or job["pinned_id"] in printer_names:
                group = group_for(job["pinned_id"], job["model_key"], job["model_label"], index)
                add_entry(group, "restore_file", job["trashed_file"], job, detail=job["trashed_file"])
            continue
        if job["manual_start"]:
            group = group_for(job["pinned_id"], job["model_key"], job["model_label"], index)
            add_entry(group, "start_staged", (), job)

    out_groups = []
    count = 0
    for group in sorted(groups.values(), key=lambda g: g["_first"]):
        entries = []
        for kind in _TODO_KIND_ORDER:
            for (k, _sub), entry in group["entries"].items():
                if k != kind:
                    continue
                entries.append({
                    "kind": entry["kind"],
                    "jobs": entry["jobs"],
                    "detail": entry["detail"],
                    "printers": entry["printers"],
                    "plate_capacity": entry["plate_capacity"],
                    "filaments": [],
                })
        if not entries:
            continue
        count += len(entries)
        out_groups.append({
            "printer_id": group["printer_id"],
            "printer_name": group["printer_name"],
            "target_model": group["target_model"],
            "printer_model": group["printer_model"],
            "entries": entries,
        })
    return 200, {"count": count, "groups": out_groups}


_BATCH_CONSUMING = ("pending", "printing", "completed")
_BATCH_COUNTED = ("pending", "printing", "completed", "failed", "cancelled", "skipped")


def _batch_progress(con: sqlite3.Connection, batch_id: int) -> dict:
    plate_rows = con.execute(
        "SELECT plate_id, plate_name, quantity_target, sort_order FROM print_batch_plates "
        "WHERE batch_id = ? ORDER BY sort_order, COALESCE(plate_id, 0), id", (batch_id,)).fetchall()
    has_targets = bool(plate_rows)
    by_plate: dict[int | None, dict] = {}
    for row in plate_rows:
        by_plate[row["plate_id"]] = {
            "plate_id": row["plate_id"], "plate_name": row["plate_name"],
            "quantity_target": int(row["quantity_target"]), "sort_order": int(row["sort_order"]),
            "pending": 0, "printing": 0, "completed": 0, "failed": 0, "cancelled": 0, "skipped": 0,
            "actual_cost": None, "filament_used_grams": None, "print_time_seconds": 0, "has_source": False,
        }
    item_rows = con.execute(
        "SELECT plate_id, status, COUNT(*) AS c, COALESCE(SUM(print_time_seconds), 0) AS t "
        "FROM print_queue WHERE batch_id = ? GROUP BY plate_id, status", (batch_id,)).fetchall()
    for row in item_rows:
        pid = row["plate_id"]
        status = row["status"]
        count = int(row["c"])
        plate = by_plate.get(pid)
        if plate is None:
            plate = by_plate[pid] = {
                "plate_id": pid, "plate_name": None, "quantity_target": 0,
                "sort_order": int(pid) if pid is not None else 0,
                "pending": 0, "printing": 0, "completed": 0, "failed": 0, "cancelled": 0, "skipped": 0,
                "actual_cost": None, "filament_used_grams": None, "print_time_seconds": 0, "has_source": False,
            }
            if status in _BATCH_CONSUMING:
                plate["quantity_target"] += count
        elif not has_targets and status in _BATCH_CONSUMING:
            plate["quantity_target"] += count
        plate["has_source"] = True
        if status in _BATCH_COUNTED:
            plate[status] += count
        plate["print_time_seconds"] += int(row["t"] or 0)
    cost_rows = con.execute(
        "SELECT q.plate_id AS plate_id, "
        "SUM(COALESCE(l.cost, 0.0) + COALESCE(l.energy_cost, 0.0) + COALESCE(l.wear_cost, 0.0)) AS c, "
        "SUM(l.filament_used_grams) AS g "
        "FROM print_log_entries l JOIN print_queue q ON q.id = l.queue_item_id "
        "WHERE q.batch_id = ? GROUP BY q.plate_id", (batch_id,)).fetchall()
    for row in cost_rows:
        plate = by_plate.get(row["plate_id"])
        if plate is None:
            continue
        plate["actual_cost"] = float(row["c"]) if row["c"] is not None else None
        plate["filament_used_grams"] = float(row["g"]) if row["g"] else None
    plates = sorted(by_plate.values(), key=lambda p: (p["sort_order"], p["plate_id"] or 0))
    for plate in plates:
        dispatched = plate["pending"] + plate["printing"] + plate["completed"]
        plate["dispatched"] = dispatched
        plate["remaining"] = max(0, plate["quantity_target"] - dispatched)
        plate["can_dispatch"] = plate["remaining"] > 0 and plate["has_source"]
        if plate["completed"] > 0 and plate["actual_cost"] is not None:
            plate["estimated_remaining_cost"] = plate["actual_cost"] / plate["completed"] * plate["remaining"]
        else:
            plate["estimated_remaining_cost"] = None
    return {"plates": plates, "has_targets": has_targets}


def _batch_summary(progress: dict) -> dict:
    plates = progress["plates"]

    def total(key: str) -> int:
        return sum(int(p[key]) for p in plates)

    costs = [p["actual_cost"] for p in plates if p["actual_cost"] is not None]
    estimates = [p["estimated_remaining_cost"] for p in plates if p["estimated_remaining_cost"] is not None]
    grams = [p["filament_used_grams"] for p in plates if p["filament_used_grams"] is not None]
    return {
        "pending_count": total("pending"), "printing_count": total("printing"),
        "completed_count": total("completed"), "failed_count": total("failed"),
        "cancelled_count": total("cancelled"), "skipped_count": total("skipped"),
        "has_targets": bool(progress["has_targets"]),
        "target_count": sum(int(p["quantity_target"]) for p in plates),
        "remaining_count": sum(int(p["remaining"]) for p in plates),
        "dispatchable_count": sum(int(p["remaining"]) for p in plates if p["has_source"]),
        "actual_cost": sum(costs) if costs else None,
        "estimated_remaining_cost": sum(estimates) if estimates else None,
        "filament_used_grams": sum(grams) if grams else None,
        "print_time_seconds": total("print_time_seconds"),
    }


def _batch_is_fulfilled(progress: dict) -> bool:
    summary = _batch_summary(progress)
    return (summary["target_count"] > 0 and summary["remaining_count"] == 0
            and summary["pending_count"] == 0 and summary["printing_count"] == 0)


def _batch_row(con: sqlite3.Connection, batch_id: int) -> sqlite3.Row | None:
    return con.execute("SELECT * FROM print_batches WHERE id = ?", (batch_id,)).fetchone()


def _batch_response(con: sqlite3.Connection, row: sqlite3.Row) -> dict:
    progress = _batch_progress(con, int(row["id"]))
    summary = _batch_summary(progress)
    username = None
    if row["created_by_id"] is not None:
        user = con.execute("SELECT username FROM users WHERE id = ?", (row["created_by_id"],)).fetchone()
        if user is not None:
            username = user["username"]
    out = {
        "id": int(row["id"]), "name": row["name"],
        "archive_id": int(row["archive_id"]) if row["archive_id"] is not None else None,
        "library_file_id": int(row["library_file_id"]) if row["library_file_id"] is not None else None,
        "quantity": int(row["quantity"]) if row["quantity"] is not None else 1,
        "status": row["status"] or "active",
        "created_at": _queue_iso_z(row["created_at"]),
        "completed_at": _queue_iso_z(row["completed_at"]),
        "created_by_id": int(row["created_by_id"]) if row["created_by_id"] is not None else None,
        "created_by_username": username,
        "project_id": int(row["project_id"]) if row["project_id"] is not None else None,
        "due_date": _queue_iso_z(row["due_date"]),
        "notes": row["notes"], "external_source": row["external_source"],
        "external_ref": row["external_ref"],
        **summary,
        "plates": [{
            "plate_id": p["plate_id"], "plate_name": p["plate_name"],
            "quantity_target": p["quantity_target"], "dispatched": p["dispatched"],
            "remaining": p["remaining"], "pending_count": p["pending"],
            "printing_count": p["printing"], "completed_count": p["completed"],
            "failed_count": p["failed"], "cancelled_count": p["cancelled"],
            "skipped_count": p["skipped"], "actual_cost": p["actual_cost"],
            "estimated_remaining_cost": p["estimated_remaining_cost"],
            "filament_used_grams": p["filament_used_grams"],
            "print_time_seconds": p["print_time_seconds"], "can_dispatch": p["can_dispatch"],
        } for p in progress["plates"]],
    }
    return out


def _batch_validate_targets(plates: object, present: bool) -> tuple[int | None, object]:
    if not present or plates is None:
        return None, None
    if not isinstance(plates, list):
        return 422, {"detail": "Invalid request"}
    if not plates:
        return 400, {"detail": "plates must contain at least one plate"}
    targets: list[dict] = []
    seen: set = set()
    for raw in plates:
        if not isinstance(raw, dict):
            return 422, {"detail": "Invalid request"}
        pid = raw.get("plate_id")
        if pid is not None and (isinstance(pid, bool) or not isinstance(pid, int)):
            return 422, {"detail": "Invalid request"}
        pname = raw.get("plate_name")
        if pname is not None and not isinstance(pname, str):
            return 422, {"detail": "Invalid request"}
        qty = raw.get("quantity_target", 1)
        if isinstance(qty, bool) or not isinstance(qty, int) or qty < 0 or qty > 999:
            return 422, {"detail": "Invalid request"}
        sort_order = raw.get("sort_order", 0)
        if isinstance(sort_order, bool) or not isinstance(sort_order, int):
            return 422, {"detail": "Invalid request"}
        if pid in seen:
            label = pid if pid is not None else "whole file"
            return 400, {"detail": f"Duplicate plate in order: {label}"}
        seen.add(pid)
        targets.append({"plate_id": pid, "plate_name": pname, "quantity_target": qty,
                        "sort_order": sort_order})
    if all(t["quantity_target"] == 0 for t in targets):
        return 400, {"detail": "Order must request at least one print"}
    return None, targets


def _batch_refresh_status(con: sqlite3.Connection, batch_id: int) -> bool:
    row = _batch_row(con, batch_id)
    if row is None:
        return False
    status = row["status"] or "active"
    if status == "cancelled":
        return False
    progress = _batch_progress(con, batch_id)
    summary = _batch_summary(progress)
    if status == "active" and _batch_is_fulfilled(progress):
        con.execute("UPDATE print_batches SET status = 'completed', completed_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (batch_id,))
        return True
    if status == "active" and not progress["has_targets"] and summary["completed_count"] == 0:
        settled = summary["pending_count"] == 0 and summary["printing_count"] == 0
        if settled and summary["cancelled_count"] > 0 and summary["failed_count"] == 0 \
                and summary["skipped_count"] == 0:
            con.execute("UPDATE print_batches SET status = 'cancelled' WHERE id = ?", (batch_id,))
            return True
        if settled and summary["failed_count"] > 0 and summary["skipped_count"] == 0:
            con.execute("UPDATE print_batches SET status = 'failed' WHERE id = ?", (batch_id,))
            return True
    if status == "failed" and (summary["pending_count"] > 0 or summary["printing_count"] > 0):
        con.execute("UPDATE print_batches SET status = 'active' WHERE id = ?", (batch_id,))
        return True
    if status == "completed" and not _batch_is_fulfilled(progress):
        con.execute("UPDATE print_batches SET status = 'active', completed_at = NULL WHERE id = ?", (batch_id,))
        return True
    return False


def _batch_actor_uid(actor: dict | None) -> int:
    return _queue_actor_user(actor)


def _batch_validate_source(con: sqlite3.Connection, archive_id: int | None, library_file_id: int | None,
                           actor: dict | None) -> tuple[int | None, object]:
    auth = bool(actor and actor.get("auth_enabled"))
    uid = _batch_actor_uid(actor)
    if archive_id is not None:
        ar = con.execute("SELECT id, created_by_id, deleted_at FROM print_archives WHERE id = ?",
                         (archive_id,)).fetchone()
        if ar is None or ar["deleted_at"] is not None:
            return 404, {"detail": "Archive not found"}
        if auth:
            owns = uid > 0 and ar["created_by_id"] is not None and int(ar["created_by_id"]) == uid
            if not actor.get("can_archive_read_all") and not owns:
                return 404, {"detail": "Archive not found"}
            if not (actor.get("can_archive_reprint_all")
                    or (owns and actor.get("can_archive_reprint_own"))):
                return 403, {"detail": "Permission archives:reprint_own or archives:reprint_all required"}
    if library_file_id is not None:
        lf = con.execute("SELECT id, created_by_id, deleted_at FROM library_files WHERE id = ?",
                         (library_file_id,)).fetchone()
        if lf is None or lf["deleted_at"] is not None:
            return 404, {"detail": "Library file not found"}
        if auth:
            owns = uid > 0 and lf["created_by_id"] is not None and int(lf["created_by_id"]) == uid
            if not actor.get("can_library_read_all") and not owns:
                return 404, {"detail": "Library file not found"}
    return None, None


def _batch_load_for_write(con: sqlite3.Connection, batch_id: int, actor: dict | None) -> sqlite3.Row | None:
    row = _batch_row(con, batch_id)
    if row is None:
        return None
    auth = bool(actor and actor.get("auth_enabled"))
    if auth and row["created_by_id"] is not None:
        uid = _batch_actor_uid(actor)
        if int(row["created_by_id"]) != uid and not actor.get("can_queue_update_all"):
            return None
    return row


def batch_create(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    name = payload.get("name")
    if not isinstance(name, str):
        return 422, {"detail": "Invalid request"}
    name = name.strip()
    if not name:
        return 400, {"detail": "Batch name is required"}
    name = name[:255]
    archive_id = payload.get("archive_id")
    library_file_id = payload.get("library_file_id")
    for val in (archive_id, library_file_id):
        if val is not None and (isinstance(val, bool) or not isinstance(val, int)):
            return 422, {"detail": "Invalid request"}
    archive_id = archive_id or None
    library_file_id = library_file_id or None
    item_ids = payload.get("item_ids")
    if item_ids is not None:
        if not isinstance(item_ids, list) or any(isinstance(v, bool) or not isinstance(v, int) for v in item_ids):
            return 422, {"detail": "Invalid request"}
    project_id = payload.get("project_id")
    if project_id is not None and (isinstance(project_id, bool) or not isinstance(project_id, int)):
        return 422, {"detail": "Invalid request"}
    plans_present = "plates" in payload
    err_status, plate_targets = _batch_validate_targets(payload.get("plates"), plans_present)
    if err_status is not None:
        return err_status, plate_targets
    notes = payload.get("notes")
    if notes is not None and not isinstance(notes, str):
        return 422, {"detail": "Invalid request"}
    due_raw = payload.get("due_date")
    due_date = None
    if due_raw is not None:
        due_date = _queue_parse_scheduled(due_raw)
        if due_date is None:
            return 422, {"detail": "Invalid request"}
    ext_source = payload.get("external_source")
    ext_ref = payload.get("external_ref")
    if ext_source is not None:
        if (not isinstance(ext_source, str) or not (1 <= len(ext_source) <= 32)
                or not re.fullmatch(r"[a-z0-9_-]+", ext_source)):
            return 422, {"detail": "Invalid request"}
    if ext_ref is not None:
        if not isinstance(ext_ref, str) or not (1 <= len(ext_ref) <= 255):
            return 422, {"detail": "Invalid request"}
    if (ext_source is None) != (ext_ref is None):
        return 422, {"detail": "Invalid request"}
    if project_id is not None:
        return 404, {"detail": "Project not found"}
    con = db_connect()
    try:
        src_status, src_body = _batch_validate_source(con, archive_id, library_file_id, actor)
        if src_status is not None:
            return src_status, src_body
        if ext_source is not None:
            existing = con.execute(
                "SELECT id FROM print_batches WHERE external_source = ? AND external_ref = ?",
                (ext_source, ext_ref)).fetchone()
            if existing is not None:
                return 409, {"detail": "A batch for this external_source and external_ref already exists"}
        quantity = len(item_ids) if item_ids else 1
        uid = _batch_actor_uid(actor) or None
        cur = con.execute(
            "INSERT INTO print_batches (name, archive_id, library_file_id, quantity, status, created_by_id, "
            "project_id, due_date, notes, external_source, external_ref) "
            "VALUES (?, ?, ?, ?, 'active', ?, NULL, ?, ?, ?, ?)",
            (name, archive_id, library_file_id, quantity, uid, due_date, notes, ext_source, ext_ref))
        batch_id = int(cur.lastrowid)
        if plate_targets is not None:
            for target in plate_targets:
                con.execute(
                    "INSERT INTO print_batch_plates (batch_id, plate_id, plate_name, quantity_target, sort_order) "
                    "VALUES (?, ?, ?, ?, ?)",
                    (batch_id, target["plate_id"], target["plate_name"], target["quantity_target"],
                     target["sort_order"]))
            quantity = max(1, sum(t["quantity_target"] for t in plate_targets))
            con.execute("UPDATE print_batches SET quantity = ? WHERE id = ?", (quantity, batch_id))
        assigned = 0
        if item_ids:
            actor_uid = _batch_actor_uid(actor)
            can_all = bool(actor and actor.get("can_queue_update_all"))
            for item_id in dict.fromkeys(item_ids):
                row = con.execute("SELECT id, status, batch_id, created_by_id FROM print_queue WHERE id = ?",
                                  (item_id,)).fetchone()
                if row is None or row["status"] != "pending" or row["batch_id"] is not None:
                    continue
                if actor is not None and actor.get("auth_enabled") and not can_all \
                        and (row["created_by_id"] is None or int(row["created_by_id"]) != actor_uid):
                    continue
                con.execute("UPDATE print_queue SET batch_id = ? WHERE id = ?", (batch_id, item_id))
                assigned += 1
            con.execute("UPDATE print_batches SET quantity = ? WHERE id = ?", (max(assigned, 1), batch_id))
        con.commit()
        row = _batch_row(con, batch_id)
        return 200, _batch_response(con, row)
    finally:
        con.close()


def batch_get(batch_id: int, actor: dict | None, read_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _batch_row(con, batch_id)
        if row is None:
            return 404, {"detail": "Batch not found"}
        if not read_all and actor is not None and actor.get("auth_enabled"):
            uid = _batch_actor_uid(actor)
            if row["created_by_id"] is None or int(row["created_by_id"]) != uid:
                return 404, {"detail": "Batch not found"}
        return 200, _batch_response(con, row)
    finally:
        con.close()


def batch_list(status: str | None, ext_source: str | None, ext_ref: str | None,
               actor: dict | None, read_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    sql = ("SELECT b.* FROM print_batches b WHERE "
           "(EXISTS (SELECT 1 FROM print_queue q WHERE q.batch_id = b.id) OR "
           "EXISTS (SELECT 1 FROM print_batch_plates p WHERE p.batch_id = b.id))")
    args: list = []
    if status:
        sql += " AND b.status = ?"
        args.append(status)
    if ext_source is not None:
        sql += " AND b.external_source = ?"
        args.append(ext_source)
    if ext_ref is not None:
        sql += " AND b.external_ref = ?"
        args.append(ext_ref)
    if not read_all and actor is not None and actor.get("auth_enabled"):
        uid = _batch_actor_uid(actor)
        if uid <= 0:
            return 200, []
        sql += " AND b.created_by_id = ?"
        args.append(uid)
    sql += " ORDER BY b.created_at DESC, b.id DESC"
    con = db_connect()
    try:
        rows = con.execute(sql, args).fetchall()
        return 200, [_batch_response(con, r) for r in rows]
    finally:
        con.close()


def batch_update(batch_id: int, payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = _batch_load_for_write(con, batch_id, actor)
        if row is None:
            return 404, {"detail": "Batch not found"}
        sets: list[str] = []
        args: list = []
        if "name" in payload and payload["name"] is not None:
            if not isinstance(payload["name"], str):
                return 422, {"detail": "Invalid request"}
            nm = payload["name"].strip()
            if not nm:
                return 400, {"detail": "Batch name is required"}
            sets.append("name = ?")
            args.append(nm[:255])
        if "status" in payload and payload["status"] is not None:
            if payload["status"] not in ("active", "cancelled"):
                return 422, {"detail": "Invalid request"}
            sets.append("status = ?")
            args.append(payload["status"])
        if "project_id" in payload:
            pid = payload["project_id"]
            if pid is not None:
                if isinstance(pid, bool) or not isinstance(pid, int):
                    return 422, {"detail": "Invalid request"}
                return 404, {"detail": "Project not found"}
            sets.append("project_id = NULL")
        if "due_date" in payload:
            due = payload["due_date"]
            if due is None:
                sets.append("due_date = NULL")
            else:
                parsed = _queue_parse_scheduled(due)
                if parsed is None:
                    return 422, {"detail": "Invalid request"}
                sets.append("due_date = ?")
                args.append(parsed)
        if "notes" in payload:
            notes = payload["notes"]
            if notes is not None and not isinstance(notes, str):
                return 422, {"detail": "Invalid request"}
            sets.append("notes = ?")
            args.append(notes)
        plates_present = "plates" in payload
        err_status, plate_targets = _batch_validate_targets(payload.get("plates"), plates_present)
        if err_status is not None:
            return err_status, plate_targets
        if sets:
            con.execute(f"UPDATE print_batches SET {', '.join(sets)} WHERE id = ?", [*args, batch_id])
        if "status" in payload and payload["status"] == "cancelled":
            con.execute("UPDATE print_batches SET status = 'cancelled' WHERE id = ?", (batch_id,))
        if plate_targets is not None:
            existing = {r["plate_id"]: r for r in con.execute(
                "SELECT plate_id, plate_name, quantity_target, sort_order FROM print_batch_plates "
                "WHERE batch_id = ?", (batch_id,)).fetchall()}
            for target in plate_targets:
                pid = target["plate_id"]
                if pid in existing:
                    old = existing.pop(pid)
                    new_name = target["plate_name"] if target["plate_name"] is not None else old["plate_name"]
                    con.execute(
                        "UPDATE print_batch_plates SET plate_name = ?, quantity_target = ?, sort_order = ? "
                        "WHERE batch_id = ? AND plate_id IS ?",
                        (new_name, target["quantity_target"], target["sort_order"], batch_id, pid))
                else:
                    con.execute(
                        "INSERT INTO print_batch_plates (batch_id, plate_id, plate_name, quantity_target, "
                        "sort_order) VALUES (?, ?, ?, ?, ?)",
                        (batch_id, pid, target["plate_name"], target["quantity_target"], target["sort_order"]))
            for old in existing.values():
                con.execute("DELETE FROM print_batch_plates WHERE batch_id = ? AND plate_id IS ?",
                            (batch_id, old["plate_id"]))
            con.execute("UPDATE print_batches SET quantity = ? WHERE id = ?",
                        (max(1, sum(t["quantity_target"] for t in plate_targets)), batch_id))
        _batch_refresh_status(con, batch_id)
        con.commit()
        row = _batch_row(con, batch_id)
        return 200, _batch_response(con, row)
    finally:
        con.close()


def batch_delete(batch_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": "STORAGE_NOT_READY"}
    con = db_connect()
    try:
        row = _batch_row(con, batch_id)
        if row is None:
            return 404, {"detail": "Batch not found"}
        cur = con.execute(
            "UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP "
            "WHERE batch_id = ? AND status = 'pending'", (batch_id,))
        cancelled = max(int(cur.rowcount), 0)
        con.execute("UPDATE print_batches SET status = 'cancelled' WHERE id = ?", (batch_id,))
        con.commit()
        return 200, {"message": f"Batch cancelled, {cancelled} pending items cancelled"}
    finally:
        con.close()


def batch_ungroup(batch_id: int, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": "STORAGE_NOT_READY"}
    con = db_connect()
    try:
        row = _batch_row(con, batch_id)
        if row is None:
            return 404, {"detail": "Batch not found"}
        auth = bool(actor and actor.get("auth_enabled"))
        uid = _batch_actor_uid(actor)
        can_all = not auth or bool(actor.get("can_queue_update_all"))
        if not can_all and row["created_by_id"] != uid:
            return 404, {"detail": "Batch not found"}
        items = con.execute("SELECT id, created_by_id FROM print_queue WHERE batch_id = ?",
                            (batch_id,)).fetchall()
        ungrouped = 0
        remaining = 0
        for item in items:
            if not can_all and item["created_by_id"] != uid:
                remaining += 1
                continue
            con.execute("UPDATE print_queue SET batch_id = NULL WHERE id = ?", (item["id"],))
            ungrouped += 1
        if remaining == 0:
            con.execute("DELETE FROM print_batch_plates WHERE batch_id = ?", (batch_id,))
            con.execute("DELETE FROM print_batches WHERE id = ?", (batch_id,))
        con.commit()
        return 200, {"ungrouped_count": ungrouped, "message": f"Ungrouped {ungrouped} item(s)"}
    finally:
        con.close()


def batch_dispatch(batch_id: int, payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    plate_filter = payload.get("plate_id")
    if plate_filter is not None and (isinstance(plate_filter, bool) or not isinstance(plate_filter, int)):
        return 422, {"detail": "Invalid request"}
    only_plate = payload.get("only_plate", False)
    if not isinstance(only_plate, bool):
        return 422, {"detail": "Invalid request"}
    limit = payload.get("limit")
    if limit is not None and (isinstance(limit, bool) or not isinstance(limit, int)
                              or limit < 1 or limit > 999):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = _batch_load_for_write(con, batch_id, actor)
        if row is None:
            return 404, {"detail": "Batch not found"}
        if row["status"] == "cancelled":
            return 400, {"detail": "Cannot dispatch a cancelled batch"}
        # Source-file gates for every distinct source among batch items.
        for ar in con.execute("SELECT DISTINCT archive_id FROM print_queue WHERE batch_id = ? "
                              "AND archive_id IS NOT NULL", (batch_id,)).fetchall():
            ar_row = con.execute("SELECT id, deleted_at FROM print_archives WHERE id = ?",
                                 (ar["archive_id"],)).fetchone()
            if ar_row is not None and ar_row["deleted_at"] is None:
                st, body = _batch_validate_source(con, int(ar["archive_id"]), None, actor)
                if st is not None:
                    return st, body
        for lf in con.execute("SELECT DISTINCT library_file_id FROM print_queue WHERE batch_id = ? "
                              "AND library_file_id IS NOT NULL", (batch_id,)).fetchall():
            st, body = _batch_validate_source(con, None, int(lf["library_file_id"]), actor)
            if st is not None:
                return st, body
        progress = _batch_progress(con, batch_id)
        created_ids: list[int] = []
        if progress["has_targets"]:
            targets = [p for p in progress["plates"] if p["remaining"] > 0]
            if only_plate:
                targets = [p for p in targets if p["plate_id"] == plate_filter]
            stranded: list[dict] = []
            auth = bool(actor and actor.get("auth_enabled"))
            review_required = bool(actor and actor.get("auth_enabled")
                                   and not actor.get("can_start_unreviewed")
                                   and not actor.get("can_queue_update_all"))
            dispatcher_uid = _batch_actor_uid(actor) or None
            for plate in targets:
                if limit is not None and len(created_ids) >= limit:
                    break
                src = con.execute(
                    "SELECT * FROM print_queue WHERE batch_id = ? AND plate_id IS ? ORDER BY id DESC LIMIT 1",
                    (batch_id, plate["plate_id"])).fetchone()
                if src is None:
                    stranded.append(plate)
                    continue
                wanted = plate["remaining"]
                if limit is not None:
                    wanted = min(wanted, limit - len(created_ids))
                max_pos = int(con.execute(
                    "SELECT COALESCE(MAX(position), 0) FROM print_queue WHERE status = 'pending'"
                ).fetchone()[0] or 0)
                position = max_pos + 1
                for _ in range(wanted):
                    created_by = dispatcher_uid if dispatcher_uid is not None else src["created_by_id"]
                    printer_id = src["printer_id"]
                    target_model = src["target_model"]
                    ams_mapping = src["ams_mapping"]
                    skip_fc = src["skip_filament_check"]
                    if printer_id is not None and target_model:
                        printer_id = None
                        ams_mapping = None
                        skip_fc = 0
                    manual = bool(src["manual_start"])
                    if review_required:
                        manual = True
                    cur = con.execute(
                        "INSERT INTO print_queue (printer_id, target_model, target_location, "
                        "required_filament_types, archive_id, library_file_id, cost_center_id, estimated_cost, "
                        "project_id, batch_id, position, manual_start, require_previous_success, auto_off_after, "
                        "skip_filament_check, ams_mapping, slicer_ams_mapping, filament_overrides, plate_id, "
                        "print_time_seconds, gcode_injection, bed_levelling, flow_cali, vibration_cali, "
                        "layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, clears_plate, "
                        "preheat_override, preheat_chamber_target_override, label, status, created_by_id) "
                        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
                        "?, ?, ?, ?, ?, ?, 'pending', ?)",
                        (printer_id, target_model, src["target_location"], src["required_filament_types"],
                         src["archive_id"], src["library_file_id"], src["cost_center_id"],
                         src["estimated_cost"], src["project_id"], batch_id, position, 1 if manual else 0,
                         src["require_previous_success"], src["auto_off_after"], skip_fc, ams_mapping,
                         src["slicer_ams_mapping"], src["filament_overrides"], src["plate_id"],
                         src["print_time_seconds"], src["gcode_injection"], src["bed_levelling"],
                         src["flow_cali"], src["vibration_cali"], src["layer_inspect"], src["timelapse"],
                         src["use_ams"], src["nozzle_offset_cali"], src["confirm_outcome"],
                         src["clears_plate"], src["preheat_override"],
                         src["preheat_chamber_target_override"], src["label"], created_by))
                    created_ids.append(int(cur.lastrowid))
                    position += 1
            if not created_ids and stranded:
                names = ", ".join((p["plate_name"] or f"Plate {p['plate_id'] if p['plate_id'] is not None else 1}")
                                  for p in stranded)
                verb = "have" if len(stranded) > 1 else "has"
                con.rollback()
                return 400, {"detail": f"{names} {verb} no queued or finished run to copy settings from. "
                                       "Queue the plate once from the file, then dispatch the rest from here."}
            if created_ids:
                _batch_refresh_status(con, batch_id)
            con.commit()
        else:
            con.commit()
        row = _batch_row(con, batch_id)
        return 200, _batch_response(con, row)
    finally:
        con.close()


def _queue_variants_json(item_id: int) -> list[dict]:
    con = db_connect()
    try:
        rows = con.execute(
            "SELECT v.library_file_id, v.target_model, v.position, v.clears_plate, "
            "v.required_filament_types, v.filament_overrides, v.plate_id, lf.filename AS lf_filename "
            "FROM print_queue_variants v LEFT JOIN library_files lf ON lf.id = v.library_file_id "
            "WHERE v.queue_item_id = ? ORDER BY v.position, v.id", (item_id,)).fetchall()
    finally:
        con.close()
    out = []
    for r in rows:
        out.append({
            "library_file_id": int(r["library_file_id"]),
            "filename": r["lf_filename"] or "",
            "target_model": r["target_model"],
            "position": int(r["position"]),
            "clears_plate": bool(r["clears_plate"]),
            "required_filament_types": _q_json_value(r["required_filament_types"], list),
            "filament_overrides": _q_json_value(r["filament_overrides"], list),
            "plate_id": int(r["plate_id"]) if r["plate_id"] is not None else None,
        })
    return out


def _parse_queue_variants(raw: object) -> tuple[tuple[int, object] | None, list[dict]]:
    if raw is None:
        return None, []
    if not isinstance(raw, list):
        return (422, {"detail": "Invalid request"}), []
    specs: list[dict] = []
    for item in raw:
        if not isinstance(item, dict):
            return (422, {"detail": "Invalid request"}), []
        lid = item.get("library_file_id")
        if isinstance(lid, bool) or not isinstance(lid, int):
            return (422, {"detail": "Invalid request"}), []
        tm = item.get("target_model")
        if tm is not None and (not isinstance(tm, str) or len(tm) > 50):
            return (422, {"detail": "Invalid request"}), []
        plate = item.get("plate_id")
        if plate is not None and (isinstance(plate, bool) or not isinstance(plate, int)):
            return (422, {"detail": "Invalid request"}), []
        ams_json = None
        if item.get("ams_mapping") is not None:
            good, ams_json = _q_int_list(item["ams_mapping"])
            if not good:
                return (422, {"detail": "Invalid request"}), []
        nozzle_json = None
        if item.get("nozzle_mapping") is not None:
            good, nozzle_json = _q_int_list(item["nozzle_mapping"])
            if not good:
                return (422, {"detail": "Invalid request"}), []
        rack_json = None
        if item.get("nozzle_rack_choice") is not None:
            rack = item["nozzle_rack_choice"]
            if not isinstance(rack, dict):
                return (422, {"detail": "Invalid request"}), []
            try:
                cleaned = {int(k): int(v) for k, v in rack.items() if not isinstance(v, bool)}
                if len(cleaned) != len(rack) or any(isinstance(v, bool) for v in rack.values()):
                    return (422, {"detail": "Invalid request"}), []
                rack_json = json.dumps(cleaned, separators=(",", ":"))
            except (TypeError, ValueError):
                return (422, {"detail": "Invalid request"}), []
        overrides_json = None
        override_types: list[str] = []
        if item.get("filament_overrides") is not None:
            good, overrides_json, override_types = _q_overrides(item["filament_overrides"])
            if not good:
                return (422, {"detail": "Invalid request"}), []
        clears = item.get("clears_plate")
        if clears is not None and not isinstance(clears, bool):
            return (422, {"detail": "Invalid request"}), []
        specs.append({"library_file_id": lid, "target_model": tm, "plate_id": plate,
                      "ams_mapping": ams_json, "nozzle_mapping": nozzle_json,
                      "nozzle_rack_choice": rack_json, "filament_overrides": overrides_json,
                      "override_types": override_types, "clears_plate": clears})
    return None, specs


def _resolve_queue_variants(con: sqlite3.Connection, specs: list[dict],
                            actor: dict) -> tuple[int, object] | list[dict]:
    file_ids = [s["library_file_id"] for s in specs]
    if len(set(file_ids)) != len(file_ids):
        return 400, {"detail": "The same file cannot be listed twice as a variant"}
    resolved: list[dict] = []
    seen_models: dict[str, str] = {}
    any_active = False
    auth = bool(actor.get("auth_enabled"))
    uid = _queue_actor_user(actor)
    for position, spec in enumerate(specs):
        lf = con.execute("SELECT id, created_by_id, deleted_at, filename, file_path, file_metadata, "
                         "clears_plate FROM library_files WHERE id = ?", (spec["library_file_id"],)).fetchone()
        if lf is None or lf["deleted_at"] is not None:
            return 404, {"detail": f"Library file not found: {spec['library_file_id']}"}
        if auth:
            owns = uid > 0 and lf["created_by_id"] is not None and int(lf["created_by_id"]) == uid
            if not actor.get("can_library_read_all") and not owns:
                return 404, {"detail": f"Library file not found: {spec['library_file_id']}"}
        valid, reason = _lib_valid_filename(lf["filename"])
        if not valid:
            return 400, {"detail": reason}
        meta = {}
        if lf["file_metadata"]:
            try:
                parsed = json.loads(lf["file_metadata"])
                if isinstance(parsed, dict):
                    meta = parsed
            except (json.JSONDecodeError, TypeError):
                meta = {}
        sliced_for = meta.get("sliced_for_model") if isinstance(meta.get("sliced_for_model"), str) else ""
        model = _queue_normalize_model(spec["target_model"] or sliced_for)
        if not model:
            return 400, {"detail": f"{lf['filename']} does not say which printer it was sliced for "
                                  f"\u2014 set its target model explicitly"}
        mismatch = _queue_gcode_mismatch(sliced_for, model)
        if mismatch:
            return 400, {"detail": mismatch.replace("cannot be dispatched", "cannot be dispatched", 1)
                         if False else f"{lf['filename']} was sliced for {sliced_for} and cannot be dispatched "
                                      f"to {model} printers"}
        active_row = con.execute(
            "SELECT model FROM printers WHERE lower(model) = lower(?) AND is_active = 1 ORDER BY id LIMIT 1",
            (model,)).fetchone()
        if active_row is not None:
            model = active_row["model"] or model
            any_active = True
        key = model.lower()
        if key in seen_models:
            other = seen_models[key]
            return 400, {"detail": f"{lf['filename']} and {other} are both for {model} \u2014 "
                                  f"variants must target different printers"}
        seen_models[key] = lf["filename"]
        required_types: set[str] = set()
        file_path = SIM_DATA / lf["file_path"]
        try:
            content = file_path.read_bytes()
            types = _queue_used_filament_types(content, spec["plate_id"])
            required_types.update(types)
        except OSError:
            pass
        if spec["override_types"]:
            required_types.update(spec["override_types"])
        required_json = json.dumps(sorted(required_types), separators=(",", ":")) if required_types else None
        print_time = meta.get("print_time_seconds")
        if not (isinstance(print_time, (int, float)) and not isinstance(print_time, bool) and print_time > 0):
            print_time = None
        else:
            print_time = int(print_time)
        file_clears = bool(lf["clears_plate"])
        spec_clears = spec["clears_plate"]
        resolved.append({
            "position": position,
            "library_file_id": int(lf["id"]),
            "target_model": model,
            "plate_id": spec["plate_id"],
            "ams_mapping": spec["ams_mapping"],
            "nozzle_mapping": spec["nozzle_mapping"],
            "nozzle_rack_choice": spec["nozzle_rack_choice"],
            "filament_overrides": spec["filament_overrides"],
            "required_filament_types": required_json,
            "print_time_seconds": print_time,
            "clears_plate": bool(spec_clears) if spec_clears is not None else file_clears,
            "file_clears": file_clears,
            "spec_clears": spec_clears,
        })
    if not any_active:
        return 400, {"detail": f"No active printers for any of: {', '.join(seen_models)}"}
    return resolved


def queue_create(payload: object, actor: dict) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    vals: dict[str, int | None] = {}
    for key in ("archive_id", "library_file_id", "printer_id", "plate_id", "quantity", "insert_position",
                "preheat_chamber_target_override", "project_id", "batch_id"):
        ok, val = _q_opt_int(payload, key)
        if not ok:
            return 422, {"detail": "Invalid request"}
        vals[key] = val
    archive_id = vals["archive_id"] or 0
    if archive_id < 0:
        archive_id = 0
    library_file_id = vals["library_file_id"] or 0
    if library_file_id < 0:
        library_file_id = 0
    var_err, parsed_variants = _parse_queue_variants(payload.get("variants") if "variants" in payload else None)
    if var_err is not None:
        return var_err
    is_variants = bool(parsed_variants)
    if is_variants:
        if vals["printer_id"]:
            return 400, {"detail": "Cannot specify both printer_id and variants \u2014 pick a printer or offer "
                                  "alternatives"}
        if (vals["archive_id"] not in (None, 0)) or (vals["library_file_id"] not in (None, 0)):
            return 400, {"detail": "Cannot combine variants with archive_id or library_file_id \u2014 the variants "
                                  "are the files"}
    if archive_id == 0 and library_file_id == 0 and not is_variants:
        return 400, {"detail": "Either archive_id or library_file_id must be provided"}
    if archive_id != 0:
        library_file_id = 0
    use_library = library_file_id != 0
    if vals["project_id"] is not None:
        return 404, {"detail": "Project not found"}
    requested_batch_id = vals["batch_id"]
    plate_id = vals["plate_id"] or 0
    if plate_id <= 0:
        plate_id = 0
    quantity = vals["quantity"] if vals["quantity"] is not None else 1
    quantity = max(1, quantity)
    if quantity > 100:
        return 422, {"detail": "Invalid request"}
    preheat_present = vals["preheat_chamber_target_override"] is not None
    preheat_chamber = vals["preheat_chamber_target_override"] or 0
    if preheat_present and not (0 <= preheat_chamber <= 65):
        return 422, {"detail": "Invalid request"}
    insert_position = vals["insert_position"]
    ins_pos_present = insert_position is not None

    def opt_str(key: str, max_len: int) -> tuple[bool, str | None]:
        if key not in payload or payload[key] is None:
            return True, None
        value = payload[key]
        if not isinstance(value, str) or len(value) > max_len:
            return False, None
        return True, value

    def opt_bool(key: str, default: bool = False) -> tuple[bool, bool]:
        if key not in payload or payload[key] is None:
            return True, default
        if not isinstance(payload[key], bool):
            return False, default
        return True, payload[key]

    ok, target_model_raw = opt_str("target_model", 50)
    ok2, target_location = opt_str("target_location", 100)
    if not (ok and ok2):
        return 422, {"detail": "Invalid request"}
    bools: dict[str, bool] = {}
    for key, default in (("require_previous_success", False), ("auto_off_after", False), ("manual_start", False),
                         ("skip_filament_check", False), ("vibration_cali", True), ("layer_inspect", False),
                         ("timelapse", False), ("use_ams", True), ("confirm_outcome", False),
                         ("clears_plate", False), ("gcode_injection", False), ("insert_at_top", False)):
        good, value = opt_bool(key, default)
        if not good:
            return 422, {"detail": "Invalid request"}
        bools[key] = value
    has_clear_plate = "clears_plate" in payload and payload["clears_plate"] is not None
    clear_plate = bools["clears_plate"]
    tris: dict[str, str] = {}
    for key in ("bed_levelling", "flow_cali", "nozzle_offset_cali"):
        if key not in payload or payload[key] is None:
            tris[key] = "auto"
        else:
            tri = _q_tristate(payload[key])
            if tri is None:
                return 422, {"detail": "Invalid request"}
            tris[key] = tri
    label: str | None = None
    if "label" in payload and payload["label"] is not None:
        if not isinstance(payload["label"], str) or len(payload["label"].strip()) > 100:
            return 422, {"detail": "Invalid request"}
        label = payload["label"].strip() or None
    ams_json: str | None = None
    if "ams_mapping" in payload and payload["ams_mapping"] is not None:
        good, ams_json = _q_int_list(payload["ams_mapping"])
        if not good:
            return 422, {"detail": "Invalid request"}
    overrides_json: str | None = None
    override_types: list[str] = []
    if "filament_overrides" in payload and payload["filament_overrides"] is not None:
        good, overrides_json, override_types = _q_overrides(payload["filament_overrides"])
        if not good:
            return 422, {"detail": "Invalid request"}
    preheat_override = "inherit"
    if "preheat_override" in payload and payload["preheat_override"] is not None:
        value = payload["preheat_override"]
        if not isinstance(value, str) or value not in ("inherit", "on", "off"):
            return 422, {"detail": "Invalid request"}
        preheat_override = value
    scheduled_time: str | None = None
    if "scheduled_time" in payload and payload["scheduled_time"] is not None:
        scheduled_time = _queue_parse_scheduled(payload["scheduled_time"])
        if scheduled_time is None:
            return 422, {"detail": "Invalid request"}
    has_printer = "printer_id" in payload and payload["printer_id"] is not None
    printer_id = vals["printer_id"] or 0
    target_model = _queue_normalize_model(target_model_raw or "")
    if has_printer and target_model:
        return 400, {"detail": "Cannot specify both printer_id and target_model"}
    if not has_printer and not (target_model_raw or ""):
        overrides_json = None
    variant_values: list[dict] = []
    con = db_connect()
    try:
        printer_model = None
        if has_printer:
            row = con.execute("SELECT model FROM printers WHERE id = ?", (printer_id,)).fetchone()
            if row is None:
                return 400, {"detail": "Printer not found"}
            printer_model = row["model"] or ""
        canonical = ""
        if is_variants:
            vres = _resolve_queue_variants(con, parsed_variants, actor)
            if isinstance(vres, tuple):
                return vres
            variant_values = vres
            canonical = variant_values[0]["target_model"]
        elif target_model:
            row = con.execute(
                "SELECT model FROM printers WHERE lower(model) = lower(?) AND is_active = 1 ORDER BY id LIMIT 1",
                (target_model,)).fetchone()
            if row is None:
                return 400, {"detail": f"No active printers for model: {target_model}"}
            canonical = row["model"] or target_model
        sliced_for = ""
        filament_csv = ""
        cached_time = None
        base_clears = False
        if use_library:
            lf = con.execute(
                "SELECT created_by_id, deleted_at, filename, thumbnail_path, file_metadata, clears_plate "
                "FROM library_files WHERE id = ?", (library_file_id,)).fetchone()
            if lf is None or lf["deleted_at"] is not None:
                return 404, {"detail": "Library file not found"}
            if actor.get("auth_enabled"):
                owns = _queue_actor_user(actor) > 0 and lf["created_by_id"] is not None \
                    and lf["created_by_id"] == _queue_actor_user(actor)
                if not actor.get("can_library_read_all") and not owns:
                    return 404, {"detail": "Library file not found"}
            lf_meta = {}
            if lf["file_metadata"]:
                try:
                    parsed = json.loads(lf["file_metadata"])
                    if isinstance(parsed, dict):
                        lf_meta = parsed
                except (json.JSONDecodeError, TypeError):
                    lf_meta = {}
            sliced_for = lf_meta.get("sliced_for_model") if isinstance(lf_meta.get("sliced_for_model"), str) else ""
            filament_csv = lf_meta.get("filament_type") if isinstance(lf_meta.get("filament_type"), str) else ""
            pt = lf_meta.get("print_time_seconds")
            if isinstance(pt, (int, float)) and not isinstance(pt, bool) and pt > 0:
                cached_time = int(pt)
            base_clears = bool(lf["clears_plate"])
        elif not is_variants:
            ar = con.execute(
                "SELECT created_by_id, deleted_at, sliced_for_model, filament_type, print_time_seconds, filename "
                "FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
            if ar is None or ar["deleted_at"] is not None:
                return 404, {"detail": "Archive not found"}
            if actor.get("auth_enabled"):
                owns = _queue_actor_user(actor) > 0 and ar["created_by_id"] is not None \
                    and ar["created_by_id"] == _queue_actor_user(actor)
                if not actor.get("can_archive_read_all") and not owns:
                    return 404, {"detail": "Archive not found"}
                if not (actor.get("can_archive_reprint_all") or (owns and actor.get("can_archive_reprint_own"))):
                    return 403, {"detail": "Permission archives:reprint_own or archives:reprint_all required"}
            sliced_for = ar["sliced_for_model"] or ""
            filament_csv = ar["filament_type"] or ""
            cached_time = ar["print_time_seconds"]
        if is_variants:
            estimates = [v["print_time_seconds"] for v in variant_values if v["print_time_seconds"]]
            cached_time = min(estimates) if estimates else None
        gate_model = canonical or printer_model or ""
        mismatch = _queue_gcode_mismatch(sliced_for, gate_model)
        if mismatch and not is_variants:
            return 400, {"detail": mismatch}
        if is_variants:
            eff_clear = clear_plate if has_clear_plate else all(v["clears_plate"] for v in variant_values)
            switches = any(
                (clear_plate if has_clear_plate else v["spec_clears"]) is True and not v["file_clears"]
                for v in variant_values)
            if switches and actor.get("auth_enabled") and not actor.get("can_clear_plate"):
                return 403, {"detail": "Setting clears_plate requires printers:clear_plate"}
        else:
            eff_clear = base_clears if (use_library and not has_clear_plate) else clear_plate
            if eff_clear and not base_clears and actor.get("auth_enabled") and not actor.get("can_clear_plate"):
                return 403, {"detail": "Setting clears_plate requires printers:clear_plate"}
        required_types = None
        if canonical:
            types = {t.strip() for t in filament_csv.split(",") if t.strip()}
            types.update(override_types)
            if types:
                required_types = json.dumps(sorted(types), separators=(",", ":"))
        manual_start = bool(bools["manual_start"])
        if _queue_review_required(actor):
            manual_start = True
        max_pos = int(con.execute(
            "SELECT COALESCE(MAX(position), 0) FROM print_queue WHERE status = 'pending'").fetchone()[0] or 0)
        start_position = max_pos + 1
        if bools["insert_at_top"] or ins_pos_present:
            insert_pos = max(1, int(insert_position)) if ins_pos_present else 1
            insert_pos = min(insert_pos, max_pos + 1)
            con.execute("UPDATE print_queue SET position = position + ? WHERE status = 'pending' AND position >= ?",
                        (quantity, insert_pos))
            start_position = insert_pos
        created_by = _queue_actor_user(actor) or None
        use_batch_id: int | None = None
        if requested_batch_id is not None:
            b_row = con.execute("SELECT id, status, created_by_id FROM print_batches WHERE id = ?",
                                (requested_batch_id,)).fetchone()
            if b_row is None:
                return 404, {"detail": "Batch not found"}
            if b_row["status"] not in ("active", "failed"):
                return 400, {"detail": "Cannot add items to a non-active batch"}
            if actor.get("auth_enabled") and b_row["created_by_id"] is not None \
                    and int(b_row["created_by_id"]) != _queue_actor_user(actor) \
                    and not actor.get("can_queue_update_all"):
                return 404, {"detail": "Batch not found"}
            if b_row["status"] == "failed":
                con.execute("UPDATE print_batches SET status = 'active' WHERE id = ?", (requested_batch_id,))
            use_batch_id = int(b_row["id"])
        elif quantity > 1:
            batch_base = "Batch"
            if is_variants:
                lf_row = con.execute("SELECT filename, file_metadata FROM library_files WHERE id = ?",
                                     (variant_values[0]["library_file_id"],)).fetchone()
                if lf_row is not None:
                    lf_name = _todo_library_display(lf_row["file_metadata"], lf_row["filename"])
                    if lf_name:
                        batch_base = lf_name
            elif use_library:
                lf_row = con.execute("SELECT filename, file_metadata FROM library_files WHERE id = ?",
                                     (library_file_id,)).fetchone()
                if lf_row is not None:
                    lf_name = _todo_library_display(lf_row["file_metadata"], lf_row["filename"])
                    if lf_name:
                        batch_base = lf_name
            else:
                ar_row = con.execute("SELECT print_name, filename FROM print_archives WHERE id = ?",
                                     (archive_id,)).fetchone()
                if ar_row is not None:
                    batch_base = ar_row["print_name"] or ar_row["filename"] or "Batch"
            batch_base = str(batch_base).replace(".gcode.3mf", "").replace(".3mf", "")
            cur_b = con.execute(
                "INSERT INTO print_batches (name, archive_id, library_file_id, quantity, status, created_by_id) "
                "VALUES (?, ?, ?, ?, 'active', ?)",
                (f"{batch_base} \u00d7{quantity}", None if use_library else archive_id,
                 library_file_id if use_library else None, quantity, created_by))
            use_batch_id = int(cur_b.lastrowid)
        first_id = 0
        inserted_queue_ids: list[int] = []
        for i in range(quantity):
            cur = con.execute(
                "INSERT INTO print_queue (printer_id, target_model, target_location, required_filament_types, "
                "archive_id, library_file_id, batch_id, position, scheduled_time, manual_start, "
                "require_previous_success, auto_off_after, skip_filament_check, "
                "ams_mapping, filament_overrides, plate_id, print_time_seconds, gcode_injection, bed_levelling, "
                "flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, "
                "clears_plate, preheat_override, preheat_chamber_target_override, label, status, created_by_id) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'pending', ?)",
                (printer_id if has_printer else None, canonical or None, target_location, required_types,
                 None if (use_library or archive_id == 0) else archive_id,
                 library_file_id if use_library else None,
                 use_batch_id, start_position + i, scheduled_time, 1 if manual_start else 0,
                 1 if bools["require_previous_success"] else 0, 1 if bools["auto_off_after"] else 0,
                 1 if bools["skip_filament_check"] else 0, ams_json,
                 overrides_json, plate_id if plate_id > 0 else None, cached_time,
                 1 if bools["gcode_injection"] else 0, tris["bed_levelling"], tris["flow_cali"],
                 1 if bools["vibration_cali"] else 0, 1 if bools["layer_inspect"] else 0,
                 1 if bools["timelapse"] else 0, 1 if bools["use_ams"] else 0, tris["nozzle_offset_cali"],
                 1 if bools["confirm_outcome"] else 0, 1 if eff_clear else 0, preheat_override,
                 preheat_chamber if preheat_present else None, label, created_by))
            if i == 0:
                first_id = int(cur.lastrowid)
            inserted_queue_ids.append(int(cur.lastrowid))
        if is_variants:
            for item_id in inserted_queue_ids:
                for value in variant_values:
                    con.execute(
                        "INSERT INTO print_queue_variants (queue_item_id, position, library_file_id, target_model, "
                        "plate_id, ams_mapping, nozzle_mapping, nozzle_rack_choice, filament_overrides, "
                        "required_filament_types, print_time_seconds, clears_plate) "
                        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                        (item_id, value["position"], value["library_file_id"], value["target_model"],
                         value["plate_id"], value["ams_mapping"], value["nozzle_mapping"],
                         value["nozzle_rack_choice"], value["filament_overrides"],
                         value["required_filament_types"], value["print_time_seconds"],
                         1 if value["clears_plate"] else 0))
        con.commit()
    finally:
        con.close()
    return queue_get(first_id)


def _queue_item_sliced_for(con: sqlite3.Connection, row: sqlite3.Row) -> str:
    """sliced_for_model of the item's archive, or of its library file metadata."""
    if row["archive_id"] is not None:
        ar = con.execute("SELECT sliced_for_model, deleted_at FROM print_archives WHERE id = ?",
                         (row["archive_id"],)).fetchone()
        if ar is not None and ar["deleted_at"] is None:
            return ar["sliced_for_model"] or ""
        return ""
    if row["library_file_id"] is not None:
        lf = con.execute("SELECT file_metadata, deleted_at FROM library_files WHERE id = ?",
                         (row["library_file_id"],)).fetchone()
        if lf is not None and lf["deleted_at"] is None and lf["file_metadata"]:
            try:
                meta = json.loads(lf["file_metadata"])
            except (json.JSONDecodeError, TypeError):
                return ""
            if isinstance(meta, dict) and isinstance(meta.get("sliced_for_model"), str):
                return meta["sliced_for_model"]
    return ""


def queue_update(item_id: int, payload: object, actor: dict, can_modify_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Queue item not found"}
        if not can_modify_all and not _queue_actor_owns(actor, row):
            return 403, {"detail": "You can only update your own queue items"}
        if (row["status"] or "pending") != "pending":
            return 400, {"detail": "Can only update pending items"}
        data = dict(row)
        ok, position_val = _q_opt_int(payload, "position")
        if not ok:
            return 422, {"detail": "Invalid request"}
        ok, plate_val = _q_opt_int(payload, "plate_id")
        if not ok:
            return 422, {"detail": "Invalid request"}
        ok, preheat_val = _q_opt_int(payload, "preheat_chamber_target_override")
        if not ok:
            return 422, {"detail": "Invalid request"}
        ok, printer_val = _q_opt_int(payload, "printer_id")
        if not ok:
            return 422, {"detail": "Invalid request"}
        printer_present = "printer_id" in payload and payload["printer_id"] is not None

        def opt_str(key: str, max_len: int) -> tuple[bool, str | None]:
            if key not in payload or payload[key] is None:
                return True, None
            value = payload[key]
            if not isinstance(value, str) or len(value) > max_len:
                return False, None
            return True, value

        def bool_update(key: str) -> tuple[bool, bool | None]:
            if key not in payload or payload[key] is None:
                return True, None
            if not isinstance(payload[key], bool):
                return False, None
            return True, payload[key]

        ok, target_model_val = opt_str("target_model", 50)
        ok2, target_location_val = opt_str("target_location", 100)
        if not (ok and ok2):
            return 422, {"detail": "Invalid request"}
        target_model_present = "target_model" in payload and payload["target_model"] is not None
        target_location_present = "target_location" in payload and payload["target_location"] is not None
        for key, col in (("require_previous_success", "require_previous_success"), ("auto_off_after", "auto_off_after"),
                         ("skip_filament_check", "skip_filament_check"), ("vibration_cali", "vibration_cali"),
                         ("layer_inspect", "layer_inspect"), ("timelapse", "timelapse"), ("use_ams", "use_ams"),
                         ("confirm_outcome", "confirm_outcome"), ("clears_plate", "clears_plate"),
                         ("gcode_injection", "gcode_injection")):
            good, value = bool_update(key)
            if not good:
                return 422, {"detail": "Invalid request"}
            if value is not None:
                data[col] = 1 if value else 0
        manual_start_present = "manual_start" in payload and payload["manual_start"] is not None
        manual_start_val = False
        if manual_start_present:
            if not isinstance(payload["manual_start"], bool):
                return 422, {"detail": "Invalid request"}
            manual_start_val = payload["manual_start"]
        for key in ("bed_levelling", "flow_cali", "nozzle_offset_cali"):
            if key in payload and payload[key] is not None:
                tri = _q_tristate(payload[key])
                if tri is None:
                    return 422, {"detail": "Invalid request"}
                data[key] = tri
        if "preheat_override" in payload and payload["preheat_override"] is not None:
            value = payload["preheat_override"]
            if not isinstance(value, str) or value not in ("inherit", "on", "off"):
                return 422, {"detail": "Invalid request"}
            data["preheat_override"] = value
        if "scheduled_time" in payload:
            if payload["scheduled_time"] is None:
                data["scheduled_time"] = None
            else:
                parsed = _queue_parse_scheduled(payload["scheduled_time"])
                if parsed is None:
                    return 422, {"detail": "Invalid request"}
                data["scheduled_time"] = parsed
        if "preheat_chamber_target_override" in payload:
            if preheat_val is None:
                data["preheat_chamber_target_override"] = None
            else:
                if not (0 <= preheat_val <= 65):
                    return 422, {"detail": "Invalid request"}
                data["preheat_chamber_target_override"] = preheat_val
        overrides_present = False
        overrides_json = None
        if "filament_overrides" in payload:
            if payload["filament_overrides"] is None:
                data["filament_overrides"] = None
            else:
                good, overrides_json, _types = _q_overrides(payload["filament_overrides"])
                if not good:
                    return 422, {"detail": "Invalid request"}
                overrides_present = True
        if "ams_mapping" in payload:
            if payload["ams_mapping"] is None:
                data["ams_mapping"] = None
            else:
                good, ams_json = _q_int_list(payload["ams_mapping"])
                if not good:
                    return 422, {"detail": "Invalid request"}
                data["ams_mapping"] = ams_json
        label_present = False
        label_val: str | None = None
        if "label" in payload:
            label_present = True
            if payload["label"] is not None:
                if not isinstance(payload["label"], str) or len(payload["label"].strip()) > 100:
                    return 422, {"detail": "Invalid request"}
                label_val = payload["label"].strip() or None

        old_manual_start = bool(row["manual_start"])
        if old_manual_start and manual_start_present and not manual_start_val:
            may_start = bool(can_modify_all) or not actor.get("auth_enabled") or (
                not _queue_review_required(actor)
                and (row["created_by_id"] is None or row["created_by_id"] == _queue_actor_user(actor)))
            if not may_start:
                return 403, {"detail": "This job waits for review: someone who can manage all queue jobs has to start it"}
        if manual_start_present:
            data["manual_start"] = 1 if manual_start_val else 0

        eff_has_printer = row["printer_id"] is not None
        if printer_present:
            eff_has_printer = printer_val != 0
        elif "printer_id" in payload and payload["printer_id"] is None:
            eff_has_printer = False
        if target_model_present:
            eff_target = _queue_normalize_model(target_model_val or "")
        elif "target_model" in payload and payload["target_model"] is None:
            eff_target = ""
        else:
            eff_target = row["target_model"] or ""
        if eff_has_printer and eff_target:
            return 400, {"detail": "Cannot specify both printer_id and target_model"}
        if not row["clears_plate"] and data["clears_plate"] and actor.get("auth_enabled") \
                and not actor.get("can_clear_plate"):
            return 403, {"detail": "Setting clears_plate requires printers:clear_plate"}

        if printer_present:
            if printer_val <= 0:
                return 400, {"detail": "Printer not found"}
            p_row = con.execute("SELECT model FROM printers WHERE id = ?", (printer_val,)).fetchone()
            if p_row is None:
                return 400, {"detail": "Printer not found"}
            mismatch = _queue_gcode_mismatch(_queue_item_sliced_for(con, row), p_row["model"] or "")
            if mismatch:
                return 400, {"detail": mismatch}
            data["printer_id"] = printer_val
        elif "printer_id" in payload and payload["printer_id"] is None:
            data["printer_id"] = None
        if target_model_present:
            norm = _queue_normalize_model(target_model_val or "")
            if not norm:
                data["target_model"] = None
            else:
                a_row = con.execute(
                    "SELECT model FROM printers WHERE lower(model) = lower(?) AND is_active = 1 ORDER BY id LIMIT 1",
                    (norm,)).fetchone()
                if a_row is None:
                    return 400, {"detail": f"No active printers for model: {norm}"}
                canonical = a_row["model"] or norm
                mismatch = _queue_gcode_mismatch(_queue_item_sliced_for(con, row), canonical)
                if mismatch:
                    return 400, {"detail": mismatch}
                data["target_model"] = canonical
        elif "target_model" in payload and payload["target_model"] is None:
            data["target_model"] = None
        if target_location_present:
            data["target_location"] = target_location_val
        elif "target_location" in payload and payload["target_location"] is None:
            data["target_location"] = None
        if data.get("target_model") and data["printer_id"] is None:
            data["ams_mapping"] = None
            if row["printer_id"] is not None and "skip_filament_check" not in payload:
                data["skip_filament_check"] = 0
        if overrides_present:
            data["filament_overrides"] = overrides_json
        elif "filament_overrides" in payload and payload["filament_overrides"] is None:
            data["filament_overrides"] = None
        if "plate_id" in payload:
            data["plate_id"] = plate_val if (plate_val is not None and plate_val > 0) else None
        if position_val is not None:
            data["position"] = position_val
        if label_present:
            data["label"] = label_val
        con.execute(
            "UPDATE print_queue SET printer_id = ?, target_model = ?, target_location = ?, position = ?, "
            "scheduled_time = ?, manual_start = ?, require_previous_success = ?, auto_off_after = ?, ams_mapping = ?, "
            "filament_overrides = ?, plate_id = ?, skip_filament_check = ?, bed_levelling = ?, flow_cali = ?, "
            "vibration_cali = ?, layer_inspect = ?, timelapse = ?, use_ams = ?, nozzle_offset_cali = ?, "
            "confirm_outcome = ?, clears_plate = ?, preheat_override = ?, preheat_chamber_target_override = ?, "
            "label = ?, gcode_injection = ? WHERE id = ?",
            (data["printer_id"], data["target_model"], data["target_location"], data["position"],
             data["scheduled_time"], data["manual_start"], data["require_previous_success"], data["auto_off_after"],
             data["ams_mapping"], data["filament_overrides"], data["plate_id"], data["skip_filament_check"],
             data["bed_levelling"], data["flow_cali"], data["vibration_cali"], data["layer_inspect"],
             data["timelapse"], data["use_ams"], data["nozzle_offset_cali"], data["confirm_outcome"],
             data["clears_plate"], data["preheat_override"], data["preheat_chamber_target_override"], data["label"],
             data["gcode_injection"], item_id))
        con.commit()
    finally:
        con.close()
    return queue_get(item_id)


def queue_bulk_update(payload: object, actor: dict | None, can_modify_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    ids = payload.get("item_ids")
    if not isinstance(ids, list) or not all(_q_is_int(x) for x in ids):
        return 422, {"detail": "Invalid request"}
    item_ids = [int(x) for x in ids]
    update: dict = {}
    if "printer_id" in payload:
        value = payload["printer_id"]
        if value is None:
            update["printer_id"] = None
        elif _q_is_int(value):
            update["printer_id"] = int(value)
        else:
            return 422, {"detail": "Invalid request"}
    if "scheduled_time" in payload:
        value = payload["scheduled_time"]
        if value is None:
            update["scheduled_time"] = None
        else:
            parsed = _queue_parse_scheduled(value)
            if parsed is None:
                return 422, {"detail": "Invalid request"}
            update["scheduled_time"] = parsed
    for key in ("require_previous_success", "auto_off_after", "manual_start", "vibration_cali", "layer_inspect",
                "timelapse", "use_ams", "confirm_outcome", "clears_plate", "gcode_injection"):
        if key in payload and payload[key] is not None:
            if not isinstance(payload[key], bool):
                return 422, {"detail": "Invalid request"}
            update[key] = payload[key]
    for key in ("bed_levelling", "flow_cali", "nozzle_offset_cali"):
        if key in payload and payload[key] is not None:
            tri = _q_tristate(payload[key])
            if tri is None:
                return 422, {"detail": "Invalid request"}
            update[key] = tri
    if "preheat_override" in payload and payload["preheat_override"] is not None:
        value = payload["preheat_override"]
        if not isinstance(value, str) or value not in ("inherit", "on", "off"):
            return 422, {"detail": "Invalid request"}
        update["preheat_override"] = value
    if "preheat_chamber_target_override" in payload:
        value = payload["preheat_chamber_target_override"]
        if value is None:
            update["preheat_chamber_target_override"] = None
        elif _q_is_int(value) and 0 <= int(value) <= 65:
            update["preheat_chamber_target_override"] = int(value)
        else:
            return 422, {"detail": "Invalid request"}
    if "label" in payload:
        value = payload["label"]
        if value is None:
            update["label"] = None
        elif isinstance(value, str) and len(value.strip()) <= 100:
            update["label"] = value.strip() or None
        else:
            return 422, {"detail": "Invalid request"}
    if "cost_center_id" in payload:
        value = payload["cost_center_id"]
        if value is not None and not _q_is_int(value):
            return 422, {"detail": "Invalid request"}
        update["cost_center_id"] = None if value is None else int(value)
    if "estimated_cost" in payload:
        value = payload["estimated_cost"]
        ok = False
        if value is None:
            ok = True
        elif isinstance(value, bool):
            ok = False
        elif isinstance(value, (int, float)):
            ok = math.isfinite(float(value))
        elif isinstance(value, str) and value.strip():
            try:
                ok = math.isfinite(float(value.strip()))
            except ValueError:
                ok = False
        if not ok:
            return 422, {"detail": "Invalid request"}
        update["estimated_cost"] = value
    if not item_ids:
        return 400, {"detail": "No item IDs provided"}
    if not update:
        return 400, {"detail": "No fields to update"}
    con = db_connect()
    try:
        bulk_model: str | None = None
        if "printer_id" in update and update["printer_id"] is not None:
            pr = con.execute("SELECT model FROM printers WHERE id = ?", (update["printer_id"],)).fetchone()
            if pr is None:
                return 400, {"detail": "Printer not found"}
            bulk_model = pr["model"] if isinstance(pr["model"], str) else ""
        rows: list[dict] = []
        seen: set[int] = set()
        for iid in item_ids:
            if iid in seen:
                continue
            seen.add(iid)
            row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (iid,)).fetchone()
            if row is not None:
                rows.append(dict(row))
        if update.get("clears_plate") is True:
            for row in rows:
                if (row["status"] or "pending") != "pending":
                    continue
                if not can_modify_all and not _queue_actor_owns(actor, row):
                    continue
                if not row["clears_plate"]:
                    if actor and actor.get("auth_enabled") and not actor.get("can_clear_plate"):
                        return 403, {"detail": "Setting clears_plate requires printers:clear_plate"}
        updated = skipped = mismatched = 0
        for row in rows:
            if (row["status"] or "pending") != "pending":
                skipped += 1
                continue
            if not can_modify_all and not _queue_actor_owns(actor, row):
                skipped += 1
                continue
            if row["manual_start"] and "manual_start" in update and update["manual_start"] is False:
                may_start = bool(can_modify_all) or not actor or not actor.get("auth_enabled") or (
                    not _queue_review_required(actor)
                    and (row["created_by_id"] is None or row["created_by_id"] == _queue_actor_user(actor)))
                if not may_start:
                    skipped += 1
                    continue
            rebinds = "printer_id" in update and update["printer_id"] != row["printer_id"]
            if rebinds and update.get("printer_id") is not None:
                if _queue_gcode_mismatch(_queue_item_sliced_for(con, row), bulk_model or ""):
                    mismatched += 1
                    continue
            data = dict(row)
            if rebinds:
                data["target_model"] = None
                data["target_location"] = None
                data["ams_mapping"] = None
                data["skip_filament_check"] = 0
            if "printer_id" in update:
                data["printer_id"] = update["printer_id"]
            for key in ("require_previous_success", "auto_off_after", "manual_start", "bed_levelling", "flow_cali",
                        "vibration_cali", "layer_inspect", "timelapse", "use_ams", "nozzle_offset_cali",
                        "confirm_outcome", "clears_plate", "preheat_override", "gcode_injection"):
                if key in update:
                    value = update[key]
                    data[key] = (1 if value else 0) if isinstance(value, bool) else value
            if "scheduled_time" in update:
                data["scheduled_time"] = update["scheduled_time"]
            if "preheat_chamber_target_override" in update:
                data["preheat_chamber_target_override"] = update["preheat_chamber_target_override"]
            if "label" in update:
                data["label"] = update["label"]
            con.execute(
                "UPDATE print_queue SET printer_id = ?, target_model = ?, target_location = ?, position = ?, "
                "scheduled_time = ?, manual_start = ?, require_previous_success = ?, auto_off_after = ?, ams_mapping = ?, "
                "filament_overrides = ?, plate_id = ?, skip_filament_check = ?, bed_levelling = ?, flow_cali = ?, "
                "vibration_cali = ?, layer_inspect = ?, timelapse = ?, use_ams = ?, nozzle_offset_cali = ?, "
                "confirm_outcome = ?, clears_plate = ?, preheat_override = ?, preheat_chamber_target_override = ?, "
                "label = ?, gcode_injection = ? WHERE id = ?",
                (data["printer_id"], data["target_model"], data["target_location"], data["position"],
                 data["scheduled_time"], data["manual_start"], data["require_previous_success"], data["auto_off_after"],
                 data["ams_mapping"], data["filament_overrides"], data["plate_id"], data["skip_filament_check"],
                 data["bed_levelling"], data["flow_cali"], data["vibration_cali"], data["layer_inspect"],
                 data["timelapse"], data["use_ams"], data["nozzle_offset_cali"], data["confirm_outcome"],
                 data["clears_plate"], data["preheat_override"], data["preheat_chamber_target_override"],
                 data["label"], data["gcode_injection"], row["id"]))
            updated += 1
        con.commit()
    finally:
        con.close()
    msg = f"Updated {updated} items"
    if skipped:
        msg += f", skipped {skipped} non-pending/not-owned"
    if mismatched and bulk_model is not None:
        msg += f", skipped {mismatched} sliced for a model {bulk_model} can't run"
    return 200, {"updated_count": updated, "skipped_count": skipped + mismatched, "message": msg}


def queue_duplicate(payload: object, actor: dict | None) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict):
        return 422, {"detail": "Invalid request"}
    ids = payload.get("item_ids")
    if not isinstance(ids, list) or not (1 <= len(ids) <= 500) or not all(_q_is_int(x) for x in ids):
        return 422, {"detail": "Invalid request"}
    unique_ids = list(dict.fromkeys(int(x) for x in ids))
    auth = bool(actor and actor.get("auth_enabled"))
    can_read_all = not auth or bool(actor.get("can_queue_read_all"))
    can_read_own = not auth or bool(actor.get("can_queue_read_own")) or bool(actor.get("can_queue_read_all"))
    uid = _queue_actor_user(actor)
    con = db_connect()
    try:
        pos_row = con.execute("SELECT COALESCE(MAX(position), -1) + 1 AS p FROM print_queue").fetchone()
        position = int(pos_row["p"])
        created: list[int] = []
        duplicable = ("pending", "printing", "completed", "failed", "cancelled", "skipped")
        for item_id in unique_ids:
            row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
            if row is None:
                continue
            if not can_read_all and not (can_read_own and _queue_actor_owns(actor, row)):
                continue
            if (row["status"] or "pending") not in duplicable:
                continue
            if row["cleanup_library_after_dispatch"] and row["archive_id"] is None:
                continue
            allowed = True
            if row["archive_id"] is not None:
                ar = con.execute("SELECT created_by_id, deleted_at FROM print_archives WHERE id = ?",
                                 (row["archive_id"],)).fetchone()
                if ar is None or ar["deleted_at"] is not None:
                    allowed = False
                elif auth:
                    owns = uid > 0 and ar["created_by_id"] is not None and ar["created_by_id"] == uid
                    if not actor.get("can_archive_read_all") and not owns:
                        allowed = False
                    if allowed and not (actor.get("can_archive_reprint_all")
                                        or (owns and actor.get("can_archive_reprint_own"))):
                        allowed = False
            variant_lf_ids = [r["library_file_id"] for r in con.execute(
                "SELECT library_file_id FROM print_queue_variants WHERE queue_item_id = ? ORDER BY position, id",
                (item_id,)).fetchall()]
            for lfid in [row["library_file_id"], *variant_lf_ids]:
                if not allowed or lfid is None:
                    continue
                lf = con.execute("SELECT created_by_id, deleted_at FROM library_files WHERE id = ?", (lfid,)).fetchone()
                if lf is None or lf["deleted_at"] is not None:
                    allowed = False
                elif auth and not actor.get("can_library_read_all") and not (
                        uid > 0 and lf["created_by_id"] is not None and lf["created_by_id"] == uid):
                    allowed = False
            if not allowed:
                continue
            manual_start = bool(row["manual_start"])
            if row["filament_short"] or row["waiting_reason"]:
                manual_start = False
            if _queue_review_required(actor):
                manual_start = True
            model_target = row["target_model"] is not None
            cur = con.execute(
                "INSERT INTO print_queue (printer_id, target_model, target_location, required_filament_types, waiting_reason, "
                "archive_id, library_file_id, cost_center_id, estimated_cost, project_id, batch_id, position, scheduled_time, "
                "manual_start, require_previous_success, auto_off_after, skip_filament_check, ams_mapping, slicer_ams_mapping, filament_overrides, "
                "plate_id, print_time_seconds, been_jumped, gcode_injection, dispatch_attempts, cleanup_library_after_dispatch, "
                "bed_levelling, flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, nozzle_offset_cali, confirm_outcome, "
                "clears_plate, preheat_override, preheat_chamber_target_override, preheat_note, label, status, started_at, "
                "completed_at, error_message, created_by_id) "
                "SELECT CASE WHEN target_model IS NOT NULL THEN NULL ELSE printer_id END, target_model, target_location, "
                "required_filament_types, NULL, archive_id, library_file_id, cost_center_id, estimated_cost, project_id, NULL, ?, NULL, ?, "
                "require_previous_success, auto_off_after, CASE WHEN target_model IS NOT NULL THEN 0 ELSE skip_filament_check END, CASE WHEN target_model IS NOT NULL THEN NULL ELSE ams_mapping END, "
                "slicer_ams_mapping, filament_overrides, plate_id, print_time_seconds, 0, gcode_injection, 0, "
                "cleanup_library_after_dispatch, bed_levelling, flow_cali, vibration_cali, layer_inspect, timelapse, use_ams, "
                "nozzle_offset_cali, confirm_outcome, clears_plate, preheat_override, preheat_chamber_target_override, preheat_note, "
                "label, 'pending', NULL, NULL, NULL, ? FROM print_queue WHERE id = ?",
                (position, 1 if manual_start else 0, uid if uid > 0 else None, item_id))
            new_id = int(cur.lastrowid)
            con.execute(
                "INSERT INTO print_queue_variants (queue_item_id, position, library_file_id, target_model, "
                "plate_id, ams_mapping, nozzle_mapping, nozzle_rack_choice, filament_overrides, "
                "required_filament_types, print_time_seconds, clears_plate, attempt_count) "
                "SELECT ?, position, library_file_id, target_model, plate_id, ams_mapping, nozzle_mapping, "
                "nozzle_rack_choice, filament_overrides, required_filament_types, print_time_seconds, "
                "clears_plate, 0 FROM print_queue_variants WHERE queue_item_id = ? ORDER BY position, id",
                (new_id, item_id))
            created.append(new_id)
            position += 1
        con.commit()
    finally:
        con.close()
    return 200, {"created_ids": created, "skipped_count": len(unique_ids) - len(created)}


def queue_resume_printer(printer_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        if con.execute("SELECT 1 FROM printers WHERE id = ?", (printer_id,)).fetchone() is None:
            return 404, {"detail": "Printer not found"}
        ack = con.execute(
            "UPDATE print_queue SET gate_acknowledged = 1 WHERE printer_id = ? AND "
            "status IN ('failed', 'aborted') AND gate_acknowledged = 0", (printer_id,)).rowcount
        restored = con.execute(
            "UPDATE print_queue SET status = 'pending', error_message = NULL, completed_at = NULL "
            "WHERE printer_id = ? AND status = 'skipped' AND "
            "error_message = 'Previous print failed or was aborted'", (printer_id,)).rowcount
        con.commit()
    finally:
        con.close()
    return 200, {"acknowledged": int(ack), "restored": int(restored)}


def queue_resume_model(model: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    raw = model if isinstance(model, str) else ""
    norm = _queue_normalize_model(raw) or raw
    con = db_connect()
    try:
        ids = [int(r["id"]) for r in con.execute(
            "SELECT id FROM printers WHERE lower(model) = lower(?) AND is_active = 1 ORDER BY id",
            (norm,)).fetchall()]
        acknowledged = 0
        for pid in ids:
            acknowledged += con.execute(
                "UPDATE print_queue SET gate_acknowledged = 1 WHERE printer_id = ? AND "
                "status IN ('failed', 'aborted') AND gate_acknowledged = 0", (pid,)).rowcount
        con.commit()
    finally:
        con.close()
    return 200, {"acknowledged": int(acknowledged), "printers": len(ids)}


def queue_start(item_id: int, actor: dict | None, can_modify_all: bool,
                skip_filament_check: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Queue item not found"}
        uid = _queue_actor_user(actor)
        if (not can_modify_all and actor and actor.get("auth_enabled")
                and row["created_by_id"] is not None
                and (uid <= 0 or row["created_by_id"] != uid)):
            return 403, {"detail": "You can only start your own queue items"}
        may_start = (can_modify_all or not actor or not actor.get("auth_enabled")
                     or (not _queue_review_required(actor)
                         and (row["created_by_id"] is None or row["created_by_id"] == uid)))
        if not may_start:
            return 403, {"detail": "This job waits for review: someone who can manage all queue jobs has to start it"}
        if (row["status"] or "pending") != "pending":
            return 400, {"detail": f"Can only start pending items, current status: '{row['status']}'"}
        con.execute(
            "UPDATE print_queue SET manual_start = 0, filament_short = 0, "
            "skip_filament_check = CASE WHEN ? THEN 1 ELSE skip_filament_check END, "
            "created_by_id = COALESCE(created_by_id, ?) WHERE id = ?",
            (1 if skip_filament_check else 0, uid if uid > 0 else None, item_id))
        con.commit()
    finally:
        con.close()
    return queue_get(item_id)


def queue_start_now(item_id: int, actor: dict | None, can_modify_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
    finally:
        con.close()
    if row is None:
        return 404, {"detail": "Queue item not found"}
    if not can_modify_all and not _queue_actor_owns(actor, row):
        return 403, {"detail": "You can only start your own queue items"}
    return 409, {"detail": "This job is not preheating"}


def queue_stop(item_id: int, actor: dict | None, can_modify_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Queue item not found"}
        if not can_modify_all and not _queue_actor_owns(actor, row):
            return 403, {"detail": "You can only stop your own queue items"}
        status = row["status"] or "pending"
        if status != "printing":
            return 400, {"detail": f"Can only stop items that are printing, current status: '{status}'"}
        con.execute("UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP, "
                    "error_message = 'Stopped by user (printer was offline)' WHERE id = ?", (item_id,))
        closed = None
        if row["archive_id"] is not None:
            cur = con.execute("UPDATE print_archives SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP, "
                              "failure_reason = 'userCancelled' WHERE id = ? AND status = 'printing'",
                              (row["archive_id"],))
            if cur.rowcount > 0:
                closed = int(row["archive_id"])
        con.commit()
    finally:
        con.close()
    if closed is not None:
        _ws_archive_updated_by_id(closed)
    return 200, {"message": "Queue item cancelled (printer was offline)"}


def queue_delete(item_id: int, actor: dict, can_modify_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Queue item not found"}
        if not can_modify_all and not _queue_actor_owns(actor, row):
            return 403, {"detail": "You can only delete your own queue items"}
        if row["status"] == "printing":
            return 400, {"detail": "Cannot delete item that is currently printing"}
        con.execute("DELETE FROM print_queue WHERE id = ?", (item_id,))
        con.commit()
    finally:
        con.close()
    return 200, {"message": "Queue item deleted", "deleted": True}


def queue_cancel(item_id: int, actor: dict, can_modify_all: bool) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = con.execute(f"{_QUEUE_SELECT} WHERE q.id = ?", (item_id,)).fetchone()
        if row is None:
            return 404, {"detail": "Queue item not found"}
        if not can_modify_all and not _queue_actor_owns(actor, row):
            return 403, {"detail": "You can only cancel your own queue items"}
        if (row["status"] or "pending") != "pending":
            return 400, {"detail": f"Cannot cancel item with status '{row['status']}'"}
        con.execute("UPDATE print_queue SET status = 'cancelled', completed_at = CURRENT_TIMESTAMP WHERE id = ?",
                    (item_id,))
        con.commit()
    finally:
        con.close()
    return 200, {"message": "Queue item cancelled"}


def queue_reorder(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict) or not isinstance(payload.get("items"), list):
        return 422, {"detail": "Invalid request"}
    items = payload["items"]
    if len(items) > 1000:
        return 422, {"detail": "Invalid request"}
    pairs: list[tuple[int, int]] = []
    positions: set[int] = set()
    for item in items:
        if not isinstance(item, dict) or not _q_is_int(item.get("id")) or not _q_is_int(item.get("position")):
            return 422, {"detail": "Invalid request"}
        pos = int(item["position"])
        if pos in positions:
            return 422, {"detail": "Invalid request"}
        positions.add(pos)
        pairs.append((int(item["id"]), pos))
    con = db_connect()
    try:
        for item_id, pos in pairs:
            con.execute("UPDATE print_queue SET position = ? WHERE id = ? AND status = 'pending'", (pos, item_id))
        con.commit()
    finally:
        con.close()
    return 200, {"message": f"Reordered {len(pairs)} items"}


# ---- Phase 2c: external sidebar links (mirrors bam_domain.cpp) --------------

_LINK_COLUMNS = "id, name, url, icon, custom_icon, open_in_new_tab, sort_order, created_at, updated_at"


def _external_url_ok(url: object) -> bool:
    return isinstance(url, str) and (url.startswith("http://") or url.startswith("https://"))


def _external_link_response(row: sqlite3.Row) -> dict:
    return {
        "name": row["name"], "url": row["url"], "icon": row["icon"],
        "open_in_new_tab": bool(row["open_in_new_tab"]), "id": int(row["id"]),
        "custom_icon": row["custom_icon"], "sort_order": int(row["sort_order"]),
        "created_at": _iso(row["created_at"]), "updated_at": _iso(row["updated_at"]), "badge_count": None,
    }


def _external_link_row(con: sqlite3.Connection, link_id: int) -> sqlite3.Row | None:
    return con.execute(f"SELECT {_LINK_COLUMNS} FROM external_links WHERE id = ?", (link_id,)).fetchone()


def external_links_list() -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        rows = con.execute(f"SELECT {_LINK_COLUMNS} FROM external_links ORDER BY sort_order, id").fetchall()
        return 200, [_external_link_response(r) for r in rows]
    finally:
        con.close()


def external_links_get(link_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _external_link_row(con, link_id)
        if row is None:
            return 404, {"detail": "External link not found"}
        return 200, _external_link_response(row)
    finally:
        con.close()


def external_links_create(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    try:
        if not isinstance(payload, dict):
            raise _ValidationError(422)
        name = _req_str(payload, "name", 50)
        url = _req_str(payload, "url", 500)
        if not _external_url_ok(url):
            raise _ValidationError(422)
        icon = payload.get("icon", "link")
        if icon is None:
            icon = "link"
        if not isinstance(icon, str) or len(icon) > 50:
            raise _ValidationError(422)
        open_new = _opt_bool(payload, "open_in_new_tab", False)
        con = db_connect()
        try:
            next_order = int(con.execute(
                "SELECT COALESCE(MAX(sort_order) + 1, 0) FROM external_links").fetchone()[0])
            cur = con.execute(
                "INSERT INTO external_links (name, url, icon, open_in_new_tab, sort_order) VALUES (?, ?, ?, ?, ?)",
                (name, url, icon, 1 if open_new else 0, next_order))
            con.commit()
            return 200, _external_link_response(_external_link_row(con, int(cur.lastrowid)))
        finally:
            con.close()
    except _ValidationError as exc:
        return exc.status, {"detail": exc.detail}


def external_links_update(link_id: int, payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _external_link_row(con, link_id)
        if row is None:
            return 404, {"detail": "External link not found"}
        try:
            if not isinstance(payload, dict):
                raise _ValidationError(422)
            data = dict(row)
            if payload.get("name") is not None:
                data["name"] = _req_str(payload, "name", 50)
            if payload.get("url") is not None:
                url = _req_str(payload, "url", 500)
                if not _external_url_ok(url):
                    raise _ValidationError(422)
                data["url"] = url
            if payload.get("icon") is not None:
                icon = _req_str(payload, "icon", 50) if payload["icon"] != "" else ""
                data["icon"] = icon
            if payload.get("open_in_new_tab") is not None:
                data["open_in_new_tab"] = _opt_bool(payload, "open_in_new_tab", False)
            con.execute(
                "UPDATE external_links SET name = ?, url = ?, icon = ?, open_in_new_tab = ?, "
                "updated_at = CURRENT_TIMESTAMP WHERE id = ?",
                (data["name"], data["url"], data["icon"], 1 if data["open_in_new_tab"] else 0, link_id))
            con.commit()
            return 200, _external_link_response(_external_link_row(con, link_id))
        except _ValidationError as exc:
            return exc.status, {"detail": exc.detail}
    finally:
        con.close()


def external_links_delete(link_id: int) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    con = db_connect()
    try:
        row = _external_link_row(con, link_id)
        if row is None:
            return 404, {"detail": "External link not found"}
        con.execute("DELETE FROM external_links WHERE id = ?", (link_id,))
        con.commit()
        return 200, {"message": f"External link '{row['name']}' deleted"}
    finally:
        con.close()


def external_links_reorder(payload: object) -> tuple[int, object]:
    if not STATE.get("sd_mounted"):
        return 503, {"detail": STORAGE_NOT_READY}
    if not isinstance(payload, dict) or not isinstance(payload.get("ids"), list) \
            or not all(_is_integer(v) for v in payload["ids"]):
        return 422, {"detail": "Invalid request"}
    con = db_connect()
    try:
        for index, link_id in enumerate(payload["ids"]):
            con.execute("UPDATE external_links SET sort_order = ? WHERE id = ?", (index, link_id))
        con.commit()
        rows = con.execute(f"SELECT {_LINK_COLUMNS} FROM external_links ORDER BY sort_order, id").fetchall()
        return 200, [_external_link_response(r) for r in rows]
    finally:
        con.close()


# ---- settings subset (mirrors components/bam_storage/bam_storage.cpp) ------


def _parse_stored(key: str, raw: str):
    spec = SETTINGS_SPEC[key]
    kind = spec[0]
    if kind == "bool":
        if raw in ("true", "True"):
            return True
        if raw in ("false", "False"):
            return False
        return None
    if kind == "int":
        try:
            value = int(raw)
        except ValueError:
            return None
        return value if spec[2] <= value <= spec[3] else None
    if kind == "float":
        try:
            value = float(raw)
        except ValueError:
            return None
        return value if spec[2] <= value <= spec[3] else None
    if kind == "enum":
        return raw if raw in spec[2] else None
    if len(raw) > spec[2]:
        return None
    return raw


def get_settings() -> dict[str, object]:
    out: dict[str, object] = {key: spec[1] for key, spec in SETTINGS_SPEC.items()}
    if not STATE.get("sd_mounted") or not db_path().exists():
        return out
    con = db_connect()
    try:
        for key, value in con.execute("SELECT key, value FROM settings"):
            if key not in SETTINGS_SPEC:
                continue
            parsed = _parse_stored(key, value)
            if parsed is not None:
                out[key] = parsed
    except sqlite3.Error:
        pass
    finally:
        con.close()
    return out


def validate_setting(key: str, value: object) -> tuple[object | None, str | None]:
    """Returns (stored_text, error)."""
    spec = SETTINGS_SPEC[key]
    kind = spec[0]
    if value is None:
        return None, f"{key}: null is not supported by the Phase-1 subset"
    if kind == "bool":
        if not isinstance(value, bool):
            return None, f"{key} must be a boolean"
        return ("true" if value else "false"), None
    if kind == "int":
        if isinstance(value, bool) or not isinstance(value, int):
            if isinstance(value, float) and value.is_integer():
                value = int(value)
            else:
                return None, f"{key} must be an integer"
        if not (spec[2] <= value <= spec[3]):
            return None, f"{key} is out of range ({spec[2]}..{spec[3]})"
        return str(value), None
    if kind == "float":
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None, f"{key} must be a number"
        if not (spec[2] <= float(value) <= spec[3]):
            return None, f"{key} is out of range ({spec[2]}..{spec[3]})"
        return f"{float(value):.10g}", None
    if not isinstance(value, str):
        return None, f"{key} must be a string"
    if kind == "enum":
        if value not in spec[2]:
            return None, f"{key} has an unsupported value"
        return value, None
    if len(value) > spec[2]:
        return None, f"{key} must not exceed {spec[2]} characters"
    return value, None


def apply_settings(patch: object) -> str | None:
    if not isinstance(patch, dict):
        return "settings update must be a JSON object"
    updates: list[tuple[str, str]] = []
    for key, value in patch.items():
        if key not in SETTINGS_SPEC:
            continue  # partial Phase-1 subset: ignore not-yet-ported settings
        stored, err = validate_setting(key, value)
        if err:
            return err
        updates.append((key, stored or ""))
    try:
        con = db_connect()
        try:
            with con:
                for key, stored in updates:
                    con.execute(
                        "INSERT INTO settings (key, value, created_at, updated_at) "
                        "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
                        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=CURRENT_TIMESTAMP",
                        (key, stored),
                    )
        finally:
            con.close()
    except sqlite3.Error as exc:
        return f"database error: {exc}"
    return None


def database_payload() -> dict[str, object]:
    payload: dict[str, object] = {
        "ready": False,
        "path": "/sdcard/bambuddy/bambuddy.db",
        "sqlite_version": SQLITE_VERSION_SIM,
        "journal_mode": "",
        "schema_version": 0,
        "table_count": 0,
        "size_bytes": 0,
        "memory_used": 0,
        "error": "",
    }
    if not bool(STATE.get("sd_mounted")):
        payload["error"] = "microSD not mounted (simulated --no-sd)"
        return payload
    path = db_path()
    if not path.exists():
        payload["error"] = "database file missing"
        return payload
    try:
        con = db_connect()
        try:
            journal = con.execute("PRAGMA journal_mode").fetchone()[0]
            row = con.execute("SELECT value FROM bam_meta WHERE key='schema_version'").fetchone()
            schema_version = int(row[0]) if row else 0
            tables = con.execute(
                "SELECT count(*) FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
            ).fetchone()[0]
        finally:
            con.close()
        payload.update(
            ready=True,
            journal_mode=str(journal),
            schema_version=schema_version,
            table_count=int(tables),
            size_bytes=path.stat().st_size,
        )
    except (sqlite3.Error, ValueError) as exc:
        payload["error"] = f"database error: {exc}"
    return payload


def health_payload() -> dict[str, object]:
    started = float(STATE["started"])
    return {
        "status": "ok",
        "service": "bambuddy-p4",
        "board": BOARD_NAME,
        "firmware_version": FIRMWARE_VERSION,
        "upstream_target": UPSTREAM_VERSION,
        "storage": {
            "sdcard_mounted": bool(STATE["sd_mounted"]),
            "mount": "/sdcard",
            "data_dir": "/sdcard/bambuddy",
            "database": "/sdcard/bambuddy/bambuddy.db",
        },
        "database": database_payload(),
        "network": {
            "ethernet_started": True,
            "ethernet_has_ip": True,
            "ethernet_ip": str(STATE["ip"]),
            "wifi": "ESP32-C5 via ESP-Hosted (Simulation: nicht gestartet)",
        },
        "uptime_ms": int((time.time() - started) * 1000),
    }


# ---- Phase-2c realtime WebSocket hub: GET /api/v1/ws?token=<ws-token> ------

WS_MAGIC = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
WS_MAX_INCOMING = 2048
WS_MAX_CLIENTS = 8


class _WsClient:
    def __init__(self, sock: socket.socket, token: str) -> None:
        self.sock = sock
        self.token = token
        self.lock = threading.Lock()
        self.alive = True


def _ws_encode_frame(opcode: int, payload: bytes) -> bytes:
    header = bytearray([0x80 | opcode])
    n = len(payload)
    if n <= 125:
        header.append(n)
    elif n < 65536:
        header.append(126)
        header += struct.pack(">H", n)
    else:
        header.append(127)
        header += struct.pack(">Q", n)
    return bytes(header) + payload


def _ws_read_exact(rfile, n: int):
    data = b""
    while len(data) < n:
        chunk = rfile.read(n - len(data))
        if not chunk:
            return None
        data += chunk
    return data


def _ws_read_frame(rfile) -> tuple[int, bytes] | None:
    header = _ws_read_exact(rfile, 2)
    if header is None:
        return None
    opcode = header[0] & 0x0F
    masked = (header[1] & 0x80) != 0
    length = header[1] & 0x7F
    if length == 126:
        ext = _ws_read_exact(rfile, 2)
        if ext is None:
            return None
        length = struct.unpack(">H", ext)[0]
    elif length == 127:
        ext = _ws_read_exact(rfile, 8)
        if ext is None:
            return None
        length = struct.unpack(">Q", ext)[0]
    if length > WS_MAX_INCOMING + 64:
        return None
    mask_key = _ws_read_exact(rfile, 4) if masked else b""
    if masked and mask_key is None:
        return None
    payload = _ws_read_exact(rfile, length) if length else b""
    if payload is None:
        return None
    if masked:
        payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    return opcode, payload


class _WsHub:
    """Broadcasts JSON text frames to authorized /api/v1/ws clients (upstream ws_manager)."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._clients: list[_WsClient] = []

    def add(self, client: _WsClient) -> bool:
        with self._lock:
            self._clients = [c for c in self._clients if c.alive]
            if len(self._clients) >= WS_MAX_CLIENTS:
                return False
            self._clients.append(client)
            return True

    def remove(self, client: _WsClient) -> None:
        with self._lock:
            if client in self._clients:
                self._clients.remove(client)

    def count(self) -> int:
        with self._lock:
            return len(self._clients)

    def _still_allowed(self, client: _WsClient) -> bool:
        # Mirrors upstream scope/token refresh checks: auth state, token validity
        # (expiry, outlived session, API-key prefix) and websocket:connect.
        con = db_connect()
        try:
            if not _is_auth_enabled(con):
                return True
            if not client.token:
                return False
            principal = verify_websocket_token_principal(client.token)
            if principal is None:
                return False
            return principal_holds(con, principal[0], principal[1], WS_PERMISSION)
        finally:
            con.close()

    def send(self, client: _WsClient, opcode: int, payload: bytes) -> bool:
        with client.lock:
            if not client.alive:
                return False
            try:
                client.sock.sendall(_ws_encode_frame(opcode, payload))
                return True
            except OSError:
                client.alive = False
                return False

    def drop(self, client: _WsClient, code: int | None = 4401) -> None:
        if code is not None:
            self.send(client, 0x8, struct.pack(">H", code))
        client.alive = False
        self.remove(client)
        try:
            client.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            client.sock.close()
        except OSError:
            pass

    def broadcast(self, message: dict) -> None:
        with self._lock:
            clients = list(self._clients)
        if not clients:
            return
        payload = json.dumps(message, separators=(",", ":")).encode("utf-8")
        for client in clients:
            if not client.alive:
                self.remove(client)
                continue
            if not self._still_allowed(client):
                self.drop(client, 4401)
                continue
            if not self.send(client, 0x1, payload):
                self.drop(client, None)


ws_hub = _WsHub()


def ws_close_all(code: int = 4401) -> None:
    with ws_hub._lock:
        clients = list(ws_hub._clients)
    for client in clients:
        ws_hub.drop(client, code)


def ws_broadcast(message: dict) -> None:
    ws_hub.broadcast(message)


def ws_broadcast_inventory_changed() -> None:
    ws_broadcast({"type": "inventory_changed"})


def ws_broadcast_spool_assignment_changed(printer_id: int, ams_id: int, tray_id: int) -> None:
    ws_broadcast({"type": "spool_assignment_changed", "printer_id": int(printer_id), "ams_id": int(ams_id),
                  "tray_id": int(tray_id)})


def ws_broadcast_printer_locations_changed() -> None:
    ws_broadcast({"type": "printer_locations_changed"})


def ws_broadcast_archive_created(printer_id: int | None) -> None:
    ws_broadcast({"type": "archive_created", "data": {"printer_id": printer_id}})


def ws_broadcast_archive_updated(printer_id: int | None) -> None:
    ws_broadcast({"type": "archive_updated", "printer_id": printer_id, "data": {"printer_id": printer_id}})


def ws_broadcast_library_files_changed() -> None:
    ws_broadcast({"type": "library_files_changed", "data": {}})


def _ws_archive_printer(archive_id: int) -> tuple[bool, int | None]:
    con = db_connect()
    try:
        row = con.execute("SELECT printer_id FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
    finally:
        con.close()
    if row is None:
        return False, None
    return True, (int(row["printer_id"]) if row["printer_id"] is not None else None)


def _ws_archive_updated_by_id(archive_id: int) -> None:
    found, pid = _ws_archive_printer(archive_id)
    if found:
        ws_broadcast_archive_updated(pid)


def ws_broadcast_printer_plates_changed(printer_id: int, plates_remaining: int | None,
                                        plate_capacity: int | None) -> None:
    ws_broadcast({"type": "printer_plates_changed", "printer_id": int(printer_id),
                  "data": {"plates_remaining": plates_remaining, "plate_capacity": plate_capacity}})


class Handler(BaseHTTPRequestHandler):
    server_version = "BamBuddy-P4-Sim/0.1"

    def _send(self, code: int, content_type: str, body: bytes, cache: bool = False) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store" if not cache else "public, max-age=300")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _json(self, code: int, obj: object, www_auth: bool = False,
              headers: dict[str, str] | None = None) -> None:
        self._last_status = code
        body = (json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        if www_auth:
            self.send_header("WWW-Authenticate", "Bearer")
        if headers:
            for key, value in headers.items():
                self.send_header(key, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def _error(self, code: int, detail: str) -> None:
        self._json(code, {"detail": detail})

    def _result(self, code: int, body: object, www: bool = False) -> None:
        """Sends an endpoint result; 204 is sent without a body."""
        if code == 204:
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            return
        self._json(code, body, www)

    def _authorize(self, permissions: tuple[str, ...] = (), require_any: bool = False,
                   require_admin: bool = False) -> dict:
        return authorize(self.headers.get("Authorization"), self.headers.get("X-API-Key"),
                         permissions, require_any=require_any, require_admin=require_admin)

    def _send_gate_failure(self, res: dict) -> None:
        self._result(res["status"], {"detail": res["detail"]}, res["www"])

    def _read_json(self) -> tuple[object | None, str | None]:
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            return None, "Invalid request body"
        if length <= 0 or length > 16384:
            return None, "Invalid request body"
        raw = self.rfile.read(length)
        try:
            return json.loads(raw.decode("utf-8")), None
        except (UnicodeDecodeError, json.JSONDecodeError):
            return None, "Invalid JSON body"

    def _serve_file(self, path: Path, content_type: str, cache: bool = True) -> None:
        try:
            self._send(200, content_type, path.read_bytes(), cache=cache)
        except OSError:
            self._error(404, "asset missing")

    def _auth_endpoint(self, path: str) -> bool:
        if not path.startswith("/api/v1/auth/"):
            return False
        auth = self.headers.get("Authorization")
        if self.command in ("GET", "HEAD"):
            if path == "/api/v1/auth/status":
                self._json(200, auth_status())
                return True
            if path == "/api/v1/auth/me":
                status, body, www = auth_me(auth, self.headers.get("X-API-Key"))
                self._json(status, body, www)
                return True
            if path == "/api/v1/auth/2fa/status":
                status, body, www = auth_2fa_status(auth)
                self._json(status, body, www)
                return True
        if self.command == "DELETE":
            segs = [s for s in path.split("/") if s]
            if len(segs) == 6 and segs[:4] == ["api", "v1", "auth", "2fa"] and segs[4] == "admin" \
                    and segs[5].isdigit():
                payload: object = {}
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length > 0:
                    payload, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                status, body, www = auth_2fa_admin_disable(auth, int(segs[5]), payload)
                self._json(status, body, www)
                return True
        if self.command == "POST":
            if path == "/api/v1/auth/logout":
                status, body = auth_logout(auth)
                self._json(status, body)
                return True
            if path == "/api/v1/auth/disable":
                status, body, www = auth_disable(auth)
                self._json(status, body, www)
                return True
            if path == "/api/v1/auth/ws-token":
                status, body, www = auth_ws_token(auth, self.headers.get("X-API-Key"))
                self._json(status, body, www)
                return True
            if path == "/api/v1/auth/media-token":
                status, body, www = auth_media_token(auth, self.headers.get("X-API-Key"))
                self._json(status, body, www)
                return True
            if path == "/api/v1/auth/2fa/verify":
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                challenge = ""
                for part in self.headers.get("Cookie", "").split(";"):
                    key, _, value = part.strip().partition("=")
                    if key == "2fa_challenge":
                        challenge = value.strip()
                status, body, www = auth_2fa_verify(payload, challenge)
                self._json(status, body, www)
                return True
            if path == "/api/v1/auth/2fa/totp/setup":
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    payload_setup: object = {}
                else:
                    payload_setup, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                status, body, www = auth_2fa_totp_setup(auth, payload_setup)
                self._json(status, body, www)
                return True
            two_fa_posts = {
                "/api/v1/auth/2fa/totp/enable": auth_2fa_totp_enable,
                "/api/v1/auth/2fa/totp/disable": auth_2fa_totp_disable,
                "/api/v1/auth/2fa/totp/regenerate-backup-codes": auth_2fa_totp_regenerate,
            }
            if path in two_fa_posts:
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                status, body, www = two_fa_posts[path](auth, payload)
                self._json(status, body, www)
                return True
            if path in ("/api/v1/auth/setup", "/api/v1/auth/login"):
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                if path == "/api/v1/auth/setup":
                    status, body = auth_setup(payload)
                    self._json(status, body)
                    return True
                status, body, www = auth_login(payload, self.client_address[0])
                headers: dict[str, str] = {}
                if status == 200 and isinstance(body, dict) and body.get("requires_2fa"):
                    # Bind the pre-auth token to a challenge cookie (upstream 2fa_challenge).
                    challenge = secrets.token_urlsafe(32)
                    con = db_connect()
                    try:
                        con.execute(
                            "UPDATE auth_ephemeral_tokens SET challenge_id = ? "
                            "WHERE token = ? AND token_type = 'pre_auth'",
                            (challenge, body["pre_auth_token"]),
                        )
                        con.commit()
                    finally:
                        con.close()
                    headers["Set-Cookie"] = (
                        f"2fa_challenge={challenge}; HttpOnly; Path=/api/v1/auth/2fa; Max-Age=300; SameSite=Lax"
                    )
                self._json(status, body, www, headers=headers)
                return True
        self._error(404, "Not Found")
        return True

    def _route_api_keys(self, method: str, rest: list[str]) -> None:
        if not rest:
            if method == "GET":
                res = self._authorize(("api_keys:read",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                return self._result(*api_keys_list())
            if method == "POST":
                res = self._authorize(("api_keys:create",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*api_keys_create(res["caller"], payload))
            return self._error(405, "Method Not Allowed")
        if len(rest) != 1 or not rest[0].isdigit():
            return self._error(404, "Not Found")
        key_id = int(rest[0])
        spec = {"GET": ("api_keys:read",), "PATCH": ("api_keys:update",), "DELETE": ("api_keys:delete",)}.get(method)
        if spec is None:
            return self._error(405, "Method Not Allowed")
        res = self._authorize(spec)
        if not res["allowed"]:
            return self._send_gate_failure(res)
        if method == "GET":
            return self._result(*api_keys_get(key_id))
        if method == "PATCH":
            payload, err = self._read_json()
            if err:
                return self._error(400, err)
            return self._result(*api_keys_update(key_id, payload))
        return self._result(*api_keys_delete(key_id))

    def _route_users(self, method: str, rest: list[str]) -> None:
        if not rest:
            if method == "GET":
                res = self._authorize(("users:read",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                return self._result(*users_list(False))
            if method == "POST":
                res = self._authorize(("users:create",), require_admin=True)
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*users_create(payload))
            return self._error(405, "Method Not Allowed")
        if rest == ["slim"] and method == "GET":
            res = self._authorize(("users:read_slim", "users:read"), require_any=True)
            if not res["allowed"]:
                return self._send_gate_failure(res)
            return self._result(*users_list(True))
        if rest == ["me", "change-password"] and method == "POST":
            payload, err = self._read_json()
            if err:
                return self._error(400, err)
            return self._result(*users_change_password(self.headers.get("Authorization"), payload))
        if len(rest) != 1 or not rest[0].isdigit():
            return self._error(404, "Not Found")
        user_id = int(rest[0])
        spec = {
            "GET": (("users:read",), False),
            "PATCH": (("users:update",), True),
            "DELETE": (("users:delete",), True),
        }.get(method)
        if spec is None:
            return self._error(405, "Method Not Allowed")
        res = self._authorize(spec[0], require_admin=spec[1])
        if not res["allowed"]:
            return self._send_gate_failure(res)
        if method == "GET":
            return self._result(*users_get(user_id))
        if method == "PATCH":
            payload, err = self._read_json()
            if err:
                return self._error(400, err)
            return self._result(*users_update(user_id, payload))
        return self._result(*users_delete(res["caller"], user_id))

    def _route_groups(self, method: str, rest: list[str]) -> None:
        if rest == ["permissions"] and method == "GET":
            res = self._authorize(("groups:read",))
            if not res["allowed"]:
                return self._send_gate_failure(res)
            return self._result(*groups_permissions())
        if not rest:
            if method == "GET":
                res = self._authorize(("groups:read",))
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                return self._result(*groups_list())
            if method == "POST":
                res = self._authorize(("groups:create",), require_admin=True)
                if not res["allowed"]:
                    return self._send_gate_failure(res)
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*groups_create(payload))
            return self._error(405, "Method Not Allowed")
        if len(rest) == 1 and rest[0].isdigit():
            group_id = int(rest[0])
            spec = {
                "GET": (("groups:read",), False),
                "PATCH": (("groups:update",), True),
                "DELETE": (("groups:delete",), True),
            }.get(method)
            if spec is None:
                return self._error(405, "Method Not Allowed")
            res = self._authorize(spec[0], require_admin=spec[1])
            if not res["allowed"]:
                return self._send_gate_failure(res)
            if method == "GET":
                return self._result(*groups_get(group_id))
            if method == "PATCH":
                payload, err = self._read_json()
                if err:
                    return self._error(400, err)
                return self._result(*groups_update(group_id, payload))
            return self._result(*groups_delete(group_id))
        if len(rest) == 3 and rest[1] == "users" and rest[0].isdigit() and rest[2].isdigit():
            if method not in ("POST", "DELETE"):
                return self._error(405, "Method Not Allowed")
            res = self._authorize(("groups:update",), require_admin=True)
            if not res["allowed"]:
                return self._send_gate_failure(res)
            if method == "POST":
                return self._result(*groups_add_user(int(rest[0]), int(rest[2])))
            return self._result(*groups_remove_user(int(rest[0]), int(rest[2])))
        return self._error(404, "Not Found")

    def _admin_request(self, path: str, method: str) -> bool:
        prefixes = ("/api/v1/api-keys", "/api/v1/users", "/api/v1/groups")
        if not any(path == prefix or path.startswith(prefix + "/") for prefix in prefixes):
            return False
        segs = [s for s in path.split("/") if s]
        resource = segs[2] if len(segs) > 2 else ""
        rest = segs[3:]
        if resource == "api-keys":
            self._route_api_keys(method, rest)
        elif resource == "users":
            self._route_users(method, rest)
        elif resource == "groups":
            self._route_groups(method, rest)
        return True

    @staticmethod
    def _sees_printer_secrets(caller: dict) -> bool:
        return (not caller.get("auth_enabled")) or bool(caller.get("is_admin")) or bool(caller.get("via_jwt"))

    def _domain_request(self, path: str, method: str, query: str = "") -> bool:
        printer_prefixes = ("/api/v1/printers", "/api/v1/inventory/locations", "/api/v1/inventory/spools",
                            "/api/v1/filament-catalog", "/api/v1/inventory/assignments",
                            "/api/v1/printer-locations")
        if not any(path == prefix or path.startswith(prefix + "/") for prefix in printer_prefixes):
            return False
        if (path == "/api/v1/filament-catalog" or path.startswith("/api/v1/filament-catalog/")
                or path == "/api/v1/inventory/assignments" or path.startswith("/api/v1/inventory/assignments/")):
            return self._catalog_request(path, method, query)
        if path == "/api/v1/printer-locations" or path.startswith("/api/v1/printer-locations/"):
            return self._printer_locations_request(path, method)
        segs = [s for s in path.split("/") if s]
        if path == "/api/v1/printers" or path.startswith("/api/v1/printers/"):
            rest = segs[3:]
            if not rest:
                if method == "GET":
                    res = self._authorize(("printers:read",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    self._result(*printers_list(self._sees_printer_secrets(res["caller"])))
                    return True
                if method == "POST":
                    res = self._authorize(("printers:create",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    payload, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                    self._result(*printers_create(payload))
                    return True
                self._error(405, "Method Not Allowed")
                return True
            if len(rest) == 1 and rest[0] in ("usb-cameras", "developer-mode-warnings"):
                if method != "GET":
                    self._error(405, "Method Not Allowed")
                    return True
                res = self._authorize(("printers:read",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                self._result(200, {"cameras": []} if rest[0] == "usb-cameras" else [])
                return True
            if len(rest) != 1 or not rest[0].isdigit():
                self._error(404, "Not Found")
                return True
            printer_id = int(rest[0])
            spec = {"GET": (("printers:read",), False), "PATCH": (("printers:update",), False),
                    "DELETE": (("printers:delete",), False)}.get(method)
            if spec is None:
                self._error(405, "Method Not Allowed")
                return True
            res = self._authorize(spec[0])
            if not res["allowed"]:
                self._send_gate_failure(res)
                return True
            if method == "GET":
                self._result(*printers_get(printer_id, self._sees_printer_secrets(res["caller"])))
                return True
            if method == "PATCH":
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                self._result(*printers_update(printer_id, payload))
                return True
            self._result(*printers_delete(printer_id))
            return True

        if path == "/api/v1/inventory/locations" or path.startswith("/api/v1/inventory/locations/"):
            rest = segs[4:]
            if not rest:
                if method == "GET":
                    res = self._authorize(("inventory:read",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    self._result(*locations_list())
                    return True
                if method == "POST":
                    res = self._authorize(("inventory:update",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    payload, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                    self._result(*locations_create(payload))
                    return True
                self._error(405, "Method Not Allowed")
                return True
            if len(rest) != 1 or not rest[0].isdigit():
                self._error(404, "Not Found")
                return True
            location_id = int(rest[0])
            if method not in ("PATCH", "DELETE"):
                self._error(405, "Method Not Allowed")
                return True
            res = self._authorize(("inventory:update",))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return True
            if method == "DELETE":
                self._result(*locations_delete(location_id))
                return True
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return True
            self._result(*locations_update(location_id, payload))
            return True

        # /api/v1/inventory/spools
        rest = segs[4:]
        if not rest:
            if method == "GET":
                res = self._authorize(("inventory:read",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                include_archived = False
                for pair in query.split("&"):
                    key, _, value = pair.partition("=")
                    if key == "include_archived" and value in ("true", "True", "1"):
                        include_archived = True
                self._result(*spools_list(include_archived))
                return True
            if method == "POST":
                res = self._authorize(("inventory:update",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                self._result(*spools_create(payload))
                return True
            self._error(405, "Method Not Allowed")
            return True
        if (method == "POST" and len(rest) == 2 and rest[0].isdigit()
                and rest[1] in ("archive", "restore", "reset-consumed-counter")):
            res = self._authorize(("inventory:update",))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return True
            action_id = int(rest[0])
            if rest[1] == "archive":
                self._result(*spools_archive(action_id))
            elif rest[1] == "restore":
                self._result(*spools_restore(action_id))
            else:
                self._result(*spools_reset_consumed(action_id))
            return True
        if len(rest) != 1 or not rest[0].isdigit():
            self._error(404, "Not Found")
            return True
        spool_id = int(rest[0])
        spec = {"GET": ("inventory:read",), "PATCH": ("inventory:update",), "DELETE": ("inventory:update",)}.get(method)
        if spec is None:
            self._error(405, "Method Not Allowed")
            return True
        res = self._authorize((spec,))
        if not res["allowed"]:
            self._send_gate_failure(res)
            return True
        if method == "GET":
            self._result(*spools_get(spool_id))
            return True
        if method == "PATCH":
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return True
            self._result(*spools_update(spool_id, payload))
            return True
        self._result(*spools_delete(spool_id))
        return True

    def _printer_locations_request(self, path: str, method: str) -> bool:
        segs = [s for s in path.split("/") if s]
        rest = segs[3:]
        if not rest:
            spec = {"GET": ("printers:read",), "POST": ("printers:update",),
                    "PATCH": ("printers:update",)}.get(method)
            if spec is None:
                self._error(405, "Method Not Allowed")
                return True
            res = self._authorize(spec)
            if not res["allowed"]:
                self._send_gate_failure(res)
                return True
            if method == "GET":
                self._result(*printer_locations_list())
                return True
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return True
            if method == "POST":
                self._result(*printer_locations_create(payload))
            else:
                self._result(*printer_locations_update(res["caller"], payload))
            return True
        if len(rest) == 1 and rest[0] in ("delete", "assign"):
            if method != "POST":
                self._error(405, "Method Not Allowed")
                return True
            res = self._authorize(("printers:update",))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return True
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return True
            if rest[0] == "delete":
                self._result(*printer_locations_delete(res["caller"], payload))
            else:
                self._result(*printer_locations_assign(res["caller"], payload))
            return True
        self._error(404, "Not Found")
        return True

    def _catalog_request(self, path: str, method: str, query: str) -> bool:
        segs = [s for s in path.split("/") if s]
        if path == "/api/v1/filament-catalog" or path.startswith("/api/v1/filament-catalog/"):
            rest = segs[3:]
            if not rest:
                if method == "GET":
                    res = self._authorize(("filaments:read",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    self._result(*filaments_list())
                    return True
                if method == "POST":
                    res = self._authorize(("filaments:create",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    payload, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                    self._result(*filaments_create(payload))
                    return True
                self._error(405, "Method Not Allowed")
                return True
            if rest == ["seed-defaults"] and method == "POST":
                res = self._authorize(("filaments:create",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                self._result(*filaments_seed_defaults())
                return True
            if rest == ["calculate-cost"] and method == "POST":
                res = self._authorize(("filaments:read",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                params: dict[str, str] = {}
                for pair in query.split("&"):
                    key, _, value = pair.partition("=")
                    params[unquote(key)] = unquote(value)
                try:
                    filament_id = int(params["filament_id"])
                    weight = float(params["weight_grams"])
                except (KeyError, ValueError):
                    self._error(422, "Invalid request")
                    return True
                if filament_id <= 0:
                    self._error(422, "Invalid request")
                    return True
                self._result(*filaments_calculate_cost(filament_id, weight))
                return True
            if len(rest) == 2 and rest[0] == "by-type" and method == "GET":
                res = self._authorize(("filaments:read",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                self._result(*filaments_by_type(unquote(rest[1])))
                return True
            if len(rest) == 1 and rest[0].isdigit():
                filament_id = int(rest[0])
                spec = {
                    "GET": ("filaments:read",), "PATCH": ("filaments:update",), "DELETE": ("filaments:delete",),
                }.get(method)
                if spec is None:
                    self._error(405, "Method Not Allowed")
                    return True
                res = self._authorize(spec)
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                if method == "GET":
                    self._result(*filaments_get(filament_id))
                    return True
                if method == "PATCH":
                    payload, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                    self._result(*filaments_update(filament_id, payload))
                    return True
                self._result(*filaments_delete(filament_id))
                return True
            self._error(404, "Not Found")
            return True

        if path == "/api/v1/inventory/assignments" or path.startswith("/api/v1/inventory/assignments/"):
            rest = segs[4:]
            if not rest:
                if method == "GET":
                    res = self._authorize(("inventory:view_assignments",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    printer_filter: int | None = None
                    for pair in query.split("&"):
                        key, _, value = pair.partition("=")
                        if key == "printer_id":
                            if not value.isdigit() or int(value) <= 0:
                                self._error(422, "Invalid request")
                                return True
                            printer_filter = int(value)
                    self._result(*assignments_list(printer_filter))
                    return True
                if method == "POST":
                    res = self._authorize(("inventory:update",))
                    if not res["allowed"]:
                        self._send_gate_failure(res)
                        return True
                    payload, err = self._read_json()
                    if err:
                        self._error(400, err)
                        return True
                    caller = res["caller"]
                    user_id = int(caller["user_id"]) if caller.get("has_user") else 0
                    self._result(*assignments_create(user_id, payload))
                    return True
                self._error(405, "Method Not Allowed")
                return True
            if (len(rest) == 3 and rest[0].isdigit() and rest[1].isdigit() and rest[2].isdigit()
                    and method == "DELETE"):
                res = self._authorize(("inventory:update",))
                if not res["allowed"]:
                    self._send_gate_failure(res)
                    return True
                self._result(*assignments_delete(int(rest[0]), int(rest[1]), int(rest[2])))
                return True
            self._error(404, "Not Found")
            return True
        return False

    def _maintenance_request(self, path: str, method: str, query: str = "") -> bool:
        if not (path == "/api/v1/maintenance" or path.startswith("/api/v1/maintenance/")):
            return False
        segs = [s for s in path.split("/") if s][3:]
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def pos(value: str | None) -> int | None:
            return int(value) if value is not None and value.isdigit() and int(value) > 0 else None

        def gate(perm: str):
            res = self._authorize((perm,))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return None
            return res

        def read_optional_json():
            try:
                length = int(self.headers.get("Content-Length", "0") or "0")
            except ValueError:
                length = 0
            if length <= 0:
                return {}, None
            return self._read_json()

        def send_csv(out):
            status, data, filename = out
            if status != 200:
                self._result(status, data)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/csv; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Content-Disposition",
                             f"attachment; filename=\"{filename}\"; filename*=UTF-8''{quote(filename)}")
            self.end_headers()
            self.wfile.write(data)

        if method == "GET":
            if segs == ["log", "export"]:
                if gate("maintenance:read") is None: return True
                send_csv(maintenance_log_csv())
                return True
            if len(segs) == 4 and segs[0] == "printers" and pos(segs[1]) is not None and segs[2] == "log" \
                    and segs[3] == "export":
                if gate("maintenance:read") is None: return True
                send_csv(maintenance_log_csv(pos(segs[1])))
                return True
            if segs == ["types"]:
                if gate("maintenance:read") is None: return True
                self._result(*maintenance_types_list())
                return True
            if segs == ["overview"]:
                if gate("maintenance:read") is None: return True
                self._result(*maintenance_overview())
                return True
            if segs == ["summary"]:
                if gate("maintenance:read") is None: return True
                self._result(*maintenance_summary())
                return True
            if len(segs) == 2 and segs[0] == "printers" and pos(segs[1]) is not None:
                if gate("maintenance:read") is None: return True
                self._result(*maintenance_printer_overview(pos(segs[1])))
                return True
            if len(segs) == 3 and segs[0] == "printers" and pos(segs[1]) is not None and segs[2] == "log":
                if gate("maintenance:read") is None: return True
                try:
                    limit = int(params.get("limit", "50"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request"); return True
                if limit < 1 or limit > 500 or offset < 0:
                    self._error(422, "Invalid request"); return True
                self._result(*maintenance_printer_log(pos(segs[1]), limit, offset))
                return True
            if len(segs) == 3 and segs[0] == "items" and pos(segs[1]) is not None and segs[2] == "history":
                if gate("maintenance:read") is None: return True
                self._result(*maintenance_item_history(pos(segs[1])))
                return True
            self._error(404, "Not Found"); return True

        if method == "POST":
            if segs == ["types", "restore-defaults"]:
                if gate("maintenance:delete") is None: return True
                self._result(*maintenance_restore_defaults())
                return True
            if segs == ["types"]:
                if gate("maintenance:create") is None: return True
                payload, err = self._read_json()
                if err:
                    self._error(400, err); return True
                self._result(*maintenance_types_create(payload))
                return True
            if len(segs) == 4 and segs[0] == "printers" and pos(segs[1]) is not None and segs[2] == "assign" \
                    and pos(segs[3]) is not None:
                if gate("maintenance:create") is None: return True
                self._result(*maintenance_assign(pos(segs[1]), pos(segs[3])))
                return True
            if len(segs) == 3 and segs[0] == "items" and pos(segs[1]) is not None and segs[2] == "perform":
                res = gate("maintenance:update")
                if res is None: return True
                payload, err = read_optional_json()
                if err:
                    self._error(400, err); return True
                self._result(*maintenance_item_perform(pos(segs[1]), payload, res["caller"]))
                return True
            self._error(404, "Not Found"); return True

        if method == "PATCH":
            if len(segs) == 2 and segs[0] == "types" and pos(segs[1]) is not None:
                if gate("maintenance:update") is None: return True
                payload, err = self._read_json()
                if err:
                    self._error(400, err); return True
                self._result(*maintenance_types_update(pos(segs[1]), payload))
                return True
            if len(segs) == 2 and segs[0] == "items" and pos(segs[1]) is not None:
                if gate("maintenance:update") is None: return True
                payload, err = self._read_json()
                if err:
                    self._error(400, err); return True
                self._result(*maintenance_item_update(pos(segs[1]), payload))
                return True
            if len(segs) == 3 and segs[0] == "printers" and pos(segs[1]) is not None and segs[2] == "hours":
                if gate("maintenance:update") is None: return True
                try:
                    total_hours = float(params["total_hours"])
                except (KeyError, ValueError):
                    self._error(422, "Invalid request"); return True
                if not math.isfinite(total_hours):
                    self._error(422, "Invalid request"); return True
                self._result(*maintenance_printer_set_hours(pos(segs[1]), total_hours))
                return True
            self._error(404, "Not Found"); return True

        if method == "DELETE":
            if len(segs) == 2 and segs[0] == "types" and pos(segs[1]) is not None:
                if gate("maintenance:delete") is None: return True
                self._result(*maintenance_types_delete(pos(segs[1])))
                return True
            if len(segs) == 2 and segs[0] == "items" and pos(segs[1]) is not None:
                if gate("maintenance:delete") is None: return True
                self._result(*maintenance_item_remove(pos(segs[1])))
                return True
            if segs == ["log"] or (len(segs) == 2 and segs[0] == "log" and pos(segs[1]) is not None):
                if gate("maintenance:delete") is None: return True
                if len(segs) == 2:
                    self._result(*maintenance_log_delete_entry(pos(segs[1])))
                    return True
                try:
                    days = int(params["older_than_days"])
                except (KeyError, ValueError):
                    self._error(422, "Invalid request"); return True
                self._result(*maintenance_log_delete_older(days))
                return True
            if len(segs) == 3 and segs[0] == "printers" and pos(segs[1]) is not None and segs[2] == "log":
                if gate("maintenance:delete") is None: return True
                try:
                    days = int(params["older_than_days"])
                except (KeyError, ValueError):
                    self._error(422, "Invalid request"); return True
                self._result(*maintenance_log_delete_older(days, pos(segs[1])))
                return True
            self._error(404, "Not Found"); return True

        self._error(405, "Method Not Allowed")
        return True

    def _archives_request(self, path: str, method: str, query: str = "") -> bool:
        if not (path == "/api/v1/archives" or path.startswith("/api/v1/archives/")):
            return False
        segs: list[str] = [s for s in path.split("/") if s][3:] if path.startswith("/api/v1/archives/") else []
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def archive_user(caller: dict) -> int | None:
            if caller["has_user"] and caller["via_jwt"] and caller["user_id"] > 0:
                return int(caller["user_id"])
            return None

        def can_own(caller: dict, row: dict) -> bool:
            uid = archive_user(caller)
            return uid is not None and row.get("created_by_id") == uid

        def visible_archive(archive_id: int, caller: dict, read_all: bool):
            status, body = archives_get(archive_id)
            if status != 200:
                self._result(status, body)
                return None
            if not read_all and not can_own(caller, body):
                self._error(404, "Archive not found")
                return None
            return body

        def parse_bool_param(name: str, default: bool) -> bool | None:
            raw = params.get(name)
            if raw is None:
                return default
            lowered = raw.lower()
            if lowered in ("true", "1", "yes", "on"):
                return True
            if lowered in ("false", "0", "no", "off"):
                return False
            return None

        def send_binary(data: bytes, content_type: str, headers: dict[str, str]) -> None:
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(data)))
            for key, value in headers.items():
                self.send_header(key, value)
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(data)

        def bad_positive(value: str) -> bool:
            return not (value.isdigit() and int(value) > 0)

        def send_download_error(code: int, message: str) -> None:
            body = (message + "\n").encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Disposition", build_content_disposition("attachment", "download-failed.txt"))
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)

        if len(segs) == 3 and segs[0] == "confirm" and method in ("GET", "POST"):
            ua = (self.headers.get("User-Agent") or "").lower()
            unattended = any(marker in ua for marker in _CONFIRM_UNATTENDED_AGENTS)
            for header, markers in (("Purpose", ("prefetch", "preview")),
                                    ("X-Purpose", ("prefetch", "preview")),
                                    ("X-Moz", ("prefetch",)),
                                    ("Sec-Purpose", ("prefetch",))):
                value = (self.headers.get(header) or "").lower()
                if value and any(marker in value for marker in markers):
                    unattended = True
            status, body, is_html = archive_confirm(
                unquote(segs[1]), unquote(segs[2]), method == "POST",
                params.get("tap") == "1", unattended)
            if is_html:
                self._send(status, "text/html; charset=utf-8", str(body).encode("utf-8"), cache=False)
            else:
                self._result(status, body)
            return True
        if method == "GET":
            if len(segs) == 5 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "media" and segs[2] == "dl":
                archive_id = int(segs[0])
                if not verify_slicer_download_token(unquote(segs[3]), "archive-timelapse", archive_id, single_use=True):
                    send_download_error(403, "This download link has already been used or has expired.")
                    return True
                meta_status, meta = archive_timelapse_meta(archive_id)
                if meta_status != 200:
                    message = ("The attached timelapse is no longer on disk."
                               if isinstance(meta, dict) and meta.get("detail") == "Timelapse file not found"
                               else "This print has no attached timelapse.")
                    send_download_error(404, message)
                    return True
                stored = meta["stored"]
                rel = meta["rel"]
                requested = unquote(segs[4])
                safe = "".join("_" if ord(ch) < 0x20 or ord(ch) == 0x7F else ch
                               for ch in requested.replace("\\", "/").rsplit("/", 1)[-1])
                safe = safe.strip(" .")
                if len(safe) > 200:
                    safe = safe[:200]
                if not safe:
                    safe = stored or "timelapse.mp4"
                send_binary(meta["path"].read_bytes(), _timelapse_content_type(rel), {
                    "Content-Disposition": build_content_disposition("attachment", safe),
                })
                return True
            if segs == ["merge-count"]:
                res = self._authorize(("archives:update_all", "archives:delete_all"))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archive_merge_count())
                return True
            if segs == ["merge-preview"]:
                res = self._authorize(("archives:update_all", "archives:delete_all"))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archive_merge_preview())
                return True
            if segs == ["compare"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if "archive_ids" not in params:
                    self._error(422, "Invalid request")
                    return True
                try:
                    ids = [int(part.strip()) for part in params["archive_ids"].split(",")]
                except ValueError:
                    self._error(400, "Invalid archive IDs format")
                    return True
                if len(ids) < 2:
                    self._error(400, "At least 2 archives required for comparison")
                    return True
                if len(ids) > 5:
                    self._error(400, "Maximum 5 archives can be compared at once")
                    return True
                owner = None if read_all else (archive_user(caller) or -1)
                self._result(*archives_compare(ids, owner))
                return True
            if segs == ["export"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                try:
                    has_printer = "printer_id" in params
                    printer_id = int(params["printer_id"]) if has_printer else None
                    has_project = "project_id" in params
                    project_id = int(params["project_id"]) if has_project else None
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if "tz" in params and len(params["tz"]) > 64:
                    self._error(422, "Invalid request")
                    return True
                status, res = archives_export(
                    params.get("format"), params.get("fields") if "fields" in params else None,
                    has_printer, printer_id, has_project, project_id,
                    params.get("status") if "status" in params else None,
                    params.get("date_from") if "date_from" in params else None,
                    params.get("date_to") if "date_to" in params else None,
                    params.get("search") if "search" in params else None,
                    None if read_all else (archive_user(caller) or -1))
                if status != 200:
                    self._result(status, res)
                    return True
                send_binary(res["bytes"], "text/csv", {
                    "Content-Disposition": build_content_disposition("attachment", res["filename"]),
                })
                return True
            if segs == ["last-per-printer"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                owner = None if read_all else (archive_user(caller) or -1)
                self._result(*archives_last_per_printer(owner))
                return True
            if segs == ["search"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if "q" not in params or len(params.get("q", "")) < 2:
                    self._error(422, "Invalid request")
                    return True
                q = params["q"]
                try:
                    has_printer = "printer_id" in params
                    printer_id = int(params["printer_id"]) if has_printer else None
                    has_project = "project_id" in params
                    project_id = int(params["project_id"]) if has_project else None
                    limit = int(params.get("limit", "50"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                limit = -1 if limit < 0 else min(limit, 2147483647)
                offset = 0 if offset < 0 else min(offset, 2147483647)
                status_filter = params["status"] if "status" in params else None
                owner = None if read_all else (archive_user(caller) or -1)
                self._result(*archives_search(q, has_printer, printer_id, has_project, project_id, status_filter,
                                              owner, limit, offset))
                return True
            if segs == ["stats"]:
                res = self._authorize(("stats:read",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                if "tz" in params and len(params["tz"]) > 64:
                    self._error(422, "Invalid request")
                    return True
                for key in ("date_from", "date_to"):
                    if key in params and _parse_date_only(params[key]) is None:
                        self._error(422, "Invalid request")
                        return True
                try:
                    has_cb = "created_by_id" in params
                    created_by_id = int(params["created_by_id"]) if has_cb else None
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if has_cb:
                    perm = self._authorize(("stats:filter_by_user",))
                    if not perm["allowed"]:
                        self._error(403, "Permission stats:filter_by_user required")
                        return True
                self._result(*archives_stats(params.get("date_from"), params.get("date_to"), has_cb, created_by_id))
                return True
            if segs == ["stats", "export"]:
                res = self._authorize(("stats:read",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                try:
                    days = int(params.get("days", "30"))
                    has_printer = "printer_id" in params
                    printer_id = int(params["printer_id"]) if has_printer else None
                    has_project = "project_id" in params
                    project_id = int(params["project_id"]) if has_project else None
                    has_cb = "created_by_id" in params
                    created_by_id = int(params["created_by_id"]) if has_cb else None
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if has_cb:
                    perm = self._authorize(("stats:filter_by_user",))
                    if not perm["allowed"]:
                        self._error(403, "Permission stats:filter_by_user required")
                        return True
                status, result = archives_stats_export(
                    params.get("format") if "format" in params else None, days,
                    has_printer, printer_id, has_project, project_id, has_cb, created_by_id)
                if status != 200:
                    self._result(status, result)
                    return True
                send_binary(result["bytes"], "text/csv", {
                    "Content-Disposition": build_content_disposition("attachment", result["filename"]),
                })
                return True
            if segs == ["analysis", "failures"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if "tz" in params and len(params["tz"]) > 64:
                    self._error(422, "Invalid request")
                    return True
                for key in ("date_from", "date_to"):
                    if key in params and _parse_date_only(params[key]) is None:
                        self._error(422, "Invalid request")
                        return True
                try:
                    days = int(params["days"]) if "days" in params else None
                    printer_id = int(params["printer_id"]) if "printer_id" in params else None
                    project_id = int(params["project_id"]) if "project_id" in params else None
                    has_cb = "created_by_id" in params
                    created_by_id = int(params["created_by_id"]) if has_cb else None
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if has_cb:
                    perm = self._authorize(("stats:filter_by_user",))
                    if not perm["allowed"]:
                        self._error(403, "Permission stats:filter_by_user required")
                        return True
                if not read_all:
                    created_by_id = archive_user(caller) or -1
                status, body = failure_analysis(days, params.get("date_from"), params.get("date_to"),
                                                printer_id, project_id, created_by_id)
                self._result(status, body)
                return True
            if segs == ["slim"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if "tz" in params and len(params["tz"]) > 64:
                    self._error(422, "Invalid request")
                    return True
                try:
                    has_query_user = "created_by_id" in params
                    query_user = int(params["created_by_id"]) if has_query_user else None
                    limit = int(params.get("limit", "10000"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if limit > 50000:
                    self._error(422, "Invalid request")
                    return True
                if has_query_user:
                    perm = self._authorize(("stats:filter_by_user",))
                    if not perm["allowed"]:
                        self._error(403, "Permission stats:filter_by_user required")
                        return True
                if not read_all:
                    has_user, user_id = True, archive_user(caller) or -1
                elif has_query_user:
                    has_user, user_id = True, query_user
                else:
                    has_user, user_id = False, None
                status, body = archives_slim(params.get("date_from"), params.get("date_to"), has_user, user_id,
                                             limit, offset)
                self._result(status, body)
                return True
            if segs == ["prints"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if "date_from" not in params or "date_to" not in params:
                    self._error(422, "Invalid request")
                    return True
                try:
                    has_printer = "printer_id" in params
                    printer_id = int(params["printer_id"]) if has_printer else None
                    limit = int(params.get("limit", "500"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                owner = None if read_all else (archive_user(caller) or -1)
                self._result(*archives_prints(params["date_from"], params["date_to"], has_printer, printer_id,
                                              limit, offset, owner))
                return True
            if len(segs) == 4 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "runs" \
                    and segs[2].isdigit() and int(segs[2]) > 0 and segs[3] == "timelapse":
                archive_id, run_id = int(segs[0]), int(segs[2])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, res = archive_run_timelapse(archive_id, run_id)
                if status != 200:
                    self._result(status, res)
                    return True
                send_binary(res["bytes"], res["content_type"], {
                    "Content-Disposition": build_content_disposition("attachment", res["filename"]),
                    "Cache-Control": "no-cache, must-revalidate",
                    "ETag": f'"{res["mtime"]}"',
                })
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "runs":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                self._result(*archives_runs(archive_id))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "project-page":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                self._result(*project_page_get(archive_id))
                return True
            if len(segs) >= 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "project-image":
                archive_id = int(segs[0])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                prefix = f"/api/v1/archives/{archive_id}/project-image/"
                image_path = unquote(path[len(prefix):]) if path.startswith(prefix) else ""
                status, res = project_page_image(archive_id, image_path)
                if status != 200:
                    self._result(status, res)
                    return True
                send_binary(res["bytes"], res["content_type"], {"Cache-Control": "max-age=3600"})
                return True
            if segs == ["tags"]:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                owner = None if read_all else archive_user(caller)
                self._result(*archive_tags_list(owner))
                return True
            if segs == ["purge", "preview"]:
                res = self._authorize(("archives:purge",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                raw_days = params.get("older_than_days", "")
                if not (raw_days.isdigit() and 1 <= int(raw_days) <= 3650):
                    self._error(422, "Invalid request")
                    return True
                purge_stats = parse_bool_param("purge_stats", False)
                if purge_stats is None:
                    self._error(422, "Invalid request")
                    return True
                self._result(*archive_purge_preview(int(raw_days), bool(purge_stats)))
                return True
            if segs == ["purge", "settings"]:
                res = self._authorize(("archives:purge",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archive_purge_settings_get())
                return True
            if len(segs) == 4 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "dl":
                archive_id = int(segs[0])
                if not verify_slicer_download_token(unquote(segs[2]), "archive", archive_id, single_use=False):
                    self._error(403, "Invalid or expired download token")
                    return True
                status, body = archives_get(archive_id)
                if status != 200:
                    if status == 503:
                        self._result(status, body)
                    else:
                        self._error(404, "Archive not found")
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found")
                    return True
                safe_name = "".join(ch for ch in (body.get("filename") or "archive.3mf")
                                    if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
                send_binary(res["bytes"], "application/vnd.ms-package.3dmanufacturing-3dmodel+xml", {
                    "Content-Disposition": f'attachment; filename="{safe_name}"',
                    "Cache-Control": "no-store",
                })
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "gcode":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                plate = None
                if "plate" in params:
                    raw_plate = params["plate"]
                    if not re.match(r"^-?\d{1,18}$", raw_plate or ""):
                        self._error(422, "Invalid request")
                        return True
                    plate = int(raw_plate)
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found")
                    return True
                if plate is not None and plate < 1:
                    self._error(400, "Plate index must be >= 1")
                    return True
                kind, data = _gcode_from_3mf(res["bytes"], plate, True)
                if kind == "zip_error":
                    self._error(400, "Invalid 3MF file")
                    return True
                if kind == "no_gcode":
                    self._error(404, "No G-code found. This file hasn't been sliced yet - G-code is only "
                                     "available after slicing in Bambu Studio.")
                    return True
                if kind == "plate_missing":
                    self._error(404, f"Plate {plate} not found in this archive")
                    return True
                if kind == "too_large":
                    self._error(413, "G-code too large")
                    return True
                send_binary(data, "text/plain; charset=utf-8", {"Cache-Control": "no-store"})
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "plates":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                body = visible_archive(archive_id, caller, read_all)
                if body is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "Archive file not found")
                    return True
                self._result(200, _plates_response("archive", archive_id, body.get("filename") or "",
                                                    res["bytes"], True))
                return True
            if len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "plate-thumbnail" \
                    and _signed_path_int(segs[2]) is not None:
                archive_id, plate_index = int(segs[0]), _signed_path_int(segs[2])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "Archive file not found")
                    return True
                thumb = _3mf_plate_thumbnail(res["bytes"], plate_index)
                if thumb is None:
                    self._error(404, f"Thumbnail for plate {plate_index} not found")
                    return True
                send_binary(thumb, "image/png", {})
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 \
                    and segs[1] == "filament-requirements":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                req_plate = None
                if "plate_id" in params:
                    raw_plate = params["plate_id"]
                    if not re.match(r"^-?\d{1,18}$", raw_plate or ""):
                        self._error(422, "Invalid request")
                        return True
                    req_plate = int(raw_plate)
                full_slots = parse_bool_param("full_slots", False)
                if full_slots is None:
                    self._error(422, "Invalid request")
                    return True
                body = visible_archive(archive_id, caller, read_all)
                if body is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "Archive file not found")
                    return True
                req = _filament_requirements_from_bytes(res["bytes"], req_plate, full_slots)
                self._result(200, {
                    "archive_id": archive_id, "filename": body.get("filename") or "",
                    "plate_id": req_plate, "filaments": req["filaments"],
                    "mixed_filaments": req["mixed_filaments"],
                    "variable_layer_height": req["variable_layer_height"],
                })
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "f3d":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                con = db_connect()
                try:
                    frow = con.execute("SELECT f3d_path FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
                finally:
                    con.close()
                rel = frow["f3d_path"] if frow is not None else None
                if not rel:
                    self._error(404, "No F3D file attached to this archive")
                    return True
                fpath = SIM_DATA / rel
                if not fpath.is_file():
                    self._error(404, "F3D file not found on disk")
                    return True
                disp = os.path.basename(rel)
                safe = "".join(ch for ch in disp if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
                send_binary(fpath.read_bytes(), "application/octet-stream", {
                    "Content-Disposition": f'attachment; filename="{safe}"', "Cache-Control": "no-store"})
                return True
            if len(segs) == 4 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "source-dl":
                archive_id = int(segs[0])
                if not verify_slicer_download_token(unquote(segs[2]), "source", archive_id, single_use=False):
                    self._error(403, "Invalid or expired download token")
                    return True
                con = db_connect()
                try:
                    srow = con.execute("SELECT source_3mf_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                finally:
                    con.close()
                if srow is None:
                    self._error(404, "Archive not found")
                    return True
                rel = srow["source_3mf_path"]
                if not rel:
                    self._error(404, "No source 3MF attached to this archive")
                    return True
                spath = SIM_DATA / rel
                if not spath.is_file():
                    self._error(404, "Source 3MF file not found on disk")
                    return True
                disp = unquote(segs[3])
                if not disp.endswith(".3mf"):
                    disp += ".3mf"
                safe = "".join(ch for ch in disp if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
                send_binary(spath.read_bytes(), "application/vnd.ms-package.3dmanufacturing-3dmodel+xml", {
                    "Content-Disposition": f'attachment; filename="{safe}"', "Cache-Control": "no-store"})
                return True
            if len(segs) in (2, 3) and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "source":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                con = db_connect()
                try:
                    srow = con.execute("SELECT source_3mf_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                finally:
                    con.close()
                rel = srow["source_3mf_path"] if srow is not None else None
                if not rel:
                    self._error(404, "No source 3MF attached to this archive")
                    return True
                spath = SIM_DATA / rel
                if not spath.is_file():
                    self._error(404, "Source 3MF file not found on disk")
                    return True
                disp = os.path.basename(rel)
                if len(segs) == 3:
                    disp = unquote(segs[2])
                    if not disp.endswith(".3mf"):
                        disp += ".3mf"
                safe = "".join(ch for ch in disp if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
                send_binary(spath.read_bytes(), "application/vnd.ms-package.3dmanufacturing-3dmodel+xml", {
                    "Content-Disposition": f'attachment; filename="{safe}"', "Cache-Control": "no-store"})
                return True
            if len(segs) == 1 and segs[0] == "no-3mf-warning":
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                owner = 0 if read_all else (int(caller.get("user_id") or 0) if caller.get("has_user") else 0)
                self._result(*archive_no_3mf_warning(owner))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "capabilities":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found")
                    return True
                caps = _archive_capabilities(res["bytes"])
                if not caps["valid_zip"]:
                    self._error(400, "Invalid 3MF file")
                    return True
                has_model, has_source = caps["has_model"], False
                volume = {"x": 256, "y": 256, "z": 256}
                colors: list[str] = []
                con = db_connect()
                try:
                    srow = con.execute("SELECT source_3mf_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                finally:
                    con.close()
                srel = srow["source_3mf_path"] if srow is not None else None
                if srel and (SIM_DATA / srel).is_file():
                    has_source = True
                    scaps = _archive_capabilities((SIM_DATA / srel).read_bytes())
                    if scaps["has_model"]:
                        has_model = True
                    if scaps["filament_colors"]:
                        colors = list(scaps["filament_colors"])
                    sv = scaps["build_volume"]
                    if sv["x"] != 256 or sv["y"] != 256 or sv["z"] != 256:
                        volume = dict(sv)
                if not has_model and caps["has_model"]:
                    has_model = True
                cv = caps["build_volume"]
                if volume["x"] == 256 and volume["y"] == 256 and (cv["x"] != 256 or cv["y"] != 256 or cv["z"] != 256):
                    volume = dict(cv)
                if not colors:
                    colors = list(caps["filament_colors"])
                self._result(200, {"has_model": has_model, "has_gcode": caps["has_gcode"],
                                   "has_source": has_source, "build_volume": volume,
                                   "filament_colors": colors})
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] in ("duplicates", "similar"):
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                limit = 10
                if segs[1] == "similar" and "limit" in params:
                    if not re.match(r"^-?\d{1,18}$", params["limit"] or ""):
                        self._error(422, "Invalid request")
                        return True
                    limit = int(params["limit"])
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                owner = 0 if read_all else (int(caller.get("user_id") or 0) if caller.get("has_user") else 0)
                if segs[1] == "duplicates":
                    self._result(*archive_duplicates(archive_id, owner))
                else:
                    self._result(*archive_similar(archive_id, owner, limit))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "delete-impact":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                con = db_connect()
                try:
                    row = con.execute(
                        "SELECT COUNT(*), COALESCE(SUM(CASE WHEN status = 'printing' THEN 1 ELSE 0 END), 0) "
                        "FROM print_queue WHERE archive_id = ?", (archive_id,)).fetchone()
                    total, printing = int(row[0]), int(row[1])
                finally:
                    con.close()
                self._result(200, {"related_queue_items": total, "currently_printing": printing})
                return True
            if len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "file" and segs[2]:
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                body = visible_archive(archive_id, caller, read_all)
                if body is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found")
                    return True
                safe = "".join(ch for ch in (body.get("filename") or "") if ord(ch) >= 0x20 and ord(ch) != 0x7F
                               and ch not in '"\\')
                send_binary(res["bytes"], "application/vnd.ms-package.3dmanufacturing-3dmodel+xml", {
                    "Content-Disposition": f'attachment; filename="{safe}"', "Cache-Control": "no-store"})
                return True
            if not segs:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                printer_id = None
                if "printer_id" in params:
                    if bad_positive(params["printer_id"]):
                        self._error(422, "Invalid request")
                        return True
                    printer_id = int(params["printer_id"])
                try:
                    limit = int(params.get("limit", "50"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if limit < 1 or limit > 500 or offset < 0:
                    self._error(422, "Invalid request")
                    return True
                owner = None if read_all else archive_user(caller)
                self._result(*archives_list(printer_id is not None, printer_id, owner, limit, offset))
                return True
            if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                status, body = archives_get_with_alias(archive_id)
                if status != 200:
                    self._result(status, body)
                    return True
                if not read_all and not can_own(caller, body):
                    self._error(404, "Archive not found")
                    return True
                self._result(200, body)
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "download":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                inline = parse_bool_param("inline", False)
                if inline is None:
                    self._error(422, "Invalid request")
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found")
                    return True
                safe_name = "".join(ch for ch in res["filename"]
                                    if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
                send_binary(res["bytes"], res["content_type"], {
                    "Content-Disposition": f'{"inline" if inline else "attachment"}; filename="{safe_name}"',
                    "Cache-Control": "no-store",
                })
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "thumbnail":
                archive_id = int(segs[0])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                body = visible_archive(archive_id, caller, read_all)
                if body is None:
                    return True
                if body["thumbnail_path"] is None:
                    self._error(404, "Thumbnail not found")
                    return True
                status, res = archives_read_file(archive_id, True)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "Thumbnail file not found")
                    return True
                send_binary(res["bytes"], "image/png", {
                    "Cache-Control": "no-cache, must-revalidate",
                    "ETag": f'"{res["mtime"]}"',
                })
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "plate-preview":
                archive_id = int(segs[0])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, res = archives_read_file(archive_id, False)
                if status != 200:
                    self._result(status, res) if status == 503 else self._error(404, "File not found")
                    return True
                status, body = _3mf_plate_preview(res["bytes"])
                if status != 200:
                    self._result(status, body)
                    return True
                send_binary(body, "image/png", {})
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "timelapse":
                archive_id = int(segs[0])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                meta_status, meta = archive_timelapse_meta(archive_id)
                if meta_status != 200:
                    self._result(meta_status, meta if isinstance(meta, dict) else {"detail": "Timelapse not found"})
                    return True
                rel = meta["rel"]
                low = rel.lower()
                suffix = next((s for s in (".mp4", ".avi", ".mkv") if low.endswith(s)), ".mp4")
                download_name = (meta["print_name"] or "timelapse") + suffix
                send_binary(meta["path"].read_bytes(), _timelapse_content_type(rel), {
                    "Content-Disposition": build_content_disposition("attachment", download_name),
                    "Cache-Control": "no-cache, must-revalidate",
                    "ETag": f'"{meta["mtime"]}"',
                })
                return True
            if len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "photos":
                archive_id = int(segs[0])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, res = archive_get_photo(archive_id, unquote(segs[2]))
                if status != 200:
                    self._result(status, res)
                    return True
                send_binary(res["bytes"], res["content_type"], {"Cache-Control": "no-cache"})
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "qrcode":
                archive_id = int(segs[0])
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "via_jwt": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "archives:read_all"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "archives:read_own"):
                            caller, read_all = {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: archives:read_own or archives:read_all")
                            return True
                    else:
                        access = ownership("archives:read_all", "archives:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
                body = visible_archive(archive_id, caller, read_all)
                if body is None:
                    return True
                raw_size = params.get("size")
                if raw_size is None:
                    size = 200
                else:
                    if not re.fullmatch(r"\s*[+-]?\d+\s*", raw_size):
                        self._error(422, "Invalid request")
                        return True
                    size = int(raw_size)
                    if size <= 0 or size > 1024:
                        self._error(500, "Failed to generate QR code")
                        return True
                host = (self.headers.get("Host") or f"127.0.0.1:{self.server.server_address[1]}").rstrip("/")
                archive_url = f"http://{host}/api/v1/archives/{archive_id}/download"
                png = qr_sized_png(archive_url, 10, 2, 0 if size == 200 else size)
                if png is None:
                    self._error(500, "Failed to generate QR code")
                    return True
                qr_filename = f"qr_{body.get('print_name') or archive_id}.png"
                send_binary(png, "image/png", {
                    "Content-Disposition": build_content_disposition("inline", qr_filename),
                })
                return True
            self._error(404, "Not Found")
            return True
        if method == "PATCH":
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "project-page":
                archive_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*project_page_update(archive_id, payload))
                return True
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            archive_id = int(segs[0])
            access = ownership("archives:update_all", "archives:update_own")
            if access is None:
                return True
            caller, read_all = access
            if visible_archive(archive_id, caller, read_all) is None:
                return True
            payload = read_json_body()
            if payload is None:
                return True
            res_status, updated = archives_update(archive_id, payload)
            self._result(res_status, updated)
            if res_status == 200 and isinstance(updated, dict):
                ws_broadcast_archive_updated(updated.get("printer_id"))
            return True
        if method == "DELETE":
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "timelapse":
                archive_id = int(segs[0])
                access = ownership("archives:delete_all", "archives:delete_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                status, body = archive_timelapse_delete(archive_id)
                self._result(status, body)
                if status == 200:
                    _ws_archive_updated_by_id(archive_id)
                return True
            if len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "photos":
                archive_id = int(segs[0])
                access = ownership("archives:delete_all", "archives:delete_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                self._result(*archive_delete_photo(archive_id, unquote(segs[2])))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "f3d":
                archive_id = int(segs[0])
                access = ownership("archives:delete_all", "archives:delete_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                con = db_connect()
                try:
                    frow = con.execute("SELECT f3d_path FROM print_archives WHERE id = ?", (archive_id,)).fetchone()
                    rel = frow["f3d_path"] if frow is not None else None
                    if not rel:
                        self._error(404, "No F3D file attached to this archive")
                        return True
                    fpath = SIM_DATA / rel
                    if fpath.is_file():
                        fpath.unlink()
                    con.execute("UPDATE print_archives SET f3d_path = NULL WHERE id = ?", (archive_id,))
                    con.commit()
                finally:
                    con.close()
                self._result(200, {"status": "deleted"})
                _ws_archive_updated_by_id(archive_id)
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "source":
                archive_id = int(segs[0])
                access = ownership("archives:delete_all", "archives:delete_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                con = db_connect()
                try:
                    srow = con.execute("SELECT source_3mf_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                    rel = srow["source_3mf_path"] if srow is not None else None
                    if not rel:
                        self._error(404, "No source 3MF attached to this archive")
                        return True
                    spath = SIM_DATA / rel
                    if spath.is_file():
                        spath.unlink()
                    con.execute("UPDATE print_archives SET source_3mf_path = NULL WHERE id = ?", (archive_id,))
                    con.commit()
                finally:
                    con.close()
                self._result(200, {"status": "deleted"})
                _ws_archive_updated_by_id(archive_id)
                return True
            if len(segs) == 2 and segs[0] == "tags":
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archive_tag_delete(unquote(segs[1])))
                return True
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            archive_id = int(segs[0])
            access = ownership("archives:delete_all", "archives:delete_own")
            if access is None:
                return True
            caller, read_all = access
            purge = parse_bool_param("purge_stats", False)
            if purge is None:
                self._error(422, "Invalid request")
                return True
            if not read_all:
                status, body = archives_get(archive_id)
                if status != 200:
                    self._result(status, body)
                    return True
                if not can_own(caller, body):
                    self._error(403, "You can only delete your own archives")
                    return True
            found_ws, ws_pid = _ws_archive_printer(archive_id)
            res_status, deleted = archives_delete(archive_id, purge)
            self._result(res_status, deleted)
            if res_status == 200 and found_ws:
                ws_broadcast_archive_updated(ws_pid)
            return True
        if method == "POST":
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "print-file":
                archive_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                # P4 archives always carry their uploaded print file (file_path is
                # NOT NULL and no fallback/no-3MF archive path exists).
                self._error(409, "This archive already has its print file")
                return True
            if segs == ["merge"]:
                res = self._authorize(("archives:update_all", "archives:delete_all"))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                raw_ids = payload.get("survivor_ids")
                if (not isinstance(raw_ids, list) or len(raw_ids) < 1 or len(raw_ids) > 500
                        or any(isinstance(v, bool) or not isinstance(v, int) for v in raw_ids)):
                    self._error(422, "Invalid request")
                    return True
                status, body = archive_merge(raw_ids)
                self._result(status, body)
                if status == 200:
                    for g in body["merged"]:
                        _ws_archive_updated_by_id(int(g["survivor_id"]))
                return True
            if segs == ["recalculate-costs"]:
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archives_recalculate_costs())
                return True
            if segs == ["backfill-hashes"]:
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archives_backfill_hashes())
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "media-download-token":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                meta_status, meta = archive_timelapse_meta(archive_id)
                if meta_status != 200:
                    self._result(meta_status, meta if isinstance(meta, dict) else {"detail": "Timelapse not found"})
                    return True
                self._result(200, {"token": create_slicer_download_token("archive-timelapse", archive_id),
                                   "filename": meta["stored"]})
                return True
            if len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "timelapse" \
                    and segs[2] == "upload":
                archive_id = int(segs[0])
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                con = db_connect()
                try:
                    arow = _archive_row(con, archive_id)
                finally:
                    con.close()
                if arow is None:
                    self._error(404, "Archive not found")
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                timelapse_max = 64 * 1024 * 1024
                if length > timelapse_max:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                status, body = archive_timelapse_upload(archive_id, upload[1], upload[0])
                self._result(status, body)
                if status == 200:
                    _ws_archive_updated_by_id(archive_id)
                return True
            if segs == ["search", "rebuild-index"]:
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*archives_rebuild_search_index())
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "reprint":
                res = self._authorize(("queue:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                raw_pid = params.get("printer_id")
                if raw_pid is None or not re.match(r"^-?\d{1,18}$", raw_pid or ""):
                    self._error(422, "Invalid request")
                    return True
                self._error(410, "Direct archive reprint has been removed. Create a print queue item with POST /queue/.")
                return True
            if segs == ["purge"]:
                res = self._authorize(("archives:purge",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*archive_purge_execute(payload))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "photos":
                archive_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > _ARCHIVE_MAX_UPLOAD:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                self._result(*archive_upload_photo(archive_id, upload[1], upload[0]))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "f3d":
                archive_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > _ARCHIVE_MAX_UPLOAD:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                safe = str(upload[0]).replace("\\", "/").rsplit("/", 1)[-1]
                if not safe.endswith(".f3d"):
                    self._error(400, "File must be a .f3d file")
                    return True
                con = db_connect()
                try:
                    arow = con.execute("SELECT file_path, f3d_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                    if arow is None:
                        self._error(404, "Archive not found")
                        return True
                    base_dir = os.path.dirname(arow["file_path"] or "archives/x").replace("\\", "/")
                    f3d_dir = (base_dir + "/f3d") if base_dir else "archive/no_source/" + str(archive_id) + "/f3d"
                    rel = f3d_dir + "/" + safe
                    target = SIM_DATA / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    old_rel = arow["f3d_path"]
                    if old_rel:
                        old_path = SIM_DATA / old_rel
                        if old_path.is_file():
                            old_path.unlink()
                    target.write_bytes(upload[1])
                    con.execute("UPDATE print_archives SET f3d_path = ? WHERE id = ?", (rel, archive_id))
                    con.commit()
                finally:
                    con.close()
                self._result(200, {"status": "uploaded", "f3d_path": rel, "filename": safe})
                _ws_archive_updated_by_id(archive_id)
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "source-slicer-token":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                con = db_connect()
                try:
                    srow = con.execute("SELECT source_3mf_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                finally:
                    con.close()
                if srow is None or not srow["source_3mf_path"]:
                    self._error(404, "No source 3MF attached to this archive")
                    return True
                self._result(200, {"token": create_slicer_download_token("source", archive_id)})
                return True
            if segs == ["upload-source"]:
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > _ARCHIVE_MAX_UPLOAD:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                safe = str(upload[0]).replace("\\", "/").rsplit("/", 1)[-1]
                if not safe or not safe.endswith(".3mf"):
                    self._error(400, "File must be a .3mf file")
                    return True
                if len(upload[1]) < 4 or upload[1][:4] != b"PK\x03\x04":
                    self._error(400, _LIB_INVALID_ZIP)
                    return True
                want = params.get("print_name") or ""
                if not want:
                    want = safe.rsplit(".3mf", 1)[0]
                    if want.endswith("_source"):
                        want = want[:-7]
                con = db_connect()
                try:
                    match = None
                    for sql, args in (
                        ("SELECT id, print_name, filename, file_path, source_3mf_path FROM print_archives "
                         "WHERE deleted_at IS NULL AND print_name = ? ORDER BY created_at DESC LIMIT 1", (want,)),
                        ("SELECT id, print_name, filename, file_path, source_3mf_path FROM print_archives "
                         "WHERE deleted_at IS NULL AND filename LIKE ? || '%' ORDER BY created_at DESC LIMIT 1",
                         (want,)),
                        ("SELECT id, print_name, filename, file_path, source_3mf_path FROM print_archives "
                         "WHERE deleted_at IS NULL AND print_name LIKE '%' || ? || '%' "
                         "ORDER BY created_at DESC LIMIT 1", (want,)),
                    ):
                        match = con.execute(sql, args).fetchone()
                        if match is not None:
                            break
                    if match is None:
                        self._error(404, f"No archive found matching '{want}'")
                        return True
                    archive_id = int(match["id"])
                    base_dir = os.path.dirname(match["file_path"] or "archives/x").replace("\\", "/")
                    rel = (base_dir + "/source" if base_dir else "archive/no_source/" + str(archive_id)) + "/" + safe
                    target = SIM_DATA / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    old_rel = match["source_3mf_path"]
                    if old_rel:
                        old_path = SIM_DATA / old_rel
                        if old_path.is_file():
                            old_path.unlink()
                    target.write_bytes(upload[1])
                    con.execute("UPDATE print_archives SET source_3mf_path = ? WHERE id = ?", (rel, archive_id))
                    con.commit()
                    archive_name = match["print_name"] or match["filename"]
                finally:
                    con.close()
                self._result(200, {"status": "uploaded", "archive_id": archive_id, "archive_name": archive_name,
                                   "source_3mf_path": rel, "filename": safe})
                _ws_archive_updated_by_id(archive_id)
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "source":
                archive_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > _ARCHIVE_MAX_UPLOAD:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                raw_name = str(upload[0]).replace("\\", "/")
                safe = raw_name.rsplit("/", 1)[-1]
                if not safe or not safe.endswith(".3mf"):
                    self._error(400, "File must be a .3mf file")
                    return True
                if len(upload[1]) < 4 or upload[1][:4] != b"PK\x03\x04":
                    self._error(400, _LIB_INVALID_ZIP)
                    return True
                con = db_connect()
                try:
                    arow = con.execute("SELECT file_path, source_3mf_path FROM print_archives WHERE id = ?",
                                       (archive_id,)).fetchone()
                    if arow is None:
                        self._error(404, "Archive not found")
                        return True
                    base_dir = os.path.dirname(arow["file_path"] or "archives/x").replace("\\", "/")
                    source_dir = (base_dir + "/source") if base_dir else "archive/no_source/" + str(archive_id)
                    rel = source_dir + "/" + safe
                    target = SIM_DATA / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    old_rel = arow["source_3mf_path"]
                    if old_rel:
                        old_path = SIM_DATA / old_rel
                        if old_path.is_file():
                            old_path.unlink()
                    target.write_bytes(upload[1])
                    con.execute("UPDATE print_archives SET source_3mf_path = ? WHERE id = ?", (rel, archive_id))
                    con.commit()
                finally:
                    con.close()
                self._result(200, {"status": "uploaded", "source_3mf_path": rel, "filename": safe})
                _ws_archive_updated_by_id(archive_id)
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "slicer-token":
                archive_id = int(segs[0])
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                self._result(200, {"token": create_slicer_download_token("archive", archive_id)})
                return True
            if segs == ["upload-bulk"]:
                res = self._authorize(("archives:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                printer_id = None
                if "printer_id" in params:
                    if bad_positive(params["printer_id"]):
                        self._error(422, "Invalid request")
                        return True
                    printer_id = int(params["printer_id"])
                prefer = parse_bool_param("prefer_filename_for_name", False)
                if prefer is None:
                    self._error(422, "Invalid request")
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                bulk_max = 32 * 1024 * 1024
                if length > bulk_max:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                content_type = self.headers.get("Content-Type", "")
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + content_type.encode("latin-1", "replace") + b"\r\n"
                        b"MIME-Version: 1.0\r\n\r\n" + raw)
                except Exception:
                    message = None
                if message is None or not message.is_multipart():
                    self._error(400, "Invalid request body")
                    return True
                parts: list[tuple[str, bytes]] = []
                for part in message.get_payload():
                    if part.get_param("name", header="content-disposition") == "files":
                        filename = part.get_filename()
                        payload = part.get_payload(decode=True)
                        if payload is not None:
                            parts.append((filename or "", payload))
                if not parts:
                    self._error(422, "Invalid request")
                    return True
                created_by = archive_user(caller)
                results: list[dict] = []
                errors: list[dict] = []
                for index, (filename, content) in enumerate(parts):
                    if not filename or not filename.endswith(".3mf"):
                        errors.append({"index": index, "filename": filename or "unknown",
                                       "error": "Not a .3mf file"})
                        continue
                    if not content.startswith(b"PK\x03\x04"):
                        errors.append({"index": index, "filename": filename, "error": _LIB_INVALID_ZIP})
                        continue
                    res_status, created = archives_create(content, filename, printer_id is not None, printer_id,
                                                          bool(prefer), created_by)
                    if res_status == 200 and isinstance(created, dict):
                        results.append({"index": index, "filename": filename, "id": created["id"],
                                        "status": "success"})
                        ws_broadcast_archive_created(created.get("printer_id"))
                    else:
                        errors.append({"index": index, "filename": filename,
                                       "error": "Failed to process file"})
                self._result(200, {"uploaded": len(results), "failed": len(errors),
                                   "results": results, "errors": errors})
                return True
            if segs == ["upload"]:
                res = self._authorize(("archives:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                printer_id = None
                if "printer_id" in params:
                    if bad_positive(params["printer_id"]):
                        self._error(422, "Invalid request")
                        return True
                    printer_id = int(params["printer_id"])
                prefer = parse_bool_param("prefer_filename_for_name", False)
                if prefer is None:
                    self._error(422, "Invalid request")
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > _ARCHIVE_MAX_UPLOAD:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                content_type = self.headers.get("Content-Type", "")
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + content_type.encode("latin-1", "replace") + b"\r\n"
                        b"MIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                created_by = archive_user(caller)
                res_status, created = archives_create(upload[1], upload[0], printer_id is not None, printer_id,
                                                      bool(prefer), created_by)
                self._result(res_status, created)
                if res_status == 200 and isinstance(created, dict):
                    ws_broadcast_archive_created(created.get("printer_id"))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "favorite":
                archive_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible_archive(archive_id, caller, read_all) is None:
                    return True
                res_status, fav = archives_favorite(archive_id)
                self._result(res_status, fav)
                if res_status == 200 and isinstance(fav, dict):
                    ws_broadcast_archive_updated(fav.get("printer_id"))
                return True
            self._error(404, "Not Found")
            return True
        if method == "PUT":
            if len(segs) == 2 and segs[0] == "purge" and segs[1] == "settings":
                res = self._authorize(("archives:purge",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*archive_purge_settings_put(payload))
                return True
            if len(segs) == 2 and segs[0] == "tags":
                res = self._authorize(("archives:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                new_name = payload.get("new_name")
                if not isinstance(new_name, str) or not new_name.strip():
                    self._error(400, "new_name is required")
                    return True
                self._result(*archive_tag_rename(unquote(segs[1]), new_name.strip()))
                return True
            self._error(404, "Not Found")
            return True
        self._error(404, "Not Found")
        return True

    def _library_add_to_queue_request(self, path: str, method: str, query: str = "") -> bool:
        base = "/api/v1/library/files/add-to-queue"
        if path.rstrip("/") != base or method != "POST":
            self._error(404, "Not Found")
            return True
        res = self._authorize(("queue:create",))
        if not res["allowed"]:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])
            return True
        caller = res["caller"]
        payload, err = self._read_json()
        if err:
            self._error(400, err)
            return True
        if not isinstance(payload, dict):
            self._error(422, "Invalid request")
            return True

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        actor = {
            "auth_enabled": bool(caller.get("auth_enabled")),
            "via_api_key": bool(caller.get("via_api_key")),
            "has_user": bool(caller.get("has_user")),
            "user_id": int(caller.get("user_id") or 0),
            "can_archive_read_all": caller_can("archives:read_all"),
            "can_archive_reprint_all": caller_can("archives:reprint_all"),
            "can_archive_reprint_own": caller_can("archives:reprint_own"),
            "can_library_read_all": caller_can("library:read_all"),
            "can_start_unreviewed": caller_can("queue:start_unreviewed"),
            "can_queue_update_all": caller_can("queue:update_all"),
            "can_clear_plate": caller_can("printers:clear_plate"),
        }
        self._result(*library_add_to_queue(payload, actor))
        return True

    def _library_bulk_request(self, path: str, method: str, query: str = "") -> bool:
        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "read_all": caller_can("library:read_all"),
                "update_all": caller_can("library:update_all"),
                "update_own": caller_can("library:update_own"),
                "delete_all": caller_can("library:delete_all"),
                "delete_own": caller_can("library:delete_own"),
                "clear_plate": caller_can("printers:clear_plate"),
            }

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        base = "/api/v1/library/stats"
        if path == base or path.startswith(base + "/"):
            if path.rstrip("/") != base or method != "GET":
                self._error(404, "Not Found")
                return True
            access = ownership("library:read_all", "library:read_own")
            if access is None:
                return True
            caller, _read_all = access
            self._result(*library_stats(build_actor(caller)))
            return True
        base = "/api/v1/library/files/move"
        if path == base or path.startswith(base + "/"):
            if path.rstrip("/") != base or method != "POST":
                self._error(404, "Not Found")
                return True
            access = ownership("library:update_all", "library:update_own")
            if access is None:
                return True
            caller, _read_all = access
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_files_move(payload, build_actor(caller)))
            return True
        base = "/api/v1/library/bulk-delete"
        if path == base or path.startswith(base + "/"):
            if path.rstrip("/") != base or method != "POST":
                self._error(404, "Not Found")
                return True
            access = ownership("library:delete_all", "library:delete_own")
            if access is None:
                return True
            caller, _read_all = access
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_bulk_delete(payload, build_actor(caller)))
            return True
        self._error(404, "Not Found")
        return True

    def _library_variant_groups_request(self, path: str, method: str, query: str = "") -> bool:
        prefix = "/api/v1/library/variant-groups"
        segs: list[str] = [s for s in path.split("/") if s][4:] if path.startswith(prefix + "/") else []

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "read_all": caller_can("library:read_all"),
                "update_all": caller_can("library:update_all"),
                "update_own": caller_can("library:update_own"),
                "delete_all": caller_can("library:delete_all"),
                "delete_own": caller_can("library:delete_own"),
                "clear_plate": caller_can("printers:clear_plate"),
            }

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        def pos_int(seg: str) -> int | None:
            if seg.isdigit() and 0 < int(seg) < 10**18:
                return int(seg)
            return None

        if method == "POST":
            if not segs:
                access = ownership("library:update_all", "library:update_own")
                if access is None:
                    return True
                caller, _read_all = access
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*library_variant_group_create(payload, build_actor(caller)))
                return True
            if len(segs) == 2 and pos_int(segs[0]) is not None and segs[1] == "members":
                access = ownership("library:update_all", "library:update_own")
                if access is None:
                    return True
                caller, _read_all = access
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*library_variant_group_add_member(
                    int(segs[0]), payload, build_actor(caller)))
                return True
            self._error(404, "Not Found")
            return True
        if method == "GET":
            group_id = None
            file_id = None
            if len(segs) == 1 and pos_int(segs[0]) is not None:
                group_id = int(segs[0])
            elif len(segs) == 2 and segs[0] == "by-file" and pos_int(segs[1]) is not None:
                file_id = int(segs[1])
            else:
                self._error(404, "Not Found")
                return True
            access = ownership("library:read_all", "library:read_own")
            if access is None:
                return True
            caller, _read_all = access
            actor = build_actor(caller)
            if file_id is not None:
                self._result(*library_variant_group_by_file(file_id, actor))
            else:
                self._result(*library_variant_group_get(group_id, actor))
            return True
        if method == "PATCH":
            if not (len(segs) == 1 and pos_int(segs[0]) is not None):
                self._error(404, "Not Found")
                return True
            access = ownership("library:update_all", "library:update_own")
            if access is None:
                return True
            caller, _read_all = access
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_variant_group_update(int(segs[0]), payload, build_actor(caller)))
            return True
        if method == "DELETE":
            group_id = None
            file_id = None
            if len(segs) == 1 and pos_int(segs[0]) is not None:
                group_id = int(segs[0])
            elif (len(segs) == 3 and pos_int(segs[0]) is not None and segs[1] == "members"
                  and pos_int(segs[2]) is not None):
                group_id, file_id = int(segs[0]), int(segs[2])
            else:
                self._error(404, "Not Found")
                return True
            access = ownership("library:update_all", "library:update_own")
            if access is None:
                return True
            caller, _read_all = access
            actor = build_actor(caller)
            if file_id is not None:
                self._result(*library_variant_group_remove_member(group_id, file_id, actor))
            else:
                self._result(*library_variant_group_delete(group_id, actor))
            return True
        self._error(404, "Not Found")
        return True

    def _library_tags_request(self, path: str, method: str, query: str = "") -> bool:
        segs: list[str] = [s for s in path.split("/") if s][4:] if path.startswith("/api/v1/library/tags/") else []

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "read_all": caller_can("library:read_all"),
                "update_all": caller_can("library:update_all"),
                "update_own": caller_can("library:update_own"),
                "delete_all": caller_can("library:delete_all"),
                "delete_own": caller_can("library:delete_own"),
                "clear_plate": caller_can("printers:clear_plate"),
            }

        def update_all_gate() -> bool:
            res = self._authorize(("library:update_all",))
            if not res["allowed"]:
                gate_failure(res)
                return False
            return True

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        if method == "GET":
            if segs:
                self._error(404, "Not Found")
                return True
            access = ownership("library:read_all", "library:read_own")
            if access is None:
                return True
            caller, _read_all = access
            self._result(*library_tags_list(build_actor(caller)))
            return True
        if method == "POST":
            if segs == ["bulk-assign"]:
                access = ownership("library:update_all", "library:update_own")
                if access is None:
                    return True
                caller, _read_all = access
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*library_tags_bulk_assign(payload, build_actor(caller)))
                return True
            if segs:
                self._error(404, "Not Found")
                return True
            if not update_all_gate():
                return True
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_tag_create(payload))
            return True
        if method == "PATCH":
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            if not update_all_gate():
                return True
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_tag_update(int(segs[0]), payload))
            return True
        if method == "DELETE":
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            if not update_all_gate():
                return True
            self._result(*library_tag_delete(int(segs[0])))
            return True
        self._error(404, "Not Found")
        return True

    def _library_trash_request(self, path: str, method: str, query: str = "") -> bool:
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "delete_all": caller_can("library:delete_all"),
                "delete_own": caller_can("library:delete_own"),
            }

        def purge_gate() -> bool:
            res = self._authorize(("library:purge",))
            if not res["allowed"]:
                gate_failure(res)
                return False
            return True

        def read_json_dict():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        if path in ("/api/v1/library/trash", "/api/v1/library/trash/") or \
                path.startswith("/api/v1/library/trash/"):
            segs: list[str] = [s for s in path.split("/") if s][4:] \
                if path.startswith("/api/v1/library/trash/") else []
            if segs == ["settings"]:
                if method == "GET":
                    if not purge_gate():
                        return True
                    self._result(*library_trash_settings())
                    return True
                if method == "PUT":
                    if not purge_gate():
                        return True
                    payload = read_json_dict()
                    if payload is None:
                        return True
                    self._result(*library_trash_settings_put(payload))
                    return True
                self._error(404, "Not Found")
                return True
            if method == "GET":
                if segs:
                    self._error(404, "Not Found")
                    return True
                access = ownership("library:delete_all", "library:delete_own")
                if access is None:
                    return True
                caller, _read_all = access
                try:
                    limit = int(params.get("limit", "100"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                self._result(*library_trash_list(build_actor(caller), limit, offset))
                return True
            if method == "DELETE":
                access = ownership("library:delete_all", "library:delete_own")
                if access is None:
                    return True
                caller, _read_all = access
                actor = build_actor(caller)
                if not segs:
                    self._result(*library_trash_empty(actor))
                    return True
                if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                    self._result(*library_trash_hard_delete(int(segs[0]), actor))
                    return True
                self._error(404, "Not Found")
                return True
            if method == "POST":
                if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "restore":
                    access = ownership("library:delete_all", "library:delete_own")
                    if access is None:
                        return True
                    caller, _read_all = access
                    self._result(*library_trash_restore(int(segs[0]), build_actor(caller)))
                    return True
                self._error(404, "Not Found")
                return True
            self._error(404, "Not Found")
            return True
        if path in ("/api/v1/library/purge", "/api/v1/library/purge/") or \
                path.startswith("/api/v1/library/purge/"):
            segs = [s for s in path.split("/") if s][4:] if path.startswith("/api/v1/library/purge/") else []
            if segs == ["preview"] and method == "GET":
                if not purge_gate():
                    return True
                raw_days = params.get("older_than_days")
                if raw_days is None or not raw_days.isdigit() or not (1 <= int(raw_days) <= 3650):
                    self._error(422, "Invalid request")
                    return True
                include_never = True
                if "include_never_printed" in params:
                    lowered = params["include_never_printed"].lower()
                    if lowered in ("true", "1", "yes", "on"):
                        include_never = True
                    elif lowered in ("false", "0", "no", "off"):
                        include_never = False
                    else:
                        self._error(422, "Invalid request")
                        return True
                self._result(*library_purge_preview(int(raw_days), include_never))
                return True
            if not segs and method == "POST":
                if not purge_gate():
                    return True
                payload = read_json_dict()
                if payload is None:
                    return True
                self._result(*library_purge_execute(payload))
                return True
            self._error(404, "Not Found")
            return True
        self._error(404, "Not Found")
        return True

    def _library_folders_request(self, path: str, method: str, query: str = "") -> bool:
        segs: list[str] = [s for s in path.split("/") if s][4:] if path.startswith("/api/v1/library/folders/") else []

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "read_all": caller_can("library:read_all"),
                "update_all": caller_can("library:update_all"),
                "update_own": caller_can("library:update_own"),
                "delete_all": caller_can("library:delete_all"),
                "delete_own": caller_can("library:delete_own"),
                "clear_plate": caller_can("printers:clear_plate"),
            }

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        if method == "GET":
            if not segs:
                access = ownership("library:read_all", "library:read_own")
                if access is None:
                    return True
                caller, _read_all = access
                self._result(*library_folders_tree(build_actor(caller)))
                return True
            mode = None
            target_id = None
            if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                mode, target_id = "get", int(segs[0])
            elif len(segs) == 2 and segs[0] == "by-project" and segs[1].isdigit() and int(segs[1]) > 0:
                mode, target_id = "by-project", int(segs[1])
            elif len(segs) == 2 and segs[0] == "by-archive" and segs[1].isdigit() and int(segs[1]) > 0:
                mode, target_id = "by-archive", int(segs[1])
            elif len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "readme":
                mode, target_id = "readme", int(segs[0])
            if mode is None:
                self._error(404, "Not Found")
                return True
            access = ownership("library:read_all", "library:read_own")
            if access is None:
                return True
            caller, _read_all = access
            actor = build_actor(caller)
            if mode == "get":
                self._result(*library_folder_get(target_id, actor))
            elif mode == "by-project":
                self._result(*library_folders_by_project(target_id, actor))
            elif mode == "by-archive":
                self._result(*library_folders_by_archive(target_id, actor))
            else:
                self._result(*library_folder_readme(target_id, actor))
            return True
        if method == "POST":
            if segs:
                self._error(404, "Not Found")
                return True
            res = self._authorize(("library:upload",))
            if not res["allowed"]:
                gate_failure(res)
                return True
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_folder_create(payload, build_actor(res["caller"])))
            return True
        if method == "PUT":
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            access = ownership("library:update_all", "library:update_own")
            if access is None:
                return True
            caller, _read_all = access
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*library_folder_update(int(segs[0]), payload, build_actor(caller)))
            return True
        if method == "DELETE":
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            access = ownership("library:delete_all", "library:delete_own")
            if access is None:
                return True
            caller, _read_all = access
            self._result(*library_folder_delete(int(segs[0]), build_actor(caller)))
            return True
        self._error(404, "Not Found")
        return True

    def _library_request(self, path: str, method: str, query: str = "") -> bool:
        if path == "/api/v1/library/files/add-to-queue" or path.startswith("/api/v1/library/files/add-to-queue/"):
            return self._library_add_to_queue_request(path, method, query)
        if (path == "/api/v1/library/stats" or path.startswith("/api/v1/library/stats/")
                or path == "/api/v1/library/files/move" or path.startswith("/api/v1/library/files/move/")
                or path == "/api/v1/library/bulk-delete" or path.startswith("/api/v1/library/bulk-delete/")):
            return self._library_bulk_request(path, method, query)
        if path == "/api/v1/library/variant-groups" or path.startswith("/api/v1/library/variant-groups/"):
            return self._library_variant_groups_request(path, method, query)
        if path == "/api/v1/library/tags" or path.startswith("/api/v1/library/tags/"):
            return self._library_tags_request(path, method, query)
        if path.startswith("/api/v1/library/trash") or path.startswith("/api/v1/library/purge"):
            return self._library_trash_request(path, method, query)
        if path == "/api/v1/library/folders" or path.startswith("/api/v1/library/folders/"):
            return self._library_folders_request(path, method, query)
        if not (path == "/api/v1/library/files" or path.startswith("/api/v1/library/files/")):
            return False
        segs: list[str] = [s for s in path.split("/") if s][4:] if path.startswith("/api/v1/library/files/") else []
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def parse_bool(name: str, default: bool) -> bool | None:
            raw = params.get(name)
            if raw is None:
                return default
            lowered = raw.lower()
            if lowered in ("true", "1", "yes", "on"):
                return True
            if lowered in ("false", "0", "no", "off"):
                return False
            return None

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "read_all": caller_can("library:read_all"),
                "update_all": caller_can("library:update_all"),
                "update_own": caller_can("library:update_own"),
                "delete_all": caller_can("library:delete_all"),
                "delete_own": caller_can("library:delete_own"),
                "clear_plate": caller_can("printers:clear_plate"),
            }

        def caller_uid(caller: dict) -> int | None:
            if caller.get("has_user") and int(caller.get("user_id") or 0) > 0:
                return int(caller["user_id"])
            return None

        def visible(file_id: int, caller: dict, read_all: bool):
            status, body = library_file_get(file_id)
            if status != 200:
                self._result(status, body)
                return None
            if not read_all and (caller_uid(caller) is None or body.get("created_by_id") != caller_uid(caller)):
                self._error(404, "File not found")
                return None
            return body

        def send_binary(data: bytes, content_type: str, headers: dict[str, str]) -> None:
            self.send_response(200)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(data)))
            for key, value in headers.items():
                self.send_header(key, value)
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(data)

        if method == "GET":
            if not segs:
                access = ownership("library:read_all", "library:read_own")
                if access is None:
                    return True
                caller, read_all = access
                folder_id = None
                if "folder_id" in params:
                    raw = params["folder_id"]
                    if not re.match(r"^-?\d{1,18}$", raw):
                        self._error(422, "Invalid request")
                        return True
                    folder_id = int(raw)
                include_root = parse_bool("include_root", True)
                internal_only = parse_bool("internal_only", False)
                external_only = parse_bool("external_only", False)
                with_variant_members = parse_bool("with_variant_members", False)
                if (include_root is None or internal_only is None or external_only is None
                        or with_variant_members is None):
                    self._error(422, "Invalid request")
                    return True
                tag_ids_f: list[int] = []
                for pair in query.split("&"):
                    tkey, _, tval = pair.partition("=")
                    if unquote(tkey) == "tag_ids":
                        if not (tval.isdigit() and 0 < int(tval) < 10**18):
                            self._error(422, "Invalid request")
                            return True
                        tag_ids_f.append(int(tval))
                owner = None if read_all else caller_uid(caller)
                self._result(*library_files_list(
                    folder_id is not None, folder_id, include_root, internal_only, external_only, owner,
                    tag_ids_f or None, bool(with_variant_members), build_actor(caller)))
                return True
            file_id = None
            kind = None
            plate_index = None
            photo_name: str | None = None
            if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                file_id, kind = int(segs[0]), "get"
            elif len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] in ("download", "thumbnail",
                                                                                         "gcode", "plates",
                                                                                         "filament-requirements"):
                file_id, kind = int(segs[0]), segs[1]
            elif (len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "plate-thumbnail"
                  and _signed_path_int(segs[2]) is not None):
                file_id, kind, plate_index = int(segs[0]), "plate-thumbnail", _signed_path_int(segs[2])
            elif len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "photos":
                file_id, kind, photo_name = int(segs[0]), "photos", unquote(segs[2])
            elif len(segs) == 4 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "dl":
                file_id, kind = int(segs[0]), "dl"
            if file_id is None:
                self._error(404, "Not Found")
                return True
            if kind == "dl":
                if not verify_slicer_download_token(unquote(segs[2]), "library", file_id, single_use=False):
                    self._error(403, "Invalid or expired download token")
                    return True
                status, body = library_file_get(file_id)
                if status != 200:
                    if status == 503:
                        self._result(status, body)
                    else:
                        self._error(404, "File not found")
                    return True
                status, res = library_file_read(file_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found on disk")
                    return True
                safe = "".join(ch for ch in (body.get("filename") or "file.3mf")
                               if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
                send_binary(res["bytes"], "application/octet-stream", {
                    "Content-Disposition": f'attachment; filename="{safe}"',
                    "Cache-Control": "no-store",
                })
                return True
            if kind in ("thumbnail", "plate-thumbnail", "photos"):
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if not auth_on:
                    caller, read_all = {"has_user": False, "user_id": 0}, True
                else:
                    token = params.get("token", "")
                    if token:
                        username = verify_media_token(token)
                        if not username:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        con = db_connect()
                        try:
                            user = _load_user(con, "username", username)
                        finally:
                            con.close()
                        if user is None or not user["is_active"]:
                            self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                            return True
                        if _has_permission(user, "library:read_all"):
                            caller, read_all = {"has_user": True, "user_id": user["id"]}, True
                        elif _has_permission(user, "library:read_own"):
                            caller, read_all = {"has_user": True, "user_id": user["id"]}, False
                        else:
                            self._error(403, "Missing permission: library:read_own or library:read_all")
                            return True
                    else:
                        access = ownership("library:read_all", "library:read_own")
                        if access is None:
                            return True
                        caller, read_all = access
            else:
                access = ownership("library:read_all", "library:read_own")
                if access is None:
                    return True
                caller, read_all = access
            plate = None
            if kind == "gcode" and "plate" in params:
                raw_plate = params["plate"]
                if not re.match(r"^-?\d{1,18}$", raw_plate or ""):
                    self._error(422, "Invalid request")
                    return True
                plate = int(raw_plate)
            req_plate = None
            req_full_slots = False
            if kind == "filament-requirements":
                if "plate_id" in params:
                    raw_plate = params["plate_id"]
                    if not re.match(r"^-?\d{1,18}$", raw_plate or ""):
                        self._error(422, "Invalid request")
                        return True
                    req_plate = int(raw_plate)
                raw_fs = params.get("full_slots")
                if raw_fs is None:
                    req_full_slots = False
                elif raw_fs.lower() in ("true", "1", "yes", "on"):
                    req_full_slots = True
                elif raw_fs.lower() in ("false", "0", "no", "off"):
                    req_full_slots = False
                else:
                    self._error(422, "Invalid request")
                    return True
            body = visible(file_id, caller, read_all)
            if body is None:
                return True
            if kind == "get":
                self._result(200, body)
                return True
            if kind == "filament-requirements":
                status, res = library_file_read(file_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found on disk")
                    return True
                fname = body.get("filename") or ""
                if not fname.lower().endswith(".3mf"):
                    self._result(200, {"file_id": file_id, "filename": fname, "plate_id": req_plate,
                                       "filaments": [], "mixed_filaments": [],
                                       "variable_layer_height": False})
                    return True
                req = _filament_requirements_from_bytes(res["bytes"], req_plate, req_full_slots)
                self._result(200, {
                    "file_id": file_id, "filename": fname, "plate_id": req_plate,
                    "filaments": req["filaments"], "mixed_filaments": req["mixed_filaments"],
                    "variable_layer_height": req["variable_layer_height"],
                })
                return True
            if kind == "plates":
                status, res = library_file_read(file_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found on disk")
                    return True
                fname = body.get("filename") or ""
                if not fname.lower().endswith(".3mf"):
                    self._result(200, {"file_id": file_id, "filename": fname, "plates": [],
                                       "is_multi_plate": False, "build_volume": None})
                    return True
                self._result(200, _plates_response("library", file_id, fname, res["bytes"], False))
                return True
            if kind == "plate-thumbnail":
                status, res = library_file_read(file_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found on disk")
                    return True
                thumb = _3mf_plate_thumbnail(res["bytes"], plate_index)
                if thumb is None:
                    self._error(404, f"Thumbnail for plate {plate_index} not found")
                    return True
                send_binary(thumb, "image/png", {})
                return True
            if kind == "gcode":
                status, res = library_file_read(file_id, False)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "File not found on disk")
                    return True
                if plate is not None and plate < 1:
                    self._error(400, "Plate index must be >= 1")
                    return True
                ftype = body.get("file_type") or "3mf"
                fname = (body.get("filename") or "").lower()
                if ftype in ("3mf", "gcode.3mf") or fname.endswith(".gcode.3mf"):
                    kindx, data = _gcode_from_3mf(res["bytes"], plate, False)
                    if kindx == "zip_error":
                        self._error(400, "Invalid 3MF file")
                        return True
                    if kindx == "no_gcode":
                        self._error(404, "No gcode found in 3MF file")
                        return True
                    if kindx == "plate_missing":
                        self._error(404, f"Plate {plate} not found in this file")
                        return True
                    if kindx == "too_large":
                        self._error(413, "G-code too large")
                        return True
                    send_binary(data, "text/plain; charset=utf-8", {"Cache-Control": "no-store"})
                    return True
                if ftype == "gcode":
                    send_binary(res["bytes"], "text/plain; charset=utf-8", {"Cache-Control": "no-store"})
                    return True
                self._error(400, "Unsupported file type")
                return True
            if kind == "photos":
                status, res = library_get_photo(file_id, photo_name or "")
                if status != 200:
                    self._result(status, res)
                    return True
                send_binary(res["bytes"], res["content_type"], {"Cache-Control": "no-cache"})
                return True
            if kind == "thumbnail":
                if body.get("thumbnail_path") is None:
                    self._error(404, "Thumbnail not found")
                    return True
                status, res = library_file_read(file_id, True)
                if status != 200:
                    if status == 503:
                        self._result(status, res)
                    else:
                        self._error(404, "Thumbnail not found")
                    return True
                send_binary(res["bytes"], "image/png", {"Cache-Control": "no-cache, must-revalidate"})
                return True
            status, res = library_file_read(file_id, False)
            if status != 200:
                if status == 503:
                    self._result(status, res)
                else:
                    self._error(404, "File not found on disk")
                return True
            safe = "".join(ch for ch in res["filename"] if ord(ch) >= 0x20 and ord(ch) != 0x7F and ch not in '"\\')
            send_binary(res["bytes"], "application/octet-stream", {
                "Content-Disposition": f'attachment; filename="{safe}"', "Cache-Control": "no-store"})
            return True
        if method == "POST":
            if path == "/api/v1/library/files/extract-zip":
                res = self._authorize(("library:upload",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                folder_id = None
                if "folder_id" in params:
                    raw = params["folder_id"]
                    if not (raw.isdigit() and int(raw) > 0):
                        self._error(422, "Invalid request")
                        return True
                    folder_id = int(raw)
                preserve_structure = parse_bool("preserve_structure", True)
                create_folder_from_zip = parse_bool("create_folder_from_zip", False)
                generate_stl_thumbnails = parse_bool("generate_stl_thumbnails", True)
                clears_plate = parse_bool("clears_plate", False)
                if (preserve_structure is None or create_folder_from_zip is None
                        or generate_stl_thumbnails is None or clears_plate is None):
                    self._error(422, "Invalid request")
                    return True
                if clears_plate and not self._authorize(("printers:clear_plate",))["allowed"]:
                    self._error(403, "Setting clears_plate requires printers:clear_plate")
                    return True
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > _ARCHIVE_MAX_UPLOAD:
                    self._error(413, "File too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                self._result(*library_extract_zip(
                    upload[1], upload[0], folder_id, bool(preserve_structure),
                    bool(create_folder_from_zip), bool(generate_stl_thumbnails), bool(clears_plate),
                    build_actor(caller)))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "print":
                res = self._authorize(("queue:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                raw_pid = params.get("printer_id")
                if raw_pid is None or not re.match(r"^-?\d{1,18}$", raw_pid or ""):
                    self._error(422, "Invalid request")
                    return True
                self._error(410, "Direct library-file print has been removed. Create a print queue item with "
                                 "POST /queue/.")
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "preview-thumbnail":
                file_id = int(segs[0])
                access = ownership("library:update_all", "library:update_own")
                if access is None:
                    return True
                caller, is_all = access
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > 3 * 1024 * 1024:
                    self._error(413, "Thumbnail too large")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "thumbnail":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                self._result(*library_upload_preview_thumbnail(file_id, upload[1], caller, is_all))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "photos":
                file_id = int(segs[0])
                access = ownership("library:update_all", "library:update_own")
                if access is None:
                    return True
                caller, is_all = access
                try:
                    length = int(self.headers.get("Content-Length", "0") or "0")
                except ValueError:
                    length = 0
                if length <= 0:
                    self._error(400, "Invalid request body")
                    return True
                if length > 12 * 1024 * 1024:
                    self._error(413, "Photo too large (max 10 MB)")
                    return True
                raw = self.rfile.read(length)
                upload = None
                try:
                    message = email.message_from_bytes(
                        b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                        b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                    if message.is_multipart():
                        for part in message.get_payload():
                            if part.get_param("name", header="content-disposition") == "file":
                                upload = (part.get_filename(), part.get_payload(decode=True))
                                break
                except Exception:
                    upload = None
                if upload is None or upload[0] is None or upload[1] is None:
                    self._error(400, "Invalid request body")
                    return True
                self._result(*library_upload_photo(file_id, upload[1], upload[0], caller, is_all))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "slicer-token":
                file_id = int(segs[0])
                access = ownership("library:read_all", "library:read_own")
                if access is None:
                    return True
                caller, read_all = access
                if visible(file_id, caller, read_all) is None:
                    return True
                self._result(200, {"token": create_slicer_download_token("library", file_id)})
                return True
            if segs:
                self._error(404, "Not Found")
                return True
            res = self._authorize(("library:upload",))
            if not res["allowed"]:
                gate_failure(res)
                return True
            caller = res["caller"]
            folder_id = None
            if "folder_id" in params:
                raw = params["folder_id"]
                if not (raw.isdigit() and int(raw) > 0):
                    self._error(422, "Invalid request")
                    return True
                folder_id = int(raw)
            clears_plate = parse_bool("clears_plate", False)
            if clears_plate is None:
                self._error(422, "Invalid request")
                return True
            try:
                length = int(self.headers.get("Content-Length", "0") or "0")
            except ValueError:
                length = 0
            if length <= 0:
                self._error(400, "Invalid request body")
                return True
            if length > _ARCHIVE_MAX_UPLOAD:
                self._error(413, "File too large")
                return True
            raw = self.rfile.read(length)
            upload = None
            try:
                message = email.message_from_bytes(
                    b"Content-Type: " + self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                    b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                if message.is_multipart():
                    for part in message.get_payload():
                        if part.get_param("name", header="content-disposition") == "file":
                            upload = (part.get_filename(), part.get_payload(decode=True))
                            break
            except Exception:
                upload = None
            if upload is None or upload[0] is None or upload[1] is None:
                self._error(400, "Invalid request body")
                return True
            self._result(*library_file_create(upload[1], upload[0], bool(clears_plate), folder_id,
                                              build_actor(caller)))
            return True
        if method == "PUT":
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            file_id = int(segs[0])
            access = ownership("library:update_all", "library:update_own")
            if access is None:
                return True
            caller, _read_all = access
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return True
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return True
            self._result(*library_file_update(file_id, payload, build_actor(caller)))
            return True
        if method == "DELETE":
            if len(segs) == 3 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "photos":
                file_id = int(segs[0])
                access = ownership("library:update_all", "library:update_own")
                if access is None:
                    return True
                caller, is_all = access
                self._result(*library_delete_photo(file_id, unquote(segs[2]), caller, is_all))
                return True
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            file_id = int(segs[0])
            access = ownership("library:delete_all", "library:delete_own")
            if access is None:
                return True
            caller, _read_all = access
            self._result(*library_file_delete(file_id, build_actor(caller)))
            return True
        self._error(404, "Not Found")
        return True

    def _queue_request(self, path: str, method: str, query: str = "") -> bool:
        if not (path == "/api/v1/queue" or path.startswith("/api/v1/queue/")):
            return False
        segs: list[str] = [s for s in path.split("/") if s][3:] if path.startswith("/api/v1/queue/") else []
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def bad_positive(value: str) -> bool:
            return not (value.isdigit() and int(value) > 0 and len(value) <= 18)

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def caller_can(perm: str) -> bool:
            return bool(self._authorize((perm,))["allowed"])

        def build_actor(caller: dict) -> dict:
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "via_api_key": bool(caller.get("via_api_key")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "can_archive_read_all": caller_can("archives:read_all"),
                "can_archive_reprint_all": caller_can("archives:reprint_all"),
                "can_archive_reprint_own": caller_can("archives:reprint_own"),
                "can_library_read_all": caller_can("library:read_all"),
                "can_start_unreviewed": caller_can("queue:start_unreviewed"),
                "can_queue_update_all": caller_can("queue:update_all"),
                "can_queue_read_all": caller_can("queue:read_all"),
                "can_queue_read_own": caller_can("queue:read_own"),
                "can_clear_plate": caller_can("printers:clear_plate"),
            }

        def parse_history_filters():
            has_printer = False
            printer_id = None
            if "printer_id" in params:
                raw = params["printer_id"]
                if not re.match(r"^-?\d{1,18}$", raw):
                    self._error(422, "Invalid request")
                    return None
                printer_id = int(raw)
                has_printer = True
            status = params.get("status") if "status" in params else None
            location = params.get("location") if "location" in params else None
            label = params.get("label") if "label" in params else None
            return has_printer, printer_id, status, location, label

        def history_owner(caller: dict, read_all: bool) -> int | None:
            if read_all:
                return None
            uid = _queue_actor_user({"auth_enabled": True, "has_user": caller.get("has_user"),
                                     "user_id": caller.get("user_id")})
            return uid if uid > 0 else -1

        if method == "GET":
            if segs == ["batches"]:
                access = ownership("queue:read_all", "queue:read_own")
                if access is None:
                    return True
                caller, read_all = access
                actor = build_actor(caller)
                self._result(*batch_list(params.get("status"), params.get("external_source"),
                                         params.get("external_ref"), actor, read_all))
                return True
            if len(segs) == 2 and segs[0] == "batches" and segs[1].isdigit() and int(segs[1]) > 0:
                access = ownership("queue:read_all", "queue:read_own")
                if access is None:
                    return True
                caller, read_all = access
                self._result(*batch_get(int(segs[1]), build_actor(caller), read_all))
                return True
            if segs == ["todo"]:
                access = ownership("queue:read_all", "queue:read_own")
                if access is None:
                    return True
                caller, read_all = access
                actor = build_actor(caller)
                uid = _queue_actor_user(actor)
                owner = None if read_all else (uid if uid > 0 else -1)
                self._result(*queue_todo(owner, bool(caller.get("auth_enabled")),
                                         caller_can("queue:update_all"), caller_can("queue:update_own"),
                                         caller_can("queue:start_unreviewed"), uid))
                return True
            if segs == ["history"]:
                access = ownership("queue:read_all", "queue:read_own")
                if access is None:
                    return True
                caller, read_all = access
                filters = parse_history_filters()
                if filters is None:
                    return True
                has_printer, printer_id, status, location, label = filters
                sort_by = params.get("sort_by", "date")
                if sort_by not in ("date", "name", "printer"):
                    self._error(422, "Invalid request")
                    return True
                reverse = False
                if "reverse" in params:
                    lowered = params["reverse"].lower()
                    if lowered in ("true", "1", "yes", "on"):
                        reverse = True
                    elif lowered in ("false", "0", "no", "off"):
                        reverse = False
                    else:
                        self._error(422, "Invalid request")
                        return True
                def int_param(name: str, default: int, minimum: int, maximum: int | None):
                    if name not in params:
                        return default
                    raw = params[name]
                    if not re.match(r"^\d{1,18}$", raw):
                        return None
                    value = int(raw)
                    if value < minimum or (maximum is not None and value > maximum):
                        return None
                    return value
                limit = int_param("limit", 50, 1, 1_000_000)
                offset = int_param("offset", 0, 0, None)
                if limit is None or offset is None:
                    self._error(422, "Invalid request")
                    return True
                self._result(*queue_history(has_printer, printer_id, status, location, label, sort_by,
                                            reverse, limit, offset, history_owner(caller, read_all)))
                return True
            if not segs:
                access = ownership("queue:read_all", "queue:read_own")
                if access is None:
                    return True
                caller, read_all = access
                printer_id = None
                if "printer_id" in params:
                    raw = params["printer_id"]
                    if not re.match(r"^-?\d{1,18}$", raw):
                        self._error(422, "Invalid request")
                        return True
                    printer_id = int(raw)
                target_model = params.get("target_model") if "target_model" in params else None
                status_csv = params.get("status") if "status" in params else None
                owner = None if read_all else (_queue_actor_user({"auth_enabled": True, "has_user": caller.get("has_user"),
                                                                   "user_id": caller.get("user_id")}) or None)
                self._result(*queue_list(printer_id is not None, printer_id, target_model, status_csv, owner))
                return True
            if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                archive_id = int(segs[0])
                access = ownership("queue:read_all", "queue:read_own")
                if access is None:
                    return True
                caller, read_all = access
                status, body = queue_get(archive_id)
                if status == 200 and not read_all:
                    uid = _queue_actor_user({"auth_enabled": True, "has_user": caller.get("has_user"),
                                             "user_id": caller.get("user_id")})
                    if not (uid > 0 and body.get("created_by_id") == uid):
                        self._error(404, "Queue item not found")
                        return True
                self._result(status, body)
                return True
            self._error(404, "Not Found")
            return True
        if method == "PATCH":
            if len(segs) == 2 and segs[0] == "batches" and segs[1].isdigit() and int(segs[1]) > 0:
                res = self._authorize(("queue:update_own",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*batch_update(int(segs[1]), payload, build_actor(caller)))
                return True
            if segs == ["bulk"]:
                access = ownership("queue:update_all", "queue:update_own")
                if access is None:
                    return True
                caller, read_all = access
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*queue_bulk_update(payload, build_actor(caller), read_all))
                return True
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            item_id = int(segs[0])
            access = ownership("queue:update_all", "queue:update_own")
            if access is None:
                return True
            caller, read_all = access
            payload = read_json_body()
            if payload is None:
                return True
            actor = {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "via_api_key": bool(caller.get("via_api_key")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
                "can_start_unreviewed": caller_can("queue:start_unreviewed"),
                "can_queue_update_all": caller_can("queue:update_all"),
                "can_clear_plate": caller_can("printers:clear_plate"),
            }
            self._result(*queue_update(item_id, payload, actor, read_all))
            return True
        if method == "DELETE":
            if len(segs) == 2 and segs[0] == "batches" and segs[1].isdigit() and int(segs[1]) > 0:
                res = self._authorize(("queue:delete_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*batch_delete(int(segs[1])))
                return True
            if not (len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0):
                self._error(404, "Not Found")
                return True
            item_id = int(segs[0])
            access = ownership("queue:delete_all", "queue:delete_own")
            if access is None:
                return True
            caller, read_all = access
            actor = {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "via_api_key": bool(caller.get("via_api_key")),
                "has_user": bool(caller.get("has_user")),
                "user_id": int(caller.get("user_id") or 0),
            }
            self._result(*queue_delete(item_id, actor, read_all))
            return True
        if method == "POST":
            if segs == ["batches"]:
                res = self._authorize(("queue:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*batch_create(payload, build_actor(caller)))
                return True
            if len(segs) == 3 and segs[0] == "batches" and segs[1].isdigit() and int(segs[1]) > 0:
                batch_id = int(segs[1])
                if segs[2] == "dispatch":
                    res = self._authorize(("queue:create",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                    caller = res["caller"]
                    payload = read_json_body()
                    if payload is None:
                        return True
                    self._result(*batch_dispatch(batch_id, payload, build_actor(caller)))
                    return True
                if segs[2] == "ungroup":
                    res = self._authorize(("queue:update_own",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                    self._result(*batch_ungroup(batch_id, build_actor(res["caller"])))
                    return True
            if segs == ["history", "clear"]:
                access = ownership("queue:delete_all", "queue:delete_own")
                if access is None:
                    return True
                del_caller, del_all = access
                read_access = ownership("queue:read_all", "queue:read_own")
                if read_access is None:
                    return True
                read_caller, read_all = read_access
                filters = parse_history_filters()
                if filters is None:
                    return True
                has_printer, printer_id, status, location, label = filters
                if del_all and read_all:
                    owner = None
                else:
                    uid_del = _queue_actor_user({"auth_enabled": True, "has_user": del_caller.get("has_user"),
                                                 "user_id": del_caller.get("user_id")})
                    uid = uid_del if uid_del > 0 else history_owner(read_caller, read_all)
                    owner = uid if uid is not None else None
                    if owner is None:
                        owner = -1
                    elif owner < 0:
                        owner = owner
                self._result(*queue_history_clear(has_printer, printer_id, status, location, label, owner))
                return True
            if not segs:
                res = self._authorize(("queue:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*queue_create(payload, build_actor(caller)))
                return True
            if segs == ["duplicate"]:
                res = self._authorize(("queue:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                caller = res["caller"]
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*queue_duplicate(payload, build_actor(caller)))
                return True
            if segs == ["reorder"]:
                res = self._authorize(("queue:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*queue_reorder(payload))
                return True
            if len(segs) == 3 and segs[0] == "printer" and segs[2] == "resume":
                if not re.fullmatch(r"-?\d{1,18}", segs[1]):
                    self._error(404, "Not Found")
                    return True
                res = self._authorize(("queue:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*queue_resume_printer(int(segs[1])))
                return True
            if len(segs) == 3 and segs[0] == "model" and segs[2] == "resume":
                res = self._authorize(("queue:update_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*queue_resume_model(unquote(segs[1])))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 \
                    and segs[1] in ("start-now", "stop", "start"):
                item_id = int(segs[0])
                access = ownership("queue:update_all", "queue:update_own")
                if access is None:
                    return True
                caller, read_all = access
                skip_flag = False
                if segs[1] == "start" and "skip_filament_check" in params:
                    lowered = params["skip_filament_check"].lower()
                    if lowered in ("true", "1", "yes", "on"):
                        skip_flag = True
                    elif lowered in ("false", "0", "no", "off"):
                        skip_flag = False
                    else:
                        self._error(422, "Invalid request")
                        return True
                actor = build_actor(caller)
                if segs[1] == "start-now":
                    self._result(*queue_start_now(item_id, actor, read_all))
                elif segs[1] == "stop":
                    self._result(*queue_stop(item_id, actor, read_all))
                else:
                    self._result(*queue_start(item_id, actor, read_all, skip_flag))
                return True
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "cancel":
                item_id = int(segs[0])
                access = ownership("queue:update_all", "queue:update_own")
                if access is None:
                    return True
                caller, read_all = access
                actor = {
                    "auth_enabled": bool(caller.get("auth_enabled")),
                    "via_api_key": bool(caller.get("via_api_key")),
                    "has_user": bool(caller.get("has_user")),
                    "user_id": int(caller.get("user_id") or 0),
                }
                self._result(*queue_cancel(item_id, actor, read_all))
                return True
            self._error(404, "Not Found")
            return True
        self._error(404, "Not Found")
        return True

    def _external_links_request(self, path: str, method: str) -> bool:
        if not (path == "/api/v1/external-links" or path.startswith("/api/v1/external-links/")):
            return False
        segs = [s for s in path.split("/") if s][3:]

        def gate(perm: str) -> bool:
            res = self._authorize((perm,))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return False
            return True

        if not segs and method == "GET":
            if not gate("external_links:read"): return True
            self._result(*external_links_list()); return True
        if not segs and method == "POST":
            if not gate("external_links:create"): return True
            payload, err = self._read_json()
            if err:
                self._error(400, err); return True
            self._result(*external_links_create(payload)); return True
        if segs == ["reorder"] and method == "PUT":
            if not gate("external_links:update"): return True
            payload, err = self._read_json()
            if err:
                self._error(400, err); return True
            self._result(*external_links_reorder(payload)); return True
        if len(segs) == 1 and segs[0].isdigit():
            link_id = int(segs[0])
            if method == "GET":
                if not gate("external_links:read"): return True
                self._result(*external_links_get(link_id)); return True
            if method == "PATCH":
                if not gate("external_links:update"): return True
                payload, err = self._read_json()
                if err:
                    self._error(400, err); return True
                self._result(*external_links_update(link_id, payload)); return True
            if method == "DELETE":
                if not gate("external_links:delete"): return True
                self._result(*external_links_delete(link_id)); return True
        self._error(404, "Not Found")
        return True

    def do_HEAD(self) -> None:  # noqa: N802
        self.do_GET()

    def _handle_websocket(self) -> None:
        parsed = urlparse(self.path)
        upgrade = (self.headers.get("Upgrade") or "").lower()
        key = self.headers.get("Sec-WebSocket-Key")
        if upgrade != "websocket" or not key:
            self._error(400, "Expected WebSocket upgrade")
            return
        token = ""
        for pair in parsed.query.split("&"):
            k, _, v = pair.partition("=")
            if unquote(k) == "token":
                token = unquote(v)
                break
        con = db_connect()
        try:
            auth_required = _is_auth_enabled(con)
            if auth_required:
                principal = verify_websocket_token_principal(token) if token else None
                if principal is None or not principal_holds(con, principal[0], principal[1], WS_PERMISSION):
                    self._error(403, "Forbidden")
                    return
        finally:
            con.close()
        accept = base64.b64encode(hashlib.sha1((key + WS_MAGIC).encode("ascii")).digest()).decode("ascii")
        self.close_connection = True
        try:
            self.wfile.write((
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode("ascii"))
            self.wfile.flush()
        except OSError:
            return
        client = _WsClient(self.connection, token if auth_required else "")
        if not ws_hub.add(client):
            ws_hub.send(client, 0x8, struct.pack(">H", 1013))
            return
        rfile = self.rfile
        try:
            while client.alive:
                frame = _ws_read_frame(rfile)
                if frame is None:
                    break
                opcode, payload = frame
                if opcode == 0x1:  # text (JSON)
                    try:
                        doc = json.loads(payload.decode("utf-8"))
                    except (UnicodeDecodeError, json.JSONDecodeError):
                        ws_hub.send(client, 0x8, struct.pack(">H", 1003))
                        break
                    if isinstance(doc, dict) and doc.get("type") == "ping":
                        ws_hub.send(client, 0x1, b'{"type":"pong"}')
                    # "get_status" / unknown types are accepted without a reply (no live printer state yet).
                elif opcode == 0x8:  # close
                    code = payload[:2] if len(payload) >= 2 else struct.pack(">H", 1000)
                    ws_hub.send(client, 0x8, code)
                    break
                elif opcode == 0x9:  # ping -> pong
                    ws_hub.send(client, 0xA, payload)
                elif opcode == 0xA:  # pong
                    pass
                else:  # binary / continuation frames are unsupported
                    ws_hub.send(client, 0x8, struct.pack(">H", 1003))
                    break
        except OSError:
            pass
        finally:
            client.alive = False
            ws_hub.remove(client)
            try:
                self.connection.close()
            except OSError:
                pass

    def _print_log_request(self, path: str, method: str, query: str = "") -> bool:
        if not (path == "/api/v1/print-log" or path.startswith("/api/v1/print-log/")):
            return False
        segs = [s for s in path.split("/") if s][3:] if path.startswith("/api/v1/print-log/") else []
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def ownership(all_perm: str, own_perm: str):
            first = self._authorize((all_perm,))
            if first["allowed"]:
                return first["caller"], True
            if first["status"] != 403:
                gate_failure(first)
                return None
            second = self._authorize((own_perm,))
            if second["allowed"]:
                return second["caller"], False
            if second["status"] != 403:
                gate_failure(second)
                return None
            self._error(403, f"Missing permission: {own_perm} or {all_perm}")
            return None

        def jwt_user_id(caller: dict) -> int | None:
            if caller.get("has_user") and caller.get("via_jwt") and caller.get("user_id", 0) > 0:
                return int(caller["user_id"])
            return None

        def media_access():
            con = db_connect()
            try:
                auth_on = _is_auth_enabled(con)
            finally:
                con.close()
            if not auth_on:
                return {"has_user": False, "via_jwt": False, "user_id": 0}, True
            token = params.get("token", "")
            if token:
                username = verify_media_token(token)
                if not username:
                    self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                    return None
                con = db_connect()
                try:
                    user = _load_user(con, "username", username)
                finally:
                    con.close()
                if user is None or not user["is_active"]:
                    self._error(401, "Valid media token required. Obtain one from POST /api/v1/auth/media-token")
                    return None
                if _has_permission(user, "archives:read_all"):
                    return {"has_user": True, "via_jwt": True, "user_id": user["id"]}, True
                if _has_permission(user, "archives:read_own"):
                    return {"has_user": True, "via_jwt": True, "user_id": user["id"]}, False
                self._error(403, "Missing permission: archives:read_own or archives:read_all")
                return None
            return ownership("archives:read_all", "archives:read_own")

        if method == "GET":
            if len(segs) == 2 and segs[0].isdigit() and int(segs[0]) > 0 and segs[1] == "thumbnail":
                entry_id = int(segs[0])
                access = media_access()
                if access is None:
                    return True
                caller, read_all = access
                status, res = print_log_thumbnail(entry_id, read_all, jwt_user_id(caller))
                if status != 200:
                    self._result(status, res)
                    return True
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Cache-Control", "public, max-age=86400")
                self.send_header("Content-Length", str(len(res["bytes"])))
                self.end_headers()
                if self.command != "HEAD":
                    self.wfile.write(res["bytes"])
                return True
            if not segs:
                access = ownership("archives:read_all", "archives:read_own")
                if access is None:
                    return True
                caller, read_all = access
                try:
                    has_printer = "printer_id" in params
                    printer_id = int(params["printer_id"]) if has_printer else None
                    limit = int(params.get("limit", "50"))
                    offset = int(params.get("offset", "0"))
                except ValueError:
                    self._error(422, "Invalid request")
                    return True
                if limit < 1 or limit > 500 or offset < 0:
                    self._error(422, "Invalid request")
                    return True
                sort_by = params.get("sort_by", "date")
                sort_dir = params.get("sort_dir", "desc")
                if sort_dir not in ("asc", "desc"):
                    self._error(422, "Invalid request")
                    return True
                date_from = None
                date_to = None
                if "date_from" in params:
                    date_from, _ = _export_parse_datetime(params["date_from"])
                    if date_from is None:
                        self._error(422, "Invalid request")
                        return True
                if "date_to" in params:
                    date_to, _ = _export_parse_datetime(params["date_to"])
                    if date_to is None:
                        self._error(422, "Invalid request")
                        return True
                owner = None if read_all else (jwt_user_id(caller) or -1)
                self._result(*print_log_list(
                    params.get("search"), has_printer, printer_id, params.get("created_by_username"),
                    params.get("status"), date_from, date_to, limit, offset, sort_by, sort_dir, owner))
                return True
            self._error(404, "Not Found")
            return True
        if method == "PATCH":
            if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                entry_id = int(segs[0])
                access = ownership("archives:update_all", "archives:update_own")
                if access is None:
                    return True
                caller, read_all = access
                payload, err = self._read_json()
                if err:
                    self._error(400, err)
                    return True
                if not isinstance(payload, dict):
                    self._error(422, "Invalid request")
                    return True
                for key in ("failure_reason", "status", "notes"):
                    if key in payload and payload[key] is not None and not isinstance(payload[key], str):
                        self._error(422, "Invalid request")
                        return True
                self._result(*print_log_patch(entry_id, payload, read_all, jwt_user_id(caller)))
                return True
            self._error(404, "Not Found")
            return True
        if method == "DELETE":
            if not segs:
                res = self._authorize(("archives:delete_all",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*print_log_clear())
                return True
            if len(segs) == 1 and segs[0].isdigit() and int(segs[0]) > 0:
                entry_id = int(segs[0])
                access = ownership("archives:delete_all", "archives:delete_own")
                if access is None:
                    return True
                caller, read_all = access
                self._result(*print_log_delete(entry_id, read_all, jwt_user_id(caller)))
                return True
            self._error(404, "Not Found")
            return True
        self._error(404, "Not Found")
        return True

    def _projects_request(self, path: str, method: str, query: str = "") -> bool:
        if not (path == "/api/v1/projects" or path.startswith("/api/v1/projects/")):
            return False
        segs = [s for s in path.split("/") if s][3:] if path.startswith("/api/v1/projects/") else []
        params: dict[str, str] = {}
        for pair in query.split("&"):
            key, _, value = pair.partition("=")
            if key:
                params[unquote(key)] = unquote(value)

        def gate_failure(res: dict) -> None:
            self._result(res["status"], {"detail": res["detail"]}, res["www"])

        def preview_actor(caller: dict) -> dict:
            mode, uid = _project_row_scope(caller, "archives:read_all", "archives:read_own")
            return {
                "auth_enabled": bool(caller.get("auth_enabled")),
                "user_id": uid,
                "archives_read_all": mode == "all",
                "archives_read_own": mode in ("all", "own"),
            }

        def read_json_body():
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return None
            if not isinstance(payload, dict):
                self._error(422, "Invalid request")
                return None
            return payload

        def numeric(item: str) -> int | None:
            if item.isdigit() and 0 < int(item) < 10**18:
                return int(item)
            return None

        if method == "GET":
            if segs == ["templates"]:
                res = self._authorize(("projects:read",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*projects_templates_list())
                return True
            if (len(segs) == 2 and numeric(segs[0]) is not None and segs[1] == "cover-image"):
                # Media-token or header permission gate (projects:read).
                con = db_connect()
                try:
                    auth_on = _is_auth_enabled(con)
                finally:
                    con.close()
                if auth_on and params.get("token"):
                    username = verify_media_token(params["token"])
                    if not username:
                        self._error(401, "Valid media token required. Obtain one from "
                                         "POST /api/v1/auth/media-token")
                        return True
                    con = db_connect()
                    try:
                        user = _load_user(con, "username", username)
                    finally:
                        con.close()
                    if user is None or not user["is_active"]:
                        self._error(401, "Valid media token required. Obtain one from "
                                         "POST /api/v1/auth/media-token")
                        return True
                    if not _has_permission(user, "projects:read"):
                        self._error(403, "Missing required permissions: projects:read")
                        return True
                else:
                    res = self._authorize(("projects:read",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                result = projects_get_cover(int(segs[0]))
                if result[0] == 200 and isinstance(result[1], dict) and "bytes" in result[1]:
                    self._send(200, result[1]["content_type"], result[1]["bytes"], cache=False)
                else:
                    self._result(*result)
                return True
            res = self._authorize(("projects:read",))
            if not res["allowed"]:
                gate_failure(res)
                return True
            if not segs:
                actor = preview_actor(res["caller"])
                status_filter = params.get("status") or None
                self._result(*projects_list(status_filter, actor))
                return True
            if len(segs) == 2 and numeric(segs[0]) is not None and segs[1] == "bom":
                self._result(*projects_bom_list(int(segs[0]), res["caller"]))
                return True
            if len(segs) == 2 and numeric(segs[0]) is not None and segs[1] in (
                    "archives", "queue", "file-progress", "timeline"):
                pid = int(segs[0])
                action = segs[1]

                def int_query(key: str, default: int):
                    if key not in params:
                        return default
                    raw = params[key]
                    if not re.match(r"^-?\d{1,18}$", raw or ""):
                        return None
                    return int(raw)

                if action == "archives":
                    limit = int_query("limit", 100)
                    offset = int_query("offset", 0)
                    if limit is None or offset is None:
                        self._error(422, "Invalid request")
                        return True
                    self._result(*projects_archives_list(
                        pid, limit, offset, _project_full_actor(res["caller"])))
                    return True
                if action == "queue":
                    self._result(*projects_queue_list(pid, _project_full_actor(res["caller"])))
                    return True
                if action == "file-progress":
                    self._result(*projects_file_progress(pid, _project_full_actor(res["caller"])))
                    return True
                limit = int_query("limit", 50)
                if limit is None:
                    self._error(422, "Invalid request")
                    return True
                self._result(*projects_timeline(pid, limit, _project_full_actor(res["caller"])))
                return True
            if len(segs) == 1 and numeric(segs[0]) is not None:
                self._result(*projects_get(int(segs[0])))
                return True
            self._error(404, "Not Found")
            return True
        if method == "POST":
            if not segs:
                res = self._authorize(("projects:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*projects_create(payload))
                return True
            if len(segs) == 2 and segs[0] == "from-template" and numeric(segs[1]) is not None:
                res = self._authorize(("projects:create",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*projects_from_template(int(segs[1]), params.get("name")))
                return True
            if len(segs) == 2 and numeric(segs[0]) is not None:
                pid = int(segs[0])
                if segs[1] == "create-template":
                    res = self._authorize(("projects:create",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                    self._result(*projects_create_template(pid))
                    return True
                if segs[1] == "bom":
                    res = self._authorize(("projects:update",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                    payload = read_json_body()
                    if payload is None:
                        return True
                    self._result(*projects_bom_create(pid, payload, res["caller"]))
                    return True
                if segs[1] in ("add-archives", "remove-archives", "add-queue"):
                    res = self._authorize(("projects:update",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                    payload = read_json_body()
                    if payload is None:
                        return True
                    if segs[1] == "add-archives":
                        self._result(*projects_add_archives(pid, payload, res["caller"]))
                    elif segs[1] == "remove-archives":
                        self._result(*projects_remove_archives(pid, payload, res["caller"]))
                    else:
                        self._result(*projects_add_queue(pid, payload, res["caller"]))
                    return True
                if segs[1] == "cover-image":
                    res = self._authorize(("projects:update",))
                    if not res["allowed"]:
                        gate_failure(res)
                        return True
                    try:
                        length = int(self.headers.get("Content-Length", "0") or "0")
                    except ValueError:
                        length = 0
                    if length <= 0:
                        self._error(400, "Invalid request body")
                        return True
                    if length > _ARCHIVE_MAX_UPLOAD:
                        self._error(413, "File too large")
                        return True
                    raw = self.rfile.read(length)
                    upload = None
                    try:
                        message = email.message_from_bytes(
                            b"Content-Type: " +
                            self.headers.get("Content-Type", "").encode("latin-1", "replace") +
                            b"\r\nMIME-Version: 1.0\r\n\r\n" + raw)
                        if message.is_multipart():
                            for part in message.get_payload():
                                if part.get_param("name", header="content-disposition") == "file":
                                    upload = (part.get_filename(), part.get_payload(decode=True))
                                    break
                    except Exception:
                        upload = None
                    if upload is None or upload[0] is None or upload[1] is None:
                        self._error(400, "Invalid request body")
                        return True
                    self._result(*projects_upload_cover(pid, upload[1], upload[0]))
                    return True
            self._error(404, "Not Found")
            return True
        if method == "PATCH":
            if len(segs) == 3 and numeric(segs[0]) is not None and segs[1] == "bom" and numeric(segs[2]) is not None:
                res = self._authorize(("projects:update",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                payload = read_json_body()
                if payload is None:
                    return True
                self._result(*projects_bom_update(int(segs[0]), int(segs[2]), payload, res["caller"]))
                return True
            if not (len(segs) == 1 and numeric(segs[0]) is not None):
                self._error(404, "Not Found")
                return True
            res = self._authorize(("projects:update",))
            if not res["allowed"]:
                gate_failure(res)
                return True
            payload = read_json_body()
            if payload is None:
                return True
            self._result(*projects_update(int(segs[0]), payload))
            return True
        if method == "DELETE":
            if len(segs) == 3 and numeric(segs[0]) is not None and segs[1] == "bom" and numeric(segs[2]) is not None:
                res = self._authorize(("projects:update",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*projects_bom_delete(int(segs[0]), int(segs[2])))
                return True
            if len(segs) == 2 and numeric(segs[0]) is not None and segs[1] == "cover-image":
                res = self._authorize(("projects:update",))
                if not res["allowed"]:
                    gate_failure(res)
                    return True
                self._result(*projects_delete_cover(int(segs[0])))
                return True
            if not (len(segs) == 1 and numeric(segs[0]) is not None):
                self._error(404, "Not Found")
                return True
            res = self._authorize(("projects:delete",))
            if not res["allowed"]:
                gate_failure(res)
                return True
            self._result(*projects_delete(int(segs[0])))
            return True
        self._error(404, "Not Found")
        return True

    def do_GET(self) -> None:  # noqa: N802
        path = urlparse(self.path).path
        if path == "/api/v1/ws":
            self._handle_websocket()
            return
        if path == "/api/health":
            self._json(200, health_payload())
            return
        if path in ("/api/v1/settings", "/api/v1/settings/"):
            res = self._authorize(("settings:read",))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return
            self._json(200, get_settings())
            return
        if self._auth_endpoint(path):
            return
        if self._admin_request(path, "GET"):
            return
        if self._external_links_request(path, "GET"):
            return
        if self._library_request(path, "GET", urlparse(self.path).query):
            return
        if self._queue_request(path, "GET", urlparse(self.path).query):
            return
        if self._archives_request(path, "GET", urlparse(self.path).query):
            return
        if self._print_log_request(path, "GET", urlparse(self.path).query):
            return
        if self._maintenance_request(path, "GET", urlparse(self.path).query):
            return
        if self._projects_request(path, "GET", urlparse(self.path).query):
            return
        if self._domain_request(path, "GET", urlparse(self.path).query):
            return
        if path in ("/", "/index.html"):
            self._serve_file(SIM_WEB / "index.html", "text/html; charset=utf-8", cache=False)
            return
        if path in ("/favicon.ico", "/assets/favicon.ico"):
            icon = ROOT / "Logo" / "favicon.ico"
            if icon.exists():
                self._serve_file(icon, "image/x-icon")
            else:
                self._send(204, "image/x-icon", b"")
            return
        if path == "/favicon.svg":
            svg = ROOT / "Logo" / "favicon.svg"
            if svg.exists():
                self._serve_file(svg, "image/svg+xml")
            else:
                self._send(204, "image/svg+xml", b"")
            return
        if path in ("/assets/logo.png", "/assets/bambutagger.png"):
            self._serve_file(ROOT / "Logo" / "bambutagger.png", "image/png")
            return
        if path == "/assets/klein.png":
            self._serve_file(ROOT / "Logo" / "klein.png", "image/png")
            return
        self._error(404, "Not Found")

    def _handle_settings_update(self, method: str) -> None:
        path = urlparse(self.path).path
        if path in ("/api/v1/settings", "/api/v1/settings/"):
            res = self._authorize(("settings:update",))
            if not res["allowed"]:
                self._send_gate_failure(res)
                return
            if not bool(STATE.get("sd_mounted")):
                self._error(422, "database not ready (microSD missing or database open failed)")
                return
            payload, err = self._read_json()
            if err:
                self._error(400, err)
                return
            problem = apply_settings(payload)
            if problem:
                self._error(422, problem)
                return
            self._json(200, get_settings())
            return
        if self._admin_request(path, method):
            return
        if self._external_links_request(path, method):
            return
        if self._library_request(path, method, urlparse(self.path).query):
            if 200 <= getattr(self, "_last_status", 0) < 300 and "/settings" not in path:
                ws_broadcast_library_files_changed()
            return
        if self._queue_request(path, method, urlparse(self.path).query):
            return
        if self._archives_request(path, method, urlparse(self.path).query):
            return
        if self._print_log_request(path, method, urlparse(self.path).query):
            return
        if self._maintenance_request(path, method, urlparse(self.path).query):
            return
        if self._projects_request(path, method, urlparse(self.path).query):
            return
        if self._domain_request(path, method, urlparse(self.path).query):
            return
        self._error(404, "Not Found")

    def do_PUT(self) -> None:  # noqa: N802
        self._handle_settings_update("PUT")

    def do_PATCH(self) -> None:  # noqa: N802
        self._handle_settings_update("PATCH")

    def do_DELETE(self) -> None:  # noqa: N802
        parsed = urlparse(self.path)
        if self._auth_endpoint(parsed.path):
            return
        if self._admin_request(parsed.path, "DELETE"):
            return
        if self._external_links_request(parsed.path, "DELETE"):
            return
        if self._library_request(parsed.path, "DELETE", parsed.query):
            if 200 <= getattr(self, "_last_status", 0) < 300:
                ws_broadcast_library_files_changed()
            return
        if self._queue_request(parsed.path, "DELETE", parsed.query):
            return
        if self._archives_request(parsed.path, "DELETE", parsed.query):
            return
        if self._print_log_request(parsed.path, "DELETE", parsed.query):
            return
        if self._maintenance_request(parsed.path, "DELETE", parsed.query):
            return
        if self._projects_request(parsed.path, "DELETE", parsed.query):
            return
        if self._domain_request(parsed.path, "DELETE", parsed.query):
            return
        self._error(404, "Not Found")

    def do_POST(self) -> None:  # noqa: N802
        parsed = urlparse(self.path)
        if self._auth_endpoint(parsed.path):
            return
        if self._admin_request(parsed.path, "POST"):
            return
        if self._external_links_request(parsed.path, "POST"):
            return
        if self._library_request(parsed.path, "POST", parsed.query):
            if 200 <= getattr(self, "_last_status", 0) < 300:
                ws_broadcast_library_files_changed()
            return
        if self._queue_request(parsed.path, "POST", parsed.query):
            return
        if self._archives_request(parsed.path, "POST", parsed.query):
            return
        if self._maintenance_request(parsed.path, "POST", parsed.query):
            return
        if self._projects_request(parsed.path, "POST", parsed.query):
            return
        if self._domain_request(parsed.path, "POST", parsed.query):
            return
        self._error(404, "Not Found")

    def log_message(self, fmt: str, *args: object) -> None:
        print(f"[sim] {self.address_string()} {fmt % args}", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description="Simulate BambuTagger-BamBuddy-P4 HTTP/Web-UI access")
    parser.add_argument("--host", default="127.0.0.1", help="bind address (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8080, help="HTTP port (default: 8080)")
    parser.add_argument("--ip", default="192.168.88.220", help="simulated Ethernet IPv4 address")
    parser.add_argument("--no-sd", action="store_true", help="simulate a missing/unmounted microSD card")
    parser.add_argument("--reset-sim-db", action="store_true", help="delete .sim/bambuddy.db before start")
    args = parser.parse_args()

    if args.reset_sim_db and (SIM_DATA / "bambuddy.db").exists():
        (SIM_DATA / "bambuddy.db").unlink()
    STATE.clear()
    STATE.update(
        started=time.time(),
        sd_mounted=not args.no_sd,
        ip=args.ip,
        db_path=(SIM_DATA / "bambuddy.db"),
    )
    STATE["default_groups"] = default_groups()
    if not args.no_sd:
        init_db()
        _load_or_create_jwt_secret()

    httpd = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"BambuTagger-BamBuddy-P4 simulation (Phase 2c) listening on http://{args.host}:{args.port}")
    print("  GET  /api/health                      -> simulated P4 health JSON (incl. database)")
    print("  GET/PUT/PATCH /api/v1/settings        -> SQLite-backed settings subset (.sim/bambuddy.db)")
    print("  GET  /api/v1/auth/status              -> auth state (setup_completed/auth_enabled)")
    print("  POST /api/v1/auth/setup|login|logout|disable, GET /api/v1/auth/me")
    print("  POST /api/v1/auth/2fa/totp/setup|enable|disable|regenerate-backup-codes, /2fa/verify")
    print("  /api/v1/api-keys, /api/v1/users, /api/v1/groups -> Phase-1c admin APIs (permission-gated)")
    print("  /api/v1/printers, /api/v1/inventory/locations|spools|assignments, /api/v1/filament-catalog")
    print("  GET  /api/v1/ws?token=<ws-token>       -> realtime WebSocket (domain broadcasts, ping/pong)")
    print("  GET  /                                -> Phase-2b web UI preview")
    print(f"  SD mount: {'disabled (--no-sd)' if args.no_sd else 'simulated mounted at /sdcard/bambuddy'}")
    print("Press Ctrl+C to stop.")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping simulation.")
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
