"""Tests for Phase-2c project export/import (JSON + ZIP, linked folders/files,
path safety, schema validation, auth scoping)."""
from __future__ import annotations
import io
import json
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http, multipart, PNG  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class ProjectsExportImportTestCase(unittest.TestCase):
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

    def add_lib_file(self, folder_id: int, filename: str, content: bytes, *, created_by: int | None = None,
                     file_type: str = "3mf", thumb: bytes | None = None, deleted: bool = False,
                     notes: str | None = None) -> tuple[int, str, str | None]:
        rel = f"library/library_{time.time_ns()}_{len(filename)}.3mf"
        (self.tmp / rel).parent.mkdir(parents=True, exist_ok=True)
        (self.tmp / rel).write_bytes(content)
        thumb_rel = None
        if thumb is not None:
            thumb_rel = f"library/library_{time.time_ns()}_{len(filename)}.png"
            (self.tmp / thumb_rel).write_bytes(thumb)
        fid = self.sql(
            "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, "
            "thumbnail_path, notes, created_by_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
            (folder_id, filename, rel, file_type, len(content), thumb_rel, notes, created_by))
        if deleted:
            self.sql("UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (fid,))
        return fid, rel, thumb_rel

    def make_project(self, **extra) -> dict:
        st, body, _ = self.req("POST", "/api/v1/projects", payload={"name": "Frame Build", **extra})
        self.assertEqual(st, 200, body)
        return body

    def add_bom(self, project_id: int, **fields) -> dict:
        st, body, _ = self.req("POST", f"/api/v1/projects/{project_id}/bom", payload=fields)
        self.assertEqual(st, 200, body)
        return body

    def upload_import(self, filename: str | None, content: bytes, headers: dict[str, str] | None = None,
                      path: str = "/api/v1/projects/import/file"):
        body, ctype = multipart(filename or "", content)
        return self.req("POST", path, raw=body, ctype=ctype, headers=headers)[:2]

    def test_export_json_and_zip_with_scoping(self) -> None:
        p = self.make_project(description="desc", color="#abcdef", target_count=3, target_parts_count=4,
                              target_sets=2, notes="notes", tags="t1,t2",
                              due_date="2026-06-07T08:09:10", priority="high", budget=99.5,
                              url="https://example.com/ignored")
        self.assertEqual(self.req("PATCH", f"/api/v1/projects/{p['id']}",
                                  payload={"status": "completed"})[0], 200)
        pid = p["id"]
        a1 = self.add_bom(pid, name="Screw", quantity_needed=4, unit_price=0.5,
                          sourcing_url="https://buy", archive_id=None, stl_filename="s.stl", remarks="m3")
        self.sql("UPDATE project_bom_items SET quantity_acquired = 2 WHERE id = ?", (a1["id"],))
        self.add_bom(pid, name="Nut", quantity_needed=2)
        fid_b = self.sql("INSERT INTO library_folders (name, project_id, shared) VALUES ('Zfolder', ?, 1)", (pid,))
        fid_a = self.sql("INSERT INTO library_folders (name, project_id, shared) VALUES ('Afolder', ?, 1)", (pid,))
        file_a, _, _ = self.add_lib_file(fid_a, "model.3mf", b"3mf-bytes", notes="main", thumb=PNG)
        self.add_lib_file(fid_a, "gone.3mf", b"gone", deleted=True)
        file_b, _, _ = self.add_lib_file(fid_b, "sub/part.stl", b"solid part")

        st, data, _ = self.req("GET", f"/api/v1/projects/{pid}/export?format=json")
        self.assertEqual(st, 200, data)
        self.assertEqual(data, {
            "name": "Frame Build", "description": "desc", "color": "#abcdef", "status": "completed",
            "target_count": 3, "target_parts_count": 4, "target_sets": 2, "notes": "notes",
            "tags": "t1,t2", "due_date": "2026-06-07T08:09:10", "priority": "high", "budget": 99.5,
            "bom_items": [
                {"name": "Screw", "quantity_needed": 4, "quantity_acquired": 2, "unit_price": 0.5,
                 "sourcing_url": "https://buy", "stl_filename": "s.stl", "remarks": "m3"},
                {"name": "Nut", "quantity_needed": 2, "quantity_acquired": 0, "unit_price": None,
                 "sourcing_url": None, "stl_filename": None, "remarks": None},
            ],
            "linked_folders": [
                {"name": "Afolder", "files": [{"filename": "model.3mf", "file_type": "3mf",
                                                "notes": "main"}]},
                {"name": "Zfolder", "files": [{"filename": "sub/part.stl", "file_type": "3mf",
                                                "notes": None}]},
            ],
        })
        self.assertEqual(self.req("GET", "/api/v1/projects/9999/export?format=json")[:2],
                         (404, {"detail": "Project not found"}))

        # Default zip export.
        st, raw, rh = self.req("GET", f"/api/v1/projects/{pid}/export")
        self.assertEqual((st, rh["content-type"]), (200, "application/zip"))
        disp = rh["content-disposition"]
        self.assertIn('filename="Frame Build_', disp)
        self.assertIn(".zip", disp)
        self.assertIn("filename*=UTF-8''", disp)
        zf = zipfile.ZipFile(io.BytesIO(raw))
        self.assertEqual(set(zf.namelist()), {
            "project.json", "files/Afolder/model.3mf", "files/Afolder/.thumbnails/model.3mf.png",
            "files/Zfolder/sub/part.stl"})
        self.assertEqual(json.loads(zf.read("project.json")), data)
        self.assertEqual(zf.read("files/Afolder/model.3mf"), b"3mf-bytes")
        self.assertEqual(zf.read("files/Afolder/.thumbnails/model.3mf.png"), PNG)
        self.assertEqual(zf.read("files/Zfolder/sub/part.stl"), b"solid part")

        # Auth scoping: read_all sees all, read_own sees own folders/files only, no library perms sees none.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        owner, owner_id = self.make_user("owner", ["projects:read", "library:read_own"], "192.168.88.61")
        allread, _ = self.make_user("allread", ["projects:read", "library:read_all"], "192.168.88.62")
        nomer, _ = self.make_user("nomer", ["projects:read"], "192.168.88.63")
        fid_c = self.sql("INSERT INTO library_folders (name, project_id, shared, created_by_id) "
                         "VALUES ('Cprivate', ?, 0, ?)", (pid, admin_id))
        f_admin, _, _ = self.add_lib_file(fid_a, "admin.3mf", b"adminfile", created_by=admin_id)
        f_owner, _, _ = self.add_lib_file(fid_a, "owner.3mf", b"ownerfile", created_by=owner_id)
        self.add_lib_file(fid_c, "secret.3mf", b"secret", created_by=admin_id)

        st, d_all, _ = self.req("GET", f"/api/v1/projects/{pid}/export?format=json",
                                headers={"Authorization": f"Bearer {allread}"})
        self.assertEqual(st, 200)
        self.assertEqual([f["name"] for f in d_all["linked_folders"]], ["Afolder", "Cprivate", "Zfolder"])
        a_files = next(f for f in d_all["linked_folders"] if f["name"] == "Afolder")["files"]
        self.assertEqual([x["filename"] for x in a_files], ["admin.3mf", "model.3mf", "owner.3mf"])
        st, d_own, _ = self.req("GET", f"/api/v1/projects/{pid}/export?format=json",
                                headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual(st, 200)
        self.assertEqual([f["name"] for f in d_own["linked_folders"]], ["Afolder", "Zfolder"])
        own_files = next(f for f in d_own["linked_folders"] if f["name"] == "Afolder")["files"]
        # Afolder visible via the owner's own file; only owner-created files are exported.
        self.assertEqual([x["filename"] for x in own_files], ["owner.3mf"])
        z_own = next(f for f in d_own["linked_folders"] if f["name"] == "Zfolder")["files"]
        self.assertEqual(z_own, [])  # shared folder visible, no own files in it
        st, raw_own, _ = self.req("GET", f"/api/v1/projects/{pid}/export",
                                  headers={"Authorization": f"Bearer {owner}"})
        self.assertEqual(st, 200)
        names = set(zipfile.ZipFile(io.BytesIO(raw_own)).namelist())
        self.assertEqual(names, {"project.json", "files/Afolder/owner.3mf"})
        st, d_none, _ = self.req("GET", f"/api/v1/projects/{pid}/export?format=json",
                                 headers={"Authorization": f"Bearer {nomer}"})
        self.assertEqual((st, d_none["linked_folders"]), (200, []))
        self.assertEqual(self.req("GET", f"/api/v1/projects/{pid}/export")[:2],
                         (401, {"detail": "Authentication required"}))

    def test_import_json_validation_and_folder_linking(self) -> None:
        payload = {
            "name": "Imported", "description": "d", "color": "#111", "status": "completed",
            "target_count": 2, "target_parts_count": 3, "target_sets": 4, "notes": "n", "tags": "x,y",
            "due_date": "2027-02-03T04:05:06", "priority": "urgent", "budget": 12.5,
            "bom_items": [{"name": "A", "quantity_needed": 2, "quantity_acquired": 1, "unit_price": 1.5,
                           "sourcing_url": None, "stl_filename": "a.stl", "remarks": None}],
            "linked_folders": [{"name": "SharedFolder"}, {"name": "NewFolder"}, {"name": ""}],
        }
        old_folder = self.sql("INSERT INTO library_folders (name, shared, created_by_id) VALUES ('SharedFolder', 0, NULL)")
        st, proj, _ = self.req("POST", "/api/v1/projects/import", payload=payload)
        self.assertEqual(st, 200, proj)
        self.assertEqual((proj["name"], proj["description"], proj["color"], proj["status"],
                          proj["target_count"], proj["target_parts_count"], proj["target_sets"],
                          proj["notes"], proj["tags"], proj["due_date"], proj["priority"],
                          proj["budget"]),
                         ("Imported", "d", "#111", "completed", 2, 3, 4, "n", "x,y",
                          "2027-02-03T04:05:06", "urgent", 12.5))
        self.assertEqual((proj["stats"]["bom_total_items"], proj["stats"]["bom_completed_items"],
                          proj["stats"]["bom_cost"]), (1, 0, 3.0))
        st, bom, _ = self.req("GET", f"/api/v1/projects/{proj['id']}/bom")
        self.assertEqual([(i["name"], i["quantity_needed"], i["quantity_acquired"], i["unit_price"],
                           i["stl_filename"], i["sort_order"]) for i in bom],
                         [("A", 2, 1, 1.5, "a.stl", 0)])
        con = sim.db_connect()
        try:
            rows = con.execute("SELECT id, name, project_id, shared FROM library_folders ORDER BY id").fetchall()
            by_name = {r["name"]: r for r in rows}
            self.assertEqual(by_name["SharedFolder"]["project_id"], proj["id"])
            self.assertEqual(by_name["SharedFolder"]["shared"], 0)  # reused unchanged
            self.assertEqual(by_name["NewFolder"]["project_id"], proj["id"])
            self.assertEqual(by_name["NewFolder"]["shared"], 1)  # created shared
        finally:
            con.close()
        # Invalid status/priority strings fall back to active/normal.
        st, fallback, _ = self.req("POST", "/api/v1/projects/import",
                                   payload={"name": "Fallback", "status": "weird", "priority": "weird"})
        self.assertEqual((st, fallback["status"], fallback["priority"]), (200, "active", "normal"))
        # Validation errors.
        for bad in ({}, {"name": 5}, {"name": "X", "status": None}, {"name": "X", "priority": 5},
                    {"name": "X", "target_count": "1"}, {"name": "X", "budget": "5"},
                    {"name": "X", "due_date": "bad"}, {"name": "X", "bom_items": "x"},
                    {"name": "X", "bom_items": [{"name": "A"}]},
                    {"name": "X", "linked_folders": "x"},
                    {"name": "X", "linked_folders": [{"name": 5}]}):
            self.assertEqual(self.req("POST", "/api/v1/projects/import", payload=bad)[:2],
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/projects/import", raw=b"", ctype="application/json")[:2],
                         (400, {"detail": "Invalid request body"}))
        # Path traversal rejected.
        for evil in ("/etc/passwd", "../escape", "a/../../escape", "\\abs"):
            self.assertEqual(self.req("POST", "/api/v1/projects/import",
                                      payload={"name": "Evil", "linked_folders": [{"name": evil}]})[:2],
                             (400, {"detail": "Invalid path in upload"}), evil)
        # Auth: own-only import cannot reuse an existing folder; creates a shared new one.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        user, user_id = self.make_user("importer", ["projects:create"], "192.168.88.61")
        st, proj2, _ = self.req("POST", "/api/v1/projects/import",
                                payload={"name": "AuthImport", "linked_folders": [{"name": "SharedFolder"}]},
                                headers={"Authorization": f"Bearer {user}"})
        self.assertEqual(st, 200, proj2)
        con = sim.db_connect()
        try:
            sf = con.execute("SELECT project_id FROM library_folders WHERE id = ?", (old_folder,)).fetchone()
            self.assertEqual(sf["project_id"], proj["id"])  # untouched
            new_f = con.execute(
                "SELECT project_id, created_by_id, shared FROM library_folders "
                "WHERE name = 'SharedFolder' AND id <> ?", (old_folder,)).fetchone()
            self.assertEqual((new_f["project_id"], new_f["created_by_id"], new_f["shared"]),
                             (proj2["id"], user_id, 1))
        finally:
            con.close()
        # Admin with library:update_all reuses existing.
        st, proj3, _ = self.req("POST", "/api/v1/projects/import",
                                payload={"name": "AdminImport", "linked_folders": [{"name": "SharedFolder"}]},
                                headers={"Authorization": f"Bearer {admin}"})
        self.assertEqual(st, 200, proj3)
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT project_id FROM library_folders WHERE id = ?",
                                         (old_folder,)).fetchone()["project_id"], proj3["id"])
        finally:
            con.close()

    def test_import_file_json_zip_errors_and_traversal(self) -> None:
        # Build an export zip from a real project incl. nested files and thumbnails.
        p = self.make_project(name="Zip Project", description="zd", due_date="2026-08-09T10:11:12")
        self.add_bom(p["id"], name="Part", quantity_needed=3, unit_price=2.0,
                     sourcing_url="https://s", stl_filename="p.stl", remarks="r")
        folder = self.sql("INSERT INTO library_folders (name, project_id, shared) VALUES ('Root', ?, 1)",
                          (p["id"],))
        self.add_lib_file(folder, "model.3mf", b"dummy", thumb=PNG, notes="note")
        gcode_3mf = b"PK\x03\x04gcode"
        # A 3MF with gcode member would classify gcode.3mf only if actual zip; use plain .gcode file.
        self.add_lib_file(folder, "sub/print.gcode", b"G1 X0\n", file_type="gcode")
        st, zip_bytes, rh = self.req("GET", f"/api/v1/projects/{p['id']}/export")
        self.assertEqual(st, 200)
        self.assertEqual(rh["content-type"], "application/zip")
        st, exported_json, _ = self.req("GET", f"/api/v1/projects/{p['id']}/export?format=json")
        self.assertEqual(st, 200)
        self.assertEqual(exported_json["due_date"], "2026-08-09T10:11:12")

        # Import JSON file.
        st, from_json = self.upload_import("proj.json", json.dumps(exported_json).encode())
        self.assertEqual(st, 200, from_json)
        self.assertEqual((from_json["name"], from_json["description"], from_json["due_date"],
                          from_json["stats"]["bom_total_items"], from_json["stats"]["bom_cost"]),
                         ("Zip Project", "zd", "2026-08-09T10:11:12", 1, 6.0))
        # Rename the existing linked folder so ZIP import creates a fresh Root folder.
        self.sql("UPDATE library_folders SET name = 'RootOld' WHERE id = ?", (folder,))
        # Import ZIP file: creates project, BOM, links folder, imports files (thumbnails skipped).
        st, from_zip = self.upload_import("proj.zip", zip_bytes)
        self.assertEqual(st, 200, from_zip)
        self.assertEqual((from_zip["name"], from_zip["stats"]["bom_total_items"], from_zip["stats"]["bom_cost"]),
                         ("Zip Project", 1, 6.0))
        con = sim.db_connect()
        try:
            folders = con.execute("SELECT id, name, project_id, shared FROM library_folders "
                                  "WHERE name = 'Root' ORDER BY id").fetchall()
            self.assertEqual(len(folders), 1)
            new_folder = folders[0]
            self.assertEqual((new_folder["project_id"], new_folder["shared"]), (from_zip["id"], 1))
            files = con.execute(
                "SELECT filename, file_path, file_type, file_size, file_hash, thumbnail_path "
                "FROM library_files WHERE folder_id = ? ORDER BY filename", (new_folder["id"],)).fetchall()
            self.assertEqual([(f["filename"], f["file_type"], f["file_size"], f["file_hash"],
                               f["thumbnail_path"]) for f in files],
                             [("model.3mf", "3mf", 5, None, None),
                              ("sub/print.gcode", "gcode", 6, None, None)])
            self.assertEqual((self.tmp / files[0]["file_path"]).read_bytes(), b"dummy")
            self.assertEqual((self.tmp / files[1]["file_path"]).read_bytes(), b"G1 X0\n")
        finally:
            con.close()

        # Error paths.
        self.assertEqual(self.upload_import("x.txt", b"hello"),
                         (400, {"detail": "File must be .zip or .json"}))
        self.assertEqual(self.upload_import("x.zip", b"not zip"),
                         (400, {"detail": "Invalid ZIP file"}))
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w") as zf:
            zf.writestr("other.txt", "x")
        self.assertEqual(self.upload_import("x.zip", buf.getvalue()),
                         (400, {"detail": "ZIP must contain project.json"}))
        self.assertEqual(self.upload_import("x.json", b"{bad"),
                         (400, {"detail": "Invalid JSON file"}))
        # Traversal inside ZIP entries and linked folder names.
        def evil_zip(folder_name: str, entry_name: str) -> bytes:
            b = io.BytesIO()
            with zipfile.ZipFile(b, "w") as zf:
                zf.writestr("project.json", json.dumps({
                    "name": "EvilZip", "linked_folders": [{"name": folder_name}]}))
                zf.writestr(entry_name, b"evil")
            return b.getvalue()
        self.assertEqual(self.upload_import("e.zip", evil_zip("Safe", "files/Safe/../../escape.txt")),
                         (400, {"detail": "Invalid path in upload"}))
        self.assertEqual(self.upload_import("e.zip", evil_zip("../Evil", "files/../Evil/x.txt")),
                         (400, {"detail": "Invalid path in upload"}))
        self.assertFalse((self.tmp / "escape.txt").exists())
        # Multipart missing field / empty body.
        body, ctype = multipart("x.json", b"{}")
        self.assertEqual(self.req("POST", "/api/v1/projects/import/file", raw=b"", ctype=ctype)[:2],
                         (400, {"detail": "Invalid request body"}))
        # Auth gates.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        reader, _ = self.make_user("reader", ["projects:read"], "192.168.88.61")
        self.assertEqual(self.req("POST", "/api/v1/projects/import/file", raw=b"",
                                  ctype="multipart/form-data; boundary=x")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", "/api/v1/projects/import/file", raw=b"",
                                  ctype="multipart/form-data; boundary=x",
                                  headers={"Authorization": f"Bearer {reader}"})[:2],
                         (403, {"detail": "Missing required permissions: projects:create"}))


if __name__ == "__main__":
    unittest.main()
