"""Tests for Phase-2c project activity: project archives/queue listings,
file-progress counters and timeline events with ownership scoping."""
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


class ProjectsActivityTestCase(unittest.TestCase):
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

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object | None = None, raw: bytes | None = None,
            headers: dict[str, str] | None = None, ctype: str = "application/json"):
        hdrs = dict(headers or {})
        if payload is not None and raw is None:
            raw = json.dumps(payload).encode("utf-8")
        if raw is not None:
            hdrs.setdefault("Content-Type", ctype)
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        st, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def make_project(self, name: str = "P", created_at: str | None = None) -> dict:
        st, body, _ = self.req("POST", "/api/v1/projects", payload={"name": name})
        self.assertEqual(st, 200, body)
        if created_at:
            self.sql("UPDATE projects SET created_at = ? WHERE id = ?", (created_at, body["id"]))
            body["created_at"] = created_at.replace(" ", "T")
        return body

    def add_archive(self, project_id: int | None, name: str, *, created_by: int | None = None,
                    created_at: str = "2026-01-01 10:00:00", status: str = "completed",
                    deleted: bool = False, completed_at: str | None = None, print_time: int | None = None,
                    grams: float | None = None, quantity: int = 1, content_hash: str | None = None,
                    library_file_id: int | None = None) -> int:
        aid = self.sql(
            "INSERT INTO print_archives (project_id, library_file_id, filename, file_path, print_name, quantity, "
            "status, created_by_id, created_at, completed_at, print_time_seconds, filament_used_grams, "
            "content_hash) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (project_id, library_file_id, f"{name}.3mf", f"archives/{name}.3mf", name, quantity, status,
             created_by, created_at, completed_at, print_time, grams, content_hash))
        if deleted:
            self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (aid,))
        return aid

    def add_log(self, archive_id: int | None, status: str, *, print_name: str | None = None,
                started: str | None = None, completed: str | None = None, duration: int | None = None,
                grams: float = 0, verdict: str | None = None) -> int:
        return self.sql(
            "INSERT INTO print_log_entries (archive_id, print_name, status, started_at, completed_at, "
            "duration_seconds, filament_used_grams, user_verdict, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, COALESCE(?, '2026-01-01 00:00:00'))",
            (archive_id, print_name, status, started, completed, duration, grams, verdict, completed or started))

    def add_queue(self, project_id: int | None, status: str, position: int, *,
                  archive_id: int | None = None, library_file_id: int | None = None,
                  created_by: int | None = None, created_at: str = "2026-01-01 00:00:00",
                  started_at: str | None = None) -> int:
        return self.sql(
            "INSERT INTO print_queue (project_id, status, position, archive_id, library_file_id, created_by_id, "
            "created_at, started_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
            (project_id, status, position, archive_id, library_file_id, created_by, created_at, started_at))

    def add_library_file(self, filename: str, *, folder_id: int | None = None, file_hash: str | None = None,
                         file_metadata: str | None = None, deleted: bool = False) -> int:
        fid = self.sql(
            "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, file_hash, "
            "file_metadata, created_by_id) VALUES (?, ?, ?, '3mf', 1, ?, ?, NULL)",
            (folder_id, filename, f"library/{filename}", file_hash, file_metadata))
        if deleted:
            self.sql("UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (fid,))
        return fid

    # -- archives/queue listings ----------------------------------------------

    def test_project_archives_and_queue_lists_with_scope(self) -> None:
        p = self.make_project("Lists")
        other = self.make_project("Other")
        a1 = self.add_archive(p["id"], "old", created_at="2026-01-01 10:00:00")
        a2 = self.add_archive(p["id"], "new", created_at="2026-01-03 10:00:00")
        a3 = self.add_archive(p["id"], "mid", created_at="2026-01-02 10:00:00")
        self.add_archive(p["id"], "dead", deleted=True)
        self.add_archive(other["id"], "other")
        st, rows, _ = self.req("GET", f"/api/v1/projects/{p['id']}/archives")
        self.assertEqual(st, 200)
        self.assertEqual([r["id"] for r in rows], [a2, a3, a1])
        self.assertEqual(rows[0]["print_name"], "new")
        self.assertIn("filename", rows[0])
        st, page, _ = self.req("GET", f"/api/v1/projects/{p['id']}/archives?limit=1&offset=1")
        self.assertEqual((st, [r["id"] for r in page]), (200, [a3]))
        for q in ("?limit=x", "?offset=1.5", "?limit=1&offset=bad"):
            self.assertEqual(self.req("GET", f"/api/v1/projects/{p['id']}/archives{q}")[:2],
                             (422, {"detail": "Invalid request"}), q)
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/archives")[:2],
                         (404, {"detail": "Project not found"}))

        q2 = self.add_queue(p["id"], "pending", 2)
        q1 = self.add_queue(p["id"], "printing", 1)
        q3 = self.add_queue(p["id"], "completed", 3)
        self.add_queue(other["id"], "pending", 1)
        st, qrows, _ = self.req("GET", f"/api/v1/projects/{p['id']}/queue")
        self.assertEqual(st, 200)
        self.assertEqual([r["id"] for r in qrows], [q1, q2, q3])
        self.assertEqual([r["status"] for r in qrows], ["printing", "pending", "completed"])
        self.assertEqual([r["position"] for r in qrows], [1, 2, 3])
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/queue")[:2],
                         (404, {"detail": "Project not found"}))

        # Auth scope: projects:read alone gives no archive/queue rows; own/all scopes apply.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        plain, plain_id = self.make_user("plain", ["projects:read"], "192.168.88.61")
        owner, owner_id = self.make_user("owner", ["projects:read", "archives:read_own",
                                                   "queue:read_own"], "192.168.88.62")
        archiver, _ = self.make_user("archiver", ["projects:read", "archives:read_all",
                                                  "queue:read_all"], "192.168.88.63")
        self.sql("UPDATE print_archives SET created_by_id = ? WHERE id IN (?, ?)", (owner_id, a1, a2))
        self.sql("UPDATE print_archives SET created_by_id = ? WHERE id = ?", (admin_id, a3))
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id IN (?, ?)", (owner_id, q1, q2))
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id = ?", (admin_id, q3))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{p['id']}/archives",
                                  headers={"Authorization": f"Bearer {plain}"})[:2], (200, []))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{p['id']}/queue",
                                  headers={"Authorization": f"Bearer {plain}"})[:2], (200, []))
        st, rows_owner, _ = self.req("GET", f"/api/v1/projects/{p['id']}/archives",
                                     headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual((st, [r["id"] for r in rows_owner]), (200, [a2, a1]))
        st, q_owner, _ = self.req("GET", f"/api/v1/projects/{p['id']}/queue",
                                  headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual((st, [r["id"] for r in q_owner]), (200, [q1, q2]))
        st, rows_all, _ = self.req("GET", f"/api/v1/projects/{p['id']}/archives",
                                   headers={"Authorization": f"Bearer {archiver}"})
        self.assertEqual((st, [r["id"] for r in rows_all]), (200, [a2, a3, a1]))
        st, q_all, _ = self.req("GET", f"/api/v1/projects/{p['id']}/queue",
                                headers={"Authorization": f"Bearer {archiver}"})
        self.assertEqual((st, [r["id"] for r in q_all]), (200, [q1, q2, q3]))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{p['id']}/archives")[:2],
                         (401, {"detail": "Authentication required"}))

    # -- file progress ---------------------------------------------------------

    def test_file_progress_counts_and_queue_scope(self) -> None:
        p = self.make_project("Progress")
        folder = self.sql("INSERT INTO library_folders (name, project_id, shared) VALUES ('Proj', ?, 1)",
                          (p["id"],))
        other_folder = self.sql("INSERT INTO library_folders (name, shared) VALUES ('Other', 1)")
        f1 = self.add_library_file("a.3mf", folder_id=folder, file_hash="h1")
        f2 = self.add_library_file("b.3mf", folder_id=folder, file_hash="h2")
        f3 = self.add_library_file("c.3mf", folder_id=folder, file_hash="h3")
        self.add_library_file("deleted.3mf", folder_id=folder, file_hash="h4", deleted=True)
        self.add_library_file("elsewhere.3mf", folder_id=other_folder, file_hash="h5")

        # Matches by library_file_id / hash / filename; rejected and failed runs counted differently.
        a1 = self.add_archive(p["id"], "r1", library_file_id=f1, content_hash="zzz")
        self.add_log(a1, "completed", verdict=None)
        self.add_log(a1, "completed", verdict="reject")
        self.add_log(a1, "failed")
        self.add_log(a1, "aborted")
        self.add_log(a1, "running")
        a2 = self.add_archive(p["id"], "r2", content_hash="h2")
        self.add_log(a2, "completed")
        a3 = self.add_archive(p["id"], "a", content_hash="unknown")
        self.add_log(a3, "completed")
        a4 = self.add_archive(p["id"], "unmatched")
        self.add_log(a4, "completed")
        a5 = self.add_archive(p["id"], "deleted", library_file_id=f1, deleted=True)
        self.add_log(a5, "completed")
        # Archive in another project does not contribute.
        a_other = self.add_archive(self.make_project("OtherP")["id"], "other", library_file_id=f1)
        self.add_log(a_other, "completed")

        # Queue items: project item, other-project item pointing at project file, archive link,
        # completed ignored, unmatched ignored.
        q1 = self.add_queue(p["id"], "pending", 1, library_file_id=f1)
        q2 = self.add_queue(p["id"], "printing", 2, library_file_id=f2)
        q3 = self.add_queue(p["id"], "pending", 3, archive_id=a1)
        q4 = self.add_queue(self.make_project("QOther")["id"], "pending", 4, library_file_id=f2)
        q5 = self.add_queue(p["id"], "printing", 5, archive_id=a2)
        self.add_queue(p["id"], "completed", 6, library_file_id=f1)
        self.add_queue(p["id"], "pending", 7)

        st, rows, _ = self.req("GET", f"/api/v1/projects/{p['id']}/file-progress")
        self.assertEqual(st, 200, rows)
        self.assertEqual(rows, [
            {"file_id": f1, "completed_count": 2, "failed_count": 2, "rejected_count": 1,
             "queued_count": 2, "printing_count": 0},
            {"file_id": f2, "completed_count": 1, "failed_count": 0, "rejected_count": 0,
             "queued_count": 1, "printing_count": 2},
        ])
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/file-progress")[:2],
                         (404, {"detail": "Project not found"}))
        nofiles = self.make_project("NoFiles")
        self.assertEqual(self.req("GET", f"/api/v1/projects/{nofiles['id']}/file-progress")[:2], (200, []))

        # Auth: runs stay unscoped; queue counters follow queue read scope.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        plain, _ = self.make_user("plain", ["projects:read"], "192.168.88.61")
        owner, owner_id = self.make_user("owner", ["projects:read", "queue:read_own"], "192.168.88.62")
        allq, _ = self.make_user("allq", ["projects:read", "queue:read_all"], "192.168.88.63")
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id IN (?, ?)", (owner_id, q1, q2))
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id = ?", (admin_id, q3))
        # q4/q5 belong to owner for this scope check.
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id IN (?, ?)", (owner_id, q4, q5))
        st, rows_plain, _ = self.req("GET", f"/api/v1/projects/{p['id']}/file-progress",
                                     headers={"Authorization": f"Bearer {plain}"})
        self.assertEqual((st, rows_plain), (200, [
            {"file_id": f1, "completed_count": 2, "failed_count": 2, "rejected_count": 1,
             "queued_count": 0, "printing_count": 0},
            {"file_id": f2, "completed_count": 1, "failed_count": 0, "rejected_count": 0,
             "queued_count": 0, "printing_count": 0},
        ]))
        st, rows_owner, _ = self.req("GET", f"/api/v1/projects/{p['id']}/file-progress",
                                     headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual((st, rows_owner), (200, [
            {"file_id": f1, "completed_count": 2, "failed_count": 2, "rejected_count": 1,
             "queued_count": 1, "printing_count": 0},  # q1 owned; q3 admin-owned hidden
            {"file_id": f2, "completed_count": 1, "failed_count": 0, "rejected_count": 0,
             "queued_count": 1, "printing_count": 2},  # q4 pending; q2/q5 printing
        ]))
        st, rows_all, _ = self.req("GET", f"/api/v1/projects/{p['id']}/file-progress",
                                   headers={"Authorization": f"Bearer {allq}"})
        self.assertEqual((st, rows_all[0]["queued_count"], rows_all[0]["printing_count"]), (200, 2, 0))
        st, rows_admin, _ = self.req("GET", f"/api/v1/projects/{p['id']}/file-progress",
                                     headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual((st, rows_admin), (200, rows))

    # -- timeline --------------------------------------------------------------

    def test_timeline_events_ordering_limit_and_scope(self) -> None:
        p = self.make_project("Timeline", created_at="2026-01-01 00:00:00")
        owner_arch = self.add_archive(p["id"], "OwnerArch", created_at="2026-01-01 05:00:00")
        self.add_log(owner_arch, "completed", print_name="RunA", completed="2026-01-02 10:00:00",
                     duration=3600, grams=12.34)
        self.add_log(owner_arch, "completed", print_name="Rejected", completed="2026-01-02 11:00:00",
                     duration=10, grams=1, verdict="reject")
        self.add_log(owner_arch, "failed", print_name=None, completed="2026-01-03 09:30:00",
                     duration=60, grams=2)
        legacy_done = self.add_archive(p["id"], "LegacyDone", created_at="2026-01-01 06:00:00",
                                       status="completed", completed_at="2026-01-04 08:00:00",
                                       print_time=1800, grams=5.26)
        legacy_fail = self.add_archive(p["id"], "LegacyFail", created_at="2026-01-01 07:00:00",
                                       status="failed", completed_at="2026-01-05 08:00:00")
        self.add_archive(p["id"], "Dead", created_at="2026-01-01 08:00:00", deleted=True)
        dead_log_arch = self.add_archive(p["id"], "DeadLog", deleted=True)
        self.add_log(dead_log_arch, "completed", completed="2026-01-09 00:00:00", duration=10)
        self.add_archive(p["id"], "StillPrinting", status="printing")

        lib_folder = self.sql("INSERT INTO library_folders (name, shared) VALUES ('Lib', 1)")
        lf1 = self.add_library_file("lib1.3mf", folder_id=lib_folder,
                                    file_metadata=json.dumps({"print_name": "LibTitle"}))
        lf2 = self.add_library_file("variant.3mf", folder_id=lib_folder)
        q_pending = self.add_queue(p["id"], "pending", 1, archive_id=legacy_done,
                                   created_at="2026-01-06 12:00:00")
        q_printing = self.add_queue(p["id"], "printing", 2, library_file_id=lf1,
                                    created_at="2026-01-07 08:00:00", started_at="2026-01-07 12:00:00")
        q_variant = self.add_queue(p["id"], "pending", 3, created_at="2026-01-08 12:00:00")
        self.sql("INSERT INTO print_queue_variants (queue_item_id, position, library_file_id, target_model) "
                 "VALUES (?, 0, ?, 'X1C')", (q_variant, lf2))
        q_completed = self.add_queue(p["id"], "completed", 4, created_at="2026-01-10 00:00:00")
        q_admin_top = self.add_queue(p["id"], "pending", 5, archive_id=owner_arch,
                                     created_at="2026-01-10 01:00:00")
        other_p = self.make_project("OtherTimeline")
        self.add_queue(other_p["id"], "pending", 1, archive_id=owner_arch, created_at="2026-01-11 00:00:00")

        st, events, _ = self.req("GET", f"/api/v1/projects/{p['id']}/timeline")
        self.assertEqual(st, 200, events)
        self.assertEqual([e["event_type"] for e in events],
                         ["queued", "queued", "print_started", "queued", "print_failed",
                          "print_completed", "print_failed", "print_completed", "project_created"])
        self.assertEqual([e["timestamp"] for e in events], [
            "2026-01-10T01:00:00", "2026-01-08T12:00:00", "2026-01-07T12:00:00",
            "2026-01-06T12:00:00", "2026-01-05T08:00:00", "2026-01-04T08:00:00",
            "2026-01-03T09:30:00", "2026-01-02T10:00:00", "2026-01-01T00:00:00"])
        by_type = {(e["event_type"], e["description"]): e for e in events}
        self.assertEqual(events[-1], {"event_type": "project_created", "timestamp": "2026-01-01T00:00:00",
                                      "title": "Project created", "description": "Project 'Timeline' was created",
                                      "metadata": None})
        completed_run = by_type[("print_completed", "RunA")]
        self.assertEqual((completed_run["title"], completed_run["metadata"]),
                         ("Print completed", {"archive_id": owner_arch, "print_time_hours": 1.0,
                                              "filament_grams": 12.3}))
        failed_run = by_type[("print_failed", "OwnerArch")]
        self.assertEqual((failed_run["title"], failed_run["metadata"]),
                         ("Print failed", {"archive_id": owner_arch}))
        legacy_done_event = by_type[("print_completed", "LegacyDone")]
        self.assertEqual(legacy_done_event["metadata"],
                         {"archive_id": legacy_done, "print_time_hours": 0.5, "filament_grams": 5.3})
        legacy_fail_event = by_type[("print_failed", "LegacyFail")]
        self.assertEqual(legacy_fail_event["metadata"], {"archive_id": legacy_fail})
        self.assertEqual(by_type[("print_failed", "LegacyFail")]["timestamp"], "2026-01-05T08:00:00")
        queued_events = [e for e in events if e["event_type"] == "queued"]
        self.assertEqual([(e["description"], e["metadata"]) for e in queued_events], [
            ("OwnerArch", {"queue_item_id": q_admin_top}),
            ("variant.3mf", {"queue_item_id": q_variant}),
            ("LegacyDone", {"queue_item_id": q_pending}),
        ])
        started = by_type[("print_started", "LibTitle")]
        self.assertEqual((started["timestamp"], started["metadata"]),
                         ("2026-01-07T12:00:00", {"queue_item_id": q_printing}))

        # Limit/query validation.
        # Each source query is limited too (upstream), so limit=3 drops older queue/run rows
        # before the global sort (the Jan 7 print_started falls outside the queue top 3).
        st, limited, _ = self.req("GET", f"/api/v1/projects/{p['id']}/timeline?limit=3")
        self.assertEqual((st, [e["event_type"] for e in limited]),
                         (200, ["queued", "queued", "print_failed"]))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{p['id']}/timeline?limit=0")[:2], (200, []))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{p['id']}/timeline?limit=x")[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/timeline")[:2],
                         (404, {"detail": "Project not found"}))

        # Auth scope: owner sees own archive events + own queue events + project_created.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        plain, _ = self.make_user("plain", ["projects:read"], "192.168.88.61")
        owner, owner_id = self.make_user("owner", ["projects:read", "archives:read_own",
                                                   "queue:read_own"], "192.168.88.62")
        self.sql("UPDATE print_archives SET created_by_id = ? WHERE id IN (?, ?)",
                 (owner_id, owner_arch, legacy_done))
        self.sql("UPDATE print_archives SET created_by_id = ? WHERE id = ?", (admin_id, legacy_fail))
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id IN (?, ?)",
                 (owner_id, q_pending, q_variant))
        self.sql("UPDATE print_queue SET created_by_id = ? WHERE id IN (?, ?)",
                 (admin_id, q_printing, q_admin_top))
        st, ev_plain, _ = self.req("GET", f"/api/v1/projects/{p['id']}/timeline",
                                   headers={"Authorization": f"Bearer {plain}"})
        self.assertEqual((st, [e["event_type"] for e in ev_plain]), (200, ["project_created"]))
        st, ev_owner, _ = self.req("GET", f"/api/v1/projects/{p['id']}/timeline",
                                   headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual(st, 200)
        self.assertEqual([e["event_type"] for e in ev_owner],
                         ["queued", "queued", "print_completed", "print_failed",
                          "print_completed", "project_created"])
        # owner queue items: q_variant and q_pending; admin-owned printing/top items excluded.
        self.assertEqual([e["description"] for e in ev_owner if e["event_type"] == "queued"],
                         ["variant.3mf", "LegacyDone"])
        st, ev_admin, _ = self.req("GET", f"/api/v1/projects/{p['id']}/timeline",
                                   headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual((st, len(ev_admin)), (200, len(events)))


if __name__ == "__main__":
    unittest.main()
