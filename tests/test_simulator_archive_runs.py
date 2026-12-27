"""Tests for GET /api/v1/archives/{id}/runs (print_log_entries, schema v18 /
31 tables): newest started_at first, open 'running' rows hidden, photo list
filtered by archive.photos, single-run estimate fallback, ownership gates."""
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
ITEM_KEYS = {
    "id", "archive_id", "queue_item_id", "print_name", "plate_id", "printer_name", "printer_id",
    "status", "started_at", "completed_at", "duration_seconds", "filament_type", "filament_color",
    "filament_used_grams", "cost", "energy_kwh", "energy_cost", "wear_cost", "failure_reason",
    "user_verdict", "user_verdict_source", "confirm_requested", "duration_unmeasured", "quantity",
    "notes", "photos", "timelapse_path", "estimate_seconds", "estimate_grams", "thumbnail_path",
    "created_by_id", "created_by_username", "created_at",
}


class ArchiveRunsTestCase(unittest.TestCase):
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
        if data and data[:1] in (b"{", b"["):
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def upload(self, title: str = "Runs", token: str | None = None) -> dict:
        body, ctype = multipart("runs.3mf", make_3mf(title=title))
        status, data = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return data

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def insert_run(self, archive_id: int, **cols) -> int:
        cols = {"archive_id": archive_id, **cols}
        names = ", ".join(cols)
        marks = ", ".join("?" for _ in cols)
        con = sim.db_connect()
        try:
            cur = con.execute(f"INSERT INTO print_log_entries ({names}) VALUES ({marks})",
                              tuple(cols.values()))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        status, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        return self.login(username, USER_PASSWORD, ip)

    def test_runs_list_filtering_photos_and_estimates(self) -> None:
        a = self.upload()
        aid = a["id"]
        self.sql("UPDATE print_archives SET print_time_seconds = 3600, filament_used_grams = 12.5, "
                 "photos = '[\"a.png\", \"b.png\"]' WHERE id = ?", (aid,))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/runs"),
                         (200, {"items": [], "total": 0, "deleted_archive_ids": []}))
        r1 = self.insert_run(
            aid, queue_item_id=7, print_name="Run 1", plate_id=2, printer_name="P1", printer_id=1,
            status="completed", started_at="2026-01-02 10:00:00", completed_at="2026-01-02 10:05:00",
            duration_seconds=300, filament_type="PLA", filament_color="#FF0000", filament_used_grams=12.5,
            cost=1.25, energy_kwh=0.5, energy_cost=0.1, wear_cost=0.2, duration_unmeasured=0,
            user_verdict="good", user_verdict_source="dialog", confirm_requested=1, quantity=2, notes="note",
            photos='["a.png","gone.png"]', timelapse_path="tl/r1.mp4", thumbnail_path="thumbs/r1.png",
            created_by_id=3, created_by_username="alice", created_at="2026-01-02 10:06:00")
        r2 = self.insert_run(aid, status="failed", started_at=None, completed_at="2026-01-01 09:00:00",
                             created_at="2026-01-01 09:01:00")
        r3 = self.insert_run(aid, status="running", started_at="2026-01-05 10:00:00",
                             created_at="2026-01-05 10:00:00")
        r4 = self.insert_run(aid, status="completed", started_at="2026-01-03 10:00:00",
                             duration_unmeasured=1, confirm_requested=0, photos="[]",
                             created_at="2026-01-03 10:01:00")
        status, body = self.req("GET", f"/api/v1/archives/{aid}/runs")
        self.assertEqual(status, 200)
        self.assertEqual((body["total"], body["deleted_archive_ids"]), (3, []))
        self.assertEqual([i["id"] for i in body["items"]], [r4, r1, r2])
        self.assertNotIn(r3, [i["id"] for i in body["items"]])
        self.assertTrue(all(set(i) == ITEM_KEYS for i in body["items"]))
        i1, i4, i2 = body["items"][1], body["items"][0], body["items"][2]
        self.assertEqual(i1, {
            "id": r1, "archive_id": aid, "queue_item_id": 7, "print_name": "Run 1", "plate_id": 2,
            "printer_name": "P1", "printer_id": 1, "status": "completed",
            "started_at": "2026-01-02T10:00:00", "completed_at": "2026-01-02T10:05:00",
            "duration_seconds": 300, "filament_type": "PLA", "filament_color": "#FF0000",
            "filament_used_grams": 12.5, "cost": 1.25, "energy_kwh": 0.5, "energy_cost": 0.1,
            "wear_cost": 0.2, "failure_reason": None, "user_verdict": "good",
            "user_verdict_source": "dialog", "confirm_requested": True, "duration_unmeasured": False,
            "quantity": 2, "notes": "note", "photos": ["a.png"], "timelapse_path": "tl/r1.mp4",
            "estimate_seconds": None, "estimate_grams": None, "thumbnail_path": "thumbs/r1.png",
            "created_by_id": 3, "created_by_username": "alice", "created_at": "2026-01-02T10:06:00",
        })
        self.assertEqual((i4["confirm_requested"], i4["duration_unmeasured"], i4["photos"]),
                         (False, True, []))
        self.assertEqual((i2["started_at"], i2["completed_at"], i2["photos"], i2["duration_unmeasured"],
                          i2["confirm_requested"], i2["notes"]), (None, "2026-01-01T09:00:00", None, None, None, None))
        # Single run inherits archive estimates (no per-plate table on the P4).
        b = self.upload("Single", token=None)
        bid = b["id"]
        self.sql("UPDATE print_archives SET print_time_seconds = 1800, filament_used_grams = 7.5 WHERE id = ?",
                 (bid,))
        self.insert_run(bid, status="completed", started_at="2026-01-01 10:00:00", created_at="2026-01-01 10:00:00")
        status, body = self.req("GET", f"/api/v1/archives/{bid}/runs")
        self.assertEqual((status, body["total"], body["items"][0]["estimate_seconds"],
                          body["items"][0]["estimate_grams"]), (200, 1, 1800, 7.5))
        # Missing/deleted/malformed archive.
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/runs"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/abc/runs"),
                         (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/runs"),
                         (404, {"detail": "Archive not found"}))

    def test_auth_ownership_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload("Admin Runs", token=admin)
        b = self.upload("Bob Runs", token=bob)
        ra = self.insert_run(a["id"], status="completed")
        rb = self.insert_run(b["id"], status="failed")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/runs"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/runs", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/runs", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual([i["id"] for i in self.req("GET", f"/api/v1/archives/{b['id']}/runs", token=bob)[1]
                          ["items"]], [rb])
        for token in (admin, alice):
            self.assertEqual([i["id"] for i in self.req("GET", f"/api/v1/archives/{a['id']}/runs", token=token)[1]
                              ["items"]], [ra])
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "runs-key", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/runs", api_key=key["key"])[1]["total"], 1)
        status, key_no = sim.api_keys_create(caller, {"name": "runs-no", "can_read_status": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/runs", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/runs", token=admin),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
