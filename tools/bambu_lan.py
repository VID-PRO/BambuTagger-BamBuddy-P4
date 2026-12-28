#!/usr/bin/env python3
"""Minimal Bambu Lab LAN protocol client (stdlib only) for the host simulator.

Implements the read-only subset needed to validate live printer integration
without the ESP32-P4 board:

* MQTT 3.1.1 over TLS 8883 (username ``bblp``, password = LAN access code):
  connect, subscribe ``device/<serial>/report``, publish ``pushall`` on
  ``device/<serial>/request`` and collect the first full report.
* Implicit-TLS FTPS 990 (``FTP_TLS`` + ``prot_p``) directory listing.

Mapping follows the upstream ``PrinterStatus``/``AMSUnit``/``AMSTray`` schemas
closely enough for the SPA to render live telemetry.
"""
from __future__ import annotations

import ftplib
import json
import re
import socket
import ssl
import struct
import time
from typing import Any

MQTT_PORT = 8883
FTPS_PORT = 990


class BambuLanError(RuntimeError):
    pass


# ---- MQTT wire helpers -----------------------------------------------------


def _mqtt_str(value: str) -> bytes:
    raw = value.encode("utf-8")
    return struct.pack(">H", len(raw)) + raw


def _mqtt_packet(ptype: int, flags: int, payload: bytes) -> bytes:
    rem = len(payload)
    header = bytes([(ptype << 4) | flags])
    enc = bytearray()
    while True:
        digit = rem % 128
        rem //= 128
        if rem > 0:
            digit |= 0x80
        enc.append(digit)
        if rem == 0:
            break
    return header + bytes(enc) + payload


def _read_packet(sock: socket.socket, timeout: float) -> tuple[int, int, bytes] | None:
    sock.settimeout(timeout)
    first = sock.recv(1)
    if not first:
        return None
    header = first[0]
    multiplier = 1
    remaining = 0
    while True:
        b = sock.recv(1)
        if not b:
            return None
        remaining += (b[0] & 0x7F) * multiplier
        if not (b[0] & 0x80):
            break
        multiplier *= 128
        if multiplier > 128 * 128 * 128:
            raise BambuLanError("invalid MQTT remaining length")
    body = bytearray()
    while len(body) < remaining:
        chunk = sock.recv(remaining - len(body))
        if not chunk:
            raise BambuLanError("MQTT connection closed")
        body.extend(chunk)
    return header >> 4, header & 0x0F, bytes(body)


def _tls_context() -> ssl.SSLContext:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE  # printers use self-signed LAN certificates
    return ctx


def _parse_publish(flags: int, body: bytes) -> tuple[str, bytes]:
    if len(body) < 2:
        raise BambuLanError("short PUBLISH packet")
    tlen = struct.unpack(">H", body[:2])[0]
    pos = 2
    topic = body[pos:pos + tlen].decode("utf-8", "replace")
    pos += tlen
    qos = (flags >> 1) & 0x03
    if qos > 0:
        pos += 2  # packet identifier
    return topic, body[pos:]


def query_print_report(ip: str, access_code: str, serial: str, *, timeout: float = 4.0,
                       collect_seconds: float = 1.2) -> dict[str, Any]:
    """Fetch a full printer report via MQTT/TLS (read-only pushall)."""
    if not ip or not access_code or not serial:
        raise BambuLanError("ip, access code and serial are required")
    raw_sock = None
    sock = None
    try:
        raw_sock = socket.create_connection((ip, MQTT_PORT), timeout=timeout)
        sock = _tls_context().wrap_socket(raw_sock, server_hostname=ip)
        client_id = f"bambutagger-sim-{serial[-6:]}-{int(time.time() * 1000) % 100000}"
        connect = (
            _mqtt_str("MQTT") + bytes([4, 0xC2]) + struct.pack(">H", 60)
            + _mqtt_str(client_id) + _mqtt_str("bblp") + _mqtt_str(access_code)
        )
        sock.sendall(_mqtt_packet(1, 0, connect))
        pkt = _read_packet(sock, timeout)
        if pkt is None or pkt[0] != 2 or len(pkt[2]) < 2 or pkt[2][1] != 0:
            raise BambuLanError("MQTT CONNECT rejected")
        report_topic = f"device/{serial}/report"
        sock.sendall(_mqtt_packet(8, 2, struct.pack(">H", 1) + _mqtt_str(report_topic) + b"\x00"))
        suback = _read_packet(sock, timeout)
        if suback is None or suback[0] != 9:
            raise BambuLanError("MQTT SUBSCRIBE failed")
        request_topic = f"device/{serial}/request"
        payload = json.dumps({"pushing": {"sequence_id": "1", "command": "pushall"}}).encode("utf-8")
        sock.sendall(_mqtt_packet(3, 0, _mqtt_str(request_topic) + payload))
        deadline = time.time() + collect_seconds
        best: dict[str, Any] = {}
        while time.time() < deadline:
            pkt = _read_packet(sock, max(0.1, deadline - time.time()))
            if pkt is None:
                break
            ptype, flags, body = pkt
            if ptype != 3:
                continue
            _topic, payload_bytes = _parse_publish(flags, body)
            try:
                msg = json.loads(payload_bytes.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                continue
            part = msg.get("print")
            if isinstance(part, dict):
                best.update(part)
                # pushall usually returns the full snapshot first; stop once we
                # have the identifying state fields.
                if "gcode_state" in best and ("ams" in best or "nozzle_temper" in best):
                    break
        if not best:
            raise BambuLanError("no MQTT report received")
        return best
    except (OSError, ssl.SSLError, ValueError) as exc:
        raise BambuLanError(str(exc)) from exc
    finally:
        for s in (sock, raw_sock):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass


# ---- FTPS ------------------------------------------------------------------


class _ImplicitFTP_TLS(ftplib.FTP_TLS):
    def connect(self, host: str = "", port: int = 0, timeout: float = -999,
                source_address: Any = None) -> str:
        self.host = host
        self.port = port or FTPS_PORT
        self.timeout = timeout
        self.sock = socket.create_connection((host, self.port), timeout if timeout and timeout > 0 else 8)
        self.af = self.sock.family
        self.sock = self.context.wrap_socket(self.sock, server_hostname=self.host)
        self.file = self.sock.makefile("r", encoding=self.encoding)
        self.welcome = self.getresp()
        return self.welcome

    def ntransfercmd(self, cmd: str, rest: Any = None):
        # Bambu's vsftpd requires TLS session reuse on the data connection.
        conn, size = ftplib.FTP.ntransfercmd(self, cmd, rest)
        if self._prot_p:
            tls = self.context.wrap_socket(conn, server_hostname=self.host, do_handshake_on_connect=False)
            session = getattr(self.sock, "session", None)
            if session is not None:
                tls.session = session
            tls.do_handshake()
            conn = tls
        return conn, size


def list_printer_files(ip: str, access_code: str, *, timeout: float = 6.0) -> list[dict[str, Any]]:
    """List printer storage via implicit-TLS FTPS (read-only)."""
    ftp = _ImplicitFTP_TLS(context=_tls_context())
    try:
        ftp.connect(ip, FTPS_PORT, timeout=timeout)
        ftp.login("bblp", access_code)
        ftp.prot_p()
        entries: list[dict[str, Any]] = []
        lines: list[str] = []
        try:
            ftp.retrlines("LIST", lines.append)
        except ftplib.Error:
            lines = []
        for line in lines:
            line = line.rstrip("\r\n")
            if not line or line.startswith("total "):
                continue
            parts = line.split(None, 8)
            if len(parts) < 9:
                continue
            mode, size_s, name = parts[0], parts[4], parts[8]
            if name in (".", ".."):
                continue
            entries.append({
                "name": name,
                "is_directory": mode.startswith("d"),
                "size": int(size_s) if size_s.isdigit() else None,
                "modified": " ".join(parts[5:8]),
            })
        if not entries:
            try:
                for name in ftp.nlst():
                    if name not in (".", ".."):
                        entries.append({"name": name, "is_directory": None, "size": None, "modified": None})
            except ftplib.Error:
                pass
        return entries
    except (OSError, ssl.SSLError, ftplib.Error) as exc:
        raise BambuLanError(str(exc)) from exc
    finally:
        try:
            ftp.close()
        except Exception:  # noqa: BLE001
            pass


# ---- report -> upstream PrinterStatus shape --------------------------------


def _int(value: Any, default: int | None = None) -> int | None:
    try:
        return int(float(value))
    except (TypeError, ValueError):
        return default


def _float(value: Any, default: float | None = None) -> float | None:
    try:
        return float(value)
    except (TypeError, ValueError):
        return default


def _bool(value: Any) -> bool:
    if isinstance(value, str):
        return value.strip().lower() in ("1", "true", "yes", "on")
    return bool(value)


def _map_tray(raw: dict[str, Any]) -> dict[str, Any]:
    return {
        "id": _int(raw.get("id"), 0) or 0,
        "tray_color": raw.get("tray_color"),
        "tray_type": raw.get("tray_type"),
        "tray_sub_brands": raw.get("tray_sub_brands"),
        "tray_id_name": raw.get("tray_id_name"),
        "tray_info_idx": raw.get("tray_info_idx"),
        "remain": _int(raw.get("remain"), 0) or 0,
        "k": _float(raw.get("k")),
        "cali_idx": _int(raw.get("cali_idx")),
        "tag_uid": raw.get("tag_uid"),
        "tray_uuid": raw.get("tray_uuid"),
        "nozzle_temp_min": _int(raw.get("nozzle_temp_min")),
        "nozzle_temp_max": _int(raw.get("nozzle_temp_max")),
        "drying_temp": _int(raw.get("drying_temp")),
        "drying_time": _int(raw.get("drying_time")),
        "state": _int(raw.get("state")),
        "exists": None,
        "in_hotend": None,
    }


def _map_ams_unit(raw: dict[str, Any], index: int) -> dict[str, Any]:
    trays = raw.get("tray") if isinstance(raw.get("tray"), list) else []
    return {
        "id": _int(raw.get("id"), index) or 0,
        "humidity": _int(raw.get("humidity_raw", raw.get("humidity"))),
        "temp": _float(raw.get("temp")),
        "is_ams_ht": len(trays) == 1,
        "tray": [_map_tray(t) for t in trays if isinstance(t, dict)],
        "serial_number": str(raw.get("sn") or ""),
        "sw_ver": str(raw.get("sw_ver") or ""),
        "dry_time": _int(raw.get("dry_time"), 0) or 0,
        "dry_countdown_stalled": False,
        "dry_status": _int(raw.get("dry_status"), 0) or 0,
        "dry_sub_status": _int(raw.get("dry_sub_status"), 0) or 0,
        "dry_sf_reason": raw.get("dry_sf_reason") if isinstance(raw.get("dry_sf_reason"), list) else [],
        "dry_target_temp": None,
        "dry_filament": raw.get("dry_filament") if isinstance(raw.get("dry_filament"), str) else None,
        "dry_duration_hours": None,
        "module_type": str(raw.get("module_type") or "ams"),
        "ams_type": _int(raw.get("ams_type")),
        "dryer_slots": [],
        "dryer_humidity": None,
        "dryer_temp": None,
    }


def map_printer_status(printer_id: int, name: str, report: dict[str, Any],
                       base: dict[str, Any] | None = None) -> dict[str, Any]:
    """Map a Bambu MQTT ``print`` report onto the upstream PrinterStatus shape."""
    out: dict[str, Any] = dict(base) if isinstance(base, dict) else {}
    defaults: dict[str, Any] = {
        "id": printer_id, "name": name, "connected": False, "state": None,
        "current_print": None, "subtask_name": None, "gcode_file": None,
        "progress": None, "remaining_time": None, "layer_num": None, "total_layers": None,
        "temperatures": None, "cover_url": None, "hms_errors": [], "ams": [], "ams_exists": False,
        "vt_tray": [], "sdcard": False, "store_to_sdcard": False, "timelapse": False,
        "ipcam": False, "wifi_signal": None, "wired_network": False, "door_open": False,
        "nozzles": [], "nozzle_rack": [], "print_options": None, "stg_cur": -1,
        "stg_cur_name": None, "stg": [], "airduct_mode": 0, "speed_level": 2,
        "chamber_light": False, "active_extruder": 0, "ams_mapping": [],
        "ams_extruder_map": {}, "fila_switch": None, "ams_switch_inlet": {},
        "extruder_slots": {}, "tray_now": 255, "tray_change_log": [], "expected_tray": None,
        "previous_tray": None, "ams_status_main": 0, "ams_status_sub": 0,
        "mc_print_sub_stage": 0, "last_ams_update": 0.0, "printable_objects_count": 0,
        "next_pause": None, "cooling_fan_speed": None, "big_fan1_speed": None,
        "big_fan2_speed": None, "heatbreak_fan_speed": None, "left_aux_fan_speed": None,
        "exhaust_fan_present": False, "firmware_version": None, "developer_mode": None,
        "ams_filament_backup": None, "awaiting_plate_clear": False, "queue_preheat": None,
        "supports_drying": False, "supports_drying_while_printing": False,
        "drying_screen_only": False, "supports_chamber_heater": False,
        "current_archive_id": None, "current_plate_id": None, "panda_breath": None,
    }
    defaults.update(out)
    out = defaults
    out["id"] = printer_id
    out["name"] = name
    out["connected"] = True
    out["state"] = report.get("gcode_state")
    subtask = report.get("subtask_name")
    gcode_file = report.get("gcode_file")
    out["subtask_name"] = subtask
    out["gcode_file"] = gcode_file
    out["current_print"] = subtask or gcode_file
    pct = _float(report.get("mc_percent"))
    out["progress"] = pct
    out["remaining_time"] = _int(report.get("mc_remaining_time"))
    out["layer_num"] = _int(report.get("layer_num"))
    out["total_layers"] = _int(report.get("total_layer_num"))
    temps: dict[str, Any] = {}
    nozzle = _float(report.get("nozzle_temper"))
    if nozzle is not None:
        temps["nozzle"] = nozzle
    bed = _float(report.get("bed_temper"))
    if bed is not None:
        temps["bed"] = bed
    chamber = report.get("chamber_temper")
    if chamber is None:
        dev = report.get("device") if isinstance(report.get("device"), dict) else {}
        ctc = dev.get("ctc") if isinstance(dev.get("ctc"), dict) else {}
        info = ctc.get("info") if isinstance(ctc.get("info"), dict) else {}
        chamber = info.get("temp")
    if chamber is not None:
        temps["chamber"] = _float(chamber)
    # second nozzle (dual-nozzle models)
    raw_nozzles = report.get("nozzle")
    if isinstance(raw_nozzles, dict):
        temps["nozzle"] = _float(raw_nozzles.get("temp")) if raw_nozzles.get("temp") is not None else temps.get("nozzle")
        temps["nozzle_2"] = _float(raw_nozzles.get("temp2")) if raw_nozzles.get("temp2") is not None else None
    out["temperatures"] = temps or None
    out["sdcard"] = _bool(report.get("sdcard", False))
    out["ipcam"] = _bool(report.get("ipcam", False))
    wifi = report.get("wifi_signal")
    if isinstance(wifi, str):
        m = re.search(r"-?\d+", wifi)
        out["wifi_signal"] = int(m.group(0)) if m else None
    elif isinstance(wifi, (int, float)):
        out["wifi_signal"] = int(wifi)
    lights = report.get("lights_report")
    if isinstance(lights, list):
        for light in lights:
            if isinstance(light, dict) and light.get("node") == "chamber_light":
                out["chamber_light"] = str(light.get("mode") or "").lower() == "on"
    dev = report.get("device") if isinstance(report.get("device"), dict) else {}
    airduct = dev.get("airduct") if isinstance(dev.get("airduct"), dict) else {}
    out["airduct_mode"] = _int(airduct.get("modeCur"), 0) or 0
    out["speed_level"] = _int(report.get("spd_lvl"), 2) or 2
    out["stg_cur"] = _int(report.get("stg_cur"), -1)
    out["stg"] = report.get("stg") if isinstance(report.get("stg"), list) else []
    out["active_extruder"] = _int(report.get("active_extruder"), 0) or 0
    out["ams_mapping"] = report.get("ams_mapping") if isinstance(report.get("ams_mapping"), list) else []
    ams_wrap = report.get("ams") if isinstance(report.get("ams"), dict) else {}
    raw_ams = ams_wrap.get("ams") if isinstance(ams_wrap.get("ams"), list) else []
    out["ams"] = [_map_ams_unit(u, i) for i, u in enumerate(raw_ams) if isinstance(u, dict)]
    out["ams_exists"] = bool(out["ams"])
    vt = report.get("vt_tray")
    if isinstance(vt, list):
        out["vt_tray"] = [_map_tray(t) for t in vt if isinstance(t, dict)]
    elif isinstance(vt, dict):
        out["vt_tray"] = [_map_tray(vt)]
    # Fans and speeds come as raw integers when present.
    for key, src in (("cooling_fan_speed", "cooling_fan_speed"), ("big_fan1_speed", "big_fan1_speed"),
                     ("big_fan2_speed", "big_fan2_speed"), ("heatbreak_fan_speed", "heatbreak_fan_speed")):
        val = _int(report.get(src))
        if val is not None:
            out[key] = val
    out["ams_filament_backup"] = report.get("ams_filament_backup")
    return out


def fetch_status(printer_id: int, name: str, ip: str, access_code: str, serial: str,
                 base: dict[str, Any] | None = None, **kwargs: Any) -> dict[str, Any]:
    report = query_print_report(ip, access_code, serial, **kwargs)
    return map_printer_status(printer_id, name, report, base)
