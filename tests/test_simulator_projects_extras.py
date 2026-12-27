"""Tests for Phase-2c project extras: templates, BOM endpoints, archive/queue
link endpoints, cover image upload/serve/delete and row-permission scoping."""
from __future__ import annotations
import json
import re
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http, multipart, PNG  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class ProjectsExtrasTestCase(unittest.TestCase):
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

    def make_project(self, name: str = "P", **extra):
        st, body, _ = self.req("POST", "/api/v1/projects", payload={"name": name, **extra})
        self.assertEqual(st, 200, body)
        return body

    def add_archive(self, name: str, created_by: int | None = None, project_id: int | None = None,
                    deleted: bool = False) -> int:
        aid = self.sql(
            "INSERT INTO print_archives (project_id, filename, file_path, print_name, quantity, status, "
            "created_by_id) VALUES (?, ?, ?, ?, 1, 'completed', ?)",
            (project_id, f"{name}.3mf", f"archives/{name}.3mf", name, created_by))
        if deleted:
            self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (aid,))
        return aid

    def add_queue(self, position: int, created_by: int | None = None, project_id: int | None = None) -> int:
        return self.sql(
            "INSERT INTO print_queue (project_id, status, position, created_by_id) VALUES (?, 'pending', ?, ?)",
            (project_id, position, created_by))

    # -- templates -------------------------------------------------------------

    def test_templates_create_from_and_template_copies(self) -> None:
        src = self.make_project("Frame", description="desc", color="#123456", target_count=3,
                                target_parts_count=7, target_sets=2, notes="n", tags="a,b",
                                due_date="2026-05-06T07:08:09", priority="high", budget=50.0,
                                url="https://example.com/frame")
        _, src_patched, _ = self.req("PATCH", f"/api/v1/projects/{src['id']}", payload={"status": "completed"})
        self.assertEqual(src_patched["status"], "completed")
        parent = self.make_project("Parent")
        _, src_patched, _ = self.req("PATCH", f"/api/v1/projects/{src['id']}", payload={"parent_id": parent["id"]})
        self.assertEqual(src_patched["parent_id"], parent["id"])
        arch = self.add_archive("bomref", project_id=src["id"])
        st, b1, _ = self.req("POST", f"/api/v1/projects/{src['id']}/bom", payload={
            "name": "Screw", "quantity_needed": 4, "unit_price": 0.5, "sourcing_url": "https://buy",
            "archive_id": arch, "stl_filename": "part.stl", "remarks": "M3"})
        self.assertEqual(st, 200, b1)
        st, b2, _ = self.req("POST", f"/api/v1/projects/{src['id']}/bom", payload={"name": "Nut"})
        self.assertEqual(st, 200, b2)
        self.req("PATCH", f"/api/v1/projects/{src['id']}/bom/{b1['id']}", payload={"quantity_acquired": 4})
        src_full = self.req("GET", f"/api/v1/projects/{src['id']}")[1]
        self.assertEqual((src_full["stats"]["bom_total_items"], src_full["stats"]["bom_completed_items"],
                          src_full["stats"]["bom_cost"]), (2, 1, 2.0))

        # create-template copies settings + BOM, resets acquired/archive/parent/due_date/status/cover.
        st, tpl, _ = self.req("POST", f"/api/v1/projects/{src['id']}/create-template")
        self.assertEqual(st, 200, tpl)
        self.assertEqual(tpl["name"], "Frame (Template)")
        self.assertEqual((tpl["is_template"], tpl["template_source_id"], tpl["status"]), (True, src["id"], "active"))
        self.assertEqual((tpl["description"], tpl["color"], tpl["target_count"], tpl["target_parts_count"],
                          tpl["target_sets"], tpl["notes"], tpl["tags"], tpl["priority"], tpl["budget"],
                          tpl["url"]),
                         ("desc", "#123456", 3, 7, 2, "n", "a,b", "high", 50.0,
                          "https://example.com/frame"))
        self.assertEqual((tpl["due_date"], tpl["parent_id"], tpl["parent_name"], tpl["cover_image_filename"]),
                         (None, None, None, None))
        self.assertEqual((tpl["stats"]["bom_total_items"], tpl["stats"]["bom_completed_items"],
                          tpl["stats"]["bom_cost"]), (2, 0, 2.0))
        st, tpl_bom, _ = self.req("GET", f"/api/v1/projects/{tpl['id']}/bom")
        self.assertEqual(st, 200)
        self.assertEqual([(i["name"], i["quantity_acquired"], i["archive_id"], i["archive_name"],
                           i["quantity_needed"], i["unit_price"], i["sourcing_url"], i["stl_filename"],
                           i["remarks"]) for i in tpl_bom],
                         [("Screw", 0, None, None, 4, 0.5, "https://buy", "part.stl", "M3"),
                          ("Nut", 0, None, None, 1, None, None, None, None)])
        # Template archive_count in /templates counts live archive rows.
        self.add_archive("tplarch", project_id=tpl["id"])
        self.add_archive("tpldead", project_id=tpl["id"], deleted=True)
        st, templates, _ = self.req("GET", "/api/v1/projects/templates")
        self.assertEqual(st, 200)
        self.assertEqual(len(templates), 1)
        tr = templates[0]
        self.assertEqual((tr["id"], tr["name"], tr["archive_count"], tr["queue_count"], tr["progress_percent"],
                          tr["archives"], tr["parent_id"], tr["child_count"]),
                         (tpl["id"], "Frame (Template)", 1, 0, None, [], None, 0))
        self.assertEqual((tr["budget"], tr["tags"], tr["due_date"], tr["priority"], tr["url"]),
                         (50.0, "a,b", None, "high", "https://example.com/frame"))

        # from-template default name strips " (Template)"; copies BOM reset acquired/archive.
        st, copy, _ = self.req("POST", f"/api/v1/projects/from-template/{tpl['id']}")
        self.assertEqual(st, 200, copy)
        self.assertEqual((copy["name"], copy["is_template"], copy["template_source_id"], copy["status"],
                          copy["due_date"], copy["budget"], copy["url"]),
                         ("Frame", False, tpl["id"], "active", None, 50.0, "https://example.com/frame"))
        self.assertEqual((copy["stats"]["bom_total_items"], copy["stats"]["bom_cost"]), (2, 2.0))
        st, copy_bom, _ = self.req("GET", f"/api/v1/projects/{copy['id']}/bom")
        self.assertEqual([(i["name"], i["quantity_acquired"], i["archive_id"]) for i in copy_bom],
                         [("Screw", 0, None), ("Nut", 0, None)])
        st, custom, _ = self.req("POST", f"/api/v1/projects/from-template/{tpl['id']}?name=My%20Build")
        self.assertEqual((st, custom["name"]), (200, "My Build"))
        st, empty_name, _ = self.req("POST", f"/api/v1/projects/from-template/{tpl['id']}?name=")
        self.assertEqual((st, empty_name["name"]), (200, "Frame"))

        # Second template sorts by name.
        _, tpl2, _ = self.req("POST", f"/api/v1/projects/{parent['id']}/create-template")
        st, templates, _ = self.req("GET", "/api/v1/projects/templates")
        self.assertEqual([t["name"] for t in templates], ["Frame (Template)", "Parent (Template)"])

        self.assertEqual(self.req("POST", "/api/v1/projects/from-template/9999")[:2],
                         (404, {"detail": "Template not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/projects/from-template/{src['id']}")[:2],
                         (400, {"detail": "Project is not a template"}))
        self.assertEqual(self.req("POST", "/api/v1/projects/9999/create-template")[:2],
                         (404, {"detail": "Project not found"}))

    # -- BOM -------------------------------------------------------------------

    def test_bom_crud_validation_and_archive_visibility(self) -> None:
        p = self.make_project("BomProj")
        st, rows, _ = self.req("GET", f"/api/v1/projects/{p['id']}/bom")
        self.assertEqual((st, rows), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/bom")[:2],
                         (404, {"detail": "Project not found"}))
        arch = self.add_archive("Ref")
        dead = self.add_archive("Dead", deleted=True)
        st, b1, _ = self.req("POST", f"/api/v1/projects/{p['id']}/bom", payload={"name": "Screw"})
        self.assertEqual(st, 200, b1)
        self.assertEqual((b1["project_id"], b1["quantity_needed"], b1["quantity_acquired"], b1["unit_price"],
                          b1["sourcing_url"], b1["archive_id"], b1["archive_name"], b1["stl_filename"],
                          b1["remarks"], b1["sort_order"], b1["is_complete"]),
                         (p["id"], 1, 0, None, None, None, None, None, None, 1, False))
        st, b2, _ = self.req("POST", f"/api/v1/projects/{p['id']}/bom", payload={
            "name": "Bolt", "quantity_needed": 4, "unit_price": 0.5, "sourcing_url": "https://buy/bolt",
            "archive_id": arch, "stl_filename": "bolt.stl", "remarks": "M4"})
        self.assertEqual(st, 200, b2)
        self.assertEqual((b2["archive_id"], b2["archive_name"], b2["sort_order"], b2["unit_price"]),
                         (arch, "Ref", 2, 0.5))
        st, zero, _ = self.req("POST", f"/api/v1/projects/{p['id']}/bom", payload={"name": "Zero", "archive_id": 0})
        self.assertEqual((st, zero["archive_id"], zero["sort_order"]), (200, None, 3))

        for bad in ({"quantity_needed": 1}, {"name": 1}, {"name": "X", "quantity_needed": "1"},
                    {"name": "X", "quantity_needed": True}, {"name": "X", "unit_price": "1"},
                    {"name": "X", "archive_id": "1"}, {"name": "X", "sourcing_url": 5},
                    {"name": "X", "stl_filename": []}, {"name": "X", "remarks": 1}):
            self.assertEqual(self.req("POST", f"/api/v1/projects/{p['id']}/bom", payload=bad)[:2],
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", f"/api/v1/projects/{p['id']}/bom",
                                  payload={"name": "X", "archive_id": 9999})[:2],
                         (400, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/projects/{p['id']}/bom",
                                  payload={"name": "X", "archive_id": dead})[:2],
                         (400, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", "/api/v1/projects/9999/bom", payload={"name": "X"})[:2],
                         (404, {"detail": "Project not found"}))

        # PATCH: non-null fields update; null ignored; 0/empty clear.
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{p['id']}/bom/{b2['id']}", payload={
            "name": "Bolt2", "quantity_needed": 5, "quantity_acquired": 5, "unit_price": 0.75,
            "sourcing_url": "", "archive_id": 0, "stl_filename": "", "remarks": ""})
        self.assertEqual(st, 200, patched)
        self.assertEqual((patched["name"], patched["quantity_needed"], patched["quantity_acquired"],
                          patched["unit_price"], patched["sourcing_url"], patched["archive_id"],
                          patched["archive_name"], patched["stl_filename"], patched["remarks"],
                          patched["is_complete"]),
                         ("Bolt2", 5, 5, 0.75, None, None, None, None, None, True))
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{p['id']}/bom/{b2['id']}", payload={
            "name": None, "quantity_needed": None, "quantity_acquired": None, "unit_price": 0,
            "archive_id": arch})
        self.assertEqual((st, patched["name"], patched["quantity_needed"], patched["quantity_acquired"],
                          patched["unit_price"], patched["archive_id"], patched["archive_name"]),
                         (200, "Bolt2", 5, 5, None, arch, "Ref"))
        st, patched, _ = self.req("PATCH", f"/api/v1/projects/{p['id']}/bom/{b2['id']}", payload={
            "unit_price": 1.25, "sourcing_url": "https://buy2", "stl_filename": "b2.stl", "remarks": "ok"})
        self.assertEqual((st, patched["unit_price"], patched["sourcing_url"], patched["stl_filename"],
                          patched["remarks"]), (200, 1.25, "https://buy2", "b2.stl", "ok"))
        for bad in ({"name": 5}, {"quantity_needed": "1"}, {"quantity_acquired": True},
                    {"unit_price": "2"}, {"archive_id": "1"}, {"sourcing_url": 1}):
            self.assertEqual(self.req("PATCH", f"/api/v1/projects/{p['id']}/bom/{b2['id']}",
                                      payload=bad)[:2],
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{p['id']}/bom/{b2['id']}",
                                  payload={"archive_id": dead})[:2],
                         (400, {"detail": "Archive not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{p['id']}/bom/9999",
                                  payload={"name": "x"})[:2],
                         (404, {"detail": "BOM item not found"}))
        other = self.make_project("Other")
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{other['id']}/bom/{b2['id']}",
                                  payload={"name": "x"})[:2],
                         (404, {"detail": "BOM item not found"}))

        st, rows, _ = self.req("GET", f"/api/v1/projects/{p['id']}/bom")
        self.assertEqual([r["name"] for r in rows], ["Screw", "Bolt2", "Zero"])
        # DELETE scoped to project.
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{other['id']}/bom/{b1['id']}")[:2],
                         (404, {"detail": "BOM item not found"}))
        st, resp, _ = self.req("DELETE", f"/api/v1/projects/{p['id']}/bom/{b1['id']}")
        self.assertEqual((st, resp), (200, {"status": "success", "message": "BOM item deleted"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{p['id']}/bom/{b1['id']}")[:2],
                         (404, {"detail": "BOM item not found"}))
        self.assertEqual([r["name"] for r in self.req("GET", f"/api/v1/projects/{p['id']}/bom")[1]],
                         ["Bolt2", "Zero"])

        # Auth: archive link visibility is owner-scoped; hidden archives read as missing.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        owner, owner_id = self.make_user("owner", ["projects:read", "projects:update",
                                                   "archives:read_own"], "192.168.88.61")
        reader, reader_id = self.make_user("reader", ["projects:read"], "192.168.88.62")
        a_admin = self.add_archive("AdminArch", created_by=admin_id)
        a_owner = self.add_archive("OwnerArch", created_by=owner_id)
        st, proj, _ = self.req("POST", "/api/v1/projects", payload={"name": "AuthBom"},
                               headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual(st, 200, proj)
        pid = proj["id"]
        # Hidden archive cannot be linked by the owner; admin links both.
        self.assertEqual(self.req("POST", f"/api/v1/projects/{pid}/bom",
                                  payload={"name": "No", "archive_id": a_admin},
                                  headers={"Authorization": f"Bearer {owner}"})[:2],
                         (400, {"detail": "Archive not found"}))
        st, item_admin, _ = self.req("POST", f"/api/v1/projects/{pid}/bom",
                                     payload={"name": "Hidden", "archive_id": a_admin},
                                     headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual((st, item_admin["archive_id"], item_admin["archive_name"]),
                         (200, a_admin, "AdminArch"))
        st, item_owner, _ = self.req("POST", f"/api/v1/projects/{pid}/bom",
                                     payload={"name": "Visible", "archive_id": a_owner},
                                     headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual((st, item_owner["archive_id"], item_owner["archive_name"]),
                         (200, a_owner, "OwnerArch"))
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{pid}/bom/{item_owner['id']}",
                                  payload={"archive_id": a_admin},
                                  headers={"Authorization": f"Bearer {owner}"})[:2],
                         (400, {"detail": "Archive not found"}))
        # Owner only sees own archive_name; hidden link id is blanked.
        st, rows_owner, _ = self.req("GET", f"/api/v1/projects/{pid}/bom",
                                     headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual([(r["name"], r["archive_id"], r["archive_name"]) for r in rows_owner],
                         [("Hidden", None, None), ("Visible", a_owner, "OwnerArch")])
        st, rows_reader, _ = self.req("GET", f"/api/v1/projects/{pid}/bom",
                                      headers={"Authorization": f"Bearer {reader}"})
        self.assertEqual([(r["archive_id"], r["archive_name"]) for r in rows_reader],
                         [(None, None), (None, None)])
        st, rows_admin, _ = self.req("GET", f"/api/v1/projects/{pid}/bom",
                                     headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual([(r["archive_id"], r["archive_name"]) for r in rows_admin],
                         [(a_admin, "AdminArch"), (a_owner, "OwnerArch")])

    # -- links -----------------------------------------------------------------

    def test_add_remove_archives_queue_and_scoping(self) -> None:
        p = self.make_project("Links")
        pid = p["id"]
        a1 = self.add_archive("A1")
        a2 = self.add_archive("A2")
        q1 = self.add_queue(1)
        q2 = self.add_queue(2)

        # Validation happens before the project existence check.
        for body in ({}, {"archive_ids": "x"}, {"archive_ids": [True]}, {"archive_ids": [1.5]}, {"archive_ids": None}):
            self.assertEqual(self.req("POST", f"/api/v1/projects/{pid}/add-archives", payload=body)[:2],
                             (422, {"detail": "Invalid request"}), body)
            self.assertEqual(self.req("POST", "/api/v1/projects/9999/add-archives", payload=body)[:2],
                             (422, {"detail": "Invalid request"}), body)
        self.assertEqual(self.req("POST", "/api/v1/projects/9999/add-archives",
                                  payload={"archive_ids": [a1]})[:2],
                         (404, {"detail": "Project not found"}))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{pid}/add-archives",
                               payload={"archive_ids": [a1, a2, a2, 9999]})
        self.assertEqual((st, resp), (200, {"message": "Added 2 archives to project", "count": 2}))
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT project_id FROM print_archives WHERE id = ?", (a1,)).fetchone()[0], pid)
            self.assertEqual(con.execute("SELECT project_id FROM print_archives WHERE id = ?", (a2,)).fetchone()[0], pid)
        finally:
            con.close()
        # remove-archives only touches rows currently in this project; no project-exists check.
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{pid}")[0], 200)  # unlink first via project delete
        st, resp, _ = self.req("POST", f"/api/v1/projects/{pid}/add-archives",
                               payload={"archive_ids": [a1]})
        self.assertEqual(st, 404)
        # Recreate project with same id? Use a second project instead.
        p2 = self.make_project("Links2")
        pid2 = p2["id"]
        st, resp, _ = self.req("POST", f"/api/v1/projects/{pid2}/add-archives", payload={"archive_ids": [a1, a2]})
        self.assertEqual((st, resp["count"]), (200, 2))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{pid2}/remove-archives",
                               payload={"archive_ids": [a1, 9999]})
        self.assertEqual((st, resp), (200, {"message": "Removed 1 archives from project", "count": 1}))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{pid2}/remove-archives",
                               payload={"archive_ids": [a1]})
        self.assertEqual((st, resp), (200, {"message": "Removed 0 archives from project", "count": 0}))
        st, resp, _ = self.req("POST", "/api/v1/projects/9999/remove-archives",
                               payload={"archive_ids": [a1]})
        self.assertEqual((st, resp), (200, {"message": "Removed 0 archives from project", "count": 0}))
        for body in ({}, {"archive_ids": "x"}, {"archive_ids": ["1"]}):
            self.assertEqual(self.req("POST", f"/api/v1/projects/{pid2}/remove-archives",
                                      payload=body)[:2], (422, {"detail": "Invalid request"}))

        # add-queue.
        for body in ({}, {"queue_item_ids": "x"}, {"queue_item_ids": [True]}):
            self.assertEqual(self.req("POST", f"/api/v1/projects/{pid2}/add-queue", payload=body)[:2],
                             (422, {"detail": "Invalid request"}), body)
        self.assertEqual(self.req("POST", "/api/v1/projects/9999/add-queue",
                                  payload={"queue_item_ids": [q1]})[:2],
                         (404, {"detail": "Project not found"}))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{pid2}/add-queue",
                               payload={"queue_item_ids": [q1, q2, q1, 9999]})
        self.assertEqual((st, resp), (200, {"message": "Added 2 queue items to project", "count": 2}))
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT project_id FROM print_queue WHERE id = ?", (q1,)).fetchone()[0], pid2)
            self.assertEqual(con.execute("SELECT project_id FROM print_queue WHERE id = ?", (q2,)).fetchone()[0], pid2)
        finally:
            con.close()

        # Auth ownership scoping for editable rows (owner-based, also for API keys).
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        owner, owner_id = self.make_user("owner", ["projects:read", "projects:update",
                                                   "archives:update_own", "queue:update_own"], "192.168.88.61")
        nobody, nobody_id = self.make_user("nobody", ["projects:read", "projects:update"], "192.168.88.62")
        st, proj, _ = self.req("POST", "/api/v1/projects", payload={"name": "Scoped"},
                               headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual(st, 200, proj)
        spid = proj["id"]
        oa = self.add_archive("OwnA", created_by=owner_id)
        aa = self.add_archive("AdminA", created_by=admin_id)
        oq = self.add_queue(10, created_by=owner_id)
        aq = self.add_queue(11, created_by=admin_id)
        st, resp, _ = self.req("POST", f"/api/v1/projects/{spid}/add-archives",
                               payload={"archive_ids": [oa, aa]},
                               headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual((st, resp["count"]), (200, 1))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{spid}/add-archives",
                               payload={"archive_ids": [oa, aa]},
                               headers={"Authorization": f"Bearer {nobody}"})
        self.assertEqual((st, resp["count"]), (200, 0))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{spid}/add-queue",
                               payload={"queue_item_ids": [oq, aq]},
                               headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual((st, resp["count"]), (200, 1))
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT project_id FROM print_archives WHERE id = ?", (oa,)).fetchone()[0], spid)
            self.assertIsNone(con.execute("SELECT project_id FROM print_archives WHERE id = ?", (aa,)).fetchone()[0])
            self.assertEqual(con.execute("SELECT project_id FROM print_queue WHERE id = ?", (oq,)).fetchone()[0], spid)
            self.assertIsNone(con.execute("SELECT project_id FROM print_queue WHERE id = ?", (aq,)).fetchone()[0])
        finally:
            con.close()
        # API key acts with its owner's (admin) row rights regardless of its own archive/queue scopes.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key = sim.api_keys_create(caller, {"name": "proj-link", "can_manage_projects": True,
                                               "can_manage_archives": False, "can_queue": False})
        self.assertEqual(st, 201)
        st, resp, _ = self.req("POST", f"/api/v1/projects/{spid}/add-archives",
                               payload={"archive_ids": [aa]}, headers={"X-API-Key": key["key"]})
        self.assertEqual((st, resp["count"]), (200, 1))
        st, resp, _ = self.req("POST", f"/api/v1/projects/{spid}/add-queue",
                               payload={"queue_item_ids": [aq]}, headers={"X-API-Key": key["key"]})
        self.assertEqual((st, resp["count"]), (200, 1))

    # -- cover image -----------------------------------------------------------

    def test_cover_image_upload_serve_delete_and_auth(self) -> None:
        p = self.make_project("CoverProj")
        pid = p["id"]
        self.assertEqual(self.req("GET", f"/api/v1/projects/{pid}/cover-image")[:2],
                         (404, {"detail": "No cover image set"}))
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/cover-image")[:2],
                         (404, {"detail": "Project not found"}))
        body, ctype = multipart("Cover.PNG", PNG)
        st, up, rh = self.req("POST", f"/api/v1/projects/{pid}/cover-image", raw=body, ctype=ctype)
        self.assertEqual(st, 200, up)
        self.assertEqual(up["status"], "success")
        self.assertRegex(up["filename"], r"^cover_[0-9a-f]{32}\.png$")
        self.assertEqual(up["size"], len(PNG))
        folder = self.tmp / "projects" / str(pid) / "attachments"
        self.assertTrue((folder / up["filename"]).is_file())
        st, info, _ = self.req("GET", f"/api/v1/projects/{pid}")
        self.assertEqual((st, info["cover_image_filename"]), (200, up["filename"]))
        st, data, rh = self.req("GET", f"/api/v1/projects/{pid}/cover-image")
        self.assertEqual((st, data, rh["content-type"]), (200, PNG, "image/png"))

        # Replace: old file removed, new extension/content served.
        jpg = b"\xff\xd8\xff\xe0FAKEJPEG"
        body, ctype = multipart("new.JPG", jpg)
        st, up2, _ = self.req("POST", f"/api/v1/projects/{pid}/cover-image", raw=body, ctype=ctype)
        self.assertEqual(st, 200, up2)
        self.assertRegex(up2["filename"], r"^cover_[0-9a-f]{32}\.jpg$")
        self.assertFalse((folder / up["filename"]).exists())
        self.assertTrue((folder / up2["filename"]).is_file())
        st, data2, rh = self.req("GET", f"/api/v1/projects/{pid}/cover-image")
        self.assertEqual((st, data2, rh["content-type"]), (200, jpg, "image/jpeg"))

        # Validation and errors.
        for fname in ("bad.svg", "bad.txt", "noext"):
            body, ctype = multipart(fname, b"x")
            self.assertEqual(self.req("POST", f"/api/v1/projects/{pid}/cover-image", raw=body, ctype=ctype)[:2],
                             (400, {"detail": "Cover image must be one of ['.gif', '.jpeg', '.jpg', '.png', '.webp']"}))
        self.assertEqual(self.req("POST", f"/api/v1/projects/{pid}/cover-image", raw=b"",
                                  ctype="multipart/form-data; boundary=x")[:2],
                         (400, {"detail": "Invalid request body"}))
        body, ctype = multipart("c.png", PNG)
        self.assertEqual(self.req("POST", "/api/v1/projects/9999/cover-image", raw=body, ctype=ctype)[:2],
                         (404, {"detail": "Project not found"}))

        # Missing file on disk clears the dangling reference.
        (folder / up2["filename"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/projects/{pid}/cover-image")[:2],
                         (404, {"detail": "Cover image file not found"}))
        self.assertIsNone(self.req("GET", f"/api/v1/projects/{pid}")[1]["cover_image_filename"])
        self.assertEqual(self.req("GET", f"/api/v1/projects/{pid}/cover-image")[:2],
                         (404, {"detail": "No cover image set"}))

        # Delete clears existing; deleting when none still succeeds.
        body, ctype = multipart("again.webp", b"RIFFWEBP")
        st, up3, _ = self.req("POST", f"/api/v1/projects/{pid}/cover-image", raw=body, ctype=ctype)
        self.assertEqual(st, 200, up3)
        self.assertTrue((folder / up3["filename"]).is_file())
        st, resp, _ = self.req("DELETE", f"/api/v1/projects/{pid}/cover-image")
        self.assertEqual((st, resp), (200, {"status": "success"}))
        self.assertFalse((folder / up3["filename"]).exists())
        self.assertIsNone(self.req("GET", f"/api/v1/projects/{pid}")[1]["cover_image_filename"])
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{pid}/cover-image")[:2],
                         (200, {"status": "success"}))
        self.assertEqual(self.req("DELETE", "/api/v1/projects/9999/cover-image")[:2],
                         (404, {"detail": "Project not found"}))

        # Auth: header and media-token gates; upload/delete require projects:update.
        body, ctype = multipart("auth.png", PNG)
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        reader, _ = self.make_user("reader", ["projects:read"], "192.168.88.61")
        writer, _ = self.make_user("writer", ["projects:update"], "192.168.88.62")
        nobody, _ = self.make_user("nobody", ["printers:read"], "192.168.88.63")
        st, proj, _ = self.req("POST", "/api/v1/projects", payload={"name": "AuthCover"},
                               headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual(st, 200, proj)
        apid = proj["id"]
        self.assertEqual(self.req("POST", f"/api/v1/projects/{apid}/cover-image", raw=body, ctype=ctype)[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", f"/api/v1/projects/{apid}/cover-image", raw=body, ctype=ctype,
                                  headers={"Authorization": f"Bearer {reader}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:update"}))
        st, up, _ = self.req("POST", f"/api/v1/projects/{apid}/cover-image", raw=body, ctype=ctype,
                             headers={"Authorization": f"Bearer {writer}"})
        self.assertEqual(st, 200, up)
        self.assertEqual(self.req("GET", f"/api/v1/projects/{apid}/cover-image")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{apid}/cover-image",
                                  headers={"Authorization": f"Bearer {nobody}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:read"}))
        st, data, rh = self.req("GET", f"/api/v1/projects/{apid}/cover-image",
                                headers={"Authorization": f"Bearer {reader}"})
        self.assertEqual((st, data, rh["content-type"]), (200, PNG, "image/png"))
        # Media token path.
        st, tok, _ = self.req("POST", "/api/v1/auth/media-token", raw=b"",
                              headers={"Authorization": f"Bearer {reader}"})
        self.assertEqual(st, 200, tok)
        st, data, _ = self.req("GET", f"/api/v1/projects/{apid}/cover-image?token={tok['token']}")
        self.assertEqual((st, data), (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{apid}/cover-image?token=bad")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from "
                                          "POST /api/v1/auth/media-token"}))
        st, tok_nobody, _ = self.req("POST", "/api/v1/auth/media-token", raw=b"",
                                     headers={"Authorization": f"Bearer {nobody}"})
        self.assertEqual(st, 200, tok_nobody)
        self.assertEqual(self.req("GET", f"/api/v1/projects/{apid}/cover-image?token={tok_nobody['token']}")[:2],
                         (403, {"detail": "Missing required permissions: projects:read"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{apid}/cover-image",
                                  headers={"Authorization": f"Bearer {reader}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:update"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/projects/{apid}/cover-image",
                                  headers={"Authorization": f"Bearer {writer}"})[:2],
                         (200, {"status": "success"}))


if __name__ == "__main__":
    unittest.main()
