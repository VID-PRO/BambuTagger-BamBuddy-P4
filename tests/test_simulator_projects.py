"""Tests for Phase-2c projects core (schema v23): CRUD, hierarchy/subtree
stats, print_log/queue/BOM aggregates, list previews, validation, and auth/API
key scopes."""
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


class ProjectsTestCase(unittest.TestCase):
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

    def add_archive(self, project_id: int | None, name: str, quantity: int = 1,
                    created_by: int | None = None, created_at: str = "2026-01-01 10:00:00") -> int:
        return self.sql(
            "INSERT INTO print_archives (project_id, filename, file_path, print_name, quantity, status, "
            "created_by_id, created_at) VALUES (?, ?, ?, ?, ?, 'completed', ?, ?)",
            (project_id, f"{name}.3mf", f"archives/{name}.3mf", name, quantity, created_by, created_at))

    def add_log(self, archive_id: int, status: str, *, duration: int | None = None, grams: float = 0,
                cost: float = 0, energy: float = 0, energy_cost: float = 0, wear: float = 0,
                verdict: str | None = None) -> int:
        return self.sql(
            "INSERT INTO print_log_entries (archive_id, status, duration_seconds, filament_used_grams, cost, "
            "energy_kwh, energy_cost, wear_cost, user_verdict, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, '2026-01-01 10:00:00')",
            (archive_id, status, duration, grams, cost, energy, energy_cost, wear, verdict))

    def add_queue(self, project_id: int | None, status: str, position: int, archive_id: int | None = None) -> int:
        return self.sql(
            "INSERT INTO print_queue (project_id, status, position, archive_id) VALUES (?, ?, ?, ?)",
            (project_id, status, position, archive_id))

    # -- tests -----------------------------------------------------------------

    def test_create_get_list_validation(self) -> None:
        st, rows, _ = self.req("GET", "/api/v1/projects")
        self.assertEqual((st, rows), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/projects/")[:2], (200, []))

        st, p, _ = self.req("POST", "/api/v1/projects", payload={"name": "Alpha"})
        self.assertEqual(st, 200, p)
        self.assertEqual(p["name"], "Alpha")
        self.assertEqual(p["status"], "active")
        self.assertEqual(p["priority"], "normal")
        self.assertEqual(p["description"], None)
        self.assertEqual(p["color"], None)
        self.assertEqual(p["url"], None)
        self.assertEqual(p["cover_image_filename"], None)
        self.assertEqual(p["target_count"], None)
        self.assertEqual(p["target_parts_count"], None)
        self.assertEqual(p["target_sets"], None)
        self.assertEqual(p["budget"], None)
        self.assertEqual(p["notes"], None)
        self.assertEqual(p["attachments"], None)
        self.assertEqual(p["tags"], None)
        self.assertEqual(p["due_date"], None)
        self.assertEqual(p["is_template"], False)
        self.assertEqual(p["template_source_id"], None)
        self.assertEqual(p["parent_id"], None)
        self.assertEqual(p["parent_name"], None)
        self.assertEqual(p["children"], [])
        self.assertEqual(p["descendant_count"], 0)
        self.assertEqual(p["rollup_stats"], None)
        self.assertEqual(p["stats"]["total_archives"], 0)
        self.assertEqual(p["stats"]["progress_percent"], None)
        self.assertIsInstance(p["created_at"], str)
        self.assertIsInstance(p["updated_at"], str)

        st, full, _ = self.req("POST", "/api/v1/projects", payload={
            "name": "Full", "description": "desc", "color": "#112233", "target_count": 4,
            "target_parts_count": 10, "target_sets": 2, "notes": "note", "tags": "a,b",
            "due_date": "2026-03-04T05:06:07", "priority": "high", "budget": 123.45,
            "url": "  HTTPS://Example.com/x  ", "ignored_extra": True})
        self.assertEqual(st, 200, full)
        self.assertEqual((full["description"], full["color"], full["due_date"]), ("desc", "#112233",
                                                                                  "2026-03-04T05:06:07"))
        self.assertEqual((full["priority"], full["budget"], full["tags"]), ("high", 123.45, "a,b"))
        self.assertEqual(full["url"], "HTTPS://Example.com/x")
        self.assertEqual(full["stats"]["progress_percent"], 0.0)
        self.assertEqual(full["stats"]["remaining_prints"], 4)
        self.assertEqual(full["stats"]["parts_progress_percent"], 0.0)
        self.assertEqual(full["stats"]["remaining_parts"], 10)
        self.assertEqual(full["stats"]["bom_cost"], 0.0)

        # Parent relation and 0-as-no-parent.
        st, child, _ = self.req("POST", "/api/v1/projects", payload={"name": "Child", "parent_id": p["id"]})
        self.assertEqual(st, 200, child)
        self.assertEqual((child["parent_id"], child["parent_name"]), (p["id"], "Alpha"))
        st, root, _ = self.req("POST", "/api/v1/projects", payload={"name": "Root0", "parent_id": 0})
        self.assertEqual((st, root["parent_id"]), (200, None))
        self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "Orphan", "parent_id": 999})[:2],
                         (400, {"detail": "Parent project not found"}))
        st, blank_url, _ = self.req("POST", "/api/v1/projects", payload={"name": "Blank", "url": "   "})
        self.assertEqual((st, blank_url["url"]), (200, None))

        # Validation errors.
        for payload in ({"name": 123}, {"name": None}, {}, [], "text"):
            self.assertEqual(self.req("POST", "/api/v1/projects", payload=payload)[:2],
                             (422, {"detail": "Invalid request"}), payload)
        self.assertEqual(self.req("POST", "/api/v1/projects", raw=b"", ctype="application/json")[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", "/api/v1/projects", raw=b"{bad", ctype="application/json")[:2],
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "X", "priority": "weird"})[:2],
                         (400, {"detail": "Invalid priority"}))
        for field, bad in (("priority", None), ("priority", 5), ("target_count", "3"),
                           ("target_parts_count", True), ("target_sets", 1.5), ("budget", "5"),
                           ("due_date", "2026-99-01T00:00:00"), ("due_date", 123),
                           ("url", "javascript:alert(1)"), ("url", "ftp://example.com"),
                           ("url", 5), ("description", 5), ("tags", [])):
            self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "X", field: bad})[:2],
                             (422, {"detail": "Invalid request"}), (field, bad))

        st, got, _ = self.req("GET", f"/api/v1/projects/{p['id']}")
        self.assertEqual((st, got["id"], got["name"], got["stats"]["total_archives"]), (200, p["id"], "Alpha", 0))
        self.assertEqual(self.req("GET", "/api/v1/projects/9999")[:2], (404, {"detail": "Project not found"}))
        self.assertEqual(self.req("GET", "/api/v1/projects/abc")[0], 404)
        self.assertEqual(self.req("GET", "/api/v1/projects/1/extra")[0], 404)

        # List ordering newest-updated first and status filter.
        st, listing, _ = self.req("GET", "/api/v1/projects")
        self.assertEqual(st, 200)
        self.assertEqual({r["name"] for r in listing}, {"Alpha", "Full", "Child", "Root0", "Blank"})
        self.assertEqual(listing[0]["id"], blank_url["id"])
        self.assertEqual(self.req("GET", "/api/v1/projects?status=completed")[:2], (200, []))

    def test_stats_tree_patch_delete(self) -> None:
        _, parent, _ = self.req("POST", "/api/v1/projects",
                                payload={"name": "Parent", "target_count": 2, "target_parts_count": 4})
        _, child_a, _ = self.req("POST", "/api/v1/projects", payload={"name": "A", "parent_id": parent["id"],
                                                                      "target_count": 2})
        _, grand, _ = self.req("POST", "/api/v1/projects", payload={"name": "G", "parent_id": child_a["id"]})
        _, child_b, _ = self.req("POST", "/api/v1/projects", payload={"name": "B", "parent_id": parent["id"]})
        pid = parent["id"]
        # Parent: archive quantity 2, two completed logs (one rejected) + one failed.
        a1 = self.add_archive(pid, "p1", quantity=2)
        self.add_log(a1, "completed", duration=3600, grams=100, cost=5, energy=1.5, energy_cost=0.3, wear=0.2)
        self.add_log(a1, "completed", duration=600, grams=20, cost=1, energy=0.1, energy_cost=0.02,
                     wear=0.01, verdict="reject")
        self.add_log(a1, "failed", duration=120, grams=5, cost=0.25, energy=0.05, energy_cost=0.01, wear=0.02)
        # An archive without log rows contributes nothing (runs source).
        self.add_archive(pid, "p-nolog", quantity=5)
        self.add_queue(pid, "pending", 1, a1)
        self.add_queue(pid, "printing", 2, a1)
        self.add_queue(pid, "completed", 3, a1)
        self.sql("INSERT INTO project_bom_items (project_id, name, quantity_needed, quantity_acquired, unit_price) "
                 "VALUES (?, 'screw', 10, 10, 0.5)", (pid,))
        self.sql("INSERT INTO project_bom_items (project_id, name, quantity_needed, quantity_acquired, unit_price) "
                 "VALUES (?, 'nut', 4, 1, 0.25)", (pid,))
        # Child A + grandchild G logs.
        a2 = self.add_archive(child_a["id"], "c1", quantity=3)
        self.add_log(a2, "completed", duration=1800, grams=30, cost=2, energy=0.5, energy_cost=0.1, wear=0.05)
        a3 = self.add_archive(grand["id"], "g1", quantity=1)
        self.add_log(a3, "aborted", duration=300, grams=4, cost=0.5, energy=0.2, energy_cost=0.04, wear=0.01)
        # Child B archive (no logs) + queue count.
        self.add_archive(child_b["id"], "b1", quantity=1)
        self.add_queue(child_b["id"], "pending", 4)
        # Deleted archive is excluded from project stats/previews.
        deleted = self.add_archive(pid, "deleted", quantity=9)
        self.add_log(deleted, "completed", duration=999, grams=999, cost=99)
        self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (deleted,))

        st, got, _ = self.req("GET", f"/api/v1/projects/{pid}")
        self.assertEqual(st, 200, got)
        stats = got["stats"]
        self.assertEqual((stats["total_archives"], stats["total_items"], stats["completed_prints"],
                          stats["failed_prints"], stats["queued_prints"], stats["in_progress_prints"]),
                         (3, 6, 2, 1, 1, 1))
        self.assertEqual(stats["total_print_time_hours"], 1.2)
        self.assertEqual(stats["total_filament_grams"], 125.0)
        self.assertEqual(stats["estimated_cost"], 6.25)
        self.assertEqual(stats["total_energy_kwh"], 1.65)
        self.assertEqual(stats["total_energy_cost"], 0.33)
        self.assertEqual(stats["total_wear_cost"], 0.23)
        self.assertEqual(stats["progress_percent"], 150.0)
        self.assertEqual(stats["remaining_prints"], 0)
        self.assertEqual(stats["parts_progress_percent"], 50.0)
        self.assertEqual(stats["remaining_parts"], 2)
        self.assertEqual((stats["bom_total_items"], stats["bom_completed_items"], stats["bom_cost"]),
                         (2, 1, 6.0))

        # Subtree roll-up: Parent + A + G + B.
        self.assertEqual(got["descendant_count"], 3)
        self.assertEqual([c["name"] for c in got["children"]], ["A", "B"])
        child_a_preview, child_b_preview = got["children"]
        self.assertEqual(child_a_preview["id"], child_a["id"])
        self.assertEqual(child_a_preview["descendant_count"], 1)
        self.assertEqual((child_a_preview["total_archives"], child_a_preview["completed_prints"]), (2, 3))
        self.assertEqual(child_a_preview["progress_percent"], 100.0)  # 2 runs / A target 2
        self.assertEqual(child_b_preview["descendant_count"], 0)
        self.assertEqual(child_b_preview["total_archives"], 0)
        self.assertIsNone(child_b_preview["progress_percent"])
        rollup = got["rollup_stats"]
        self.assertEqual((rollup["total_archives"], rollup["total_items"], rollup["completed_prints"],
                          rollup["failed_prints"], rollup["queued_prints"], rollup["in_progress_prints"]),
                         (5, 10, 5, 2, 2, 1))
        self.assertEqual(rollup["total_print_time_hours"], 1.78)
        self.assertEqual(rollup["total_filament_grams"], 159.0)
        self.assertEqual(rollup["estimated_cost"], 8.75)
        self.assertEqual(rollup["total_energy_kwh"], 2.35)
        self.assertEqual(rollup["total_energy_cost"], 0.47)
        self.assertEqual(rollup["total_wear_cost"], 0.29)
        self.assertEqual(rollup["progress_percent"], 125.0)  # 5 runs / (P2 + A2) target 4
        self.assertEqual(rollup["remaining_prints"], 0)
        self.assertEqual(rollup["parts_progress_percent"], 125.0)
        self.assertEqual(rollup["remaining_parts"], 0)
        self.assertEqual(rollup["bom_cost"], 6.0)

        # List quick stats and previews.
        st, listing, _ = self.req("GET", "/api/v1/projects")
        by_id = {r["id"]: r for r in listing}
        row = by_id[pid]
        self.assertEqual((row["archive_count"], row["total_items"], row["completed_count"], row["failed_count"],
                          row["queue_count"], row["progress_percent"], row["child_count"]),
                         (3, 6, 2, 1, 2, 150.0, 2))
        self.assertEqual([a["print_name"] for a in row["archives"]], ["p-nolog", "p1"])  # deleted excluded
        preview = row["archives"][0]
        self.assertEqual(set(preview), {"id", "print_name", "thumbnail_path", "status", "filament_type",
                                        "filament_color"})
        self.assertEqual(by_id[child_a["id"]]["archive_count"], 1)
        self.assertEqual(by_id[child_b["id"]]["queue_count"], 1)

        # PATCH semantics: required null ignored, clearable fields null clear.
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{pid}", payload={
            "name": "Parent 2", "description": "d", "color": "#abc", "status": "completed",
            "target_count": 10, "target_parts_count": 8, "target_sets": 3, "notes": "n",
            "tags": "x", "due_date": "2027-01-02T03:04:05", "priority": "urgent", "budget": 12.5,
            "url": "http://x.test"})
        self.assertEqual(st, 200, patched)
        self.assertEqual((patched["name"], patched["description"], patched["color"], patched["status"],
                          patched["target_count"], patched["target_parts_count"], patched["target_sets"],
                          patched["notes"], patched["tags"], patched["due_date"], patched["priority"],
                          patched["budget"], patched["url"]),
                         ("Parent 2", "d", "#abc", "completed", 10, 8, 3, "n", "x", "2027-01-02T03:04:05",
                          "urgent", 12.5, "http://x.test"))
        self.assertEqual(patched["stats"]["progress_percent"], 30.0)
        self.assertEqual(patched["stats"]["remaining_prints"], 7)
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{pid}", payload={
            "name": None, "description": None, "color": None, "status": None, "target_count": None,
            "target_parts_count": None, "notes": None, "priority": None, "parent_id": None})
        self.assertEqual(st, 200, patched)
        self.assertEqual((patched["name"], patched["description"], patched["color"], patched["status"],
                          patched["target_count"], patched["notes"], patched["priority"]),
                         ("Parent 2", "d", "#abc", "completed", 10, "n", "urgent"))
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{pid}", payload={
            "target_sets": None, "tags": None, "due_date": None, "budget": None, "url": None})
        self.assertEqual(st, 200, patched)
        self.assertEqual((patched["target_sets"], patched["tags"], patched["due_date"], patched["budget"],
                          patched["url"]), (None, None, None, None, None))
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{pid}", payload={"url": "   "})
        self.assertEqual((st, patched["url"]), (200, None))

        # PATCH validation and hierarchy guards.
        self.assertEqual(self.req("PATCH", "/api/v1/projects/9999", payload={"name": "x"})[:2],
                         (404, {"detail": "Project not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"status": "bad"})[:2],
                         (400, {"detail": "Invalid status"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"priority": "bad"})[:2],
                         (400, {"detail": "Invalid priority"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"parent_id": pid})[:2],
                         (400, {"detail": "Project cannot be its own parent"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"parent_id": 999})[:2],
                         (400, {"detail": "Parent project not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"parent_id": child_a["id"]})[:2],
                         (400, {"detail": "Project cannot be moved under one of its own sub-projects"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"parent_id": grand["id"]})[:2],
                         (400, {"detail": "Project cannot be moved under one of its own sub-projects"}))
        for bad in ({"name": 5}, {"status": 5}, {"target_count": "1"}, {"tags": []},
                    {"due_date": "nope"}, {"url": "data:x"}, {"parent_id": 1.5}):
            self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload=bad)[:2],
                             (422, {"detail": "Invalid request"}), bad)
        # Valid reparenting.
        st, moved, _ = self.req("PATCH", f"/api/v1/projects/{child_a['id']}", payload={"parent_id": child_b["id"]})
        self.assertEqual((st, moved["parent_id"], moved["parent_name"]), (200, child_b["id"], "B"))
        st, p_now, _ = self.req("GET", f"/api/v1/projects/{pid}")
        self.assertEqual([c["name"] for c in p_now["children"]], ["B"])
        self.assertEqual(p_now["descendant_count"], 3)
        self.assertEqual(p_now["children"][0]["descendant_count"], 2)
        # Clear parent with 0.
        st, cleared, _ = self.req("PATCH", f"/api/v1/projects/{child_a['id']}", payload={"parent_id": 0})
        self.assertEqual((st, cleared["parent_id"], cleared["parent_name"]), (200, None, None))

        # Delete middle node reparents children and unlinks archives/queue/folders.
        _, d, _ = self.req("POST", "/api/v1/projects", payload={"name": "D"})
        _, e, _ = self.req("POST", "/api/v1/projects", payload={"name": "E", "parent_id": d["id"]})
        _, f, _ = self.req("POST", "/api/v1/projects", payload={"name": "F", "parent_id": e["id"]})
        e_arch = self.add_archive(e["id"], "e1", 1)
        e_q = self.add_queue(e["id"], "pending", 10)
        self.add_log(e_arch, "completed", duration=10)
        folder_id = self.sql("INSERT INTO library_folders (name, project_id, shared) VALUES ('ProjFolder', ?, 1)",
                             (e["id"],))
        self.sql("INSERT INTO project_bom_items (project_id, name) VALUES (?, 'item')", (e["id"],))
        self.assertEqual(self.req("DELETE", "/api/v1/projects/9999")[:2],
                         (404, {"detail": "Project not found"}))
        st, resp, _ = self.req("DELETE", f"/api/v1/projects/{e['id']}")
        self.assertEqual((st, resp), (200, {"message": "Project deleted"}))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{e['id']}")[:2],
                         (404, {"detail": "Project not found"}))
        st, f_now, _ = self.req("GET", f"/api/v1/projects/{f['id']}")
        self.assertEqual((st, f_now["parent_id"]), (200, d["id"]))
        st, d_now, _ = self.req("GET", f"/api/v1/projects/{d['id']}")
        self.assertEqual((st, [c["id"] for c in d_now["children"]], d_now["descendant_count"]),
                         (200, [f["id"]], 1))
        con = sim.db_connect()
        try:
            self.assertIsNone(con.execute("SELECT project_id FROM print_archives WHERE id = ?",
                                          (e_arch,)).fetchone()[0])
            self.assertIsNone(con.execute("SELECT project_id FROM print_queue WHERE id = ?",
                                          (e_q,)).fetchone()[0])
            self.assertIsNone(con.execute("SELECT project_id FROM library_folders WHERE id = ?",
                                          (folder_id,)).fetchone()[0])
            self.assertEqual(con.execute("SELECT COUNT(*) FROM project_bom_items WHERE project_id = ?",
                                         (e["id"],)).fetchone()[0], 0)
        finally:
            con.close()
        # Deleting root without parent nulls children's parent.
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{d['id']}")[0], 200)
        self.assertIsNone(self.req("GET", f"/api/v1/projects/{f['id']}")[1]["parent_id"])

    def test_auth_scopes_previews_and_sd_missing(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        reader, reader_id = self.make_user("reader", ["projects:read"], "192.168.88.61")
        owner, owner_id = self.make_user("owner", ["projects:read", "archives:read_own"], "192.168.88.62")
        archiver, archiver_id = self.make_user("archiver", ["projects:read", "archives:read_all"],
                                               "192.168.88.63")
        writer, _ = self.make_user("writer", ["projects:read", "projects:create", "projects:update",
                                              "projects:delete"], "192.168.88.64")
        outsider, _ = self.make_user("outsider", ["printers:read"], "192.168.88.65")

        # Auth gates.
        self.assertEqual(self.req("GET", "/api/v1/projects")[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/projects",
                                  headers={"Authorization": f"Bearer {outsider}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:read"}))
        self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "X"},
                                  headers={"Authorization": f"Bearer {reader}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:create"}))
        self.assertEqual(self.req("PATCH", "/api/v1/projects/1", payload={"name": "X"},
                                  headers={"Authorization": f"Bearer {reader}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:update"}))
        self.assertEqual(self.req("DELETE", "/api/v1/projects/1",
                                  headers={"Authorization": f"Bearer {reader}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:delete"}))
        st, created, _ = self.req("POST", "/api/v1/projects", payload={"name": "AuthProj"},
                                  headers={"Authorization": f"Bearer {writer}"})
        self.assertEqual(st, 200, created)
        pid = created["id"]
        self.assertEqual(self.req("GET", f"/api/v1/projects/{pid}",
                                  headers={"Authorization": f"Bearer {reader}"})[0], 200)
        # API keys: scope messages and access.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_ro = sim.api_keys_create(caller, {"name": "proj-ro", "can_read_status": True,
                                                  "can_manage_projects": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/projects", headers={"X-API-Key": key_ro["key"]})[0], 200)
        self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "K"},
                                  headers={"X-API-Key": key_ro["key"]})[:2],
                         (403, {"detail": "API key does not have 'can_manage_projects' permission"}))
        st, key_rw = sim.api_keys_create(caller, {"name": "proj-rw", "can_read_status": True,
                                                  "can_manage_projects": True})
        self.assertEqual(st, 201)
        st, key_proj, _ = self.req("POST", "/api/v1/projects", payload={"name": "ApiProj"},
                                   headers={"X-API-Key": key_rw["key"]})
        self.assertEqual(st, 200, key_proj)
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{key_proj['id']}", payload={"priority": "low"},
                                  headers={"X-API-Key": key_rw["key"]})[1]["priority"], "low")
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{key_proj['id']}",
                                  headers={"X-API-Key": key_rw["key"]})[0], 200)

        # Archive preview scoping in list (quick stats stay unscoped).
        archives = {}
        for idx in range(7):
            aid = self.add_archive(pid, f"a{idx}", quantity=1, created_by=admin_id,
                                   created_at=f"2026-01-0{idx + 1} 10:00:00")
            self.add_log(aid, "completed", duration=60)
            archives[f"admin{idx}"] = aid
        aid_owner = self.add_archive(pid, "own1", quantity=1, created_by=owner_id,
                                     created_at="2026-02-01 10:00:00")
        self.add_log(aid_owner, "completed", duration=60)
        aid_owner2 = self.add_archive(pid, "own2", quantity=2, created_by=owner_id,
                                      created_at="2026-02-02 10:00:00")
        self.add_log(aid_owner2, "completed", duration=60)

        st, rows_reader, _ = self.req("GET", "/api/v1/projects",
                                      headers={"Authorization": f"Bearer {reader}"})
        row = next(r for r in rows_reader if r["id"] == pid)
        self.assertEqual(row["archives"], [])
        self.assertEqual(row["archive_count"], 9)  # 7 admin + 2 owner log runs, unscoped
        self.assertEqual(row["completed_count"], 10)
        st, rows_owner, _ = self.req("GET", "/api/v1/projects",
                                     headers={"Authorization": f"Bearer {owner}"})
        row_owner = next(r for r in rows_owner if r["id"] == pid)
        self.assertEqual([a["print_name"] for a in row_owner["archives"]], ["own2", "own1"])
        self.assertEqual(row_owner["archive_count"], 9)
        st, rows_arch, _ = self.req("GET", "/api/v1/projects",
                                    headers={"Authorization": f"Bearer {archiver}"})
        row_arch = next(r for r in rows_arch if r["id"] == pid)
        # admin-only archives are visible to read_all; limit 6 newest overall.
        self.assertEqual(len(row_arch["archives"]), 6)
        self.assertEqual(row_arch["archives"][0]["print_name"], "own2")
        self.assertTrue(all(a["id"] in set(archives.values()) | {aid_owner, aid_owner2}
                            for a in row_arch["archives"]))
        # A JWT without projects:create still cannot create; archiver has no create.
        self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "Nope"},
                                  headers={"Authorization": f"Bearer {archiver}"})[0], 403)

        # SD missing -> 503 before doing anything (bodyless for early gate).
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/projects")[:2], (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{pid}")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("POST", "/api/v1/projects", payload={"name": "X"})[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}", payload={"name": "X"})[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{pid}")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
