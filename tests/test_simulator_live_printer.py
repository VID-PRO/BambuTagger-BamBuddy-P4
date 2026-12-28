"""Live Bambu LAN printer telemetry (host simulator integration)."""
from __future__ import annotations

import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bambu_lan  # noqa: E402
import simulate_p4 as sim  # noqa: E402
from test_simulator_archives import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"


def sample_report() -> dict:
    return {
        "gcode_state": "RUNNING",
        "subtask_name": "BambuTagger-SpoolBuddy-7_plate_5",
        "gcode_file": "/data/Metadata/plate_5.gcode",
        "mc_percent": 55,
        "mc_remaining_time": 30,
        "layer_num": 30,
        "total_layer_num": 107,
        "nozzle_temper": 255.0,
        "nozzle_target_temper": 255.0,
        "bed_temper": 70.0,
        "bed_target_temper": 70.0,
        "wifi_signal": "-46dBm",
        "sdcard": True,
        "ipcam": True,
        "spd_lvl": 3,
        "stg_cur": 0,
        "lights_report": [{"mode": "on", "node": "chamber_light"},
                          {"mode": "flashing", "node": "work_light"}],
        "device": {"airduct": {"modeCur": 1}, "ctc": {"info": {"temp": 41}}},
        "ams": {"ams": [{
            "id": "0", "humidity": "2", "humidity_raw": "36", "temp": "25.6", "dry_time": 0,
            "dry_status": 0, "dry_sf_reason": [],
            "tray": [
                {"id": "0", "tray_color": "808080FF", "tray_type": "PLA", "tray_info_idx": "GFA00",
                 "remain": -1, "state": 11, "tag_uid": "0000000000000000",
                 "tray_uuid": "00000000000000000000000000000000", "nozzle_temp_min": "190",
                 "nozzle_temp_max": "240", "cols": ["808080FF"], "ctype": 2},
                {"id": "1", "tray_color": "572C0FFF", "tray_type": "PETG", "remain": 80, "state": 10},
            ],
        }]},
        "vt_tray": [{"id": "254", "tray_color": "FFFFFFFF", "tray_type": "PLA", "remain": 50, "state": 11}],
    }


class LivePrinterTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        self._orig_query = bambu_lan.query_print_report
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=None)
        sim.init_db()
        sim._load_or_create_jwt_secret()
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                       "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        status, body = sim.printers_create({
            "name": "P2S Live", "serial_number": "00LIVE000000001", "ip_address": "192.0.2.160",
            "access_code": "secret-code", "model": "P2S",
        })
        self.assertEqual(status, 200, body)
        self.printer_id = int(body["id"])
        self.http = _Http()
        self.token = self.login("admin", ADMIN_PASSWORD)

    def tearDown(self) -> None:
        bambu_lan.query_print_report = self._orig_query
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def send(self, method: str, path: str, payload: object = None, token: str | None = None):
        body = None if payload is None else json.dumps(payload).encode("utf-8")
        hdrs = {}
        if body is not None:
            hdrs["Content-Type"] = "application/json"
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, resp_headers, raw = self.http.request(method, path, body, hdrs)
        data = json.loads(raw.decode("utf-8")) if raw else None
        return status, data, resp_headers

    def login(self, username: str, password: str) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return str(body["access_token"])

    def test_default_status_is_stub_offline(self) -> None:
        status, body, _ = self.send("GET", f"/api/v1/printers/{self.printer_id}/status", token=self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["connected"])
        self.assertIsNone(body["state"])
        self.assertEqual(body["id"], self.printer_id)

    def test_live_status_fetch_cache_refresh_and_fallback(self) -> None:
        calls: list[dict] = []

        def fake_query(ip, access_code, serial, **kwargs):
            calls.append({"ip": ip, "code": access_code, "serial": serial, "kwargs": kwargs})
            return sample_report()

        bambu_lan.query_print_report = fake_query
        sim.STATE["live_printers"] = True
        status, body, _ = self.send("GET", f"/api/v1/printers/{self.printer_id}/status", token=self.token)
        self.assertEqual(status, 200, body)
        self.assertTrue(body["connected"])
        self.assertEqual(body["state"], "RUNNING")
        self.assertEqual(body["current_print"], "BambuTagger-SpoolBuddy-7_plate_5")
        self.assertEqual(body["subtask_name"], "BambuTagger-SpoolBuddy-7_plate_5")
        self.assertEqual(body["gcode_file"], "/data/Metadata/plate_5.gcode")
        self.assertEqual((body["progress"], body["remaining_time"]), (55.0, 30))
        self.assertEqual((body["layer_num"], body["total_layers"]), (30, 107))
        self.assertEqual(body["temperatures"], {"nozzle": 255.0, "bed": 70.0, "chamber": 41.0})
        self.assertEqual(body["wifi_signal"], -46)
        self.assertTrue(body["sdcard"])
        self.assertTrue(body["ipcam"])
        self.assertTrue(body["chamber_light"])
        self.assertEqual((body["speed_level"], body["stg_cur"], body["airduct_mode"]), (3, 0, 1))
        self.assertTrue(body["ams_exists"])
        self.assertEqual(len(body["ams"]), 1)
        ams0 = body["ams"][0]
        self.assertEqual((ams0["id"], ams0["humidity"], ams0["temp"]), (0, 36, 25.6))
        self.assertEqual(len(ams0["tray"]), 2)
        self.assertEqual((ams0["tray"][0]["id"], ams0["tray"][0]["tray_type"],
                          ams0["tray"][0]["tray_info_idx"], ams0["tray"][0]["state"]),
                         (0, "PLA", "GFA00", 11))
        self.assertEqual((ams0["tray"][1]["id"], ams0["tray"][1]["tray_type"], ams0["tray"][1]["remain"]),
                         (1, "PETG", 80))
        self.assertEqual(len(body["vt_tray"]), 1)
        self.assertEqual(body["vt_tray"][0]["tray_type"], "PLA")
        self.assertEqual(len(calls), 1)
        self.assertEqual((calls[0]["ip"], calls[0]["code"], calls[0]["serial"]),
                         ("192.0.2.160", "secret-code", "00LIVE000000001"))

        # Second request within TTL uses the cache (no MQTT round trip).
        status, body, _ = self.send("GET", f"/api/v1/printers/{self.printer_id}/status", token=self.token)
        self.assertEqual(status, 200)
        self.assertTrue(body["connected"])
        self.assertEqual(len(calls), 1)

        # POST refresh-status bypasses the cache.
        report2 = sample_report()
        report2["mc_percent"] = 60
        report2["gcode_state"] = "PAUSE"
        bambu_lan.query_print_report = lambda *a, **k: report2
        status, body, _ = self.send("POST", f"/api/v1/printers/{self.printer_id}/refresh-status", {}, self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual((body["state"], body["progress"]), ("PAUSE", 60.0))

        # LAN failure returns the cached snapshot marked disconnected.
        def failing(*a, **k):
            raise bambu_lan.BambuLanError("offline")

        bambu_lan.query_print_report = failing
        status, body, _ = self.send("POST", f"/api/v1/printers/{self.printer_id}/refresh-status", {}, self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["connected"])
        self.assertEqual(body["progress"], 60.0)

        # Without a cache entry a failure falls back to the offline stub.
        sim.STATE.pop("live_status", None)
        status, body, _ = self.send("POST", f"/api/v1/printers/{self.printer_id}/refresh-status", {}, self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["connected"])
        self.assertIsNone(body["state"])

    def test_refresh_requires_printers_read(self) -> None:
        self.assertEqual(self.send("POST", f"/api/v1/printers/{self.printer_id}/refresh-status", {})[0], 401)
        status, body, _ = self.send("POST", "/api/v1/printers/9999/refresh-status", {}, self.token)
        self.assertEqual((status, body), (404, {"detail": "Printer not found"}))

    def test_mapping_helpers_edge_cases(self) -> None:
        status = bambu_lan.map_printer_status(7, "Minimal", {})
        self.assertEqual((status["id"], status["name"]), (7, "Minimal"))
        self.assertTrue(status["connected"])
        self.assertIsNone(status["state"])
        self.assertIsNone(status["temperatures"])
        self.assertEqual(status["tray_now"], 255)
        self.assertFalse(status["ams_exists"])
        self.assertFalse(status["chamber_light"])
        report = sample_report()
        report["nozzle"] = {"temp": 251.5, "temp2": 229.0}
        mapped = bambu_lan.map_printer_status(1, "P2S", report)
        self.assertEqual(mapped["temperatures"]["nozzle"], 251.5)
        self.assertEqual(mapped["temperatures"]["nozzle_2"], 229.0)
        self.assertEqual(mapped["ams"][0]["serial_number"], "")
        self.assertFalse(mapped["ams"][0]["is_ams_ht"])
        self.assertIn("dry_countdown_stalled", mapped["ams"][0])
        # MQTT packet helpers use the MQTT variable-length encoding.
        self.assertEqual(bambu_lan._mqtt_packet(1, 0, b"x")[:2], b"\x10\x01")
        self.assertEqual(bambu_lan._mqtt_str("ab"), b"\x00\x02ab")


if __name__ == "__main__":
    unittest.main()
