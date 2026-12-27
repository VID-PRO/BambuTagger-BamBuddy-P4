"""Tests for the legacy library-file print stub (410) and printer
usb-cameras / developer-mode-warnings stubs."""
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
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
PRINT_GONE = ("Direct library-file print has been removed. Create a print queue item with "
              "POST /queue/.")


class PrintersAndLibraryPrintStubsTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, None, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode())
        return status, data

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip)

    def test_library_print_stub(self) -> None:
        url = "/api/v1/library/files/1/print"
        self.assertEqual(self.req("POST", url), (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", f"{url}?printer_id=x"), (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", f"{url}?printer_id=1.5"), (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", f"{url}?printer_id=5"), (410, {"detail": PRINT_GONE}))
        self.assertEqual(self.req("POST", "/api/v1/library/files/9999/print?printer_id=-1"),
                         (410, {"detail": PRINT_GONE}))
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        bob = self.make_user("bob", ["queue:create"], "192.168.88.61")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.62")
        self.assertEqual(self.req("POST", f"{url}?printer_id=5"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", f"{url}?printer_id=5", token=carol),
                         (403, {"detail": "Missing required permissions: queue:create"}))
        self.assertEqual(self.req("POST", f"{url}?printer_id=5", token=bob), (410, {"detail": PRINT_GONE}))
        self.assertEqual(self.req("POST", url, token=bob), (422, {"detail": "Invalid request"}))
        st, key_ro = sim.api_keys_create(caller, {"name": "lp-ro", "can_read_status": True, "can_queue": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", f"{url}?printer_id=5", api_key=key_ro["key"]),
                         (403, {"detail": "API key does not have 'can_queue' permission"}))
        st, key_rw = sim.api_keys_create(caller, {"name": "lp-rw", "can_read_status": True, "can_queue": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", f"{url}?printer_id=5", api_key=key_rw["key"]),
                         (410, {"detail": PRINT_GONE}))

    def test_printer_static_stubs(self) -> None:
        self.assertEqual(self.req("GET", "/api/v1/printers/usb-cameras"), (200, {"cameras": []}))
        self.assertEqual(self.req("GET", "/api/v1/printers/developer-mode-warnings"), (200, []))
        self.assertEqual(self.req("POST", "/api/v1/printers/usb-cameras"), (405, {"detail": "Method Not Allowed"}))
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        dave = self.make_user("dave", ["printers:read"], "192.168.88.61")
        erin = self.make_user("erin", ["queue:create"], "192.168.88.62")
        self.assertEqual(self.req("GET", "/api/v1/printers/usb-cameras"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/printers/usb-cameras", token=erin),
                         (403, {"detail": "Missing required permissions: printers:read"}))
        self.assertEqual(self.req("GET", "/api/v1/printers/usb-cameras", token=dave),
                         (200, {"cameras": []}))
        self.assertEqual(self.req("GET", "/api/v1/printers/developer-mode-warnings", token=dave), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/printers/developer-mode-warnings", token=admin), (200, []))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", "/api/v1/library/files/1/print?printer_id=5", token=admin),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("GET", "/api/v1/printers/usb-cameras", token=dave),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
