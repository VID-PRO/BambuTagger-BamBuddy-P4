"""Tests for POST /api/v1/archives/recalculate-costs (filament catalogue /
default rate pricing, ROUND_HALF_UP, latest completed run mirror and Spoolman
preserve mode, archives:update_all gate)."""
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
from test_simulator_archives import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class RecalculateCostsTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        if ctype:
            headers["Content-Type"] = ctype
        status, _, data = self.http.request(method, path, raw, headers)
        return (status, json.loads(data.decode())) if data and data[:1] in (b"{", b"[") else (status, data)

    def upload(self, token: str | None = None) -> dict:
        body, ctype = multipart("rc.3mf", make_3mf(title="RC"))
        st, data = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def insert_run(self, **cols) -> int:
        names = ", ".join(cols)
        marks = ", ".join("?" for _ in cols)
        con = sim.db_connect()
        try:
            cur = con.execute(f"INSERT INTO print_log_entries ({names}) VALUES ({marks})", tuple(cols.values()))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str) -> str:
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

    def test_recalculate_pricing_mirror_and_spoolman_preserve(self) -> None:
        self.sql("INSERT INTO filaments (name, type, cost_per_kg) VALUES ('PLA Basic','PLA',30.0)")
        self.sql("INSERT INTO filaments (name, type, cost_per_kg) VALUES ('PETG Basic','PETG',40.0)")
        self.sql("INSERT INTO settings (key, value) VALUES ('default_filament_cost', '20') "
                 "ON CONFLICT(key) DO UPDATE SET value = '20'")
        a1 = self.upload()
        a2 = self.upload()
        a3 = self.upload()
        a4 = self.upload()
        a5 = self.upload()
        a6 = self.upload()
        self.sql("UPDATE print_archives SET filament_used_grams = 1000, filament_type = 'PLA', cost = NULL WHERE id = ?",
                 (a1["id"],))
        self.sql("UPDATE print_archives SET filament_used_grams = 500, filament_type = 'PLA, PETG', cost = 15.0 "
                 "WHERE id = ?", (a2["id"],))
        self.sql("UPDATE print_archives SET filament_used_grams = 123.45, filament_type = 'UNKNOWN', cost = 99.0 "
                 "WHERE id = ?", (a3["id"],))
        self.sql("UPDATE print_archives SET filament_used_grams = NULL, filament_type = 'PLA', cost = 5.0 WHERE id = ?",
                 (a4["id"],))
        self.sql("UPDATE print_archives SET filament_used_grams = 100, filament_type = NULL, cost = 7.0 WHERE id = ?",
                 (a5["id"],))
        self.sql("UPDATE print_archives SET filament_used_grams = 1000, filament_type = 'PLA', cost = NULL, "
                 "deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (a6["id"],))
        r1 = self.insert_run(archive_id=a1["id"], status="completed", cost=None)
        r3 = self.insert_run(archive_id=a3["id"], status="completed", cost=9.99)
        self.insert_run(archive_id=a3["id"], status="running", cost=None)
        status, body = self.req("POST", "/api/v1/archives/recalculate-costs")
        self.assertEqual((status, body), (200, {
            "message": "Recalculated costs for 3 archives", "updated": 3, "preserved": 0,
            "usage_repriced": 0, "spoolman_unreachable": 0}))
        costs = {int(r["id"]): r["cost"] for r in self.sql("SELECT id, cost FROM print_archives")}
        self.assertEqual(costs, {a1["id"]: 30.0, a2["id"]: 15.0, a3["id"]: 2.47, a4["id"]: 5.0,
                                 a5["id"]: 7.0, a6["id"]: 30.0})
        run_costs = {int(r["id"]): r["cost"] for r in self.sql("SELECT id, cost FROM print_log_entries")}
        self.assertEqual(run_costs[r1], 30.0)
        self.assertEqual(run_costs[r3], 9.99)  # run had its own cost, not the archive's old 99.0
        # Idempotent for archives whose cost already matches.
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs")[1]["updated"], 0)
        # Spoolman mode preserves every priced archive; unpriced ones are still computed.
        self.sql("INSERT INTO settings (key, value) VALUES ('spoolman_enabled', 'true') "
                 "ON CONFLICT(key) DO UPDATE SET value = 'true'")
        self.sql("UPDATE print_archives SET cost = NULL WHERE id = ?", (a1["id"],))
        priced = len([r for r in self.sql("SELECT cost FROM print_archives") if r["cost"] is not None])
        status, body = self.req("POST", "/api/v1/archives/recalculate-costs")
        self.assertEqual(status, 200)
        self.assertEqual((body["updated"], body["preserved"], body["usage_repriced"],
                          body["spoolman_unreachable"]), (1, priced, 0, 0))
        self.assertEqual(body["message"],
                         f"Recalculated costs for 1 archives; kept {priced} priced from Spoolman")
        self.assertEqual(self.sql("SELECT cost FROM print_archives WHERE id = ?", (a1["id"],))[0]["cost"], 30.0)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_permission_gates(self) -> None:
        a = self.upload()
        self.sql("UPDATE print_archives SET filament_used_grams = 1000, filament_type = 'PLA', cost = NULL "
                 "WHERE id = ?", (a["id"],))
        self.assertEqual(self.req("GET", "/api/v1/archives/recalculate-costs")[:2], (404, {"detail": "Not Found"}))
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:read_all"], "192.168.88.61")
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs", token=bob),
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_no = sim.api_keys_create(caller, {"name": "rc-no", "can_manage_archives": False,
                                                  "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        st, key_ok = sim.api_keys_create(caller, {"name": "rc-ok", "can_manage_archives": True})
        self.assertEqual(st, 201)
        status, body = self.req("POST", "/api/v1/archives/recalculate-costs", api_key=key_ok["key"])
        self.assertEqual((status, body["updated"]), (200, 1))
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs", token=admin)[1]["updated"], 0)
        self.assertEqual(self.req("POST", "/api/v1/archives/recalculate-costs", token=bob)[0], 403)


if __name__ == "__main__":
    unittest.main()
