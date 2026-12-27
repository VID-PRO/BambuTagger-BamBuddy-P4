"""Tests for Phase-2c external library folders and scanning (allowlist env/
monkeypatch, folder creation validation, scan add/remove, metadata/thumbnails,
hidden filtering, empty subfolder cleanup, queue reference release)."""
from __future__ import annotations
import base64
import json
import os
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http, make_3mf, PNG  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
DISABLED = ("External folders are not enabled on this deployment. Ask the operator to set "
            "BAMBUDDY_EXTERNAL_ROOTS=<colon-separated paths>.")


class ExternalFoldersTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._ext_tmp = tempfile.TemporaryDirectory()
        self.ext_root = Path(self._ext_tmp.name)
        self._orig = sim.SIM_DATA
        self._orig_roots = sim._allowed_external_roots
        sim.SIM_DATA = self.tmp
        sim._allowed_external_roots = lambda: (self.ext_root.resolve(),)
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()

    def tearDown(self) -> None:
        self.http.close()
        sim._allowed_external_roots = self._orig_roots
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()
        self._ext_tmp.cleanup()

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

    def enable_auth(self) -> tuple[str, int]:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        token = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        return token, admin_id

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        st, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def hdr(self, token: str) -> dict[str, str]:
        return {"Authorization": f"Bearer {token}"}

    def create_external(self, headers, **body) -> tuple[int, object]:
        payload = {"name": "Ext", "external_path": str(self.ext_root), **body}
        st, res, _ = self.req("POST", "/api/v1/library/folders/external", payload=payload, headers=headers)
        return st, res

    def test_external_create_validation_and_scan(self) -> None:
        # Default deployment (no allowlist) disabled.
        sim._allowed_external_roots = lambda: ()
        admin, admin_id = self.enable_auth()
        hdr = self.hdr(admin)
        self.assertEqual(self.create_external(hdr), (400, {"detail": DISABLED}))
        sim._allowed_external_roots = lambda: (self.ext_root.resolve(),)

        # Gate + body validation.
        uploader, _ = self.make_user("uploader", ["library:upload"], "192.168.88.61")
        self.assertEqual(self.create_external(self.hdr(uploader))[:2],
                         (403, {"detail": "Missing required permissions: settings:update"}))
        for bad in ({"name": ""}, {"name": 5}, {"name": "x" * 256}, {"external_path": ""},
                    {"external_path": 5}, {"readonly": 1}, {"show_hidden": "yes"}, {"parent_id": "1"},
                    {"parent_id": True}):
            payload = {"name": "Ext", "external_path": str(self.ext_root), **bad}
            self.assertEqual(self.req("POST", "/api/v1/library/folders/external", payload=payload,
                                      headers=hdr)[:2], (422, {"detail": "Invalid request"}), bad)
        # Path validation.
        outside = self.tmp.parent / (self.tmp.name + "_other")
        outside.mkdir(exist_ok=True)
        try:
            self.assertEqual(self.create_external(hdr, external_path=str(outside))[0], 400)
            self.assertIn("is not within an allowed external root", self.create_external(hdr, external_path=str(outside))[1]["detail"])
        finally:
            outside.rmdir()
        reserved = self.tmp / "reserved"
        reserved.mkdir()
        st, res = self.create_external(hdr, external_path=str(reserved))
        self.assertEqual(st, 400)
        self.assertIn("Cannot mount Bambuddy-managed directory:", res["detail"])
        missing = self.ext_root / "missing"
        self.assertEqual(self.create_external(hdr, external_path=str(missing)),
                         (400, {"detail": f"Path does not exist: {missing.resolve()}"}))
        afile = self.ext_root / "plain.txt"
        afile.write_text("x")
        self.assertEqual(self.create_external(hdr, external_path=str(afile)),
                         (400, {"detail": f"Path is not a directory: {afile.resolve()}"}))
        afile.unlink()
        self.assertEqual(self.create_external(hdr, parent_id=999)[:2],
                         (404, {"detail": "Parent folder not found"}))

        # Create external folder.
        st, folder = self.create_external(hdr, name="NAS", readonly=False, show_hidden=False)
        self.assertEqual(st, 200, folder)
        self.assertEqual((folder["name"], folder["is_external"], folder["external_path"],
                          folder["external_readonly"], folder["external_show_hidden"], folder["shared"],
                          folder["created_by_id"], folder["file_count"], folder["parent_id"]),
                         ("NAS", True, str(self.ext_root.resolve()), False, False, True, admin_id, 0, None))
        self.assertTrue(folder["can_write"])
        self.assertEqual(self.create_external(hdr)[:2],
                         (409, {"detail": "An external folder already exists for this path"}))
        st, tree, _ = self.req("GET", "/api/v1/library/folders", headers=hdr)
        self.assertEqual(st, 200)
        node = next(n for n in tree if n["id"] == folder["id"])
        self.assertEqual((node["external_path"], node["external_readonly"]), (str(self.ext_root.resolve()), False))
        # Same path duplicate is rejected even with another name/flags.
        st, dup = self.create_external(hdr, name="SubMount", readonly=True)
        self.assertEqual(st, 409)

        # Populate tree and scan.
        gcode = (b"; thumbnail begin 16x16 16\n; " + base64.b64encode(PNG) + b"\n; thumbnail end\nG1 X0\n")
        (self.ext_root / "model.3mf").write_bytes(make_3mf("ExtModel"))
        (self.ext_root / "print.gcode").write_bytes(gcode)
        (self.ext_root / "photo.png").write_bytes(PNG)
        (self.ext_root / "notes.txt").write_bytes(b"ignored")
        (self.ext_root / ".secret.gcode").write_bytes(gcode)
        deep = self.ext_root / "nested" / "deep"
        deep.mkdir(parents=True)
        (deep / "part.stl").write_bytes(b"solid part\nendsolid\n")
        hidden_dir = self.ext_root / ".hidden"
        hidden_dir.mkdir()
        (hidden_dir / "inside.gcode").write_bytes(gcode)

        st, scan, _ = self.req("POST", f"/api/v1/library/folders/{folder['id']}/scan", headers=hdr)
        self.assertEqual(st, 200, scan)
        self.assertEqual(scan, {"status": "success", "added": 4, "removed": 0})
        con = sim.db_connect()
        try:
            rows = con.execute(
                "SELECT * FROM library_files WHERE is_external = 1 ORDER BY filename").fetchall()
            self.assertEqual([r["filename"] for r in rows],
                             ["model.3mf", "part.stl", "photo.png", "print.gcode"])
            by_name = {r["filename"]: r for r in rows}
            root = con.execute("SELECT * FROM library_folders WHERE id = ?", (folder["id"],)).fetchone()
            self.assertIsNotNone(root["fs_modified_at"])
            self.assertTrue((self.ext_root / "model.3mf").stat().st_mtime > 0)
            for r in rows:
                self.assertEqual(int(r["is_external"]), 1)
                self.assertIsNone(r["file_hash"])
                self.assertIsNone(r["created_by_id"])
                self.assertIsNotNone(r["fs_modified_at"])
                self.assertEqual(Path(r["file_path"]).is_absolute(), True)
            m = by_name["model.3mf"]
            self.assertEqual((m["file_type"], m["file_size"], int(m["folder_id"])), ("3mf", len(make_3mf("ExtModel")), folder["id"]))
            self.assertIsNotNone(m["file_metadata"])
            self.assertIsNotNone(m["thumbnail_path"])
            self.assertTrue((sim.SIM_DATA / m["thumbnail_path"]).is_file())
            g = by_name["print.gcode"]
            self.assertEqual(g["file_type"], "gcode")
            self.assertRegex(g["thumbnail_path"], r"^library/thumbnails/[0-9a-f]{32}\.png$")
            self.assertTrue((sim.SIM_DATA / g["thumbnail_path"]).is_file())
            p = by_name["photo.png"]
            self.assertEqual(p["file_type"], "png")
            self.assertRegex(p["thumbnail_path"], r"^library/thumbnails/[0-9a-f]{32}\.png$")
            nested_folders = con.execute(
                "SELECT id, name, parent_id, is_external, external_path FROM library_folders "
                "WHERE is_external = 1 AND id <> ? ORDER BY id", (folder["id"],)).fetchall()
            self.assertEqual([(f["name"], f["is_external"]) for f in nested_folders],
                             [("nested", 1), ("deep", 1)])
            self.assertEqual(Path(nested_folders[0]["external_path"]).name, "nested")
            self.assertEqual(Path(nested_folders[1]["external_path"]).name, "deep")
            self.assertEqual(int(nested_folders[1]["parent_id"]), int(nested_folders[0]["id"]))
            self.assertEqual(by_name["part.stl"]["folder_id"], nested_folders[1]["id"])
            # hidden files/dirs skipped (files remain on disk untouched).
            self.assertTrue((self.ext_root / ".hidden" / "inside.gcode").exists())
            self.assertEqual(con.execute("SELECT COUNT(*) FROM library_folders WHERE name = '.hidden'").fetchone()[0], 0)
        finally:
            con.close()
        # File list exposes fs_modified_at (schema v25); detail response does not.
        st, listing, _ = self.req("GET", f"/api/v1/library/files?folder_id={folder['id']}", headers=hdr)
        self.assertEqual(st, 200, listing)
        self.assertEqual(sorted(i["filename"] for i in listing),
                         ["model.3mf", "photo.png", "print.gcode"])
        for item in listing:
            self.assertEqual(item["is_external"], True)
            self.assertRegex(item["fs_modified_at"],
                             r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}")
        st, only_ext, _ = self.req("GET", "/api/v1/library/files?include_root=false&external_only=true", headers=hdr)
        self.assertEqual(st, 200, only_ext)
        self.assertEqual(sorted(i["filename"] for i in only_ext),
                         ["model.3mf", "part.stl", "photo.png", "print.gcode"])
        st, only_int, _ = self.req("GET", "/api/v1/library/files?include_root=false&internal_only=true", headers=hdr)
        self.assertEqual((st, only_int), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/library/files?internal_only=true&external_only=true",
                                  headers=hdr)[:2],
                         (400, {"detail": "internal_only and external_only are mutually exclusive"}))
        st, detail, _ = self.req("GET", f"/api/v1/library/files/{listing[0]['id']}", headers=hdr)
        self.assertEqual(st, 200, detail)
        self.assertNotIn("fs_modified_at", detail)
        st, folder_get, _ = self.req("GET", f"/api/v1/library/folders/{folder['id']}", headers=hdr)
        self.assertEqual(st, 200, folder_get)
        self.assertIsNotNone(folder_get["latest_activity_at"])
        # Rescan idempotent; mtime refresh.
        st, again, _ = self.req("POST", f"/api/v1/library/folders/{folder['id']}/scan", headers=hdr)
        self.assertEqual((st, again), (200, {"status": "success", "added": 0, "removed": 0}))
        # Delete on disk + rescan removes file, cancels queue reference, cleans empty folder.
        con = sim.db_connect()
        try:
            part = con.execute("SELECT id FROM library_files WHERE filename = 'part.stl'").fetchone()
            part_id = int(part["id"])
        finally:
            con.close()
        qid = self.sql("INSERT INTO print_queue (library_file_id, status, position) VALUES (?, 'pending', 1)",
                       (part_id,))
        (deep / "part.stl").unlink()
        deep.rmdir()
        (self.ext_root / "nested").rmdir()
        st, removed, _ = self.req("POST", f"/api/v1/library/folders/{folder['id']}/scan", headers=hdr)
        self.assertEqual((st, removed), (200, {"status": "success", "added": 0, "removed": 1}))
        con = sim.db_connect()
        try:
            self.assertIsNone(con.execute("SELECT 1 FROM library_files WHERE id = ?", (part_id,)).fetchone())
            self.assertEqual(con.execute("SELECT COUNT(*) FROM library_folders WHERE name IN ('nested','deep')")
                             .fetchone()[0], 0)
            qrow = con.execute("SELECT status, library_file_id FROM print_queue WHERE id = ?", (qid,)).fetchone()
            self.assertEqual(qrow["status"], "cancelled")
            self.assertIsNone(qrow["library_file_id"])
        finally:
            con.close()

        # Scan errors and auth.
        plain_folder = self.sql("INSERT INTO library_folders (name, shared) VALUES ('Plain', 1)")
        self.assertEqual(self.req("POST", f"/api/v1/library/folders/{plain_folder}/scan", headers=hdr)[:2],
                         (400, {"detail": "Not an external folder"}))
        self.assertEqual(self.req("POST", "/api/v1/library/folders/9999/scan", headers=hdr)[:2],
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/library/folders/{folder['id']}/scan")[:2],
                         (401, {"detail": "Authentication required"}))
        reader, _ = self.make_user("nosc", [], "192.168.88.62")
        self.assertEqual(self.req("POST", f"/api/v1/library/folders/{folder['id']}/scan",
                                  headers=self.hdr(reader))[:2],
                         (403, {"detail": "Missing required permissions: library:upload"}))
        st, scan_uploader, _ = self.req("POST", f"/api/v1/library/folders/{folder['id']}/scan",
                                        headers=self.hdr(uploader))
        self.assertEqual(st, 200)  # shared mount can be scanned by uploaders
        # Missing external path becomes inaccessible.
        gone = self.ext_root / "gone"
        gone.mkdir()
        st, gfolder = self.create_external(hdr, name="Gone", external_path=str(gone))
        self.assertEqual(st, 200, gfolder)
        gone.rmdir()
        self.assertEqual(self.req("POST", f"/api/v1/library/folders/{gfolder['id']}/scan", headers=hdr)[:2],
                         (400, {"detail": f"External path is not accessible: {gone.resolve()}"}))

        # show_hidden=true scans dot files/dirs.
        subroot = self.ext_root / "hiddenroot"
        subroot.mkdir()
        (subroot / ".dot.gcode").write_bytes(gcode)
        (subroot / ".dotdir").mkdir()
        (subroot / ".dotdir" / "x.stl").write_bytes(b"solid x\n")
        st, hfolder = self.create_external(hdr, name="ShowHidden", external_path=str(subroot),
                                           show_hidden=True, readonly=True)
        self.assertEqual(st, 200, hfolder)
        st, hscan, _ = self.req("POST", f"/api/v1/library/folders/{hfolder['id']}/scan", headers=hdr)
        self.assertEqual((st, hscan), (200, {"status": "success", "added": 2, "removed": 0}))
        con = sim.db_connect()
        try:
            names = [r["filename"] for r in con.execute(
                "SELECT filename FROM library_files WHERE folder_id IN (SELECT id FROM library_folders "
                "WHERE id = ? OR parent_id = ?) ORDER BY filename", (hfolder["id"], hfolder["id"])).fetchall()]
            self.assertIn(".dot.gcode", names)
            self.assertIn("x.stl", names)
        finally:
            con.close()


if __name__ == "__main__":
    unittest.main()
