"""Tests for GET /v1/archives/slim (per-run dashboard events joined with archive
print_time_seconds; created_by_id stats:filter_by_user gate; date/day/limits)."""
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
SLIM_KEYS = {
    "printer_id", "print_name", "print_time_seconds", "actual_time_seconds", "filament_used_grams",
    "filament_type", "filament_color", "status", "started_at", "completed_at", "cost", "energy_kwh",
    "energy_cost", "wear_cost", "quantity", "created_at",
}


class ArchiveSlimTestCase(unittest.TestCase):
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

    def req_json(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
                 payload: object = None, raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, body, headers)
        return (status, json.loads(data.decode("utf-8"))) if data and data[:1] in (b"{", b"[") else (status, data)

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("s.3mf", make_3mf(title=title))
        st, data = self.req_json("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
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
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        return self.login(username, USER_PASSWORD, ip)

    def test_slim_rows_join_fallback_limits_and_filters(self) -> None:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00SL000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        a = self.upload("A")
        b = self.upload("B")
        c = self.upload("C")
        self.sql("UPDATE print_archives SET print_time_seconds = 3600 WHERE id = ?", (a["id"],))
        self.sql("UPDATE print_archives SET print_time_seconds = 1800 WHERE id = ?", (b["id"],))
        self.sql("UPDATE print_archives SET print_time_seconds = 600 WHERE id = ?", (c["id"],))
        self.assertEqual(self.req_json("DELETE", f"/api/v1/archives/{c['id']}")[0], 200)
        r1 = self.insert_run(archive_id=a["id"], status="completed", print_name="Run 1", printer_id=p1["id"],
                             created_at="2026-01-02 10:00:00", started_at="2026-01-02 10:00:00",
                             completed_at="2026-01-02 10:30:00", filament_used_grams=12.5,
                             filament_type="PLA", filament_color="#FF0000", cost=1.25, energy_kwh=0.5,
                             energy_cost=0.1, wear_cost=0.2, created_by_id=5)
        r2 = self.insert_run(archive_id=b["id"], status="failed", print_name="Run 2", printer_id=p1["id"],
                             created_at="2026-01-03 10:00:00", started_at="2026-01-03 10:00:00",
                             completed_at="2026-01-03 10:00:30", created_by_id=6)
        r3 = self.insert_run(archive_id=b["id"], status="cancelled", print_name="Run 3",
                             created_at="2026-01-01 10:00:00", started_at="2026-01-01 10:00:00",
                             completed_at="2026-01-01 11:00:00", duration_seconds=0)
        r4 = self.insert_run(archive_id=a["id"], status="running", created_at="2026-01-05 10:00:00")
        r5 = self.insert_run(archive_id=None, status="completed", print_name="Orphan",
                             created_at="2026-01-04 10:00:00", created_by_id=7)
        r6 = self.insert_run(archive_id=c["id"], status="completed", print_name="Deleted Arc",
                             created_at="2026-01-02 12:00:00")
        st, body = self.req_json("GET", "/api/v1/archives/slim")
        self.assertEqual(st, 200, body)
        self.assertEqual([i["print_name"] for i in body],
                         ["Orphan", "Run 2", "Deleted Arc", "Run 1", "Run 3"])
        self.assertTrue(all(set(i) == SLIM_KEYS for i in body))
        by_name = {i["print_name"]: i for i in body}
        self.assertEqual(by_name["Run 1"], {
            "printer_id": p1["id"], "print_name": "Run 1", "print_time_seconds": 3600,
            "actual_time_seconds": 1800, "filament_used_grams": 12.5, "filament_type": "PLA",
            "filament_color": "#FF0000", "status": "completed", "started_at": "2026-01-02T10:00:00",
            "completed_at": "2026-01-02T10:30:00", "cost": 1.25, "energy_kwh": 0.5, "energy_cost": 0.1,
            "wear_cost": 0.2, "quantity": 1, "created_at": "2026-01-02T10:00:00",
        })
        self.assertEqual((by_name["Run 2"]["print_time_seconds"], by_name["Run 2"]["actual_time_seconds"]),
                         (1800, 30))
        # Explicit duration 0 is trusted, not recomputed from timestamps.
        self.assertEqual(by_name["Run 3"]["actual_time_seconds"], 0)
        self.assertEqual((by_name["Orphan"]["print_time_seconds"], by_name["Orphan"]["actual_time_seconds"]),
                         (None, None))
        # Soft-deleted archives still join for their runs (file estimate stays).
        self.assertEqual(by_name["Deleted Arc"]["print_time_seconds"], 600)

        def names(query: str = "") -> list[str]:
            st2, rows = self.req_json("GET", "/api/v1/archives/slim" + (f"?{query}" if query else ""))
            self.assertEqual(st2, 200, rows)
            return [i["print_name"] for i in rows]
        self.assertEqual(names("date_from=2026-01-03"), ["Orphan", "Run 2"])
        self.assertEqual(names("date_to=2026-01-02"), ["Deleted Arc", "Run 1", "Run 3"])
        self.assertEqual(names("date_from=2026-01-02&date_to=2026-01-02"), ["Deleted Arc", "Run 1"])
        self.assertEqual(names("date_from=&date_to="), ["Orphan", "Run 2", "Deleted Arc", "Run 1", "Run 3"])
        self.assertEqual(names("created_by_id=5"), ["Run 1"])
        self.assertEqual(names("created_by_id=-1"), [])
        self.assertEqual(names("limit=2"), ["Orphan", "Run 2"])
        self.assertEqual(names("limit=2&offset=1"), ["Run 2", "Deleted Arc"])
        self.assertEqual(names("limit=0"), [])
        self.assertEqual(names("limit=-1"), ["Orphan", "Run 2", "Deleted Arc", "Run 1", "Run 3"])
        self.assertEqual(names("limit=-1&offset=-5"), ["Orphan", "Run 2", "Deleted Arc", "Run 1", "Run 3"])
        self.assertEqual(names("tz=Europe%2FBerlin"), ["Orphan", "Run 2", "Deleted Arc", "Run 1", "Run 3"])
        for q, exp in (("date_from=bad", (422, {"detail": "Invalid request"})),
                       ("date_to=2026-1-1", (422, {"detail": "Invalid request"})),
                       ("limit=50001", (422, {"detail": "Invalid request"})),
                       ("limit=x", (422, {"detail": "Invalid request"})),
                       ("offset=x", (422, {"detail": "Invalid request"})),
                       ("created_by_id=x", (422, {"detail": "Invalid request"})),
                       ("tz=" + "a" * 65, (422, {"detail": "Invalid request"}))):
            self.assertEqual(self.req_json("GET", f"/api/v1/archives/slim?{q}"), exp, q)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req_json("GET", "/api/v1/archives/slim"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_ownership_created_by_permission_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin, admin_id = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice, _ = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        statty, statty_id = self.make_user("statty", ["archives:read_all", "stats:filter_by_user"],
                                           "192.168.88.63")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.64")
        a = self.upload("Admin", token=admin)
        b = self.upload("Bob", token=bob)
        self.insert_run(archive_id=a["id"], status="completed", print_name="Admin Run", created_by_id=admin_id,
                        created_at="2026-01-01 10:00:00")
        self.insert_run(archive_id=b["id"], status="completed", print_name="Bob Run", created_by_id=bob_id,
                        created_at="2026-01-01 11:00:00")
        self.assertEqual(self.req_json("GET", "/api/v1/archives/slim"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("GET", "/api/v1/archives/slim", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        # Own-only bob sees only own run; query created_by_id is rejected without stats:filter_by_user.
        self.assertEqual([i["print_name"] for i in self.req_json("GET", "/api/v1/archives/slim", token=bob)[1]],
                         ["Bob Run"])
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/slim?created_by_id={bob_id}", token=bob),
                         (403, {"detail": "Permission stats:filter_by_user required"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/slim?created_by_id={bob_id}", token=alice),
                         (403, {"detail": "Permission stats:filter_by_user required"}))
        # Admin is_admin and explicit stats:filter_by_user group may filter; own-only still pinned when no param.
        self.assertEqual([i["print_name"] for i in self.req_json(
            "GET", f"/api/v1/archives/slim?created_by_id={bob_id}", token=admin)[1]], ["Bob Run"])
        self.assertEqual([i["print_name"] for i in self.req_json(
            "GET", f"/api/v1/archives/slim?created_by_id={statty_id}", token=statty)[1]], [])
        self.assertEqual([i["print_name"] for i in self.req_json(
            "GET", f"/api/v1/archives/slim?created_by_id={bob_id}", token=statty)[1]], ["Bob Run"])
        # API keys: can_read_status permits listing and maps the user filter permission.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key = sim.api_keys_create(caller, {"name": "sl-key", "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req_json("GET", "/api/v1/archives/slim", api_key=key["key"])[0], 200)
        st, filtered = self.req_json("GET", f"/api/v1/archives/slim?created_by_id={bob_id}", api_key=key["key"])
        self.assertEqual((st, [i["print_name"] for i in filtered]), (200, ["Bob Run"]))


if __name__ == "__main__":
    unittest.main()
