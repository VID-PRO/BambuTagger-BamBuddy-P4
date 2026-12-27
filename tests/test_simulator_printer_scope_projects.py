"""Printer-scope enforcement in projects (#1727): list archive previews,
project archive/queue lists, file-progress queue counts, timeline runs/legacy
archives/queue items, BOM archive links and batch add-remove links, plus
scoped archive views selecting the caller's latest in-scope run."""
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

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
USER_PERMS = [
    "projects:read", "projects:update", "projects:create",
    "archives:read_all", "archives:update_all",
    "queue:read_all", "queue:update_all",
]


class ProjectsScopeTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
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
        self.p1 = self.printer("Alpha", "00SP000001")
        self.p2 = self.printer("Bravo", "00SP000002")
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        self.admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        st, group = sim.groups_create({
            "name": "TeamP1", "permissions": USER_PERMS,
            "restrict_printers": True, "printer_ids": [self.p1],
        })
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": "u1", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        self.u1_id = int(user["id"])
        self.u1_token = self.login("u1", USER_PASSWORD, "192.168.88.61")
        admin_caller = sim.authorize(f"Bearer {self.admin_token}", None)["caller"]
        st, key = sim.api_keys_create(admin_caller, {
            "name": "projects-p1", "printer_ids": [self.p1],
            "can_read_status": True, "can_manage_projects": True,
            "can_manage_archives": True, "can_queue": True,
        })
        self.assertEqual(st, 201, key)
        self.key = key["key"]

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def req(self, method: str, path: str, *, payload: object = None, token: str | None = None,
            api_key: str | None = None):
        hdrs: dict[str, str] = {}
        raw = None
        if payload is not None:
            raw = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def login(self, username: str, password: str, ip: str) -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def printer(self, name: str, serial: str) -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial,
                                        "ip_address": "192.168.88.101", "access_code": "12345678",
                                        "model": "X1C"})
        self.assertEqual(st, 200, body)
        return int(body["id"])

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def scalar(self, sql: str, params: tuple = ()):
        con = sim.db_connect()
        try:
            row = con.execute(sql, params).fetchone()
            return None if row is None else row[0]
        finally:
            con.close()

    def make_project(self, name: str) -> int:
        st, body = self.req("POST", "/api/v1/projects", payload={"name": name}, token=self.admin_token)
        self.assertEqual(st, 200, body)
        return int(body["id"])

    def add_archive(self, project_id: int | None, name: str, *, printer_id: int | None,
                    created_at: str, created_by: int, library_file_id: int | None = None,
                    photos: str | None = None, timelapse_path: str | None = None,
                    status: str = "completed", completed_at: str | None = None) -> int:
        return self.sql(
            "INSERT INTO print_archives (project_id, library_file_id, printer_id, filename, file_path, "
            "print_name, quantity, status, created_by_id, created_at, completed_at, photos, timelapse_path) "
            "VALUES (?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?, ?, ?)",
            (project_id, library_file_id, printer_id, f"{name}.3mf", f"archives/{name}.3mf", name,
             status, created_by, created_at, completed_at, photos, timelapse_path))

    def add_run(self, archive_id: int, name: str | None, *, printer_id: int | None,
                status: str = "completed", started_at: str | None = None,
                completed_at: str | None = None, duration: int | None = None,
                energy_kwh: float | None = None, wear_cost: float | None = None,
                photos: str | None = None, timelapse_path: str | None = None,
                verdict: str | None = None) -> int:
        return self.sql(
            "INSERT INTO print_log_entries (archive_id, print_name, printer_id, status, started_at, "
            "completed_at, duration_seconds, energy_kwh, wear_cost, photos, timelapse_path, "
            "user_verdict, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (archive_id, name, printer_id, status, started_at, completed_at, duration, energy_kwh,
             wear_cost, photos, timelapse_path, verdict, completed_at or started_at or "2026-01-01 00:00:00"))

    def add_queue(self, project_id: int | None, status: str, position: int, *, printer_id: int | None,
                  archive_id: int | None = None, library_file_id: int | None = None,
                  created_at: str = "2026-01-01 00:00:00", started_at: str | None = None,
                  created_by: int | None = None) -> int:
        return self.sql(
            "INSERT INTO print_queue (project_id, status, position, printer_id, archive_id, "
            "library_file_id, created_at, started_at, created_by_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (project_id, status, position, printer_id, archive_id, library_file_id, created_at,
             started_at, created_by))

    # -- tests -----------------------------------------------------------------

    def test_project_printer_scope(self) -> None:
        pid = self.make_project("ScopeProj")
        folder_id = self.sql(
            "INSERT INTO library_folders (name, project_id, shared) VALUES ('ProjFiles', ?, 1)", (pid,))
        file_id = self.sql(
            "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, file_hash) "
            "VALUES (?, 'part.3mf', 'library/part.3mf', '3mf', 1, 'hash-part')", (folder_id,))
        admin = self.admin_id
        # Archives: a1 on Alpha, a2 on Bravo, a_scope on Bravo with an in-scope
        # run on Alpha plus a newer out-of-scope run on Bravo, and a NULL one.
        a1 = self.add_archive(pid, "A1", printer_id=self.p1, created_at="2026-01-01 10:00:00",
                              created_by=admin, library_file_id=file_id,
                              photos='["finish_a1.jpg"]')
        a2 = self.add_archive(pid, "A2", printer_id=self.p2, created_at="2026-01-02 10:00:00",
                              created_by=admin, library_file_id=file_id,
                              status="failed", completed_at="2026-01-06 10:00:00")
        a_scope = self.add_archive(
            pid, "ARun", printer_id=self.p2, created_at="2026-01-03 10:00:00", created_by=admin,
            photos='["finish_out.jpg","finish_in.jpg","finish_legacy.jpg"]',
            timelapse_path="outside.mp4", completed_at="2026-01-10 12:00:00")
        a_null = self.add_archive(pid, "ANull", printer_id=None, created_at="2026-01-04 10:00:00",
                                  created_by=admin, status="completed",
                                  completed_at="2026-01-07 10:00:00")
        r_in = self.add_run(a_scope, "InScopeRun", printer_id=self.p1, started_at="2026-01-05 10:00:00",
                            completed_at="2026-01-05 11:00:00", duration=3600, energy_kwh=1.25,
                            wear_cost=0.5, photos='["finish_in.jpg"]')
        r_out = self.add_run(a_scope, "OutScopeRun", printer_id=self.p2,
                             started_at="2026-01-10 10:00:00", completed_at="2026-01-10 12:00:00",
                             duration=7200, energy_kwh=9.9, wear_cost=7.5,
                             photos='["finish_out.jpg"]', timelapse_path="outside.mp4")
        self.add_run(a1, "A1Run", printer_id=self.p1, started_at="2026-01-04 10:00:00",
                     completed_at="2026-01-04 11:00:00", duration=600)
        self.add_run(a2, "A2Run", printer_id=self.p2, status="failed",
                     started_at="2026-01-06 09:00:00", completed_at="2026-01-06 10:00:00", duration=60)

        # Queue items: in-scope, out-of-scope, NULL-printer, plus project-less
        # jobs of the project's file on both printers.
        q_p1 = self.add_queue(pid, "printing", 1, printer_id=self.p1, archive_id=a1,
                              library_file_id=file_id, created_at="2026-01-08 10:00:00",
                              started_at="2026-01-08 11:00:00", created_by=admin)
        q_p2 = self.add_queue(pid, "pending", 2, printer_id=self.p2, archive_id=a2,
                              library_file_id=file_id, created_at="2026-01-09 10:00:00",
                              created_by=admin)
        q_null = self.add_queue(pid, "pending", 3, printer_id=None, created_at="2026-01-02 10:00:00",
                                created_by=admin)
        q_other_p1 = self.add_queue(None, "pending", 4, printer_id=self.p1, library_file_id=file_id,
                                    created_at="2026-01-01 00:00:00", created_by=admin)
        self.add_queue(None, "pending", 5, printer_id=self.p2, library_file_id=file_id,
                       created_at="2026-01-01 00:00:00", created_by=admin)

        # BOM items linked to each archive.
        bom_ids = {}
        for label, aid in (("a1", a1), ("a2", a2), ("ascope", a_scope), ("anull", a_null)):
            st, item = self.req("POST", f"/api/v1/projects/{pid}/bom",
                                payload={"name": f"BOM-{label}", "archive_id": aid},
                                token=self.admin_token)
            self.assertEqual(st, 200, item)
            bom_ids[label] = item

        # -- list previews: strict printer scope, no run fallback ---------------
        u1 = {"Authorization": f"Bearer {self.u1_token}"}
        key = {"X-API-Key": self.key}
        st, rows = self.req("GET", "/api/v1/projects", token=self.u1_token)
        self.assertEqual(st, 200)
        row = next(r for r in rows if r["id"] == pid)
        self.assertEqual([a["print_name"] for a in row["archives"]], ["ANull", "A1"])
        self.assertEqual((row["archive_count"], row["completed_count"]), (4, 3))
        st, key_rows = self.req("GET", "/api/v1/projects", api_key=self.key)
        self.assertEqual(st, 200)
        key_row = next(r for r in key_rows if r["id"] == pid)
        self.assertEqual([a["print_name"] for a in key_row["archives"]], ["ANull", "A1"])
        st, admin_rows = self.req("GET", "/api/v1/projects", token=self.admin_token)
        admin_row = next(r for r in admin_rows if r["id"] == pid)
        self.assertEqual([a["print_name"] for a in admin_row["archives"]],
                         ["ANull", "ARun", "A2", "A1"])

        # -- project archives list: run-visible + scoped view -------------------
        st, arch_rows = self.req("GET", f"/api/v1/projects/{pid}/archives", token=self.u1_token)
        self.assertEqual(st, 200, arch_rows)
        self.assertEqual([a["print_name"] for a in arch_rows], ["ANull", "ARun", "A1"])
        scoped = next(a for a in arch_rows if a["print_name"] == "ARun")
        self.assertEqual((scoped["id"], scoped["printer_id"], scoped["run_id"]), (a_scope, self.p1, r_in))
        self.assertEqual((scoped["status"], scoped["started_at"], scoped["completed_at"]),
                         ("completed", "2026-01-05T10:00:00", "2026-01-05T11:00:00"))
        self.assertEqual((scoped["energy_kwh"], scoped["wear_cost"]), (1.25, 0.5))
        self.assertIsNone(scoped["actual_time_seconds"])
        self.assertEqual(scoped["photos"], ["finish_in.jpg"])
        self.assertIsNone(scoped["timelapse_path"])
        a1_row = next(a for a in arch_rows if a["id"] == a1)
        self.assertEqual(a1_row["photos"], ["finish_a1.jpg"])
        self.assertIsNone(a1_row["run_id"])
        st, admin_arch = self.req("GET", f"/api/v1/projects/{pid}/archives", token=self.admin_token)
        self.assertEqual([a["print_name"] for a in admin_arch], ["ANull", "ARun", "A2", "A1"])
        raw = next(a for a in admin_arch if a["id"] == a_scope)
        self.assertEqual((raw["printer_id"], raw["run_id"]), (self.p2, None))
        self.assertEqual((raw["energy_kwh"], raw["wear_cost"], raw["timelapse_path"]),
                         (None, None, "outside.mp4"))
        self.assertEqual(raw["photos"],
                         ["finish_out.jpg", "finish_in.jpg", "finish_legacy.jpg"])
        st, key_arch = self.req("GET", f"/api/v1/projects/{pid}/archives", api_key=self.key)
        self.assertEqual(st, 200, key_arch)
        self.assertEqual([a["print_name"] for a in key_arch], ["ANull", "ARun", "A1"])
        self.assertEqual(next(a for a in key_arch if a["id"] == a_scope)["run_id"], r_in)

        # -- project queue list: non-strict printer scope -----------------------
        st, qrows = self.req("GET", f"/api/v1/projects/{pid}/queue", token=self.u1_token)
        self.assertEqual(st, 200)
        self.assertEqual([q["id"] for q in qrows], [q_p1, q_null])
        st, key_q = self.req("GET", f"/api/v1/projects/{pid}/queue", api_key=self.key)
        self.assertEqual((st, [q["id"] for q in key_q]), (200, [q_p1, q_null]))
        st, admin_q = self.req("GET", f"/api/v1/projects/{pid}/queue", token=self.admin_token)
        self.assertEqual([q["id"] for q in admin_q], [q_p1, q_p2, q_null])

        # -- file progress: runs unscoped, queue items printer/ownership scoped --
        st, prog = self.req("GET", f"/api/v1/projects/{pid}/file-progress", token=self.u1_token)
        self.assertEqual(st, 200, prog)
        self.assertEqual(prog, [{
            "file_id": file_id, "completed_count": 1, "failed_count": 1, "rejected_count": 0,
            "queued_count": 1, "printing_count": 1,
        }])
        st, key_prog = self.req("GET", f"/api/v1/projects/{pid}/file-progress", api_key=self.key)
        self.assertEqual(key_prog, prog)
        st, admin_prog = self.req("GET", f"/api/v1/projects/{pid}/file-progress",
                                  token=self.admin_token)
        self.assertEqual(admin_prog[0]["queued_count"], 3)
        self.assertEqual(admin_prog[0]["printing_count"], 1)
        self.assertEqual((admin_prog[0]["completed_count"], admin_prog[0]["failed_count"]), (1, 1))

        # -- BOM archive links: strict printer scope ----------------------------
        st, bom = self.req("GET", f"/api/v1/projects/{pid}/bom", token=self.u1_token)
        self.assertEqual(st, 200, bom)
        by_name = {b["name"]: b for b in bom}
        self.assertEqual((by_name["BOM-a1"]["archive_id"], by_name["BOM-a1"]["archive_name"]),
                         (a1, "A1"))
        self.assertEqual((by_name["BOM-anull"]["archive_id"], by_name["BOM-anull"]["archive_name"]),
                         (a_null, "ANull"))
        self.assertEqual((by_name["BOM-a2"]["archive_id"], by_name["BOM-a2"]["archive_name"]),
                         (None, None))
        self.assertEqual((by_name["BOM-ascope"]["archive_id"],
                          by_name["BOM-ascope"]["archive_name"]), (None, None))
        st, key_bom = self.req("GET", f"/api/v1/projects/{pid}/bom", api_key=self.key)
        self.assertEqual({b["name"]: b["archive_id"] for b in key_bom},
                         {b["name"]: b["archive_id"] for b in bom})
        for aid in (a2, a_scope):
            st, body = self.req("POST", f"/api/v1/projects/{pid}/bom",
                                payload={"name": "Blocked", "archive_id": aid}, token=self.u1_token)
            self.assertEqual((st, body), (400, {"detail": "Archive not found"}))
        st, created = self.req("POST", f"/api/v1/projects/{pid}/bom",
                               payload={"name": "Allowed", "archive_id": a1}, token=self.u1_token)
        self.assertEqual((st, created["archive_id"], created["archive_name"]), (200, a1, "A1"))
        st, patched = self.req("PATCH", f"/api/v1/projects/{pid}/bom/{bom_ids['a1']['id']}",
                               payload={"archive_id": a2}, token=self.u1_token)
        self.assertEqual((st, patched), (400, {"detail": "Archive not found"}))
        st, patched = self.req("PATCH", f"/api/v1/projects/{pid}/bom/{bom_ids['a1']['id']}",
                               payload={"archive_id": a_scope}, token=self.u1_token)
        self.assertEqual((st, patched), (400, {"detail": "Archive not found"}))
        st, patched = self.req("PATCH", f"/api/v1/projects/{pid}/bom/{bom_ids['a1']['id']}",
                               payload={"archive_id": a1}, token=self.u1_token)
        self.assertEqual((st, patched["archive_id"]), (200, a1))
        st, key_created = self.req("POST", f"/api/v1/projects/{pid}/bom",
                                   payload={"name": "KeyBlocked", "archive_id": a2}, api_key=self.key)
        self.assertEqual((st, key_created), (400, {"detail": "Archive not found"}))

        # -- timeline: run visibility + run printer scope, legacy strict scope ---
        st, events = self.req("GET", f"/api/v1/projects/{pid}/timeline", token=self.u1_token)
        self.assertEqual(st, 200, events)
        descs = [e["description"] for e in events]
        self.assertIn("InScopeRun", descs)
        self.assertNotIn("OutScopeRun", descs)
        self.assertIn("A1Run", descs)
        self.assertIn("ANull", descs)
        self.assertNotIn("A2Run", descs)
        # Out-of-scope printing item hidden, in-scope printing item visible.
        q_events = [e for e in events if e["event_type"] in ("queued", "print_started")]
        self.assertIn({"event_type": "print_started", "description": "A1",
                       "metadata": {"queue_item_id": q_p1}},
                      [{k: e[k] for k in ("event_type", "description", "metadata")} for e in q_events])
        self.assertNotIn(q_p2, [e["metadata"]["queue_item_id"] for e in q_events])
        self.assertIn(q_null, [e["metadata"]["queue_item_id"] for e in q_events])
        st, key_events = self.req("GET", f"/api/v1/projects/{pid}/timeline", api_key=self.key)
        self.assertEqual([e["description"] for e in key_events], descs)
        st, admin_events = self.req("GET", f"/api/v1/projects/{pid}/timeline",
                                    token=self.admin_token)
        admin_descs = [e["description"] for e in admin_events]
        self.assertIn("OutScopeRun", admin_descs)
        self.assertIn("A2Run", admin_descs)
        self.assertIn(q_p2, [e["metadata"]["queue_item_id"] for e in admin_events
                             if e["event_type"] in ("queued", "print_started")])

        # -- batch add-archives / add-queue: printer scope on editable rows -----
        link_pid = self.make_project("LinkTarget")
        la_p1 = self.add_archive(None, "LinkA1", printer_id=self.p1, created_at="2026-01-01 00:00:00",
                                 created_by=admin)
        la_p2 = self.add_archive(None, "LinkA2", printer_id=self.p2, created_at="2026-01-01 00:00:00",
                                 created_by=admin)
        la_null = self.add_archive(None, "LinkNull", printer_id=None,
                                   created_at="2026-01-01 00:00:00", created_by=admin)
        la_run = self.add_archive(None, "LinkRun", printer_id=self.p2,
                                  created_at="2026-01-01 00:00:00", created_by=admin)
        self.add_run(la_run, "LinkRunIn", printer_id=self.p1, started_at="2026-01-01 00:00:00",
                     completed_at="2026-01-01 01:00:00")
        st, resp = self.req("POST", f"/api/v1/projects/{link_pid}/add-archives",
                            payload={"archive_ids": [la_p1, la_p2, la_null, la_run]},
                            token=self.u1_token)
        self.assertEqual((st, resp), (200, {"message": "Added 2 archives to project", "count": 2}))
        self.assertEqual(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (la_p1,)),
                         link_pid)
        self.assertIsNone(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (la_p2,)))
        self.assertEqual(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (la_null,)),
                         link_pid)
        self.assertIsNone(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (la_run,)))
        st, resp = self.req("POST", f"/api/v1/projects/{link_pid}/remove-archives",
                            payload={"archive_ids": [la_p1, la_p2]}, token=self.u1_token)
        self.assertEqual((st, resp), (200, {"message": "Removed 1 archives from project", "count": 1}))
        self.assertIsNone(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (la_p1,)))

        ql_p1 = self.add_queue(None, "pending", 1, printer_id=self.p1, created_by=admin)
        ql_p2 = self.add_queue(None, "pending", 2, printer_id=self.p2, created_by=admin)
        ql_null = self.add_queue(None, "pending", 3, printer_id=None, created_by=admin)
        st, resp = self.req("POST", f"/api/v1/projects/{link_pid}/add-queue",
                            payload={"queue_item_ids": [ql_p1, ql_p2, ql_null]},
                            token=self.u1_token)
        self.assertEqual((st, resp), (200, {"message": "Added 2 queue items to project", "count": 2}))
        self.assertEqual(self.scalar("SELECT project_id FROM print_queue WHERE id = ?", (ql_p1,)),
                         link_pid)
        self.assertIsNone(self.scalar("SELECT project_id FROM print_queue WHERE id = ?", (ql_p2,)))
        self.assertEqual(self.scalar("SELECT project_id FROM print_queue WHERE id = ?", (ql_null,)),
                         link_pid)

        # API keys resolve printer scope through own printer_ids ∩ owner scope.
        key_pid = self.make_project("KeyLinkTarget")
        ka_p1 = self.add_archive(None, "KeyA1", printer_id=self.p1,
                                 created_at="2026-01-01 00:00:00", created_by=admin)
        ka_p2 = self.add_archive(None, "KeyA2", printer_id=self.p2,
                                 created_at="2026-01-01 00:00:00", created_by=admin)
        st, resp = self.req("POST", f"/api/v1/projects/{key_pid}/add-archives",
                            payload={"archive_ids": [ka_p1, ka_p2]}, api_key=self.key)
        self.assertEqual((st, resp["count"]), (200, 1))
        self.assertEqual(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (ka_p1,)),
                         key_pid)
        self.assertIsNone(self.scalar("SELECT project_id FROM print_archives WHERE id = ?", (ka_p2,)))
        kq_p1 = self.add_queue(None, "pending", 1, printer_id=self.p1, created_by=admin)
        kq_p2 = self.add_queue(None, "pending", 2, printer_id=self.p2, created_by=admin)
        st, resp = self.req("POST", f"/api/v1/projects/{key_pid}/add-queue",
                            payload={"queue_item_ids": [kq_p1, kq_p2]}, api_key=self.key)
        self.assertEqual((st, resp["count"]), (200, 1))
        self.assertEqual(self.scalar("SELECT project_id FROM print_queue WHERE id = ?", (kq_p1,)),
                         key_pid)
        self.assertIsNone(self.scalar("SELECT project_id FROM print_queue WHERE id = ?", (kq_p2,)))


if __name__ == "__main__":
    unittest.main()
