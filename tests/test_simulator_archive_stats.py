"""Tests for GET /api/v1/archives/stats (ArchiveStats over print_log_entries:
counts/time/filament/cost/wear/accuracy, per-print vs total energy mode,
date/created_by filters and stats:read / stats:filter_by_user gates)."""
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


class ArchiveStatsTestCase(unittest.TestCase):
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
        body, ctype = multipart("st.3mf", make_3mf(title="Stats"))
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

    def login(self, username: str, password: str, ip: str) -> tuple[str, int]:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"], sim.authorize(f"Bearer {body['access_token']}", None)["caller"]["user_id"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip)

    def seed(self, token: str | None = None) -> dict:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00ST000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00ST000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        a = self.upload(token=token)
        aid = a["id"]
        self.sql("UPDATE print_archives SET print_time_seconds = 3600 WHERE id = ?", (aid,))
        self.insert_run(archive_id=aid, status="completed", printer_id=p1["id"], printer_name="P1",
                        filament_type="PLA, PETG", filament_used_grams=12.5, cost=2.5, energy_kwh=0.5,
                        energy_cost=0.2, wear_cost=0.1, duration_seconds=3600, duration_unmeasured=0,
                        created_by_id=5, created_at="2026-01-02 10:00:00")
        self.insert_run(archive_id=aid, status="failed", printer_id=p2["id"], printer_name="Old P2",
                        filament_type="PLA", filament_used_grams=5.0, cost=1.0, energy_kwh=0.2,
                        energy_cost=0.1, wear_cost=0.05, duration_seconds=None, started_at="2026-01-03 10:00:00",
                        completed_at="2026-01-03 10:30:00", created_by_id=6, created_at="2026-01-03 10:30:01")
        self.insert_run(archive_id=aid, status="completed", printer_id=None, filament_type="TPU",
                        filament_used_grams=0.01, cost=None, energy_kwh=None, energy_cost=None, wear_cost=None,
                        duration_seconds=0, started_at="2026-01-04 10:00:00", completed_at="2026-01-04 11:00:00",
                        created_by_id=None, created_at="2026-01-04 11:00:01")
        self.insert_run(archive_id=aid, status="cancelled", printer_id=None, filament_type=None,
                        filament_used_grams=2.0, cost=0.5, energy_kwh=0.1, energy_cost=0.05, wear_cost=0.02,
                        duration_seconds=1800, created_by_id=5, created_at="2026-01-05 10:00:00")
        self.insert_run(archive_id=aid, status="completed", printer_id=None, filament_type="PLA",
                        filament_used_grams=1.25, cost=0.5, energy_kwh=0.0, energy_cost=0.0, wear_cost=0.01,
                        duration_seconds=600, duration_unmeasured=1, created_by_id=6,
                        created_at="2026-01-06 10:00:00")
        self.insert_run(archive_id=aid, status="running", created_at="2026-01-02 10:00:00")
        self.sql("DELETE FROM printers WHERE id = ?", (p2["id"],))
        return {"aid": aid, "p1": p1, "p2": p2}

    def test_stats_counts_accuracy_energy_modes_and_filters(self) -> None:
        ctx = self.seed()
        st, body = self.req("GET", "/api/v1/archives/stats")
        self.assertEqual(st, 200, body)
        self.assertEqual({k: body[k] for k in (
            "total_prints", "successful_prints", "failed_prints", "cancelled_prints",
            "total_print_time_hours", "total_filament_grams", "total_cost", "average_time_accuracy",
            "total_energy_kwh", "total_energy_cost", "total_wear_cost", "energy_data_warming_up")},
            {"total_prints": 5, "successful_prints": 3, "failed_prints": 1, "cancelled_prints": 1,
             "total_print_time_hours": 2.2, "total_filament_grams": 20.8, "total_cost": 4.5,
             "average_time_accuracy": 100.0, "total_energy_kwh": 0.0, "total_energy_cost": 0.0,
             "total_wear_cost": 0.18, "energy_data_warming_up": False})
        self.assertEqual(body["prints_by_filament_type"], {"PLA": 3, "PETG": 1, "TPU": 1})
        self.assertEqual(body["prints_by_printer"],
                         {str(ctx["p1"]["id"]): 1, str(ctx["p2"]["id"]): 1, "None": 3})
        self.assertEqual(body["printer_names"],
                         {str(ctx["p1"]["id"]): "P1", str(ctx["p2"]["id"]): "Old P2"})
        self.assertEqual(body["time_accuracy_by_printer"],
                         {str(ctx["p1"]["id"]): 100.0, "unknown": 100.0})
        # Per-print energy mode sums run energy columns; total mode (default) stays 0 (no smart plugs).
        self.sql("INSERT INTO settings (key, value) VALUES ('energy_tracking_mode', 'per_print') "
                 "ON CONFLICT(key) DO UPDATE SET value = 'per_print'")
        st, per_print = self.req("GET", "/api/v1/archives/stats")
        self.assertEqual((st, per_print["total_energy_kwh"], per_print["total_energy_cost"]),
                         (200, 0.8, 0.35))
        # Date range filters created_at (UTC day bounds); created_by -1 = ownerless runs.
        st, ranged = self.req("GET", "/api/v1/archives/stats?date_from=2026-01-03&date_to=2026-01-05")
        self.assertEqual({k: ranged[k] for k in ("total_prints", "successful_prints", "failed_prints",
                                                 "cancelled_prints", "total_print_time_hours")},
                         {"total_prints": 3, "successful_prints": 1, "failed_prints": 1, "cancelled_prints": 1,
                          "total_print_time_hours": 1.0})
        st, ownerless = self.req("GET", "/api/v1/archives/stats?created_by_id=-1")
        self.assertEqual((ownerless["total_prints"], ownerless["successful_prints"]), (1, 1))
        st, by5 = self.req("GET", "/api/v1/archives/stats?created_by_id=5")
        self.assertEqual((by5["total_prints"], by5["successful_prints"], by5["cancelled_prints"]), (2, 1, 1))
        for q, expected in (
            ("date_from=2026-1-1", (422, {"detail": "Invalid request"})),
            ("date_to=bad", (422, {"detail": "Invalid request"})),
            ("created_by_id=x", (422, {"detail": "Invalid request"})),
            ("tz=" + "a" * 65, (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req("GET", f"/api/v1/archives/stats?{q}"), expected, q)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives/stats"), (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_permissions_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin, _ = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        statty, _ = self.make_user("statty", ["stats:read"], "192.168.88.61")
        filteruser, _ = self.make_user("filteruser", ["stats:read", "stats:filter_by_user"], "192.168.88.62")
        bob, _ = self.make_user("bob", ["printers:read"], "192.168.88.63")
        self.seed(token=admin)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/stats", token=bob),
                         (403, {"detail": "Missing required permissions: stats:read"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/stats", token=statty)[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats?created_by_id=5", token=statty),
                         (403, {"detail": "Permission stats:filter_by_user required"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/stats?created_by_id=5", token=filteruser)[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats?created_by_id=5", token=admin)[0], 200)
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_ok = sim.api_keys_create(caller, {"name": "st-ok", "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats?created_by_id=5", api_key=key_ok["key"])[0], 200)
        st, key_no = sim.api_keys_create(caller, {"name": "st-no", "can_read_status": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats", api_key=key_no["key"])[0], 403)


if __name__ == "__main__":
    unittest.main()
