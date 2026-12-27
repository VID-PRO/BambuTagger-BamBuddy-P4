"""Tests for POST /api/v1/library/files/extract-zip: ZIP upload extraction,
nested folder creation, create_folder_from_zip, validation, external-folder
gates, clears_plate permissions and per-file errors."""
from __future__ import annotations
import base64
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
from test_simulator_library import _Http, multipart, make_3mf, PNG, INVALID_ZIP  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def make_zip(entries: dict[str, bytes | str], directories: list[str] | None = None) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for name in directories or []:
            zf.writestr(name.rstrip("/") + "/", b"")
        for name, data in entries.items():
            zf.writestr(name, data if isinstance(data, bytes) else data.encode("utf-8"))
    return buf.getvalue()


def gcode_with_thumbnail(png_bytes: bytes) -> bytes:
    b64 = base64.b64encode(png_bytes).decode("ascii")
    return (b"; thumbnail begin 16x16 16\n; " + b64.encode() +
            b"\n; thumbnail end\nG1 X0 Y0\n")


class LibraryExtractZipTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, raw: bytes | None = None, ctype: str | None = None,
            headers: dict[str, str] | None = None):
        hdrs = dict(headers or {})
        if ctype:
            hdrs["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def extract(self, filename: str, content: bytes, query: str = "", headers: dict[str, str] | None = None,
                path: str = "/api/v1/library/files/extract-zip"):
        body, ctype = multipart(filename, content)
        return self.req("POST", f"{path}{query}", raw=body, ctype=ctype, headers=headers)[:2]

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        st, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def folders_tree(self):
        st, tree, _ = self.req("GET", "/api/v1/library/folders")
        self.assertEqual(st, 200, tree)
        return tree

    def find_folder(self, tree, name: str, parent_id=None):
        for node in tree:
            if node["name"] == name and node.get("parent_id") == parent_id:
                return node
            hit = self.find_folder(node.get("children", []), name, node["id"])
            if hit is not None:
                return hit
        return None

    def test_extract_preserve_structure_and_create_folder_modes(self) -> None:
        archive = make_zip({
            "root.3mf": make_3mf("Extract A"),
            "part.gcode": gcode_with_thumbnail(PNG),
            "docs/README.md": b"# Pack\n",
            "models/sub/part.stl": b"solid part\nendsolid part\n",
            "emptyfile": b"",
            "__MACOSX/._part.gcode": b"resource",
            "models/.hidden": b"hidden",
            ".DS_Store": b"hidden",
        }, directories=["models/"])
        st, res = self.extract("Pack.zip", archive)
        self.assertEqual(st, 200, res)
        self.assertEqual((res["extracted"], res["folders_created"], res["errors"]), (5, 3, []))
        by_name = {f["filename"]: f for f in res["files"]}
        self.assertEqual(set(by_name), {"root.3mf", "part.gcode", "README.md", "part.stl", "emptyfile"})
        self.assertIsNone(by_name["root.3mf"]["folder_id"])
        self.assertIsNone(by_name["part.gcode"]["folder_id"])
        self.assertIsNone(by_name["emptyfile"]["folder_id"])
        tree = self.folders_tree()
        docs = self.find_folder(tree, "docs")
        models = self.find_folder(tree, "models")
        sub = self.find_folder(tree, "sub", models["id"])
        self.assertIsNotNone(docs)
        self.assertIsNotNone(models)
        self.assertIsNotNone(sub)
        self.assertEqual(by_name["README.md"]["folder_id"], docs["id"])
        self.assertEqual(by_name["part.stl"]["folder_id"], sub["id"])
        self.assertIsNone(self.find_folder(tree, ".hidden"))
        self.assertIsNone(self.find_folder(tree, "__MACOSX"))

        # Stored files carry the expected types/thumbnails; non-3MF extraction works.
        st, root_file, _ = self.req("GET", f"/api/v1/library/files/{by_name['root.3mf']['file_id']}")
        self.assertEqual((st, root_file["file_type"], root_file["folder_name"]), (200, "3mf", None))
        self.assertIsNotNone(root_file["thumbnail_path"])
        st, gc_file, _ = self.req("GET", f"/api/v1/library/files/{by_name['part.gcode']['file_id']}")
        self.assertEqual((st, gc_file["file_type"]), (200, "gcode"))
        self.assertRegex(gc_file["thumbnail_path"], r"^library/library_[0-9a-f]{16}\.png$")
        st, thumb, rh = self.req("GET", f"/api/v1/library/files/{by_name['part.gcode']['file_id']}/thumbnail")
        self.assertEqual((st, thumb), (200, PNG))
        st, md_file, _ = self.req("GET", f"/api/v1/library/files/{by_name['README.md']['file_id']}")
        self.assertEqual((st, md_file["file_type"], md_file["folder_id"]), (200, "md", docs["id"]))
        st, stl_file, _ = self.req("GET", f"/api/v1/library/files/{by_name['part.stl']['file_id']}")
        self.assertEqual((st, stl_file["file_type"], stl_file["thumbnail_path"]), (200, "stl", None))
        st, _empty, _ = self.req("GET", f"/api/v1/library/files/{by_name['emptyfile']['file_id']}")
        self.assertEqual(_empty["file_size"], 0)

        # preserve_structure=false flattens everything; create_folder_from_zip makes Bundle/.
        flat = make_zip({"nested/a.txt": b"a", "b.stl": b"solid b\nendsolid b\n"})
        st, res2 = self.extract("Bundle.zip", flat,
                                "?preserve_structure=false&create_folder_from_zip=true"
                                "&generate_stl_thumbnails=false")
        self.assertEqual(st, 200, res2)
        self.assertEqual((res2["extracted"], res2["folders_created"]), (2, 1))
        bundle = self.find_folder(self.folders_tree(), "Bundle")
        self.assertIsNotNone(bundle)
        self.assertEqual({f["folder_id"] for f in res2["files"]}, {bundle["id"]})
        self.assertEqual({f["filename"] for f in res2["files"]}, {"a.txt", "b.stl"})
        # Existing writable same-named folder is reused.
        st, res3 = self.extract("Bundle.zip", make_zip({"c.txt": b"c"}),
                                "?preserve_structure=false&create_folder_from_zip=true")
        self.assertEqual(st, 200, res3)
        self.assertEqual((res3["extracted"], res3["folders_created"]), (1, 0))
        self.assertEqual(res3["files"][0]["folder_id"], bundle["id"])
        self.assertEqual(self.find_folder(self.folders_tree(), "Bundle")["file_count"], 3)
        # Nested structure under the zip-named folder.
        st, res4 = self.extract("Nested.zip", make_zip({"deep/x.txt": b"x"}),
                                "?preserve_structure=true&create_folder_from_zip=true")
        self.assertEqual(st, 200, res4)
        self.assertEqual((res4["extracted"], res4["folders_created"]), (1, 2))
        tree = self.folders_tree()
        zf = self.find_folder(tree, "Nested")
        deep = self.find_folder(tree, "deep", zf["id"])
        self.assertEqual(res4["files"][0]["folder_id"], deep["id"])

    def test_validation_and_per_file_errors(self) -> None:
        good = make_zip({"ok.txt": b"ok"})
        self.assertEqual(self.extract("pack.tar", good),
                         (400, {"detail": "Only ZIP files are supported"}))
        self.assertEqual(self.extract("pack.zip", b"not a zip"), 
                         (400, {"detail": "Invalid or corrupted ZIP file"}))
        self.assertEqual(self.req("POST", "/api/v1/library/files/extract-zip", raw=b"",
                                  ctype="multipart/form-data; boundary=x")[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", "/api/v1/library/files/extract-zip", raw=b"junk",
                                  ctype="text/plain")[:2],
                         (400, {"detail": "Invalid request body"}))
        for q in ("?folder_id=0", "?folder_id=-1", "?folder_id=abc", "?folder_id=1.5",
                  "?preserve_structure=maybe", "?create_folder_from_zip=2",
                  "?generate_stl_thumbnails=x", "?clears_plate=yesplease"):
            st, body = self.extract("pack.zip", good, q)
            self.assertEqual((st, body), (422, {"detail": "Invalid request"}), q)
        self.assertEqual(self.extract("pack.zip", good, "?folder_id=999"),
                         (404, {"detail": "Folder not found"}))
        # Trailing slash is not a registered route (bodyless: the router answers
        # 404 before reading a body, which races the local HTTP client on Windows).
        st, _ = self.req("POST", "/api/v1/library/files/extract-zip/")[:2]
        self.assertEqual(st, 404)

        # External target folders are rejected before opening the ZIP.
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO library_folders (name, is_external, external_readonly, shared) "
                "VALUES ('ExtRO', 1, 1, 1)")
            ro_id = int(cur.lastrowid)
            cur = con.execute(
                "INSERT INTO library_folders (name, is_external, external_readonly, shared) "
                "VALUES ('ExtRW', 1, 0, 1)")
            rw_id = int(cur.lastrowid)
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.extract("pack.zip", good, f"?folder_id={ro_id}"),
                         (403, {"detail": "Cannot extract ZIP to a read-only external folder"}))
        self.assertEqual(
            self.extract("pack.zip", good, f"?folder_id={rw_id}"),
            (400, {"detail": "Cannot extract ZIP directly into an external folder. Extract the ZIP on the "
                             "external mount and run 'Scan External Folder' instead."}))

        # Corrupt 3MF inside the ZIP becomes a per-file error; other files still extract.
        mixed = make_zip({"bad.3mf": b"not a zip", "good.txt": b"hello"})
        st, res = self.extract("mixed.zip", mixed)
        self.assertEqual(st, 200, res)
        self.assertEqual((res["extracted"], res["folders_created"]), (1, 0))
        self.assertEqual([f["filename"] for f in res["files"]], ["good.txt"])
        self.assertEqual(len(res["errors"]), 1)
        self.assertEqual(res["errors"][0]["filename"], "bad.3mf")
        self.assertEqual(res["errors"][0]["error"], INVALID_ZIP)
        # Empty ZIP is valid and extracts nothing.
        self.assertEqual(self.extract("empty.zip", make_zip({})),
                         (200, {"extracted": 0, "folders_created": 0, "files": [], "errors": []}))

    def test_auth_gates_clears_plate_and_folder_permissions(self) -> None:
        good = make_zip({"a.txt": b"a", "b.txt": b"b"})
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        uploader, uploader_id = self.make_user("uploader", ["library:upload"], "192.168.88.61")
        clearer, clearer_id = self.make_user("clearer", ["library:upload", "printers:clear_plate"],
                                            "192.168.88.62")
        reader, _ = self.make_user("reader", ["printers:read"], "192.168.88.63")

        # Gate order: unauthenticated -> 401, missing permission -> 403.
        self.assertEqual(self.extract("pack.zip", good),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.extract("pack.zip", good, headers={"Authorization": f"Bearer {reader}"}),
                         (403, {"detail": "Missing required permissions: library:upload"}))
        # Default clears_plate=false still works for uploader; true requires printers:clear_plate.
        st, res = self.extract("ok.zip", good, headers={"Authorization": f"Bearer {uploader}"})
        self.assertEqual(st, 200, res)
        self.assertEqual(res["extracted"], 2)
        self.assertEqual(self.extract("ok.zip", good, "?clears_plate=true",
                                      headers={"Authorization": f"Bearer {uploader}"}),
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        st, res_clear = self.extract("cleared.zip", good, "?clears_plate=true",
                                     headers={"Authorization": f"Bearer {clearer}"})
        self.assertEqual(st, 200, res_clear)
        con = sim.db_connect()
        try:
            cleared_row = con.execute("SELECT clears_plate, created_by_id FROM library_files WHERE id = ?",
                                      (res_clear["files"][0]["file_id"],)).fetchone()
        finally:
            con.close()
        self.assertEqual((bool(cleared_row["clears_plate"]), cleared_row["created_by_id"]),
                         (True, clearer_id))

        # API keys: can_manage_library controls upload; clear_plate needs can_control_printer.
        admin_token = f"Bearer {admin}"
        caller = sim.authorize(admin_token, None)["caller"]
        st, key_no = sim.api_keys_create(caller, {"name": "lib-no", "can_read_status": True,
                                                  "can_manage_library": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.extract("pack.zip", good, headers={"X-API-Key": key_no["key"]}),
                         (403, {"detail": "API key does not have 'can_manage_library' permission"}))
        st, key_ok = sim.api_keys_create(caller, {"name": "lib-ok", "can_read_status": True,
                                                  "can_manage_library": True,
                                                  "can_control_printer": False})
        self.assertEqual(st, 201)
        st, res_key = self.extract("key.zip", good, headers={"X-API-Key": key_ok["key"]})
        self.assertEqual(st, 200, res_key)
        self.assertEqual(self.extract("key.zip", good, "?clears_plate=true",
                                      headers={"X-API-Key": key_ok["key"]}),
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))

        # Folder permissions: invisible foreign private folder -> 404; visible but
        # not writable (holds an own file) -> 403; shared folder -> allowed.
        con = sim.db_connect()
        try:
            cur = con.execute("INSERT INTO library_folders (name, created_by_id, shared) "
                              "VALUES ('AdminPrivate', ?, 0)", (admin_id,))
            private_id = int(cur.lastrowid)
            cur = con.execute("INSERT INTO library_folders (name, created_by_id, shared) "
                              "VALUES ('AdminVisible', ?, 0)", (admin_id,))
            visible_id = int(cur.lastrowid)
            con.execute(
                "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, "
                "file_hash, created_by_id) VALUES (?, 'own.txt', 'library/own.txt', 'txt', 1, 'h1', ?)",
                (visible_id, uploader_id))
            cur = con.execute("INSERT INTO library_folders (name, created_by_id, shared) "
                              "VALUES ('Everyone', ?, 1)", (admin_id,))
            shared_id = int(cur.lastrowid)
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.extract("pack.zip", good, f"?folder_id={private_id}",
                                      headers={"Authorization": f"Bearer {uploader}"}),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(
            self.extract("pack.zip", good, f"?folder_id={visible_id}",
                         headers={"Authorization": f"Bearer {uploader}"}),
            (403, {"detail": "You can only add to your own folders and folders shared with everyone"}))
        st, res_shared = self.extract("shared.zip", good, f"?folder_id={shared_id}",
                                      headers={"Authorization": f"Bearer {uploader}"})
        self.assertEqual(st, 200, res_shared)
        self.assertEqual({f["folder_id"] for f in res_shared["files"]}, {shared_id})
        # Own folder is visible and writable for the uploader (read_all false).
        st, folder = sim.library_folder_create(
            {"name": "Mine"},
            {"auth_enabled": True, "has_user": True, "user_id": uploader_id,
             "read_all": False, "update_all": False, "update_own": False,
             "delete_all": False, "delete_own": False, "clear_plate": False})
        self.assertEqual(st, 200, folder)
        st, res_mine = self.extract("mine.zip", good, f"?folder_id={folder['id']}",
                                    headers={"Authorization": f"Bearer {uploader}"})
        self.assertEqual(st, 200, res_mine)
        # SD missing -> 503 before multipart parsing (no request body sent).
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", "/api/v1/library/files/extract-zip", raw=None)[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
