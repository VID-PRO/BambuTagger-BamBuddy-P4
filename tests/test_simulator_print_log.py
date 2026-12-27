"""Tests for /api/v1/print-log (schema v18 print_log_entries): list/filter/
sort/paging, PATCH classification + archive latest-run mirror, DELETE/clear,
thumbnail serving/self-heal and ownership/media-token gates."""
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
    "notes", "photos", "timelapse_path", "thumbnail_path", "created_by_id", "created_by_username",
    "created_at",
}


class PrintLogTestCase(unittest.TestCase):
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
        status, rh, data = self.http.request(method, path, raw, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def req_json(self, method: str, path: str, **kw):
        status, body, _ = self.req(method, path, **kw)
        return status, body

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

    def upload(self, title: str = "PL", token: str | None = None) -> dict:
        body, ctype = multipart("pl.3mf", make_3mf(title=title))
        status, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return data

    def login(self, username: str, password: str, ip: str) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def test_list_filter_sort_paging_and_deleted_archives(self) -> None:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00PL000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00PL000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        a = self.upload("Active Archive", token=None)
        gone = self.upload("Gone Archive", token=None)
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{gone['id']}")[0], 200)
        r1 = self.insert_run(
            archive_id=a["id"], print_name="Benchy", notes="order 42", printer_name="P1", printer_id=p1["id"],
            status="completed", started_at="2026-01-02 10:00:00", completed_at="2026-01-02 10:05:00",
            duration_seconds=300, filament_type="PLA", filament_color="#FF0000", filament_used_grams=12.5,
            cost=1.25, energy_kwh=0.5, energy_cost=0.1, wear_cost=0.2, failure_reason=None,
            user_verdict="good", user_verdict_source="dialog", confirm_requested=1, duration_unmeasured=0,
            quantity=2, photos='["a.png"]', timelapse_path="tl/r1.mp4", thumbnail_path="thumbs/r1.png",
            created_by_id=7, created_by_username="bob", created_at="2026-01-02 10:06:00")
        r2 = self.insert_run(
            archive_id=gone["id"], print_name="Skipped Job", notes="order 99 skipped", printer_name="P2",
            printer_id=p2["id"], status="skipped", started_at=None, completed_at=None, created_at="2026-01-03 09:00:00",
            created_by_username="alice")
        r3 = self.insert_run(print_name="Running", status="running", started_at="2026-01-09 10:00:00",
                             created_at="2026-01-09 10:00:00")
        r4 = self.insert_run(
            print_name="Vase", notes="gift", printer_name="P2", printer_id=p2["id"], status="failed",
            started_at="2026-01-04 10:00:00", created_at="2026-01-04 10:01:00", duration_seconds=60,
            created_by_id=8, created_by_username="alice")
        status, body = self.req_json("GET", "/api/v1/print-log")
        self.assertEqual(status, 200, body)
        self.assertEqual((body["total"], [i["id"] for i in body["items"]], body["deleted_archive_ids"]),
                         (3, [r4, r2, r1], [gone["id"]]))
        self.assertTrue(all(set(i) == ITEM_KEYS for i in body["items"]))
        i1 = body["items"][2]
        self.assertEqual(i1, {
            "id": r1, "archive_id": a["id"], "queue_item_id": None, "print_name": "Benchy", "plate_id": None,
            "printer_name": "P1", "printer_id": p1["id"], "status": "completed",
            "started_at": "2026-01-02T10:00:00", "completed_at": "2026-01-02T10:05:00",
            "duration_seconds": 300, "filament_type": "PLA", "filament_color": "#FF0000",
            "filament_used_grams": 12.5, "cost": 1.25, "energy_kwh": 0.5, "energy_cost": 0.1,
            "wear_cost": 0.2, "failure_reason": None, "user_verdict": "good",
            "user_verdict_source": "dialog", "confirm_requested": True, "duration_unmeasured": False,
            "quantity": 2, "notes": "order 42", "photos": ["a.png"], "timelapse_path": "tl/r1.mp4",
            "thumbnail_path": "thumbs/r1.png", "created_by_id": 7, "created_by_username": "bob",
            "created_at": "2026-01-02T10:06:00",
        })
        # Filters: search matches print_name/notes only (case-insensitive), not filament/designer fields.
        def ids(query: str = "") -> list[int]:
            st, b = self.req_json("GET", "/api/v1/print-log" + (f"?{query}" if query else ""))
            self.assertEqual(st, 200, b)
            return [i["id"] for i in b["items"]]
        self.assertEqual(ids("search=ORDER"), [r2, r1])
        self.assertEqual(ids("search=vase"), [r4])
        self.assertEqual(ids("search=PLA"), [])
        self.assertEqual(ids(f"printer_id={p1['id']}"), [r1])
        self.assertEqual(ids("printer_id=0"), [])
        self.assertEqual(ids("created_by_username=alice"), [r4, r2])
        self.assertEqual(ids("status=failed"), [r4])
        self.assertEqual(ids("status="), [r4, r2, r1])
        self.assertEqual(ids("date_from=2026-01-03T00:00:00"), [r4, r2])
        self.assertEqual(ids("date_to=2026-01-02T23:59:59"), [r1])
        self.assertEqual(ids("date_from=2026-01-02&date_to=2026-01-03"), [r1])
        # Sorting with NULLs last in both directions and id DESC tiebreaker.
        self.assertEqual(ids("sort_by=date&sort_dir=asc"), [r1, r2, r4])
        self.assertEqual(ids("sort_by=print_name&sort_dir=asc"), [r1, r2, r4])
        self.assertEqual(ids("sort_by=duration&sort_dir=asc"), [r4, r1, r2])
        self.assertEqual(ids("sort_by=duration&sort_dir=desc"), [r1, r4, r2])
        self.assertEqual(ids("sort_by=cost&sort_dir=asc"), [r1, r4, r2])
        self.assertEqual(ids("sort_by=user&sort_dir=desc"), [r1, r4, r2])
        self.assertEqual(ids("sort_by=printer&sort_dir=asc"), [r1, r4, r2])
        # Paging keeps total.
        st, page = self.req_json("GET", "/api/v1/print-log?limit=1&offset=1&sort_by=date&sort_dir=desc")
        self.assertEqual((st, page["total"], [i["id"] for i in page["items"]]), (200, 3, [r2]))
        # Validation errors.
        for q, exp in (
            ("sort_by=bogus", (400, {"detail": "Cannot sort by 'bogus'"})),
            ("sort_by=password", (400, {"detail": "Cannot sort by 'password'"})),
            ("sort_dir=up", (422, {"detail": "Invalid request"})),
            ("limit=0", (422, {"detail": "Invalid request"})),
            ("limit=501", (422, {"detail": "Invalid request"})),
            ("offset=-1", (422, {"detail": "Invalid request"})),
            ("printer_id=x", (422, {"detail": "Invalid request"})),
            ("date_from=nope", (422, {"detail": "Invalid request"})),
            ("date_to=nope", (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req_json("GET", f"/api/v1/print-log?{q}"), exp, q)
        self.assertNotIn(r3, ids())
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req_json("GET", "/api/v1/print-log"), (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_patch_delete_clear_and_archive_mirror(self) -> None:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00PM000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00PM000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        a = self.upload("Mirror Archive")
        aid = a["id"]
        self.sql("UPDATE print_archives SET printer_id = ?, status = 'completed' WHERE id = ?", (p1["id"], aid))
        old = self.insert_run(archive_id=aid, status="completed", started_at="2026-01-01 10:00:00",
                              completed_at="2026-01-01 10:05:00", printer_id=p1["id"],
                              created_at="2026-01-01 10:06:00")
        latest = self.insert_run(
            archive_id=aid, status="completed", started_at="2026-01-02 10:00:00",
            completed_at="2026-01-02 10:05:00", failure_reason=None, printer_id=p2["id"],
            user_verdict="good", user_verdict_source="dialog", confirm_requested=1,
            created_at="2026-01-02 10:06:00")
        running = self.insert_run(status="running", started_at="2026-01-03 10:00:00")
        # PATCH older run: classification changes on it, archive mirrors the LATEST run (unchanged).
        status, updated = self.req_json("PATCH", f"/api/v1/print-log/{old}",
                                        raw=json.dumps({"failure_reason": "layerShift", "status": "failed",
                                                        "notes": "  trimmed  ", "unknown": "ignored"}).encode(),
                                        ctype="application/json")
        self.assertEqual(status, 200, updated)
        self.assertEqual((updated["id"], updated["status"], updated["failure_reason"], updated["notes"]),
                         (old, "failed", "layerShift", "trimmed"))
        self.assertEqual(set(updated), ITEM_KEYS)
        arc = self.req_json("GET", f"/api/v1/archives/{aid}")[1]
        self.assertEqual((arc["status"], arc["failure_reason"]), ("completed", None))
        # PATCH latest run: failure_reason/status/notes update and mirror status/time/reason/printer/verdict.
        status, updated = self.req_json("PATCH", f"/api/v1/print-log/{latest}",
                                        raw=json.dumps({"status": "failed", "failure_reason": "cloggedNozzle"}).encode(),
                                        ctype="application/json")
        self.assertEqual(status, 200)
        self.assertEqual((updated["status"], updated["failure_reason"]), ("failed", "cloggedNozzle"))
        arc = self.req_json("GET", f"/api/v1/archives/{aid}")[1]
        self.assertEqual((arc["status"], arc["failure_reason"], arc["printer_id"]), ("failed", "cloggedNozzle", p2["id"]))
        row = self.sql("SELECT started_at, completed_at, user_verdict, user_verdict_source FROM print_archives "
                       "WHERE id = ?", (aid,))[0]
        self.assertEqual((row["started_at"], row["completed_at"], row["user_verdict"], row["user_verdict_source"]),
                         ("2026-01-02 10:00:00", "2026-01-02 10:05:00", "good", "dialog"))
        # Clearing classification: empty/null failure_reason -> NULL; notes whitespace -> NULL; status null ignored.
        status, updated = self.req_json("PATCH", f"/api/v1/print-log/{latest}",
                                        raw=json.dumps({"failure_reason": "", "notes": "  \t ", "status": None}).encode(),
                                        ctype="application/json")
        self.assertEqual((status, updated["failure_reason"], updated["notes"], updated["status"]),
                         (200, None, None, "failed"))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{aid}")[1]["failure_reason"], None)
        status, updated = self.req_json("PATCH", f"/api/v1/print-log/{latest}",
                                        raw=json.dumps({"failure_reason": None}).encode(),
                                        ctype="application/json")
        self.assertEqual((status, updated["failure_reason"]), (200, None))
        # Patch validation.
        for payload, expected in (
            ({"failure_reason": "notAReason"}, (400, {"detail": "Unknown failure_reason: 'notAReason'"})),
            ({"failure_reason": "UserCancelled"}, (400, {"detail": "Unknown failure_reason: 'UserCancelled'"})),
            ({"status": "running"}, (400, {"detail": "Unknown status: 'running'"})),
            ({"status": "bogus"}, (400, {"detail": "Unknown status: 'bogus'"})),
            ({"status": 1}, (422, {"detail": "Invalid request"})),
            ({"notes": 1}, (422, {"detail": "Invalid request"})),
            ({"failure_reason": 1}, (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{latest}",
                                           raw=json.dumps(payload).encode(), ctype="application/json"),
                             expected, payload)
        for raw_body, expected in ((b"[]", (422, {"detail": "Invalid request"})),
                                   (b"", (400, {"detail": "Invalid request body"})),
                                   (b"{", (400, {"detail": "Invalid JSON body"}))):
            self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{latest}", raw=raw_body,
                                           ctype="application/json"), expected, raw_body)
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{running}",
                                       raw=b"{}", ctype="application/json"),
                         (404, {"detail": "Print log entry not found"}))
        self.assertEqual(self.req_json("PATCH", "/api/v1/print-log/9999",
                                       raw=b"{}", ctype="application/json"),
                         (404, {"detail": "Print log entry not found"}))
        # Thumbnail serving and stale-path self-heal.
        thumb = self.upload("Thumb Archive")
        tr = self.insert_run(archive_id=thumb["id"], status="completed", thumbnail_path="thumbs/entry.png",
                             started_at="2026-01-01 10:00:00", created_at="2026-01-01 10:00:00")
        (sim.SIM_DATA / "thumbs").mkdir(parents=True, exist_ok=True)
        (sim.SIM_DATA / "thumbs" / "entry.png").write_bytes(b"\x89PNG\r\n\x1a\nthumb")
        status, raw, rh = self.req("GET", f"/api/v1/print-log/{tr}/thumbnail")
        self.assertEqual((status, raw, rh["content-type"], rh["cache-control"]),
                         (200, b"\x89PNG\r\n\x1a\nthumb", "image/png", "public, max-age=86400"))
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{old}/thumbnail"),
                         (404, {"detail": "Thumbnail not found"}))
        (sim.SIM_DATA / "thumbs" / "entry.png").unlink()
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{tr}/thumbnail"),
                         (404, {"detail": "Thumbnail file not found"}))
        self.assertIsNone(self.sql("SELECT thumbnail_path FROM print_log_entries WHERE id = ?", (tr,))[0][0])
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{running}/thumbnail"),
                         (404, {"detail": "Thumbnail not found"}))
        self.assertEqual(self.req_json("GET", "/api/v1/print-log/abc/thumbnail"),
                         (404, {"detail": "Not Found"}))
        # Delete one, clear remaining (running survives).
        self.assertEqual(self.req_json("DELETE", f"/api/v1/print-log/{old}"),
                         (200, {"status": "deleted", "id": old}))
        self.assertEqual(self.req_json("DELETE", f"/api/v1/print-log/{old}"),
                         (404, {"detail": "Print log entry not found"}))
        self.assertEqual(self.req_json("DELETE", f"/api/v1/print-log/{running}"),
                         (404, {"detail": "Print log entry not found"}))
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log"), (200, {"deleted": 2}))
        remaining = self.sql("SELECT id, status FROM print_log_entries ORDER BY id")
        self.assertEqual([(int(r["id"]), r["status"]) for r in remaining], [(running, "running")])
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log/"),
                         (200, {"deleted": 0}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log/"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_ownership_media_tokens_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob, bob_id = self.make_user("bob", ["archives:read_own", "archives:update_own", "archives:delete_own"],
                                     "192.168.88.61")
        alice, alice_id = self.make_user("alice", ["archives:read_all", "archives:update_all",
                                                   "archives:delete_all"], "192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.63")
        own = self.insert_run(print_name="Bob Run", status="completed", created_by_id=bob_id,
                              created_by_username="bob", started_at="2026-01-01 10:00:00",
                              created_at="2026-01-01 10:00:00", thumbnail_path="tw/bob.png")
        other = self.insert_run(print_name="Admin Run", status="completed", created_by_id=1,
                                created_by_username="admin", started_at="2026-01-02 10:00:00",
                                created_at="2026-01-02 10:00:00", thumbnail_path="tw/admin.png")
        ownerless = self.insert_run(print_name="Ownerless", status="completed", started_at="2026-01-03 10:00:00",
                                    created_at="2026-01-03 10:00:00")
        (sim.SIM_DATA / "tw").mkdir(parents=True, exist_ok=True)
        (sim.SIM_DATA / "tw" / "bob.png").write_bytes(b"bob-thumb")
        (sim.SIM_DATA / "tw" / "admin.png").write_bytes(b"admin-thumb")
        # List gates: anonymous 401; carol 403; bob read-own sees only his row; alice/admin read-all all.
        self.assertEqual(self.req_json("GET", "/api/v1/print-log"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("GET", "/api/v1/print-log", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual([i["id"] for i in self.req_json("GET", "/api/v1/print-log", token=bob)[1]["items"]],
                         [own])
        self.assertEqual([i["id"] for i in self.req_json("GET", "/api/v1/print-log", token=alice)[1]["items"]],
                         [ownerless, other, own])
        # Thumbnail media tokens/header gates.
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{own}/thumbnail"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", f"/api/v1/print-log/{own}/thumbnail", token=bob)[:2], (200, b"bob-thumb"))
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{own}/thumbnail", token=alice)[:2], (200, b"bob-thumb"))
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{other}/thumbnail", token=bob),
                         (404, {"detail": "Thumbnail not found"}))
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(self.req("GET", f"/api/v1/print-log/{other}/thumbnail?token={m_alice['token']}")[:2],
                         (200, b"admin-thumb"))
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{other}/thumbnail?token={m_bob['token']}"),
                         (404, {"detail": "Thumbnail not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{own}/thumbnail?token={m_carol['token']}"),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/print-log/{own}/thumbnail?token=bogus"),
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        # PATCH own gates.
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{own}", raw=b"{}",
                                       ctype="application/json"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{own}", token=carol, raw=b"{}",
                                       ctype="application/json"),
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{other}", token=bob,
                                       raw=json.dumps({"status": "failed"}).encode(), ctype="application/json"),
                         (403, {"detail": "You can only update your own print log entries"}))
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{ownerless}", token=bob,
                                       raw=json.dumps({"status": "failed"}).encode(), ctype="application/json"),
                         (403, {"detail": "You can only update your own print log entries"}))
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{own}", token=bob,
                                       raw=json.dumps({"failure_reason": "warping"}).encode(),
                                       ctype="application/json")[0], 200)
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{other}", token=alice,
                                       raw=json.dumps({"status": "failed"}).encode(),
                                       ctype="application/json")[0], 200)
        # DELETE own gates and clear direct gate.
        self.assertEqual(self.req_json("DELETE", f"/api/v1/print-log/{other}", token=bob),
                         (403, {"detail": "You can only delete your own print log entries"}))
        self.assertEqual(self.req_json("DELETE", f"/api/v1/print-log/{ownerless}", token=bob),
                         (403, {"detail": "You can only delete your own print log entries"}))
        self.assertEqual(self.req_json("DELETE", f"/api/v1/print-log/{own}", token=bob),
                         (200, {"status": "deleted", "id": own}))
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log", token=bob),
                         (403, {"detail": "Missing required permissions: archives:delete_all"}))
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log", token=carol),
                         (403, {"detail": "Missing required permissions: archives:delete_all"}))
        # API key mapping: can_manage_archives for update_all/delete_all; can_read_status for list.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_no = sim.api_keys_create(caller, {"name": "pl-no", "can_manage_archives": False,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{other}", api_key=key_no["key"],
                                       raw=json.dumps({"status": "completed"}).encode(),
                                       ctype="application/json"),
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        status, key_ok = sim.api_keys_create(caller, {"name": "pl-ok", "can_manage_archives": True,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.req_json("GET", "/api/v1/print-log", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req_json("PATCH", f"/api/v1/print-log/{other}", api_key=key_ok["key"],
                                       raw=json.dumps({"notes": "via key"}).encode(),
                                       ctype="application/json")[0], 200)
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req_json("DELETE", "/api/v1/print-log", token=alice)[0], 200)


if __name__ == "__main__":
    unittest.main()
