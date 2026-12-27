"""Tests for GET /api/v1/archives/analysis/failures (FailureAnalysisService over
print_log_entries: counts/rates, rejects, group breakdowns incl. deleted-printer
fallback, 24h histogram, recent failures, weekly trend, ownership/permission gates)."""
from __future__ import annotations
import datetime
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


class FailureAnalysisTestCase(unittest.TestCase):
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
                 raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        if ctype:
            headers["Content-Type"] = ctype
        status, _, data = self.http.request(method, path, raw, headers)
        return (status, json.loads(data.decode("utf-8"))) if data and data[:1] in (b"{", b"[") else (status, data)

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("fa.3mf", make_3mf(title=title))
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
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip)

    def test_fixed_range_breakdowns_recent_and_trend_shape(self) -> None:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00FA000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00FA000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        a = self.upload("A")
        b = self.upload("B")
        self.sql("UPDATE print_archives SET project_id = 7 WHERE id IN (?, ?)", (a["id"], b["id"]))
        self.req_json("DELETE", f"/api/v1/archives/{b['id']}")
        self.insert_run(archive_id=a["id"], status="completed", print_name="Good", printer_id=p1["id"],
                        printer_name="P1", filament_type="PLA", failure_reason=None, created_by_id=5,
                        created_at="2026-01-02 10:00:00", started_at="2026-01-02 10:00:00")
        self.insert_run(archive_id=a["id"], status="failed", print_name="Layer", printer_id=p1["id"],
                        printer_name="P1", filament_type="PLA", failure_reason="layerShift",
                        created_by_id=5, created_at="2026-01-03 11:00:00", started_at="2026-01-03 11:00:00")
        self.insert_run(archive_id=a["id"], status="aborted", print_name="Abort", printer_id=p2["id"],
                        printer_name="Old P2", filament_type=None, failure_reason=None,
                        created_by_id=6, created_at="2026-01-04 12:00:00", started_at="2026-01-04 12:00:00")
        self.insert_run(archive_id=a["id"], status="completed", print_name="Rejected", printer_id=p1["id"],
                        printer_name="P1", filament_type="PETG", failure_reason="stringing",
                        user_verdict="reject", created_by_id=6, created_at="2026-01-05 13:00:00")
        self.insert_run(archive_id=b["id"], status="completed", print_name="Deleted Arc", printer_id=p1["id"],
                        printer_name="P1", filament_type="PLA", created_by_id=5,
                        created_at="2026-01-10 10:00:00")
        self.insert_run(archive_id=a["id"], status="running", print_name="Running", created_by_id=5,
                        created_at="2026-01-02 10:00:00")
        self.insert_run(archive_id=a["id"], status="failed", print_name="No Owner", printer_id=p2["id"],
                        printer_name="New P2", filament_type="PLA", failure_reason="layerShift",
                        created_by_id=None, created_at="2026-01-06 09:00:00")
        self.sql("DELETE FROM printers WHERE id = ?", (p2["id"],))
        url = "/api/v1/archives/analysis/failures?date_from=2026-01-01&date_to=2026-01-06"
        st, body = self.req_json("GET", url)
        self.assertEqual(st, 200, body)
        self.assertEqual({k: body[k] for k in (
            "period_days", "total_prints", "failed_prints", "failure_rate", "rejected_prints", "yield_rate")},
            {"period_days": 5, "total_prints": 5, "failed_prints": 3, "failure_rate": 60.0,
             "rejected_prints": 1, "yield_rate": 20.0})
        self.assertEqual(body["rejects_by_reason"], {"stringing": 1})
        self.assertEqual(body["failures_by_reason"], {"layerShift": 2, "Unknown": 1})
        self.assertEqual(body["failures_by_filament"], {"PLA": 2, "Unknown": 1})
        # Deleted printer p2 uses its last recorded run name; live P1 uses the printers table.
        self.assertEqual(body["failures_by_printer"], {"New P2": 2, "P1": 1})
        self.assertEqual(len(body["failures_by_hour"]), 24)
        self.assertEqual(set(body["failures_by_hour"]), {str(h) for h in range(24)})
        self.assertEqual((body["failures_by_hour"]["11"], body["failures_by_hour"]["12"],
                          body["failures_by_hour"]["0"]), (1, 1, 0))
        self.assertEqual(body["recent_failures"], [
            {"id": a["id"], "print_name": "No Owner", "failure_reason": "layerShift",
             "filament_type": "PLA", "printer_id": p2["id"], "created_at": "2026-01-06T09:00:00"},
            {"id": a["id"], "print_name": "Abort", "failure_reason": None,
             "filament_type": None, "printer_id": p2["id"], "created_at": "2026-01-04T12:00:00"},
            {"id": a["id"], "print_name": "Layer", "failure_reason": "layerShift",
             "filament_type": "PLA", "printer_id": p1["id"], "created_at": "2026-01-03T11:00:00"},
        ])
        self.assertEqual(len(body["trend"]), 1)
        self.assertEqual(set(body["trend"][0]), {"week_start", "total_prints", "failed_prints", "failure_rate"})
        # Filters: printer truthiness, project soft-delete exclusion, created_by -1/owner.
        st, by_p1 = self.req_json("GET", url + f"&printer_id={p1['id']}")
        self.assertEqual({k: by_p1[k] for k in ("total_prints", "failed_prints", "failure_rate", "yield_rate")},
                         {"total_prints": 3, "failed_prints": 1, "failure_rate": 33.3, "yield_rate": 33.3})
        st, by_p0 = self.req_json("GET", url + "&printer_id=0")
        self.assertEqual(by_p0["total_prints"], 5)
        st, proj = self.req_json("GET", "/api/v1/archives/analysis/failures?date_from=2026-01-01&date_to=2026-01-11"
                                        "&project_id=7")
        self.assertEqual((proj["total_prints"], proj["failed_prints"]), (5, 3))
        st, all_rows = self.req_json("GET", "/api/v1/archives/analysis/failures?date_from=2026-01-01"
                                            "&date_to=2026-01-11")
        self.assertEqual(all_rows["total_prints"], 6)
        st, ownerless = self.req_json("GET", url + "&created_by_id=-1")
        self.assertEqual((ownerless["total_prints"], ownerless["failed_prints"]), (1, 1))
        st, user5 = self.req_json("GET", url + "&created_by_id=5")
        self.assertEqual((user5["total_prints"], user5["failed_prints"]), (2, 1))
        # Validation.
        for q, expected in (
            ("date_from=2026-1-1", (422, {"detail": "Invalid request"})),
            ("date_to=bad", (422, {"detail": "Invalid request"})),
            ("days=x", (422, {"detail": "Invalid request"})),
            ("printer_id=x", (422, {"detail": "Invalid request"})),
            ("project_id=x", (422, {"detail": "Invalid request"})),
            ("created_by_id=x", (422, {"detail": "Invalid request"})),
            ("tz=" + "a" * 65, (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req_json("GET", f"/api/v1/archives/analysis/failures?{q}"), expected, q)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req_json("GET", "/api/v1/archives/analysis/failures"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_days_trend_and_auth_permissions(self) -> None:
        now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
        recent = (now - datetime.timedelta(hours=1)).strftime("%Y-%m-%d %H:%M:%S")
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin, admin_id = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice, _ = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        statty, _ = self.make_user("statty", ["archives:read_all", "stats:filter_by_user"], "192.168.88.63")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.64")
        a = self.upload("Admin", token=admin)
        b = self.upload("Bob", token=bob)
        self.insert_run(archive_id=a["id"], status="completed", created_by_id=admin_id, created_at=recent)
        self.insert_run(archive_id=b["id"], status="aborted", created_by_id=bob_id, created_at=recent,
                        failure_reason="other")
        self.assertEqual(self.req_json("GET", "/api/v1/archives/analysis/failures"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("GET", "/api/v1/archives/analysis/failures", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        st, admin_view = self.req_json("GET", "/api/v1/archives/analysis/failures?days=14", token=admin)
        self.assertEqual((st, admin_view["period_days"], admin_view["total_prints"],
                          admin_view["failed_prints"], admin_view["failure_rate"]), (200, 14, 2, 1, 50.0))
        self.assertEqual(len(admin_view["trend"]), 2)
        self.assertEqual((admin_view["trend"][0]["total_prints"], admin_view["trend"][1]["total_prints"]), (0, 2))
        self.assertEqual(admin_view["trend"][1]["failure_rate"], 50.0)
        st, bob_view = self.req_json("GET", "/api/v1/archives/analysis/failures?days=7", token=bob)
        self.assertEqual((st, bob_view["total_prints"], bob_view["failed_prints"],
                          bob_view["failure_rate"]), (200, 1, 1, 100.0))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/analysis/failures?created_by_id={bob_id}", token=bob),
                         (403, {"detail": "Permission stats:filter_by_user required"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/analysis/failures?created_by_id={bob_id}", token=alice),
                         (403, {"detail": "Permission stats:filter_by_user required"}))
        st, filtered = self.req_json("GET", f"/api/v1/archives/analysis/failures?created_by_id={bob_id}", token=statty)
        self.assertEqual((st, filtered["total_prints"], filtered["failed_prints"]), (200, 1, 1))
        st, filtered_admin = self.req_json(
            "GET", f"/api/v1/archives/analysis/failures?created_by_id={admin_id}", token=admin)
        self.assertEqual((st, filtered_admin["total_prints"], filtered_admin["failed_prints"]), (200, 1, 0))
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key = sim.api_keys_create(caller, {"name": "fa-key", "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req_json("GET", "/api/v1/archives/analysis/failures", api_key=key["key"])[0], 200)
        self.assertEqual(
            self.req_json("GET", f"/api/v1/archives/analysis/failures?created_by_id={bob_id}", api_key=key["key"])[0],
            200)


if __name__ == "__main__":
    unittest.main()
