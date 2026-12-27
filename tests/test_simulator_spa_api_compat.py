"""SPA compatibility endpoints in the simulator: auth status flags, LDAP/OIDC
defaults, printer status/subresources/camera token, and the archive list
limit used by the SPA (limit=10000)."""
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
from test_simulator_archives import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


class SpaApiCompatTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=None)
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        st, login, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(st, 200, login)
        self.admin_token = login["access_token"]
        st, self.p1 = sim.printers_create({"name": "Alpha", "serial_number": "00SC000001",
                                           "ip_address": "192.168.88.101", "access_code": "12345678",
                                           "model": "X1C"})
        self.assertEqual(st, 200, self.p1)
        st, self.p2 = sim.printers_create({"name": "Bravo", "serial_number": "00SC000002",
                                           "ip_address": "192.168.88.102", "access_code": "12345678",
                                           "model": "X1C"})
        self.assertEqual(st, 200, self.p2)

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object = None, token: str | None = None):
        hdrs: dict[str, str] = {}
        raw = None
        if payload is not None:
            raw = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def set_settings(self, **values: str) -> None:
        con = sim.db_connect()
        try:
            for key, value in values.items():
                sim._set_setting(con, key, value)
            con.commit()
        finally:
            con.close()

    def test_auth_status_endpoints(self) -> None:
        st, adv = self.req("GET", "/api/v1/auth/advanced-auth/status")
        self.assertEqual((st, adv), (200, {
            "advanced_auth_enabled": False, "smtp_configured": False,
            "local_login_enabled": True, "autologin_provider_id": None,
            "autologin_remember": False,
        }))
        self.assertEqual(self.req("GET", "/api/v1/auth/ldap/status"),
                         (200, {"ldap_enabled": False, "ldap_configured": False}))
        self.assertEqual(self.req("GET", "/api/v1/auth/oidc/providers"), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/auth/oidc/providers/all")[0], 401)
        self.assertEqual(self.req("GET", "/api/v1/auth/oidc/providers/all",
                                  token=self.admin_token), (200, []))
        self.set_settings(advanced_auth_enabled="true", smtp_host="smtp.example.test",
                          smtp_port="587", smtp_from_email="bambuddy@example.test",
                          local_login_enabled="false", ldap_enabled="true",
                          ldap_server_url="ldap://ldap.example.test")
        self.assertEqual(self.req("GET", "/api/v1/auth/advanced-auth/status"), (200, {
            "advanced_auth_enabled": True, "smtp_configured": True,
            "local_login_enabled": False, "autologin_provider_id": None,
            "autologin_remember": False,
        }))
        self.assertEqual(self.req("GET", "/api/v1/auth/ldap/status"),
                         (200, {"ldap_enabled": True, "ldap_configured": True}))

    def test_printer_spa_endpoints_and_scope(self) -> None:
        p1, p2 = int(self.p1["id"]), int(self.p2["id"])
        admin = self.admin_token
        st, status = self.req("GET", f"/api/v1/printers/{p1}/status", token=admin)
        self.assertEqual(st, 200, status)
        self.assertEqual((status["id"], status["name"], status["connected"], status["state"],
                          status["ams_exists"], status["awaiting_plate_clear"], status["tray_now"]),
                         (p1, "Alpha", False, None, False, False, 255))
        self.assertEqual((status["ams"], status["hms_errors"], status["vt_tray"], status["stg_cur"]),
                         ([], [], [], -1))
        self.assertEqual(self.req("GET", f"/api/v1/printers/{p1}/status"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/printers/9999/status", token=admin),
                         (404, {"detail": "Printer not found"}))
        for sub in ("ams-labels", "slot-presets", "external-slots"):
            self.assertEqual(self.req("GET", f"/api/v1/printers/{p1}/{sub}", token=admin),
                             (200, {}), sub)
        self.assertEqual(self.req("GET", f"/api/v1/printers/{p1}/inventory-remain", token=admin),
                         (200, {"inventory_remain_g": {}, "slot_materials": []}))
        st, token_resp = self.req("POST", "/api/v1/printers/camera/stream-token", token=admin)
        self.assertEqual(st, 200, token_resp)
        self.assertIsInstance(token_resp.get("token"), str)
        self.assertGreaterEqual(len(token_resp["token"]), 20)
        self.assertEqual(self.req("POST", "/api/v1/printers/camera/stream-token")[0], 401)

        # Restricted user sees only its printer and needs camera:view for the token.
        st, group = sim.groups_create({
            "name": "PrinterReader", "permissions": ["printers:read"],
            "restrict_printers": True, "printer_ids": [p1],
        })
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": "reader", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        st, login, _ = sim.auth_login({"username": "reader", "password": USER_PASSWORD}, "192.168.88.60")
        self.assertEqual(st, 200, login)
        reader = login["access_token"]
        self.assertEqual(self.req("GET", f"/api/v1/printers/{p1}/status", token=reader)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/printers/{p2}/status", token=reader),
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/printers/camera/stream-token", token=reader),
                         (403, {"detail": "Missing required permissions: camera:view"}))

    def test_archives_accept_spa_limit_10000(self) -> None:
        admin = self.admin_token
        self.assertEqual(self.req("GET", "/api/v1/archives?limit=10000", token=admin), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/archives/?limit=10000&offset=0",
                                  token=admin), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/archives?limit=10001", token=admin),
                         (422, {"detail": "Invalid request"}))


if __name__ == "__main__":
    unittest.main()
