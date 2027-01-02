"""WLED spool search (Filament search highlighting) in the host simulator.

Ported from Bambuddy's unit/integration tests for wled_spool_search: config
validation/persistence, location parsing/zigzag mapping, frame payloads, the
manager (pulse/backoff/clear) and the REST endpoints under
/api/v1/inventory/wled-search.
"""
from __future__ import annotations

import json
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import apply_spa_branding  # noqa: E402
import simulate_p4 as sim  # noqa: E402
import wled_spool_search as wled  # noqa: E402
from test_simulator_archives import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
BASE = "/api/v1/inventory/wled-search"


class _FakeWled:
    """Local WLED JSON API stub recording /json/info + /json/state calls."""

    def __init__(self, *, status: int = 200, fail_count: int = 0,
                 info: dict | None = None) -> None:
        self.requests: list[tuple[str, str, dict | None]] = []
        self.status = status
        self.fail_count = fail_count
        self.info = info or {"name": "Shelf LEDs", "ver": "0.15.0",
                             "leds": {"count": 40, "maxseg": 16}}
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def _reply(self, code: int, payload: object) -> None:
                raw = json.dumps(payload).encode("utf-8")
                try:
                    self.send_response(code)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                except (BrokenPipeError, ConnectionAbortedError, ConnectionResetError):
                    pass

            def do_GET(self):  # noqa: N802
                owner.requests.append(("GET", self.path, None))
                if self.path != "/json/info":
                    self._reply(404, {"error": "not found"})
                elif owner.status != 200:
                    self._reply(owner.status, {"error": "nope"})
                else:
                    self._reply(200, owner.info)

            def do_POST(self):  # noqa: N802
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length else b""
                try:
                    payload = json.loads(raw.decode("utf-8")) if raw else None
                except (UnicodeDecodeError, json.JSONDecodeError):
                    payload = None
                owner.requests.append(("POST", self.path, payload))
                if owner.fail_count > 0:
                    owner.fail_count -= 1
                    self._reply(503, {"error": "offline"})
                elif owner.status != 200:
                    self._reply(owner.status, {"error": "nope"})
                elif self.path != "/json/state":
                    self._reply(404, {"error": "not found"})
                else:
                    self._reply(200, {"success": True})

            def log_message(self, fmt, *args):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.url = f"http://127.0.0.1:{self.port}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    @property
    def frames(self) -> list[dict]:
        return [payload for method, path, payload in self.requests
                if method == "POST" and path == "/json/state" and isinstance(payload, dict)]

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


def _wait_for(predicate, timeout: float = 3.0, interval: float = 0.01):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return bool(predicate())


def _shelf(**overrides) -> dict:
    values = {
        "name": "Billy-01", "enabled": True, "url": "http://wled.local",
        "segment_id": 0, "rows": 4, "cols": 5, "pixels_per_spool": 2,
    }
    values.update(overrides)
    return values


def _config(**overrides) -> dict:
    values = {"enabled": True, "pulse": False, "shelves": [_shelf()]}
    values.update(overrides)
    return values


class WledPureLogicTestCase(unittest.TestCase):
    def test_parse_spool_location_default_and_custom_formats(self) -> None:
        cases = [
            ("Billy-01 Row 4 Col 1", ("Billy-01", 4, 1)),
            ("  billy-01   row4   col 3  ", ("billy-01", 4, 3)),
            ("BILLY-01 ROW 2 COL 5", ("BILLY-01", 2, 5)),
            ("Billy 01 Row 1 Col 2", ("Billy 01", 1, 2)),
            ("Billy-01 Row 999 Col 999", ("Billy-01", 999, 999)),
            ("", None), (None, None), ("Billy-01", None), ("Billy-01 Row 4", None),
            ("Billy-01 Row 0 Col 1", None), ("Billy-01 Row 4 Col 1 extra", None),
            ("Billy-01 Row 1000 Col 1", None), ("Billy-01 Row4 Col", None),
            ("Row 1 Col 1", None),
        ]
        for location, expected in cases:
            self.assertEqual(wled.parse_spool_location(location), expected, location)
        for fmt, location, expected in [
            ("{shelf}/{row}/{col}", "Billy-01/4/3", ("Billy-01", 4, 3)),
            ("{row}-{col}@{shelf}", "4-3@Billy-01", ("Billy-01", 4, 3)),
            ("Regal {shelf} Reihe {row} Spalte {col}", "Regal Billy-01 Reihe 4 Spalte 3", ("Billy-01", 4, 3)),
            ("{col}:{row}:{shelf}", "2:5:Shelf A", ("Shelf A", 5, 2)),
            ("{shelf}/{row}/{col}", "Billy-01 Row 4 Col 3", None),
        ]:
            self.assertEqual(wled.parse_spool_location(location, fmt), expected, (fmt, location))
        self.assertEqual(wled.parse_spool_location("Billy-01 Row 1 Col 2", "invalid"), ("Billy-01", 1, 2))
        for fmt in ("", "   ", "{shelf} Row {row}", "{shelf} {shelf} {row} {col}",
                    "{shelf} {row} {col} {other}", "{shelf} {row} {col", "{shelf} {row} } {col}"):
            with self.assertRaises(wled.LocationFormatError, msg=fmt):
                wled.compile_location_format(fmt)

    def test_cell_first_led_zigzag_and_colors_pulse(self) -> None:
        mapping = [
            (1, 1, 4, 5, 2, 0), (1, 2, 4, 5, 2, 2), (2, 5, 4, 5, 2, 10),
            (2, 1, 4, 5, 2, 18), (3, 1, 4, 5, 2, 20), (4, 1, 4, 5, 2, 38),
            (4, 5, 4, 5, 2, 30), (2, 1, 3, 3, 1, 5), (2, 3, 3, 3, 1, 3),
            (1, 1, 1, 1, 8, 0), (0, 1, 4, 5, 2, None), (5, 1, 4, 5, 2, None),
            (1, 0, 4, 5, 2, None), (1, 6, 4, 5, 2, None), (1, 1, 4, 5, 0, None),
        ]
        for row, col, rows, cols, pps, expected in mapping:
            self.assertEqual(wled.cell_first_led(row, col, rows, cols, pps), expected)
        fallback = (1, 2, 3)
        self.assertEqual(wled.parse_hex_color("#00E676", fallback), (0, 230, 118))
        self.assertEqual(wled.parse_hex_color("00e676", fallback), (0, 230, 118))
        self.assertEqual(wled.parse_hex_color("FF0000FF", fallback), (255, 0, 0))
        self.assertEqual(wled.parse_hex_color("#11223380", fallback), (17, 34, 51))
        for bad in (None, "", "#12", "ZZZZZZ"):
            self.assertEqual(wled.parse_hex_color(bad, fallback), fallback)
        self.assertEqual(wled.pulse_factor(False, 0.0), 1.0)
        self.assertEqual(wled.pulse_factor(False, 12.3), 1.0)
        self.assertAlmostEqual(wled.pulse_factor(True, 0.0), wled.PULSE_MIN_FACTOR)
        self.assertAlmostEqual(wled.pulse_factor(True, 0.8), 1.0)
        self.assertAlmostEqual(wled.pulse_factor(True, 1.6), wled.PULSE_MIN_FACTOR)
        values = [wled.pulse_factor(True, t / 20) for t in range(20)]
        self.assertGreaterEqual(min(values), wled.PULSE_MIN_FACTOR - 1e-9)
        self.assertLessEqual(max(values), 1.0 + 1e-9)
        self.assertGreater(len(set(values)), 5)

    def test_config_validation_defaults_and_errors(self) -> None:
        default = wled.validate_config_payload({})
        self.assertEqual(default, {
            "enabled": False, "location_format": "{shelf} Row {row} Col {col}",
            "brightness": 100, "color": "#00E676", "pulse": True, "spool_color": False,
            "shelves": [],
        })
        config = wled.validate_config_payload({
            "color": "#00e676",
            "shelves": [{"name": "  Billy-01  ", "url": " http://wled.local/ ", "enabled": True}],
        })
        self.assertEqual(config["color"], "#00E676")
        self.assertEqual(config["shelves"][0]["name"], "Billy-01")
        self.assertEqual(config["shelves"][0]["url"], "http://wled.local")
        for url in ("ftp://wled.local", "http://169.254.169.254", "http://user:pass@wled.local",
                    "http://2130706433", "javascript:alert(1)"):
            with self.assertRaises(ValueError, msg=url):
                wled.validate_config_payload({"shelves": [_shelf(url=url)]})
        disabled = wled.validate_config_payload({"shelves": [_shelf(enabled=False, url=None)]})
        self.assertIsNone(disabled["shelves"][0]["url"])
        with self.assertRaisesRegex(ValueError, "WLED URL is required"):
            wled.validate_config_payload({"shelves": [_shelf(enabled=True, url=None)]})
        bad_payloads = [
            {"shelves": [_shelf(name="   ")]},
            {"shelves": [_shelf(name="Billy-01"), _shelf(name="billy-01", segment_id=1)]},
            {"shelves": [_shelf(name="A"), _shelf(name="B")]},
            {"shelves": [_shelf(name=f"S{i}", url=f"http://wled{i}.local") for i in range(5)]},
            {"shelves": [_shelf(rows=12, cols=12, pixels_per_spool=8)]},
            {"shelves": [_shelf(rows=13)]},
            {"shelves": [_shelf(segment_id=32)]},
            {"color": "00E676"},
            {"brightness": 101},
            {"location_format": "{shelf} {row}"},
        ]
        for payload in bad_payloads:
            with self.assertRaises(ValueError, msg=payload):
                wled.validate_config_payload(payload)
        two = wled.validate_config_payload({"shelves": [_shelf(name="A"), _shelf(name="B", segment_id=1)]})
        self.assertEqual(len(two["shelves"]), 2)
        mixed = wled.validate_config_payload({"shelves": [_shelf(name="A"), _shelf(name="B", enabled=False)]})
        self.assertEqual(len(mixed["shelves"]), 2)

    def test_highlight_plan_rendering_and_frame_payloads(self) -> None:
        config = wled.validate_config_payload(_config(shelves=[
            _shelf(name="Billy-01", url="http://wled-a.local", segment_id=0, rows=4, cols=5, pixels_per_spool=2),
            _shelf(name="Billy-02", url="http://wled-b.local", segment_id=1, rows=2, cols=3, pixels_per_spool=1),
            _shelf(name="Disabled", enabled=False, url=None),
        ]))
        spools = [
            wled.SpoolRef(1, "billy-01 row 2 col 5", "112233FF"),
            wled.SpoolRef(2, "Billy-02 Row 1 Col 1", "AABBCCFF"),
            wled.SpoolRef(3, "Billy-01 Row 9 Col 1", "FF0000FF"),
            wled.SpoolRef(4, None, "00FF00FF"),
            wled.SpoolRef(5, "Other Row 1 Col 1", "0000FFFF"),
            wled.SpoolRef(6, "Disabled Row 1 Col 1", "FFFFFFFF"),
        ]
        plan = wled.build_highlight_plan(config, spools)
        self.assertEqual(plan.located_spools, 2)
        self.assertEqual(plan.shelf_hits, [("Billy-01", 1), ("Billy-02", 1)])
        channel_a = plan.channels_by_url["http://wled-a.local"][0]
        self.assertEqual(channel_a.segment_id, 0)
        self.assertEqual(channel_a.led_count, 40)
        self.assertEqual([(p.first_led, p.pixels, p.rgb) for p in channel_a.placements],
                         [(10, 2, (0, 230, 118))])
        channel_b = plan.channels_by_url["http://wled-b.local"][0]
        self.assertEqual((channel_b.segment_id, channel_b.led_count), (1, 6))
        self.assertEqual([(p.first_led, p.pixels, p.rgb) for p in channel_b.placements],
                         [(0, 1, (0, 230, 118))])

        spool_color_cfg = wled.validate_config_payload(_config(spool_color=True))
        plan2 = wled.build_highlight_plan(spool_color_cfg, [
            wled.SpoolRef(1, "Billy-01 Row 1 Col 1", "112233FF"),
            wled.SpoolRef(2, "Billy-01 Row 1 Col 2", None),
            wled.SpoolRef(3, "Billy-01 Row 1 Col 3", "nope"),
        ])
        channel = plan2.channels_by_url["http://wled.local"][0]
        self.assertEqual([p.rgb for p in channel.placements],
                         [(17, 34, 51), (0, 230, 118), (0, 230, 118)])
        self.assertEqual([p.first_led for p in channel.placements], [0, 2, 4])

        shared = wled.validate_config_payload(_config(shelves=[
            _shelf(name="A", url="http://shared.local", segment_id=0),
            _shelf(name="B", url="http://shared.local", segment_id=2, rows=1, cols=2, pixels_per_spool=1),
        ]))
        shared_plan = wled.build_highlight_plan(shared, [
            wled.SpoolRef(1, "A Row 1 Col 1", None), wled.SpoolRef(2, "B Row 1 Col 2", None)])
        self.assertEqual([(c.segment_id, c.shelf_name) for c in shared_plan.channels_by_url["http://shared.local"]],
                         [(0, "A"), (2, "B")])
        self.assertEqual(shared_plan.shelf_hits, [("A", 1), ("B", 1)])

        self.assertEqual(wled.build_highlight_plan(config, []).channels_by_url, {})
        self.assertEqual(wled.build_highlight_plan(config, [wled.SpoolRef(1, "nope", None)]).channels_by_url, {})
        disabled = wled.build_highlight_plan(wled.validate_config_payload(_config(enabled=False)),
                                             [wled.SpoolRef(1, "Billy-01 Row 1 Col 1", None)])
        self.assertEqual((disabled.channels_by_url, disabled.located_spools, disabled.shelf_hits), ({}, 0, []))
        custom = wled.validate_config_payload(_config(location_format="Regal {shelf} Reihe {row} Spalte {col}"))
        custom_plan = wled.build_highlight_plan(custom, [wled.SpoolRef(1, "Regal Billy-01 Reihe 2 Spalte 1", None)])
        self.assertEqual(custom_plan.channels_by_url["http://wled.local"][0].placements[0].first_led, 18)

        half = wled.validate_config_payload(_config(brightness=50))
        plan_half = wled.build_highlight_plan(half, [wled.SpoolRef(1, "Billy-01 Row 2 Col 5", None)])
        leds = wled.render_channel_leds(plan_half.channels_by_url["http://wled.local"][0], half, 1.0)
        self.assertEqual((len(leds), leds[10], leds[11], leds[9], leds[12]),
                         (40, "00733B", "00733B", "000000", "000000"))

        grouped = wled.validate_config_payload(_config(spool_color=True, shelves=[
            _shelf(name="A", url="http://shared.local", segment_id=0, rows=1, cols=2, pixels_per_spool=1),
            _shelf(name="B", url="http://shared.local", segment_id=3, rows=1, cols=1, pixels_per_spool=1),
        ]))
        grouped_plan = wled.build_highlight_plan(grouped, [
            wled.SpoolRef(1, "A Row 1 Col 2", "FF0000FF"), wled.SpoolRef(2, "B Row 1 Col 1", "0000FFFF")])
        self.assertEqual(wled.build_frame_payloads(grouped_plan.channels_by_url["http://shared.local"], grouped, 1.0), [{
            "seg": [{"id": 0, "i": ["000000", "FF0000"]}, {"id": 3, "i": ["0000FF"]}],
        }])
        large = wled.validate_config_payload(_config(shelves=[_shelf(rows=5, cols=12, pixels_per_spool=5)]))
        large_plan = wled.build_highlight_plan(large, [wled.SpoolRef(1, "Billy-01 Row 1 Col 1", None)])
        payloads = wled.build_frame_payloads(large_plan.channels_by_url["http://wled.local"], large, 1.0)
        self.assertEqual(len(payloads), 2)
        first = payloads[0]["seg"][0]
        second = payloads[1]["seg"][0]
        self.assertEqual((first["id"], len(first["i"]), first["i"][0], first["i"][4], first["i"][5]),
                         (0, 256, "00E676", "00E676", "000000"))
        self.assertEqual((len(second["i"]), second["i"][0]), (45, 256))
        self.assertEqual(second["i"][1:], ["000000"] * 44)


class WledSimulatorApiTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=None)
        sim.init_db()
        sim._load_or_create_jwt_secret()
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                       "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        self.http = _Http()
        self.token = self.login("admin", ADMIN_PASSWORD)
        self.manager = wled.wled_spool_search_manager
        self._orig_timing = (self.manager.debounce_seconds, self.manager.tick_seconds,
                             self.manager.retry_seconds)
        self.manager.stop_for_tests()
        self.manager.resume_for_tests()
        self.manager.debounce_seconds = 0.01
        self.manager.tick_seconds = 0.01
        self.manager.retry_seconds = 0.04

    def tearDown(self) -> None:
        self.manager.stop_for_tests()
        self.manager.resume_for_tests()
        (self.manager.debounce_seconds, self.manager.tick_seconds,
         self.manager.retry_seconds) = self._orig_timing
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return str(body["access_token"])

    def send(self, method: str, path: str, payload: object = None, token: str | None = None,
             headers: dict[str, str] | None = None):
        body = None if payload is None else json.dumps(payload).encode("utf-8")
        hdrs = dict(headers or {})
        if body is not None:
            hdrs["Content-Type"] = "application/json"
        if token is not None:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _resp_headers, raw = self.http.request(method, path, body, hdrs)
        return status, json.loads(raw.decode("utf-8")) if raw else None

    def create_spool(self, material: str, storage_location: str | None = None,
                     rgba: str = "FFFFFFFF") -> dict:
        status, body = sim.spools_create({"material": material, "storage_location": storage_location,
                                          "rgba": rgba})
        self.assertEqual(status, 200, body)
        return body

    def test_config_defaults_validation_and_persistence(self) -> None:
        status, defaults = self.send("GET", f"{BASE}/config", token=self.token)
        self.assertEqual(status, 200, defaults)
        self.assertEqual(defaults, {
            "enabled": False, "location_format": "{shelf} Row {row} Col {col}",
            "brightness": 100, "color": "#00E676", "pulse": True, "spool_color": False,
            "shelves": [],
        })
        payload = _config(
            brightness=60, color="#ff0000", pulse=True, spool_color=True,
            location_format="Regal {shelf} Reihe {row} Spalte {col}",
            shelves=[
                {"name": "  Billy-01 ", "enabled": True, "url": " http://192.168.1.50/ ",
                 "segment_id": 0, "rows": 4, "cols": 5, "pixels_per_spool": 2},
                {"name": "Billy-02", "enabled": True, "url": "http://192.168.1.50",
                 "segment_id": 1, "rows": 2, "cols": 3, "pixels_per_spool": 1},
            ],
        )
        status, body = self.send("PUT", f"{BASE}/config", payload, token=self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["color"], "#FF0000")
        self.assertEqual(body["brightness"], 60)
        self.assertTrue(body["spool_color"])
        self.assertEqual(body["shelves"][0]["name"], "Billy-01")
        self.assertEqual(body["shelves"][0]["url"], "http://192.168.1.50")
        self.assertEqual(self.manager.config, body)
        status, reloaded = self.send("GET", f"{BASE}/config", token=self.token)
        self.assertEqual((status, reloaded), (200, body))
        con = sim.db_connect()
        try:
            row = con.execute("SELECT value FROM settings WHERE key = 'wled_spool_search_config'").fetchone()
            self.assertEqual(json.loads(row["value"]), body)
        finally:
            con.close()

        # Reject invalid payloads without changing the stored configuration.
        base = _config()
        bad_cases = [
            ({"shelves": [_shelf(), _shelf()]}, "used more than once"),
            ({"location_format": "{shelf} {row}"}, "must contain {shelf}, {row} and {col}"),
            ({"shelves": [_shelf(enabled=True, url=None)]}, "WLED URL is required"),
            ({"shelves": [_shelf(url="ftp://wled.local")]}, "WLED URL"),
            ({"shelves": [_shelf(rows=12, cols=12, pixels_per_spool=8)]}, "at most 300"),
            ({"color": "green"}, "#RRGGBB"),
            ({"shelves": [_shelf(name=f"S{i}", url=f"http://wled{i}.local") for i in range(5)]},
             "at most 4"),
        ]
        for overrides, part in bad_cases:
            bad = dict(base)
            bad.update(overrides)
            status, body = self.send("PUT", f"{BASE}/config", bad, token=self.token)
            self.assertEqual(status, 422, (overrides, body))
            self.assertIn(part, body["detail"], overrides)
        status, current = self.send("GET", f"{BASE}/config", token=self.token)
        self.assertEqual(current["color"], "#FF0000")

    def test_config_permissions_and_storage_gate(self) -> None:
        self.assertEqual(self.send("GET", f"{BASE}/config")[0], 401)
        self.assertEqual(self.send("PUT", f"{BASE}/config", _config())[0], 401)
        self.assertEqual(self.send("POST", f"{BASE}/highlight", {"spool_ids": []})[0], 401)
        self.assertEqual(self.send("POST", f"{BASE}/clear")[0], 401)
        self.assertEqual(self.send("POST", f"{BASE}/test-connection", {"url": "http://wled.local"})[0], 401)
        # inventory:read can highlight/clear but cannot read/change the WLED config.
        status, group = sim.groups_create({"name": "Inventory readers", "permissions": ["inventory:read"]})
        self.assertEqual(status, 201, group)
        status, _ = sim.users_create({"username": "reader", "password": USER_PASSWORD,
                                      "role": "user", "group_ids": [group["id"]]})
        self.assertEqual(status, 201)
        reader = self.login("reader", USER_PASSWORD, "192.168.88.51")
        self.assertEqual(self.send("GET", f"{BASE}/config", token=reader)[0], 403)
        self.assertEqual(self.send("PUT", f"{BASE}/config", _config(), token=reader)[0], 403)
        self.assertEqual(self.send("POST", f"{BASE}/test-connection",
                                   {"url": "http://wled.local"}, token=reader)[0], 403)
        self.assertEqual(self.send("POST", f"{BASE}/highlight", {"spool_ids": []}, token=reader)[0], 200)
        self.assertEqual(self.send("POST", f"{BASE}/clear", token=reader)[0], 200)
        # Read-only API key: highlight/clear allowed, config/test denied.
        caller = sim.authorize(f"Bearer {self.token}", None, ("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "wled-read", "can_read_status": True,
                                                   "can_manage_inventory": False})
        self.assertEqual(status, 201, key)
        self.assertEqual(self.send("POST", f"{BASE}/highlight", {"spool_ids": []},
                                   headers={"X-API-Key": key["key"]})[0], 200)
        self.assertEqual(self.send("GET", f"{BASE}/config", headers={"X-API-Key": key["key"]})[0], 403)
        self.assertEqual(self.send("PUT", f"{BASE}/config", _config(),
                                   headers={"X-API-Key": key["key"]})[0], 403)
        self.assertEqual(self.send("POST", f"{BASE}/test-connection", {"url": "http://wled.local"},
                                   headers={"X-API-Key": key["key"]})[0], 403)
        # SpoolBuddy-style key: can_manage_inventory maps inventory:update, so
        # config read/write and test-connection work with an API key.
        status, key = sim.api_keys_create(caller, {"name": "spoolbuddy", "can_read_status": True,
                                                   "can_manage_inventory": True})
        self.assertEqual(status, 201, key)
        headers = {"X-API-Key": key["key"]}
        wled_sink = _FakeWled()
        try:
            status, cfg = self.send("GET", f"{BASE}/config", headers=headers)
            self.assertEqual(status, 200, cfg)
            status, saved = self.send("PUT", f"{BASE}/config",
                                      _config(shelves=[_shelf(url=wled_sink.url)]), headers=headers)
            self.assertEqual(status, 200, saved)
            status, info = self.send("POST", f"{BASE}/test-connection",
                                     {"url": wled_sink.url}, headers=headers)
            self.assertEqual(status, 200, info)
        finally:
            wled_sink.close()
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.send("GET", f"{BASE}/config", token=self.token)[0], 503)
        self.assertEqual(self.send("PUT", f"{BASE}/config", _config(), token=self.token)[0], 503)

    def test_highlight_maps_spools_and_clear_unfreezes(self) -> None:
        wled_sink = _FakeWled()
        try:
            first = self.create_spool("PLA", "Billy-01 Row 2 Col 5", "FF0000FF")
            second = self.create_spool("PETG", "Billy-01 Row 1 Col 2", "00FF00FF")
            unplaced = self.create_spool("ABS", None)
            archived = self.create_spool("TPU", "Billy-01 Row 4 Col 1", "0000FFFF")
            status, _ = sim.spools_archive(archived["id"])
            self.assertEqual(status, 200)
            status, saved = self.send("PUT", f"{BASE}/config", _config(shelves=[
                _shelf(url=wled_sink.url)]), token=self.token)
            self.assertEqual(status, 200, saved)
            status, body = self.send("POST", f"{BASE}/highlight", {"spool_ids": [
                first["id"], second["id"], unplaced["id"], archived["id"], 99999, first["id"], -5,
            ]}, token=self.token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body, {
                "active": True, "matched_spools": 3, "located_spools": 2,
                "shelves": [{"name": "Billy-01", "count": 2}],
            })
            self.assertTrue(_wait_for(lambda: any(
                isinstance(f.get("seg"), list) and "i" in f["seg"][0] for f in wled_sink.frames)))
            frames = wled_sink.frames
            self.assertEqual(frames[0], {"on": True, "tt": 0})
            frame = next(f for f in frames
                         if isinstance(f.get("seg"), list) and "i" in f["seg"][0])
            self.assertEqual(frame["seg"][0]["id"], 0)
            leds = frame["seg"][0]["i"]
            self.assertEqual(len(leds), 40)
            self.assertEqual((leds[10], leds[11], leds[2], leds[3]),
                             ("00E676", "00E676", "00E676", "00E676"))
            self.assertEqual((leds[38], leds[39]), ("000000", "000000"))
            self.assertTrue(all(color == "000000" for i, color in enumerate(leds)
                                if i not in {2, 3, 10, 11}))

            status, cleared = self.send("POST", f"{BASE}/highlight", {"spool_ids": []}, token=self.token)
            self.assertEqual((status, cleared["active"]), (200, False))
            self.assertTrue(_wait_for(lambda: wled_sink.frames and
                                      wled_sink.frames[-1] == {"seg": [{"id": 0, "frz": False}]}))
            self.assertTrue(_wait_for(lambda: not self.manager._touched))
            status, again = self.send("POST", f"{BASE}/clear", token=self.token)
            self.assertEqual((status, again["active"]), (200, False))
        finally:
            wled_sink.close()

    def test_highlight_spool_colour_custom_format_and_frontend_payload(self) -> None:
        wled_sink = _FakeWled()
        try:
            spool = self.create_spool("PLA", "Regal Billy-01 Reihe 2 Spalte 1", "123456FF")
            status, saved = self.send("PUT", f"{BASE}/config", _config(
                spool_color=True, brightness=50,
                location_format="Regal {shelf} Reihe {row} Spalte {col}",
                shelves=[_shelf(url=wled_sink.url)]), token=self.token)
            self.assertEqual(status, 200, saved)
            status, body = self.send("POST", f"{BASE}/highlight",
                                     {"spool_ids": [spool["id"]]}, token=self.token)
            self.assertEqual((status, body["located_spools"]), (200, 1))
            self.assertTrue(_wait_for(lambda: any(
                len(((f.get("seg") or [{}])[0].get("i")) or []) == 40 for f in wled_sink.frames)))
            frame = next(f for f in reversed(wled_sink.frames)
                         if isinstance(f.get("seg"), list) and "i" in f["seg"][0]
                         and isinstance(f["seg"][0]["i"], list))
            leds = frame["seg"][0]["i"]
            self.assertEqual((leds[18], leds[19], leds[16], leds[17]),
                             ("091A2B", "091A2B", "000000", "000000"))

            # Explicit frontend spool payload works for Spoolman-style IDs.
            status, body = self.send("PUT", f"{BASE}/config", _config(
                spool_color=True, shelves=[_shelf(url=wled_sink.url)]), token=self.token)
            self.assertEqual(status, 200, body)
            status, body = self.send("POST", f"{BASE}/highlight", {"spools": [
                {"id": 9001, "storage_location": "Billy-01 Row 1 Col 1", "rgba": "112233FF"},
                {"id": 9002, "storage_location": "Billy-01 Row 1 Col 2", "rgba": None},
                {"id": 9001, "storage_location": "Billy-01 Row 4 Col 1", "rgba": "FFFFFF00"},
                {"id": -3, "storage_location": "Billy-01 Row 2 Col 1", "rgba": None},
                {"id": 9003, "storage_location": None, "rgba": "AABBCCFF"},
            ]}, token=self.token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body, {
                "active": True, "matched_spools": 3, "located_spools": 2,
                "shelves": [{"name": "Billy-01", "count": 2}],
            })
            self.assertTrue(_wait_for(lambda: any(
                isinstance(f.get("seg"), list) and isinstance(f["seg"][0].get("i"), list)
                and len(f["seg"][0]["i"]) == 40
                and f["seg"][0]["i"][0] == "112233" for f in wled_sink.frames)))
            frame = next(f for f in reversed(wled_sink.frames)
                         if isinstance(f.get("seg"), list) and "i" in f["seg"][0]
                         and isinstance(f["seg"][0]["i"], list) and len(f["seg"][0]["i"]) == 40)
            leds = frame["seg"][0]["i"]
            self.assertEqual((leds[0], leds[1], leds[2], leds[3], leds[38], leds[39]),
                             ("112233", "112233", "00E676", "00E676", "000000", "000000"))
            cleared = self.send("POST", f"{BASE}/highlight", {"spools": []}, token=self.token)
            self.assertEqual((cleared[0], cleared[1]["active"]), (200, False))
        finally:
            wled_sink.close()

    def test_highlight_when_disabled_does_not_touch_wled(self) -> None:
        wled_sink = _FakeWled()
        try:
            spool = self.create_spool("PLA", "Billy-01 Row 1 Col 1")
            status, body = self.send("POST", f"{BASE}/highlight",
                                     {"spool_ids": [spool["id"]]}, token=self.token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body, {"active": False, "matched_spools": 0,
                                    "located_spools": 0, "shelves": []})
            time.sleep(0.05)
            self.assertEqual(wled_sink.requests, [])
            # Payload validation errors are rejected with 422.
            for bad in ([], {"spool_ids": "x"}, {"spools": [{"id": "1"}]},
                        {"spools": [{"id": 1, "storage_location": "x" * 256}]}):
                status, body = self.send("POST", f"{BASE}/highlight", bad, token=self.token)
                self.assertEqual(status, 422, (bad, body))
        finally:
            wled_sink.close()

    def test_test_connection_reads_info_and_maps_failures(self) -> None:
        wled_sink = _FakeWled()
        try:
            status, body = self.send("POST", f"{BASE}/test-connection",
                                     {"url": wled_sink.url + "/"}, token=self.token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body, {"name": "Shelf LEDs", "version": "0.15.0",
                                    "leds": 40, "max_segments": 16})
            self.assertEqual(wled_sink.requests, [("GET", "/json/info", None)])
            for url in ("ftp://wled.local", "http://a:b@wled.local", "http://169.254.169.254"):
                status, body = self.send("POST", f"{BASE}/test-connection",
                                         {"url": url}, token=self.token)
                self.assertEqual(status, 422, (url, body))
            status, body = self.send("POST", f"{BASE}/test-connection",
                                     {"url": "http://127.0.0.1:1"}, token=self.token)
            self.assertEqual((status, body), (502, {"detail": "Could not connect to WLED"}))
        finally:
            wled_sink.close()
        failing = _FakeWled(status=503)
        try:
            status, body = self.send("POST", f"{BASE}/test-connection",
                                     {"url": failing.url}, token=self.token)
            self.assertEqual((status, body), (502, {"detail": "WLED returned HTTP 503"}))
        finally:
            failing.close()

    def test_manager_pulse_debounce_segment_switch_and_backoff(self) -> None:
        wled_sink = _FakeWled()
        try:
            # Pulse sends varying frames; rapid search edits are debounced.
            manager = wled.WLEDSpoolSearchManager(debounce_seconds=0.05, tick_seconds=0.02,
                                                  retry_seconds=0.04)
            manager.configure(wled.validate_config_payload(_config(pulse=True, color="#FFFFFF",
                                                                    shelves=[_shelf(url=wled_sink.url)])))
            manager.set_search([1], [wled.SpoolRef(1, "Billy-01 Row 1 Col 1", None)])
            manager.set_search([2], [wled.SpoolRef(2, "Billy-01 Row 1 Col 2", None)])
            manager.set_search([3], [wled.SpoolRef(3, "Billy-01 Row 1 Col 3", None)])
            self.assertTrue(_wait_for(lambda: len([f for f in wled_sink.frames
                                                   if "i" in (f.get("seg") or [{}])[0]]) >= 3, 3.0))
            highlighted = [f for f in wled_sink.frames
                           if isinstance(f.get("seg"), list) and "i" in f["seg"][0]
                           and isinstance(f["seg"][0]["i"], list)]
            self.assertEqual(wled_sink.frames.count({"on": True, "tt": 0}), 1)
            self.assertTrue(all(frame["seg"][0]["i"][4] == frame["seg"][0]["i"][5]
                                and frame["seg"][0]["i"][0] == "000000" for frame in highlighted))
            colors = [frame["seg"][0]["i"][4] for frame in highlighted]
            self.assertGreater(len(set(colors)), 1)
            self.assertGreaterEqual(min(int(c[:2], 16) for c in colors), int(255 * wled.PULSE_MIN_FACTOR) - 2)
            manager.stop_for_tests()

            # Switching active segments only unfreezes the old segment.
            shared = _FakeWled()
            try:
                manager = wled.WLEDSpoolSearchManager(debounce_seconds=0.01, tick_seconds=0.01,
                                                      retry_seconds=0.04)
                manager.configure(wled.validate_config_payload(_config(shelves=[
                    _shelf(name="A", url=shared.url, segment_id=0, rows=1, cols=2, pixels_per_spool=1),
                    _shelf(name="B", url=shared.url, segment_id=1, rows=1, cols=2, pixels_per_spool=1),
                ])))
                manager.set_search([1], [wled.SpoolRef(1, "A Row 1 Col 1", None)])
                self.assertTrue(_wait_for(lambda: any(
                    isinstance(f.get("seg"), list) and f["seg"][0].get("id") == 0
                    and "i" in f["seg"][0] for f in shared.frames)))
                manager.set_search([2], [wled.SpoolRef(2, "B Row 1 Col 2", None)])
                self.assertTrue(_wait_for(lambda: any(
                    isinstance(f.get("seg"), list) and f["seg"][0].get("id") == 1
                    and "i" in f["seg"][0] for f in shared.frames)))
                self.assertIn({"seg": [{"id": 0, "frz": False}]}, shared.frames)
                # The frame reaches the server before the client processes the
                # response and drops the old segment from its touched set.
                self.assertTrue(_wait_for(lambda: sorted(manager._touched) == [(shared.url, 1)]))
                before = len(shared.frames)
                manager.clear()
                self.assertTrue(_wait_for(lambda: len(shared.frames) > before and
                                          any(f == {"seg": [{"id": 1, "frz": False}]}
                                              for f in shared.frames[before:])))
                self.assertNotIn({"seg": [{"id": 0, "frz": False}]}, shared.frames[before:])
                self.assertTrue(_wait_for(lambda: not manager._touched))
                manager.stop_for_tests()
            finally:
                shared.close()

            # Unreachable controller backs off and recovers; configure while active recomputes.
            flaky = _FakeWled(fail_count=2)
            try:
                manager = wled.WLEDSpoolSearchManager(debounce_seconds=0.01, tick_seconds=0.01,
                                                      retry_seconds=0.05)
                manager.configure(wled.validate_config_payload(_config(shelves=[_shelf(url=flaky.url)])))
                summary = manager.set_search([1], [wled.SpoolRef(1, "Billy-01 Row 1 Col 1", None)])
                self.assertTrue(summary["active"])
                self.assertTrue(_wait_for(lambda: len(flaky.requests) >= 1))
                self.assertTrue(_wait_for(lambda: flaky.url in manager._unreachable))
                self.assertTrue(_wait_for(lambda: len(flaky.requests) >= 3, 3.0))
                self.assertTrue(_wait_for(lambda: flaky.url not in manager._unreachable))
                disabled = manager.configure(wled.validate_config_payload(_config(enabled=False)))
                self.assertFalse(disabled["enabled"])
                self.assertFalse(manager.summary()["active"])
                self.assertTrue(_wait_for(lambda: flaky.frames and
                                          flaky.frames[-1] == {"seg": [{"id": 0, "frz": False}]}))
                manager.configure(wled.validate_config_payload(_config()))
                self.assertTrue(_wait_for(lambda: any(
                    isinstance(f.get("seg"), list) and "i" in f["seg"][0] for f in flaky.frames)))
                self.assertTrue(manager.summary()["active"])
                manager.reset()
                self.assertFalse(manager.config["enabled"])
                self.assertEqual(manager.config["shelves"], [])
                self.assertTrue(_wait_for(lambda: flaky.frames and
                                          flaky.frames[-1] == {"seg": [{"id": 0, "frz": False}]}))
                manager.stop_for_tests()
            finally:
                flaky.close()
        finally:
            wled_sink.close()


class WledSpaOverlayTestCase(unittest.TestCase):
    def test_overlay_patches_client_settings_inventory_and_locales_idempotently(self) -> None:
        client_ts = """export interface WLEDConnectionInfo {
  name: string | null;
  version: string | null;
}
...
  testWledPreset: (id: number, baseUrl: string, presetId: number) =>
    request<{ success: boolean }>(`/printers/${id}/wled/test-preset`, {
      method: 'POST',
      body: JSON.stringify({ base_url: baseUrl, preset_id: presetId }),
    }),
  deletePrinter: (id: number) => request<void>(`/printers/${id}`, { method: 'DELETE' }),
"""
        settings_tsx = """import { WLEDSettings } from '../components/WLEDSettings';
export function SettingsPage() {
  return (
    <>
      {activeTab === 'wled' && canManageWled && <WLEDSettings />}
    </>
  );
}
"""
        inventory_tsx = """import { api } from '../api/client';
export function InventoryPage() {
  useEffect(() => { api.getSpools(); }, []);
  // Reset page on filter changes
  const resetPage = () => setPageIndex(0);
}
"""
        en = """export default {
  // Settings page
  wled: {
    title: 'WLED',
  },
};
"""
        de = """export default {
  // Settings page
  wled: {
    title: 'WLED',
  },
};
"""
        with tempfile.TemporaryDirectory() as tmp:
            frontend = Path(tmp) / "frontend"
            for sub in ("src/api", "src/pages", "src/components", "src/utils", "src/i18n/locales"):
                (frontend / sub).mkdir(parents=True, exist_ok=True)
            (frontend / "src" / "api" / "client.ts").write_text(client_ts, encoding="utf-8")
            (frontend / "src" / "pages" / "SettingsPage.tsx").write_text(settings_tsx, encoding="utf-8")
            (frontend / "src" / "pages" / "InventoryPage.tsx").write_text(inventory_tsx, encoding="utf-8")
            (frontend / "src" / "i18n" / "locales" / "en.ts").write_text(en, encoding="utf-8")
            (frontend / "src" / "i18n" / "locales" / "de.ts").write_text(de, encoding="utf-8")

            apply_spa_branding._apply_wled_overlay(frontend)
            apply_spa_branding._apply_wled_overlay(frontend)

            self.assertTrue((frontend / "src" / "components" / "WLEDSpoolSearchSettings.tsx").is_file())
            self.assertTrue((frontend / "src" / "utils" / "wledSpoolSearch.ts").is_file())
            client = (frontend / "src" / "api" / "client.ts").read_text(encoding="utf-8")
            self.assertEqual(client.count("export interface WLEDSpoolSearchConfig"), 1)
            self.assertEqual(client.count("export interface WLEDSpoolConnectionInfo"), 1)
            self.assertEqual(client.count("getWledSpoolSearchConfig:"), 1)
            self.assertEqual(client.count("highlightWledSpools:"), 1)
            settings = (frontend / "src" / "pages" / "SettingsPage.tsx").read_text(encoding="utf-8")
            self.assertEqual(settings.count("import { WLEDSpoolSearchSettings }"), 1)
            self.assertEqual(settings.count("<WLEDSpoolSearchSettings />"), 1)
            self.assertIn("<WLEDSettings />", settings)
            inventory = (frontend / "src" / "pages" / "InventoryPage.tsx").read_text(encoding="utf-8")
            self.assertEqual(inventory.count("const wledHighlightSpools = useMemo("), 1)
            self.assertEqual(inventory.count("api.highlightWledSpools(wledHighlightSpools)"), 1)
            self.assertEqual(inventory.count("api.highlightWledSpools([])"), 1)
            self.assertLess(inventory.index("wledHighlightSpools"), inventory.index("const resetPage"))
            locale_en = (frontend / "src" / "i18n" / "locales" / "en.ts").read_text(encoding="utf-8")
            locale_de = (frontend / "src" / "i18n" / "locales" / "de.ts").read_text(encoding="utf-8")
            self.assertEqual(locale_en.count("spoolSearch: {"), 1)
            self.assertIn("Spool search highlighting", locale_en)
            self.assertEqual(locale_de.count("spoolSearch: {"), 1)
            self.assertIn("Spulensuche-Hervorhebung", locale_de)


if __name__ == "__main__":
    unittest.main()
