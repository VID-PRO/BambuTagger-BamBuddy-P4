"""Printer-scope filtering for WebSocket broadcasts (upstream #1727): events
carrying a printer_id (printer_plates_changed, spool_assignment_changed,
archive_created/archive_updated data.printer_id) only reach clients whose
principal scope allows that printer; unrestricted events reach everyone;
scope changes apply to open sockets without reconnecting."""
from __future__ import annotations

import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_websocket import WSClient  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


class WsPrinterScopeTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        self._orig_now = sim._now
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        with sim.ws_hub._lock:
            leftover = list(sim.ws_hub._clients)
        for client in leftover:
            sim.ws_hub.drop(client, None)
        self.server = sim.ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self._clients: list[WSClient] = []
        st, p1 = sim.printers_create({"name": "Alpha", "serial_number": "00WS000001",
                                      "ip_address": "192.168.88.101", "access_code": "12345678"})
        self.assertEqual(st, 200, p1)
        st, p2 = sim.printers_create({"name": "Bravo", "serial_number": "00WS000002",
                                      "ip_address": "192.168.88.102", "access_code": "12345678"})
        self.assertEqual(st, 200, p2)
        self.p1, self.p2 = int(p1["id"]), int(p2["id"])
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        st, group = sim.groups_create({"name": "TeamA", "permissions": ["websocket:connect", "printers:read"],
                                       "restrict_printers": True, "printer_ids": [self.p1]})
        self.assertEqual(st, 201, group)
        self.group_id = int(group["id"])
        st, user = sim.users_create({"username": "u1", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [self.group_id]})
        self.assertEqual(st, 201, user)
        self.u1_token = self.login("u1", USER_PASSWORD, "192.168.88.61")
        admin_caller = sim.authorize(f"Bearer {self.admin_token}", None, ())["caller"]
        st, key = sim.api_keys_create(admin_caller, {"name": "p2-key", "printer_ids": [self.p2]})
        self.assertEqual(st, 201, key)
        self.key_token = sim.auth_ws_token(None, key["key"])[1]["token"]

    def tearDown(self) -> None:
        for client in self._clients:
            client.close()
        with sim.ws_hub._lock:
            leftover = list(sim.ws_hub._clients)
        for client in leftover:
            sim.ws_hub.drop(client, None)
        self.server.shutdown()
        self.server.server_close()
        sim._now = self._orig_now
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    def login(self, username: str, password: str, ip: str) -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def ws_token(self, jwt: str) -> str:
        st, body, _ = sim.auth_ws_token(f"Bearer {jwt}")
        self.assertEqual(st, 200, body)
        return body["token"]

    def ws(self, token: str) -> WSClient:
        client = WSClient(self.port, f"/api/v1/ws?token={token}")
        self.assertEqual(client.status, 101)
        self._clients.append(client)
        return client

    def expect_event(self, client: WSClient, expected: dict) -> None:
        self.assertEqual(client.recv_json(), expected)

    def expect_silent(self, client: WSClient) -> None:
        client.send_json({"type": "ping"})
        self.assertEqual(client.recv_json(), {"type": "pong"})

    def test_ws_events_filtered_by_printer_scope(self) -> None:
        u1 = self.ws(self.ws_token(self.u1_token))
        admin = self.ws(self.ws_token(self.admin_token))
        key = self.ws(self.key_token)

        # printer-plates: Alpha -> u1 + admin, not P2-scoped key.
        sim.ws_broadcast_printer_plates_changed(self.p1, 3, 4)
        plate_p1 = {"type": "printer_plates_changed", "printer_id": self.p1,
                    "data": {"plates_remaining": 3, "plate_capacity": 4}}
        self.expect_event(u1, plate_p1)
        self.expect_event(admin, plate_p1)
        self.expect_silent(key)
        # Bravo -> admin + key, not u1.
        sim.ws_broadcast_printer_plates_changed(self.p2, 1, 2)
        plate_p2 = {"type": "printer_plates_changed", "printer_id": self.p2,
                    "data": {"plates_remaining": 1, "plate_capacity": 2}}
        self.expect_event(admin, plate_p2)
        self.expect_event(key, plate_p2)
        self.expect_silent(u1)

        # spool assignment events carry top-level printer_id.
        sim.ws_broadcast_spool_assignment_changed(self.p2, 0, 1)
        assignment = {"type": "spool_assignment_changed", "printer_id": self.p2, "ams_id": 0, "tray_id": 1}
        self.expect_event(admin, assignment)
        self.expect_event(key, assignment)
        self.expect_silent(u1)

        # archive_created only carries data.printer_id (NULL -> everyone).
        sim.ws_broadcast_archive_created(self.p1)
        created_p1 = {"type": "archive_created", "data": {"printer_id": self.p1}}
        self.expect_event(u1, created_p1)
        self.expect_event(admin, created_p1)
        self.expect_silent(key)
        sim.ws_broadcast_archive_created(None)
        created_none = {"type": "archive_created", "data": {"printer_id": None}}
        for client in (u1, admin, key):
            self.expect_event(client, created_none)

        # archive_updated: top-level + data printer_id.
        sim.ws_broadcast_archive_updated(self.p2)
        updated_p2 = {"type": "archive_updated", "printer_id": self.p2, "data": {"printer_id": self.p2}}
        self.expect_event(admin, updated_p2)
        self.expect_event(key, updated_p2)
        self.expect_silent(u1)

        # Unscoped events go to every connected client.
        sim.ws_broadcast_inventory_changed()
        for client in (u1, admin, key):
            self.expect_event(client, {"type": "inventory_changed"})

        # Scope changes apply to open sockets without reconnecting: removing
        # Alpha from the restricted group silences Alpha events for u1.
        st, _ = sim.groups_update(self.group_id, {"printer_ids": []})
        self.assertEqual(st, 200)
        sim.ws_broadcast_printer_plates_changed(self.p1, 2, 4)
        self.expect_event(admin, {"type": "printer_plates_changed", "printer_id": self.p1,
                                  "data": {"plates_remaining": 2, "plate_capacity": 4}})
        self.expect_silent(u1)
        # Giving Alpha back restores delivery.
        st, _ = sim.groups_update(self.group_id, {"printer_ids": [self.p1]})
        self.assertEqual(st, 200)
        sim.ws_broadcast_printer_plates_changed(self.p1, 1, 4)
        self.expect_event(u1, {"type": "printer_plates_changed", "printer_id": self.p1,
                               "data": {"plates_remaining": 1, "plate_capacity": 4}})
        self.expect_event(admin, {"type": "printer_plates_changed", "printer_id": self.p1,
                                  "data": {"plates_remaining": 1, "plate_capacity": 4}})
        self.expect_silent(key)


if __name__ == "__main__":
    unittest.main()
