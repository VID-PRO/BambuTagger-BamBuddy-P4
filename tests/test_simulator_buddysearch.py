"""BuddySearch configuration API (Settings tab backend) in the simulator."""
from __future__ import annotations

import json
import struct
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
from test_simulator_archives import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


def _default_shelves() -> list[dict]:
    return [
        {"name": "", "pin": 10 + i, "enabled": False, "rows": 4, "cols": 5, "pixelsPerSpool": 2}
        for i in range(4)
    ]


class _FakeBuddySearch:
    """Tiny BuddySearch device stub: GET /api/config + PUT /api/config/*."""

    def __init__(self) -> None:
        self.gets: list[str] = []
        self.puts: list[tuple[str, dict]] = []
        self.put_responses: dict[str, tuple[int, object]] = {}
        self.raw_config = json.dumps({"config": {
            "bambuddy": {"locationFormat": "{shelf} Row {row} Col {col}"},
            "led": {"brightness": 75, "highlightColor": "#00E676", "pulse": True,
                    "spoolColor": False, "allowedPins": [10, 11, 12, 13],
                    "shelves": _default_shelves()},
        }}).encode("utf-8")
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802
                owner.gets.append(self.path)
                if self.path != "/api/config":
                    self.send_response(404)
                    self.end_headers()
                    return
                self._reply(200, owner.raw_config)

            def do_PUT(self):  # noqa: N802
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length else b""
                try:
                    body = json.loads(raw.decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    body = {}
                owner.puts.append((self.path, body))
                code, response = owner.put_responses.get(self.path, (200, {"ok": True}))
                data = response if isinstance(response, bytes) else json.dumps(response).encode("utf-8")
                self._reply(code, data)

            def _reply(self, code: int, data: bytes) -> None:
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, fmt, *args):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.host = f"127.0.0.1:{self.port}"
        self.url = f"http://{self.host}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def set_config(self, config: dict) -> None:
        self.raw_config = json.dumps({"config": config}).encode("utf-8")

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


class BuddySearchTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        self._orig_candidates = sim._buddysearch_mdns_candidates
        self._orig_probe = sim._buddysearch_probe_meta
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=None)
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        self.token = ""

    def tearDown(self) -> None:
        sim._buddysearch_mdns_candidates = self._orig_candidates
        sim._buddysearch_probe_meta = self._orig_probe
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    def enable_auth(self) -> str:
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                       "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        status, login, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD},
                                          "192.168.88.50")
        self.assertEqual(status, 200, login)
        self.token = login["access_token"]
        return self.token

    def send(self, method: str, path: str, payload: object = None, token: str | None = None,
             headers: dict[str, str] | None = None):
        body = None if payload is None else json.dumps(payload).encode("utf-8")
        hdrs = dict(headers or {})
        if body is not None:
            hdrs["Content-Type"] = "application/json"
        if token is not None:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _resp_headers, raw = self.http.request(method, path, body, hdrs)
        data = json.loads(raw.decode("utf-8")) if raw else None
        return status, data

    def raw_send(self, method: str, path: str, body: bytes | None, token: str | None = None):
        hdrs = {"Content-Type": "application/json"} if body is not None else {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _resp_headers, raw = self.http.request(method, path, body, hdrs)
        return status, json.loads(raw.decode("utf-8")) if raw else None

    def test_default_config_save_normalize_and_disable(self) -> None:
        token = self.enable_auth()
        status, body = self.send("GET", "/api/v1/buddysearch/config", token=token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["urls"], ["http://bambutagger-buddysearch.local"])
        self.assertTrue(body["enabled"])
        self.assertEqual(body["max_targets"], 8)
        self.assertEqual(body["discovery"], {
            "running": False, "done": False, "generation": 0, "message": "", "results": []})

        status, body = self.send("PUT", "/api/v1/buddysearch/config", {
            "urls": [" 192.168.1.125 ", "http://bambutagger-buddysearch-hl.local/",
                     "http://192.168.1.126:8081"],
        }, token=token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["urls"], [
            "http://192.168.1.125",
            "http://bambutagger-buddysearch-hl.local",
            "http://192.168.1.126:8081",
        ])
        self.assertTrue(body["enabled"])
        # Persisted in the settings table and returned again on read.
        con = sim.db_connect()
        try:
            row = con.execute("SELECT value FROM settings WHERE key = 'buddysearch_urls'").fetchone()
            self.assertEqual(json.loads(row["value"]), body["urls"])
        finally:
            con.close()
        status, again = self.send("GET", "/api/v1/buddysearch/config/", token=token)
        self.assertEqual((status, again["urls"]), (200, body["urls"]))

        # Single legacy URL form + POST update alias.
        status, legacy = self.send("POST", "/api/v1/buddysearch/config",
                                   {"url": "http://192.168.1.127"}, token=token)
        self.assertEqual((status, legacy["urls"]), (200, ["http://192.168.1.127"]))
        status, prefixed = self.send("PATCH", "/api/v1/buddysearch/config",
                                     {"buddysearch_url": "192.168.1.128"}, token=token)
        self.assertEqual((status, prefixed["urls"]), (200, ["http://192.168.1.128"]))

        # Empty list disables forwarding and stays empty (does not revert to default).
        status, disabled = self.send("PUT", "/api/v1/buddysearch/config", {"urls": []}, token=token)
        self.assertEqual((status, disabled["urls"], disabled["enabled"]), (200, [], False))
        status, again = self.send("GET", "/api/v1/buddysearch/config", token=token)
        self.assertEqual((status, again["urls"], again["enabled"]), (200, [], False))

    def test_validation_errors(self) -> None:
        token = self.enable_auth()
        cases = [
            ({"urls": "192.168.1.125"}, "urls muss eine Liste sein."),
            ({"urls": [f"192.168.1.{i}" for i in range(1, 10)]},
             "Maximal 8 BuddySearch-Geräte werden unterstützt."),
            ({"urls": ["https://bambutagger-buddysearch.local"]},
             "Bitte nur den Hostnamen oder die IP-Adresse angeben (BuddySearch nutzt HTTP)."),
            ({"urls": ["ftp://192.168.1.125"]},
             "Bitte nur den Hostnamen oder die IP-Adresse angeben."),
            ({"urls": ["192.168.1.125/path"]},
             "Bitte nur den Hostnamen oder die IP-Adresse angeben (ohne Pfad)."),
            ({"urls": ["192.168.1.125", "http://192.168.1.125/"]},
             "Jede BuddySearch-URL darf nur einmal vorkommen."),
            ({"urls": [""]}, "Bitte einen BuddySearch-Hostnamen angeben."),
            ({"urls": ["a" * 180]}, "Die BuddySearch-Adresse ist zu lang."),
            ({"urls": [123]}, "Bitte einen BuddySearch-Hostnamen angeben."),
            ({"urls": ["bad host"]},
             "Bitte nur den Hostnamen oder die IP-Adresse angeben (ohne Pfad)."),
            ({}, "Bitte BuddySearch-URLs angeben."),
        ]
        for payload, detail in cases:
            status, body = self.send("PUT", "/api/v1/buddysearch/config", payload, token=token)
            self.assertEqual((status, body), (422, {"detail": detail}), payload)
        status, body = self.send("PUT", "/api/v1/buddysearch/config", ["not", "an", "object"], token=token)
        self.assertEqual((status, body), (422, {"detail": "Bitte BuddySearch-URLs angeben."}))
        status, body = self.raw_send("PUT", "/api/v1/buddysearch/config", b"{not json", token)
        self.assertEqual((status, body), (400, {"detail": "Invalid JSON body"}))
        status, body = self.raw_send("PUT", "/api/v1/buddysearch/config", None, token)
        self.assertEqual((status, body), (400, {"detail": "Invalid request body"}))
        # Failed updates leave the previous configuration untouched.
        status, body = self.send("GET", "/api/v1/buddysearch/config", token=token)
        self.assertEqual(body["urls"], ["http://bambutagger-buddysearch.local"])

    def test_discovery_scan_and_results(self) -> None:
        token = self.enable_auth()
        candidates = [
            {"host": "192.168.1.200:8080", "hostname": "bambutagger-buddysearch.local",
             "ip": "192.168.1.200", "port": 8080, "instance": "BuddySearch", "priority": 0},
            {"host": "192.168.1.201", "hostname": "other.lan", "ip": "192.168.1.201",
             "port": 80, "instance": "Other", "priority": 1},
        ]
        meta = {
            "192.168.1.200:8080": {"name": "BambuTagger-BuddySearch", "version": "1.2.3",
                                   "chip": "ESP32-S3", "mac": "AA:BB:CC:DD:EE:FF"},
            "192.168.1.201": {"name": "Other device", "version": "1.0", "chip": "ESP32"},
        }
        sim._buddysearch_mdns_candidates = lambda timeout=None: list(candidates)
        sim._buddysearch_probe_meta = lambda host: meta.get(host)
        status, body = self.send("POST", "/api/v1/buddysearch/scan", token=token)
        self.assertEqual(status, 200, body)
        self.assertFalse(body["running"])
        self.assertTrue(body["done"])
        self.assertEqual(body["generation"], 2)
        self.assertEqual(body["message"], "1 BuddySearch-Gerät gefunden.")
        self.assertEqual(body["results"], [{
            "host": "192.168.1.200:8080", "hostname": "bambutagger-buddysearch.local",
            "ip": "192.168.1.200", "version": "1.2.3", "chip": "ESP32-S3",
            "mac": "AA:BB:CC:DD:EE:FF",
        }])
        status, config = self.send("GET", "/api/v1/buddysearch/config", token=token)
        self.assertEqual(status, 200)
        self.assertEqual(config["discovery"], body)

        # Multiple matches, empty scan and mDNS failure messages.
        meta["192.168.1.201"] = {"name": "BuddySearch Wand", "version": "2.0", "chip": "ESP32-S3",
                                 "mac": "11:22:33:44:55:66"}
        status, body = self.send("POST", "/api/v1/buddysearch/scan", token=token)
        self.assertEqual((status, body["message"], len(body["results"])),
                         (200, "2 BuddySearch-Geräte gefunden.", 2))
        sim._buddysearch_mdns_candidates = lambda timeout=None: []
        status, body = self.send("POST", "/api/v1/buddysearch/scan", token=token)
        self.assertEqual(status, 200)
        self.assertEqual((body["message"], body["results"]),
                         ("Keine BuddySearch-Geräte im lokalen Netzwerk gefunden.", []))
        self.assertFalse(body["running"])
        self.assertTrue(body["done"])

        def failing(timeout=None):
            raise OSError("network down")

        sim._buddysearch_mdns_candidates = failing
        status, body = self.send("POST", "/api/v1/buddysearch/scan", token=token)
        self.assertEqual(status, 200)
        self.assertEqual(body["message"], "mDNS-Suche fehlgeschlagen: network down")
        self.assertEqual(body["results"], [])

    def test_discovery_probe_real_http(self) -> None:
        token = self.enable_auth()

        class MetaHandler(BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802
                if self.path != "/api/meta":
                    self.send_response(404)
                    self.end_headers()
                    return
                raw = json.dumps({"name": "BambuTagger-BuddySearch", "version": "9.9",
                                  "chip": "ESP32-S3", "mac": "00:11:22:33:44:55"}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

            def log_message(self, fmt, *args):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), MetaHandler)
        port = server.server_address[1]
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            host = f"127.0.0.1:{port}"
            sim._buddysearch_mdns_candidates = lambda timeout=None: [{
                "host": host, "hostname": "bambutagger-buddysearch.local", "ip": "127.0.0.1",
                "port": port, "instance": "BuddySearch", "priority": 0,
            }]
            status, body = self.send("POST", "/api/v1/buddysearch/scan", token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body["results"], [{
                "host": host, "hostname": "bambutagger-buddysearch.local", "ip": "127.0.0.1",
                "version": "9.9", "chip": "ESP32-S3", "mac": "00:11:22:33:44:55",
            }])
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)

    def test_search_forwarding_and_clear(self) -> None:
        token = self.enable_auth()
        received: list[tuple[str, bytes, str]] = []
        got_one = threading.Event()

        class SinkHandler(BaseHTTPRequestHandler):
            def do_POST(self):  # noqa: N802
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length > 0 else b""
                received.append((self.path, raw, self.headers.get("Content-Type", "")))
                body = b'{"ok":true}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                got_one.set()

            def log_message(self, fmt, *args):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), SinkHandler)
        port = server.server_address[1]
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            status, body = self.send("PUT", "/api/v1/buddysearch/config",
                                     {"urls": [f"127.0.0.1:{port}"]}, token=token)
            self.assertEqual(status, 200, body)
            got_one.clear()
            status, body = self.send("POST", "/api/v1/buddysearch/search",
                                     {"query": "pla", "ids": [3, 7]}, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual((body["ok"], body["targets"], body["queued"]), (True, 1, True))
            self.assertTrue(got_one.wait(5), "BuddySearch target did not receive the search")
            path, raw, content_type = received[0]
            self.assertEqual(path, "/api/search")
            self.assertTrue(content_type.startswith("application/json"))
            self.assertEqual(json.loads(raw.decode("utf-8")), {"query": "pla", "ids": [3, 7]})

            # Clearing the search sends an empty query/ids list to release the highlight.
            got_one.clear()
            status, body = self.send("POST", "/api/v1/buddysearch/search",
                                     {"query": "", "ids": []}, token=token)
            self.assertEqual(status, 200, body)
            self.assertTrue(got_one.wait(5), "BuddySearch target did not receive the clear")
            self.assertGreaterEqual(len(received), 2)
            self.assertEqual(received[1][0], "/api/search")
            self.assertEqual(json.loads(received[1][1].decode("utf-8")), {"query": "", "ids": []})

            # Very long id lists are capped at 512 entries like SpoolBuddy.
            got_one.clear()
            status, body = self.send("POST", "/api/v1/buddysearch/search",
                                     {"query": "x", "ids": list(range(600))}, token=token)
            self.assertEqual(status, 200, body)
            self.assertTrue(got_one.wait(5), "BuddySearch target did not receive the capped search")
            self.assertEqual(len(json.loads(received[-1][1].decode("utf-8"))["ids"]), 512)

            # With no configured targets the request succeeds but nothing is queued.
            status, body = self.send("PUT", "/api/v1/buddysearch/config", {"urls": []}, token=token)
            self.assertEqual(status, 200, body)
            status, body = self.send("POST", "/api/v1/buddysearch/search",
                                     {"query": "petg", "ids": [1]}, token=token)
            self.assertEqual((status, body["ok"], body["targets"], body["queued"]),
                             (200, True, 0, False))
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)

    def test_search_permissions_and_validation(self) -> None:
        token = self.enable_auth()
        status, body = self.send("PUT", "/api/v1/buddysearch/config", {"urls": []}, token=token)
        self.assertEqual(status, 200, body)

        # Anonymous users and users without inventory:read are rejected.
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/search",
                                   {"query": "", "ids": []})[0], 401)
        status, group = sim.groups_create({"name": "Settings only", "permissions": ["settings:read"]})
        self.assertEqual(status, 201, group)
        status, _ = sim.users_create({"username": "settingsonly", "password": USER_PASSWORD,
                                      "role": "user", "group_ids": [group["id"]]})
        self.assertEqual(status, 201)
        status, login, _ = sim.auth_login({"username": "settingsonly", "password": USER_PASSWORD},
                                          "192.168.88.52")
        self.assertEqual(status, 200, login)
        status, body = self.send("POST", "/api/v1/buddysearch/search",
                                 {"query": "", "ids": []}, token=login["access_token"])
        self.assertEqual(status, 403, body)

        status, inv_group = sim.groups_create({"name": "Inventory readers",
                                               "permissions": ["inventory:read"]})
        self.assertEqual(status, 201, inv_group)
        status, _ = sim.users_create({"username": "invreader", "password": USER_PASSWORD,
                                      "role": "user", "group_ids": [inv_group["id"]]})
        self.assertEqual(status, 201)
        status, login, _ = sim.auth_login({"username": "invreader", "password": USER_PASSWORD},
                                          "192.168.88.53")
        self.assertEqual(status, 200, login)
        status, body = self.send("POST", "/api/v1/buddysearch/search",
                                 {"query": "", "ids": []}, token=login["access_token"])
        self.assertEqual((status, body["ok"]), (200, True), body)

        # API keys map inventory:read to can_read_status.
        caller = sim.authorize(f"Bearer {token}", None, ("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "inventory", "can_read_status": True})
        self.assertEqual(status, 201, key)
        status, body = self.send("POST", "/api/v1/buddysearch/search", {"query": "", "ids": []},
                                 headers={"X-API-Key": key["key"]})
        self.assertEqual((status, body["ok"]), (200, True), body)

        bad_payloads = [
            ("not-an-object", "Ungültiger Suchauftrag."),
            ({"ids": []}, None),  # missing query defaults to ""
            ({"query": 5, "ids": []}, "query muss ein String sein."),
            ({"query": "x"}, "ids muss eine Liste sein."),
            ({"query": "x", "ids": "1,2"}, "ids muss eine Liste sein."),
            ({"query": "x", "ids": ["1"]}, "ids muss eine Liste sein."),
            ({"query": "x", "ids": [-1]}, "ids muss eine Liste sein."),
            ({"query": "x", "ids": [True]}, "ids muss eine Liste sein."),
        ]
        for payload, detail in bad_payloads:
            status, body = self.send("POST", "/api/v1/buddysearch/search", payload, token=token)
            if detail is None:
                self.assertEqual(status, 200, body)
                self.assertEqual(body["targets"], 0)
            else:
                self.assertEqual((status, body), (422, {"detail": detail}), payload)
        status, body = self.raw_send("POST", "/api/v1/buddysearch/search", None, token)
        self.assertEqual((status, body), (400, {"detail": "Invalid request body"}))
        status, body = self.raw_send("POST", "/api/v1/buddysearch/search", b"{oops", token)
        self.assertEqual((status, body), (400, {"detail": "Invalid JSON body"}))

        sim.STATE["sd_mounted"] = False
        status, body = self.send("POST", "/api/v1/buddysearch/search",
                                 {"query": "", "ids": []}, token=token)
        self.assertEqual((status, body), (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_device_settings_defaults_save_and_push(self) -> None:
        token = self.enable_auth()
        device = _FakeBuddySearch()
        try:
            status, body = self.send("PUT", "/api/v1/buddysearch/config",
                                     {"urls": [device.host]}, token=token)
            self.assertEqual(status, 200, body)
            status, locations = self.send("GET", "/api/v1/buddysearch/locations", token=token)
            self.assertEqual(status, 200, locations)
            self.assertEqual(locations["locationFormat"], "{shelf} Row {row} Col {col}")
            self.assertEqual(locations["led"],
                             {"brightness": 75, "highlightColor": "#00E676", "pulse": True,
                              "spoolColor": False})
            self.assertFalse(locations["saved"])
            self.assertEqual(locations["sync"], {
                "running": False, "mode": "", "done": 0, "total": 0, "results": []})
            self.assertEqual(locations["targets"], [{
                "url": device.url, "loaded": False, "allowedPins": [],
                "shelves": _default_shelves(),
            }])

            shelves = [
                {"name": " A1 ", "pin": 10, "enabled": True, "rows": 4, "cols": 5, "pixelsPerSpool": 2},
                {"name": "", "pin": 11, "enabled": False, "rows": 4, "cols": 5, "pixelsPerSpool": 2},
                {"name": "", "pin": 12, "enabled": False, "rows": 4, "cols": 5, "pixelsPerSpool": 2},
                {"name": "", "pin": 13, "enabled": False, "rows": 6, "cols": 5, "pixelsPerSpool": 2},
            ]
            payload = {
                "locationFormat": " {shelf}/{row}/{col} ",
                "led": {"brightness": 80, "highlightColor": "#abcdef", "pulse": False,
                        "spoolColor": True},
                "targets": [{"url": device.url, "shelves": shelves}],
            }
            status, body = self.send("PUT", "/api/v1/buddysearch/locations", payload, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body["locationFormat"], "{shelf}/{row}/{col}")
            self.assertEqual(body["led"], {"brightness": 80, "highlightColor": "#ABCDEF",
                                           "pulse": False, "spoolColor": True})
            self.assertTrue(body["saved"])
            self.assertEqual(body["targets"][0]["loaded"], True)
            self.assertEqual(body["targets"][0]["shelves"][0]["name"], "A1")
            self.assertEqual(body["sync"], {
                "running": False, "mode": "push", "done": 1, "total": 1,
                "results": [{"url": device.url, "ok": True, "message": ""}]})
            self.assertEqual(device.puts, [
                ("/api/config/bambuddy", {"locationFormat": "{shelf}/{row}/{col}"}),
                ("/api/config/led", {
                    "brightness": 80, "highlightColor": "#ABCDEF", "pulse": False,
                    "spoolColor": True,
                    "shelves": [
                        {"name": "A1", "pin": 10, "enabled": True, "rows": 4, "cols": 5,
                         "pixelsPerSpool": 2},
                        {"name": "", "pin": 11, "enabled": False, "rows": 4, "cols": 5,
                         "pixelsPerSpool": 2},
                        {"name": "", "pin": 12, "enabled": False, "rows": 4, "cols": 5,
                         "pixelsPerSpool": 2},
                        {"name": "", "pin": 13, "enabled": False, "rows": 6, "cols": 5,
                         "pixelsPerSpool": 2},
                    ],
                }),
            ])
            con = sim.db_connect()
            try:
                row = con.execute("SELECT value FROM settings WHERE key = 'buddysearch_locations'").fetchone()
                stored = json.loads(row["value"])
                self.assertEqual(stored["locationFormat"], "{shelf}/{row}/{col}")
                self.assertEqual(stored["targets"][0]["shelves"][0]["name"], "A1")
            finally:
                con.close()
            status, again = self.send("GET", "/api/v1/buddysearch/locations", token=token)
            self.assertEqual((status, again["saved"], again["targets"][0]["loaded"]),
                             (200, True, True))

            # Push failures are reported per target but the config stays saved.
            device.puts.clear()
            device.put_responses["/api/config/led"] = (400, {"error": "bad shelf"})
            status, body = self.send("PUT", "/api/v1/buddysearch/locations", payload, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body["sync"]["results"], [{
                "url": device.url, "ok": False, "message": "Regale: HTTP 400: bad shelf"}])
            device.puts.clear()
            device.put_responses.clear()
            device.put_responses["/api/config/bambuddy"] = (500, b"not json")
            status, body = self.send("PUT", "/api/v1/buddysearch/locations", payload, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body["sync"]["results"], [{
                "url": device.url, "ok": False,
                "message": "Location-Format: HTTP 500"}])
        finally:
            device.close()

    def test_device_settings_validation(self) -> None:
        token = self.enable_auth()
        device = _FakeBuddySearch()
        try:
            status, body = self.send("PUT", "/api/v1/buddysearch/config",
                                     {"urls": [device.host]}, token=token)
            self.assertEqual(status, 200, body)
            good_shelf = {"name": "A1", "pin": 10, "enabled": True, "rows": 4, "cols": 5,
                          "pixelsPerSpool": 2}
            good_payload = {
                "locationFormat": "{shelf}/{row}/{col}",
                "led": {"brightness": 75, "highlightColor": "#00E676", "pulse": True,
                        "spoolColor": False},
                "targets": [{"url": device.url, "shelves": [good_shelf] + _default_shelves()[1:]}],
            }

            def mutate(fn):
                payload = json.loads(json.dumps(good_payload))
                fn(payload)
                return payload

            cases: list[tuple[object, str]] = [
                ([], "Ungültige Konfiguration."),
                (mutate(lambda p: p.update(locationFormat="{shelf}/{row}")),
                 "Location-Format muss {shelf}, {row} und {col} je einmal enthalten (maximal 63 Zeichen)."),
                (mutate(lambda p: p.update(locationFormat="{shelf} {row} {col} {shelf}")),
                 "Location-Format muss {shelf}, {row} und {col} je einmal enthalten (maximal 63 Zeichen)."),
                (mutate(lambda p: p.update(locationFormat="{shelf} {row} {col} " + "x" * 60)),
                 "Location-Format muss {shelf}, {row} und {col} je einmal enthalten (maximal 63 Zeichen)."),
                (mutate(lambda p: p.pop("led")), "led fehlt."),
                (mutate(lambda p: p["led"].update(brightness=101)),
                 "Helligkeit muss zwischen 0 und 100 Prozent liegen."),
                (mutate(lambda p: p["led"].update(brightness=True)),
                 "Helligkeit muss zwischen 0 und 100 Prozent liegen."),
                (mutate(lambda p: p["led"].update(highlightColor="red")),
                 "Markierungsfarbe muss das Format #RRGGBB haben."),
                (mutate(lambda p: p["led"].update(pulse="yes")),
                 "Ungültige LED-Einstellung."),
                (mutate(lambda p: p.update(targets="x")), "targets muss eine Liste sein."),
                (mutate(lambda p: p["targets"][0].update(url="http://other")),
                 "Unbekanntes BuddySearch-Gerät: http://other"),
                (mutate(lambda p: p["targets"][0].update(shelves=[good_shelf] * 3)),
                 "Jedes BuddySearch-Gerät braucht genau 4 Regal-Einträge."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(name="x" * 32)),
                 f"Regal 1 ({device.url}): Name darf maximal 31 Zeichen lang sein."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(pin=99)),
                 f"Regal 1 ({device.url}): GPIO 99 ist nicht erlaubt (erlaubt: 10, 11, 12, 13, 14, 17, 18)."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(rows=0)),
                 f"Regal 1 ({device.url}): ungültiges Raster (1-12 Reihen/Spalten, 1-8 Pixel pro Spule)."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(pixelsPerSpool=9)),
                 f"Regal 1 ({device.url}): ungültiges Raster (1-12 Reihen/Spalten, 1-8 Pixel pro Spule)."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(rows=12, cols=12, pixelsPerSpool=8)),
                 f"Regal 1 ({device.url}): zu viele LEDs (maximal 300)."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(name="")),
                 f"Regal 1 ({device.url}): Bitte einen Regalnamen eintragen."),
                (mutate(lambda p: p["targets"][0]["shelves"][1].update(
                    name="a1", enabled=True, pin=11, rows=4, cols=5, pixelsPerSpool=2)),
                 'Regalname "a1" wird doppelt verwendet.'),
                (mutate(lambda p: p["targets"][0]["shelves"][1].update(
                    name="A2", pin=10, enabled=True, rows=4, cols=5, pixelsPerSpool=2)),
                 f"Regal 2 ({device.url}): GPIO 10 wird von mehreren Regalen verwendet."),
                (mutate(lambda p: p["targets"][0]["shelves"][0].update(enabled=False)),
                 f"Mindestens ein Regal muss bei {device.url} aktiviert sein."),
                (mutate(lambda p: p["targets"][0].update(shelves=["x", good_shelf, good_shelf, good_shelf])),
                 f"Regal 1 ({device.url}): ungültiger Eintrag."),
            ]
            for payload, detail in cases:
                status, body = self.send("PUT", "/api/v1/buddysearch/locations", payload, token=token)
                self.assertEqual((status, body), (422, {"detail": detail}), payload)
            # Missing shelves for a known target without stored config.
            status, body = self.send("PUT", "/api/v1/buddysearch/locations",
                                     mutate(lambda p: p.update(targets=[])), token=token)
            self.assertEqual((status, body),
                             (422, {"detail": f"Für {device.url} fehlt die Regal-Konfiguration."}))
            self.assertEqual(device.puts, [])

            # With no configured BuddySearch targets saving is rejected.
            status, body = self.send("PUT", "/api/v1/buddysearch/config", {"urls": []}, token=token)
            self.assertEqual(status, 200, body)
            status, body = self.send("PUT", "/api/v1/buddysearch/locations", good_payload, token=token)
            self.assertEqual((status, body), (422, {"detail": "Keine BuddySearch-Geräte konfiguriert."}))
        finally:
            device.close()

    def test_device_settings_pull_and_local_resolution(self) -> None:
        token = self.enable_auth()
        device = _FakeBuddySearch()
        orig_resolve = sim._buddysearch_resolve_host
        try:
            mdns_name = "bambutagger-buddysearch-hl.local"
            sim._buddysearch_resolve_host = lambda host: "127.0.0.1" if host == mdns_name else orig_resolve(host)
            status, body = self.send("PUT", "/api/v1/buddysearch/config",
                                     {"urls": [f"http://{mdns_name}:{device.port}"]}, token=token)
            self.assertEqual(status, 200, body)
            url = f"http://{mdns_name}:{device.port}"
            shelves = [
                {"name": "Billy-01", "pin": 10, "enabled": True, "rows": 6, "cols": 5,
                 "pixelsPerSpool": 2},
                {"name": "", "pin": 11, "enabled": False, "rows": 4, "cols": 5, "pixelsPerSpool": 2},
                {"name": "", "pin": 12, "enabled": False, "rows": 4, "cols": 5, "pixelsPerSpool": 2},
                {"name": "", "pin": 13, "enabled": False, "rows": 4, "cols": 5, "pixelsPerSpool": 2},
            ]
            device.set_config({
                "bambuddy": {"locationFormat": "{row}-{col}@{shelf}"},
                "led": {"brightness": 42, "highlightColor": "#12abEF", "pulse": False,
                        "spoolColor": True, "allowedPins": [10, 11, 12, 13, 17], "shelves": shelves},
            })
            status, body = self.send("POST", "/api/v1/buddysearch/locations/pull",
                                     {"includeShared": True}, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body["locationFormat"], "{row}-{col}@{shelf}")
            self.assertEqual(body["led"], {"brightness": 42, "highlightColor": "#12ABEF",
                                           "pulse": False, "spoolColor": True})
            self.assertTrue(body["saved"])
            self.assertEqual(body["targets"], [{
                "url": url, "loaded": True, "allowedPins": [10, 11, 12, 13, 17], "shelves": shelves,
            }])
            self.assertEqual(body["sync"], {
                "running": False, "mode": "pull", "done": 1, "total": 1,
                "results": [{"url": url, "ok": True, "message": ""}]})
            self.assertEqual(device.gets, ["/api/config"])

            # includeShared=false updates per-device settings only, keeping shared format/LED.
            shelves2 = [dict(sh) for sh in shelves]
            shelves2[0]["rows"] = 7
            device.set_config({
                "bambuddy": {"locationFormat": "{shelf}|{row}|{col}"},
                "led": {"brightness": 90, "highlightColor": "#000000", "pulse": True,
                        "spoolColor": False, "allowedPins": [10, 11, 12, 13, 17],
                        "shelves": shelves2},
            })
            status, body = self.send("POST", "/api/v1/buddysearch/locations/pull",
                                     {"includeShared": False}, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(body["locationFormat"], "{row}-{col}@{shelf}")
            self.assertEqual(body["led"]["brightness"], 42)
            self.assertEqual(body["targets"][0]["shelves"][0]["rows"], 7)

            # Device config parse/pull errors are reported per target.
            for raw, message in [
                (b"{oops", "Antwort des Geräts ist kein gültiges JSON"),
                (json.dumps({"config": {}}).encode(),
                 "Konfiguration enthält keine Regal-Daten"),
                (json.dumps({"config": {"led": {"shelves": shelves2[:3]}}}).encode(),
                 "Gerät liefert nicht genau 4 Regale"),
                (json.dumps({}).encode(), "Antwort enthält keine Konfiguration"),
            ]:
                device.raw_config = raw
                status, body = self.send("POST", "/api/v1/buddysearch/locations/pull",
                                         {"includeShared": True}, token=token)
                self.assertEqual(status, 200, body)
                self.assertEqual(body["sync"]["results"], [{
                    "url": url, "ok": False, "message": message}])
                # The previously stored target stays intact on failure.
                self.assertEqual(body["targets"][0]["loaded"], True)
                self.assertEqual(body["targets"][0]["shelves"][0]["rows"], 7)

            # Unreachable target reports a connection error.
            status, body = self.send("PUT", "/api/v1/buddysearch/config",
                                     {"urls": [mdns_name + f":{device.port}", "127.0.0.1:1"]},
                                     token=token)
            self.assertEqual(status, 200, body)
            device.raw_config = json.dumps({"config": {
                "bambuddy": {"locationFormat": "{shelf}/{row}/{col}"},
                "led": {"brightness": 75, "highlightColor": "#00E676", "pulse": True,
                        "spoolColor": False, "allowedPins": [10, 11, 12, 13],
                        "shelves": _default_shelves()},
            }}).encode()
            status, body = self.send("POST", "/api/v1/buddysearch/locations/pull",
                                     {"includeShared": True}, token=token)
            self.assertEqual(status, 200, body)
            self.assertEqual(len(body["sync"]["results"]), 2)
            self.assertTrue(body["sync"]["results"][0]["ok"])
            self.assertFalse(body["sync"]["results"][1]["ok"])
            self.assertTrue(body["sync"]["results"][1]["message"].startswith("Verbindung fehlgeschlagen"))
            self.assertEqual(body["targets"][1]["loaded"], False)
        finally:
            sim._buddysearch_resolve_host = orig_resolve
            device.close()

    def test_mdns_a_resolution_query_and_cache(self) -> None:
        host = "bambutagger-buddysearch-hl.local"
        labels = host.split(".")
        qname = b"".join(bytes([len(part)]) + part.encode() for part in labels) + b"\x00"
        a_record = qname + struct.pack(">HHIH", 1, 1, 120, 4) + bytes([192, 168, 1, 77])
        packet = struct.pack(">HHHHHH", 0, 0, 0, 1, 0, 0) + a_record
        seen: list[bytes] = []
        orig_exchange = sim._mdns_exchange

        def fake_exchange(query, wait, handler, stop_early=None):
            seen.append(query)
            handler(packet)

        sim._mdns_exchange = fake_exchange
        sim._BUDDYSEARCH_IP_CACHE.clear()
        try:
            self.assertEqual(sim._buddysearch_mdns_resolve_ipv4(host), "192.168.1.77")
            self.assertIn(qname, seen[0])
            self.assertEqual(seen[0][-4:], struct.pack(">HH", 1, 1))
            # Second lookup is served from the cache (no new query).
            self.assertEqual(sim._buddysearch_mdns_resolve_ipv4(host.upper()), "192.168.1.77")
            self.assertEqual(len(seen), 1)
            self.assertEqual(sim._buddysearch_resolve_host("192.168.1.5"), "192.168.1.5")
            # Non-.local hostnames are left to the normal resolver.
            self.assertEqual(sim._buddysearch_resolve_host("example.test"), "example.test")
        finally:
            sim._mdns_exchange = orig_exchange
            sim._BUDDYSEARCH_IP_CACHE.clear()

    def test_mdns_packet_parsing_and_name_compression(self) -> None:
        # One PTR question/answer, SRV target compressed, A record for target.
        question = b"\x05_http\x04_tcp\x05local\x00" + struct.pack(">HH", 12, 1)
        ptr = b"\x05_http\x04_tcp\x05local\x00" + struct.pack(">HHIH", 12, 1, 120, 17) + \
            b"\x0eBuddySearch-01\xc0\x0c"
        srv_name = b"\x0eBuddySearch-01\xc0\x0c"
        # Type 33, class 1, ttl 120, rdlen 6 + target name (buddy.local at offset computed below)
        srv_rd = struct.pack(">HHH", 0, 0, 80) + b"\x05buddy\x05local\x00"
        srv = srv_name + struct.pack(">HHIH", 33, 1, 120, len(srv_rd)) + srv_rd
        a = b"\x05buddy\x05local\x00" + struct.pack(">HHIH", 1, 1, 120, 4) + bytes([192, 168, 1, 42])
        packet = struct.pack(">HHHHHH", 0x1234, 0x8400, 1, 2, 0, 1) + question + ptr + srv + a
        ptr_instances: set[str] = set()
        srv_map: dict[str, tuple[str, int]] = {}
        a_map: dict[str, str] = {}
        sim._parse_mdns_packet(packet, ptr_instances, srv_map, a_map)
        self.assertEqual(ptr_instances, {"BuddySearch-01._http._tcp.local"})
        self.assertEqual(srv_map["buddysearch-01._http._tcp.local"], ("buddy.local", 80))
        self.assertEqual(a_map["buddy.local"], "192.168.1.42")

    def test_permissions_and_storage_gate(self) -> None:
        # Anonymous access is rejected when auth is enabled.
        self.enable_auth()
        self.assertEqual(self.send("GET", "/api/v1/buddysearch/config")[0], 401)
        self.assertEqual(self.send("PUT", "/api/v1/buddysearch/config", {"urls": []})[0], 401)
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/scan")[0], 401)

        # settings:read can view but not save or scan.
        status, group = sim.groups_create({"name": "Settings readers",
                                           "permissions": ["settings:read"]})
        self.assertEqual(status, 201, group)
        status, _ = sim.users_create({"username": "reader", "password": USER_PASSWORD,
                                      "role": "user", "group_ids": [group["id"]]})
        self.assertEqual(status, 201)
        status, login, _ = sim.auth_login({"username": "reader", "password": USER_PASSWORD},
                                          "192.168.88.51")
        self.assertEqual(status, 200, login)
        reader = login["access_token"]
        self.assertEqual(self.send("GET", "/api/v1/buddysearch/config", token=reader)[0], 200)
        self.assertEqual(self.send("PUT", "/api/v1/buddysearch/config",
                                   {"urls": ["192.168.1.125"]}, token=reader)[0], 403)
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/scan", token=reader)[0], 403)

        # API key with settings:read mapped to can_read_status: read only.
        admin = self.token
        caller = sim.authorize(f"Bearer {admin}", None, ("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "buddy", "can_read_status": True})
        self.assertEqual(status, 201, key)
        self.assertEqual(self.send("GET", "/api/v1/buddysearch/config",
                                   headers={"X-API-Key": key["key"]})[0], 200)
        self.assertEqual(self.send("PUT", "/api/v1/buddysearch/config", {"urls": []},
                                   headers={"X-API-Key": key["key"]})[0], 403)
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/scan",
                                   headers={"X-API-Key": key["key"]})[0], 403)

        # Device settings: GET needs settings:read, PUT/pull need settings:update.
        self.assertEqual(self.send("GET", "/api/v1/buddysearch/locations")[0], 401)
        self.assertEqual(self.send("PUT", "/api/v1/buddysearch/locations", {})[0], 401)
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/locations/pull", {})[0], 401)
        self.assertEqual(self.send("GET", "/api/v1/buddysearch/locations", token=reader)[0], 200)
        self.assertEqual(self.send("PUT", "/api/v1/buddysearch/locations", {}, token=reader)[0], 403)
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/locations/pull", {}, token=reader)[0], 403)
        self.assertEqual(self.send("GET", "/api/v1/buddysearch/locations",
                                   headers={"X-API-Key": key["key"]})[0], 200)
        self.assertEqual(self.send("PUT", "/api/v1/buddysearch/locations", {},
                                   headers={"X-API-Key": key["key"]})[0], 403)
        self.assertEqual(self.send("POST", "/api/v1/buddysearch/locations/pull", {},
                                   headers={"X-API-Key": key["key"]})[0], 403)

        # Missing microSD/database gates the storage-backed config endpoints.
        sim.STATE["sd_mounted"] = False
        status, body = self.send("GET", "/api/v1/buddysearch/config", token=admin)
        self.assertEqual((status, body), (503, {"detail": sim.STORAGE_NOT_READY}))
        status, body = self.send("PUT", "/api/v1/buddysearch/config", {"urls": []}, token=admin)
        self.assertEqual((status, body), (503, {"detail": sim.STORAGE_NOT_READY}))
        for method, path, payload in (
            ("GET", "/api/v1/buddysearch/locations", None),
            ("PUT", "/api/v1/buddysearch/locations", {"locationFormat": "{shelf}/{row}/{col}"}),
            ("POST", "/api/v1/buddysearch/locations/pull", {"includeShared": True}),
        ):
            status, body = self.send(method, path, payload, token=admin)
            self.assertEqual((status, body), (503, {"detail": sim.STORAGE_NOT_READY}))


class SpaBuddySearchOverlayTestCase(unittest.TestCase):
    def test_overlay_patches_settings_inventory_and_locales_idempotently(self) -> None:
        settings_page = """import { SpoolBuddySettings } from '../components/SpoolBuddySettings';
const validTabs = ['general', 'plugs', 'sensors', 'notifications', 'queue', 'filament', 'camera', 'network', 'wled', 'apikeys', 'virtual-printer', 'spoolbuddy', 'failure-detection', 'users', 'backup'] as const;
registerSettingsSearch({ labelKey: 'settings.tabs.spoolbuddy', tab: 'spoolbuddy', keywords: 'spoolbuddy device scale nfc rfid kiosk unregister', anchor: 'card-spoolbuddy' });
...
  const otherTabs = ([
    { tab: 'spoolbuddy', icon: Scale, label: t('settings.tabs.spoolbuddy'), extra: <>{countBadge(spoolbuddyDeviceCount)}{statusDot(!!spoolbuddyAnyOnline)}</> },
  ] as SettingsTabEntry[]).sort((x, y) => x.label.localeCompare(y.label, i18n.language));
...
        {[generalTab, ...otherTabs].map(({ tab, icon: Icon, label, extra }) => (
...
      {/* SpoolBuddy Tab */}
      {activeTab === 'spoolbuddy' && (
        <div id="card-spoolbuddy">
          <SpoolBuddySettings />
        </div>
      )}
"""
        inventory_page = """import { filterSpoolsByQuery } from '../utils/inventorySearch';
...
  // Reset page on filter changes
  const resetPage = () => setPageIndex(0);
"""
        en_locale = """export default {
  settings: {
    tabs: {
      spoolbuddy: 'SpoolBuddy',
      failureDetection: 'Failure Detection',
    },
    spoolbuddy: {
      infoTitle: 'SpoolBuddy devices',
    },
  },
};
"""
        de_locale = """export default {
  settings: {
    tabs: {
      spoolbuddy: 'SpoolBuddy',
      failureDetection: 'Fehlererkennung',
    },
    spoolbuddy: {
      infoTitle: 'SpoolBuddy-Geräte',
    },
  },
};
"""
        with tempfile.TemporaryDirectory() as tmp:
            frontend = Path(tmp) / "frontend"
            (frontend / "src" / "components").mkdir(parents=True)
            (frontend / "src" / "pages").mkdir(parents=True)
            (frontend / "src" / "utils").mkdir(parents=True)
            (frontend / "src" / "i18n" / "locales").mkdir(parents=True)
            (frontend / "src" / "pages" / "SettingsPage.tsx").write_text(settings_page, encoding="utf-8")
            (frontend / "src" / "pages" / "InventoryPage.tsx").write_text(inventory_page, encoding="utf-8")
            (frontend / "src" / "i18n" / "locales" / "en.ts").write_text(en_locale, encoding="utf-8")
            (frontend / "src" / "i18n" / "locales" / "de.ts").write_text(de_locale, encoding="utf-8")

            apply_spa_branding._apply_buddysearch_overlay(frontend)
            apply_spa_branding._apply_buddysearch_overlay(frontend)

            self.assertTrue((frontend / "src" / "components" / "BuddySearchSettings.tsx").is_file())
            self.assertTrue((frontend / "src" / "components" / "BuddySearchLocations.tsx").is_file())
            self.assertTrue((frontend / "src" / "utils" / "buddySearchForward.ts").is_file())
            page = (frontend / "src" / "pages" / "SettingsPage.tsx").read_text(encoding="utf-8")
            self.assertIn("import { BuddySearchSettings } from '../components/BuddySearchSettings';", page)
            self.assertIn("'spoolbuddy', 'buddysearch', 'failure-detection'", page)
            self.assertIn("anchor: 'card-buddysearch'", page)
            # Tab is inserted below WLED (WLED index + 1), not into sorted otherTabs.
            self.assertNotIn("    { tab: 'buddysearch', icon: Search", page)
            self.assertIn("otherTabs.findIndex((entry) => entry.tab === 'wled')", page)
            self.assertIn("buddySearchWledIndex >= 0 ? buddySearchWledIndex + 1", page)
            self.assertEqual(page.count("const otherTabsWithBuddySearch = [...otherTabs];"), 1)
            self.assertIn("{[generalTab, ...otherTabsWithBuddySearch].map", page)
            self.assertIn('id="card-buddysearch"', page)
            self.assertIn("<BuddySearchSettings />", page)

            inv = (frontend / "src" / "pages" / "InventoryPage.tsx").read_text(encoding="utf-8")
            self.assertIn("import { forwardInventorySearchToBuddySearch } from '../utils/buddySearchForward';", inv)
            self.assertEqual(inv.count("const buddySearchLastSent = useRef('');"), 1)
            self.assertIn("void forwardInventorySearchToBuddySearch(query, ids);", inv)
            self.assertIn("}, [search, buddySearchKey]);", inv)
            self.assertLess(inv.index("// Forward the active inventory search"), inv.index("// Reset page on filter changes"))

            en = (frontend / "src" / "i18n" / "locales" / "en.ts").read_text(encoding="utf-8")
            de = (frontend / "src" / "i18n" / "locales" / "de.ts").read_text(encoding="utf-8")
            self.assertEqual(en.count("      buddysearch: 'BuddySearch',"), 1)
            self.assertEqual(en.count("    buddysearch: {"), 1)
            self.assertIn("Forward inventory search results to up to 8 BuddySearch devices.", en)
            self.assertIn("settings: {", en)
            self.assertEqual(de.count("      buddysearch: 'BuddySearch',"), 1)
            self.assertEqual(de.count("    buddysearch: {"), 1)
            self.assertIn("Leitet Suchergebnisse aus dem Inventar", de)


if __name__ == "__main__":
    unittest.main()
