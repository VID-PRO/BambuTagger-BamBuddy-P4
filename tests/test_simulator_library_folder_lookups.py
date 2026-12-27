"""Tests for Phase-2c library folder lookups + markdown readme in the host
simulator: GET /folders/by-project/{id}, /folders/by-archive/{id} and
/folders/{id}/readme (mirrors components/bam_library + api/routes/library.py;
see docs/LIBRARY.md).
"""
from __future__ import annotations

import http.client
import io
import json
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
PNG = b"\x89PNG\r\n\x1a\n" + b"\x00\x00\x00\rIHDRfake-thumb"
_MISSING = object()


def make_3mf(title: str = "Archive Job") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config",
                    "<config><plate><metadata key=\"prediction\" value=\"3600\"/>"
                    "<metadata key=\"weight\" value=\"12.5\"/>"
                    "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"12.5\"/></plate></config>")
        zf.writestr("Metadata/project_settings.config",
                    json.dumps({"layer_height": 0.2, "nozzle_diameter": 0.4, "title": title,
                                "printer_model": "X1 Carbon"}))
        zf.writestr("Metadata/plate_1.png", PNG)
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamtestboundary") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="file"; filename="{filename}"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8")
    body += content + f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)

    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class FolderLookupsTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        self._seq = 0

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def enable_auth(self) -> str:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        return self.login("admin", ADMIN_PASSWORD)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip), body["id"]

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = None
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def upload_archive(self, title: str = "Archive Job", token: str | None = None) -> dict:
        self._seq += 1
        body, ctype = multipart(f"a{self._seq}.3mf", make_3mf(title))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def upload_lib(self, filename: str = "lib.3mf", folder_id: int | None = None,
                   token: str | None = None) -> dict:
        self._seq += 1
        body, ctype = multipart(filename, make_3mf("Lib"))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        query = f"?folder_id={folder_id}" if folder_id else ""
        status, _, raw = self.http.request("POST", f"/api/v1/library/files{query}", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def folder(self, name: str, token: str | None = None, **extra) -> dict:
        status, body = self.req("POST", "/api/v1/library/folders", payload={"name": name, **extra}, token=token)
        self.assertEqual(status, 200, body)
        return body

    def add_md(self, folder_id: int, filename: str, content: bytes, *, creator: int | None = None,
               deleted: bool = False) -> int:
        self._seq += 1
        rel = f"library/md_{self._seq}.md"
        (self.tmp / rel).parent.mkdir(parents=True, exist_ok=True)
        (self.tmp / rel).write_bytes(content)
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO library_files (folder_id, filename, file_path, file_type, file_size, "
                "print_count, created_by_id, deleted_at) VALUES (?, ?, ?, 'md', ?, 0, ?, "
                "CASE WHEN ? THEN CURRENT_TIMESTAMP ELSE NULL END)",
                (folder_id, filename, rel, len(content), creator, 1 if deleted else 0))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    # -- auth disabled ---------------------------------------------------------

    def test_by_archive_and_by_project_lookups(self) -> None:
        arch_a = self.upload_archive("Benchy")
        arch_b = self.upload_archive("Cube")
        self.assertEqual(arch_a["print_name"], "Benchy")
        zeta = self.folder("Zeta", archive_id=arch_a["id"])
        alpha = self.folder("Alpha", archive_id=arch_a["id"])
        nested = self.folder("Nested", parent_id=zeta["id"], archive_id=arch_a["id"])
        middle = self.folder("Middle", archive_id=arch_b["id"])
        plain = self.folder("Plain")
        lib = self.upload_lib("in_alpha.3mf", folder_id=alpha["id"])

        status, rows = self.req("GET", f"/api/v1/library/folders/by-archive/{arch_a['id']}")
        self.assertEqual(status, 200, rows)
        self.assertEqual([r["name"] for r in rows], ["Alpha", "Nested", "Zeta"])
        self.assertEqual([r["id"] for r in rows], [alpha["id"], nested["id"], zeta["id"]])
        by_name = {r["name"]: r for r in rows}
        self.assertEqual((by_name["Alpha"]["archive_id"], by_name["Alpha"]["archive_name"],
                          by_name["Alpha"]["file_count"], by_name["Alpha"]["parent_id"],
                          by_name["Alpha"]["project_id"], by_name["Alpha"]["project_name"]),
                         (arch_a["id"], "Benchy", 1, None, None, None))
        self.assertEqual((by_name["Nested"]["parent_id"], by_name["Nested"]["archive_id"],
                          by_name["Nested"]["file_count"], by_name["Nested"]["can_write"],
                          by_name["Nested"]["can_rename"], by_name["Nested"]["can_delete"]),
                         (zeta["id"], arch_a["id"], 0, True, True, True))
        self.assertTrue(by_name["Alpha"]["shared"] is True)  # auth off creatorless -> shared
        self.assertTrue(str(by_name["Alpha"]["latest_activity_at"]).startswith("20"))

        # Renaming the archive is reflected in archive_name.
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{arch_a['id']}",
                                  payload={"print_name": "Renamed"})[0], 200)
        rows = self.req("GET", f"/api/v1/library/folders/by-archive/{arch_a['id']}")[1]
        self.assertEqual(rows[0]["archive_name"], "Renamed")

        # Soft-deleted or unknown archives return [] (folder Middle stays linked
        # to arch_b, but arch_b is no longer linkable).
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{arch_b['id']}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/by-archive/{arch_b['id']}"), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/library/folders/by-archive/9999"), (200, []))

        # Project lookups: project_id links set directly (projects are deferred).
        self.sql("UPDATE library_folders SET project_id = 42 WHERE id IN (?, ?)", (zeta["id"], plain["id"]))
        status, rows = self.req("GET", "/api/v1/library/folders/by-project/42")
        self.assertEqual(status, 200, rows)
        self.assertEqual([r["name"] for r in rows], ["Plain", "Zeta"])
        self.assertEqual([(r["project_id"], r["project_name"]) for r in rows], [(42, None), (42, None)])
        self.assertEqual(rows[1]["archive_id"], arch_a["id"])
        self.assertEqual(rows[1]["archive_name"], "Renamed")
        self.assertEqual(self.req("GET", "/api/v1/library/folders/by-project/999"), (200, []))

        # Unknown / malformed lookup paths.
        for path in ("/api/v1/library/folders/by-project/abc", "/api/v1/library/folders/by-archive/0",
                     "/api/v1/library/folders/by-project/1/extra"):
            self.assertEqual(self.req("GET", path), (404, {"detail": "Not Found"}), path)
        # Ordinary folder get still works (and ordinary folder response has no by-* shape changes).
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{plain['id']}")[1]["name"], "Plain")
        # The uploaded library file name count is scoped to active files in that folder.
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{alpha['id']}")[1]["file_count"], 1)
        self.assertEqual(lib["filename"], "in_alpha.3mf")

    def test_folder_readme_selection_limits_and_decoding(self) -> None:
        folder = self.folder("Docs")
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{folder['id']}/readme"),
                         (404, {"detail": "No markdown description in folder"}))
        self.assertEqual(self.req("GET", "/api/v1/library/folders/9999/readme"),
                         (404, {"detail": "Folder not found"}))

        self.add_md(folder["id"], "zeta.md", b"zeta body")
        self.add_md(folder["id"], "alpha.md", b"alpha body")
        # Non-markdown files never count.
        self.upload_lib("model.3mf", folder_id=folder["id"])
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{folder['id']}/readme"),
                         (200, {"filename": "alpha.md", "content": "alpha body", "truncated": False}))
        self.add_md(folder["id"], "description.md", b"desc body")
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{folder['id']}/readme")[1]["filename"],
                         "description.md")
        self.add_md(folder["id"], "README.md", b"readme body")
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{folder['id']}/readme"),
                         (200, {"filename": "README.md", "content": "readme body", "truncated": False}))
        # Soft-deleted markdown rows are ignored: removing README.md falls back.
        self.sql("UPDATE library_files SET deleted_at = CURRENT_TIMESTAMP WHERE folder_id = ? AND filename = ?",
                 (folder["id"], "README.md"))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{folder['id']}/readme")[1]["filename"],
                         "description.md")
        # Markdown in a child folder is not considered for the parent.
        child = self.folder("Child", parent_id=folder["id"])
        empty_child = self.folder("EmptyChild", parent_id=folder["id"])
        self.add_md(child["id"], "README.md", b"child")
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{empty_child['id']}/readme"),
                         (404, {"detail": "No markdown description in folder"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{child['id']}/readme")[1]["filename"],
                         "README.md")

        # 512 KiB cap.
        big = self.folder("Big")
        self.add_md(big["id"], "README.md", b"x" * (512 * 1024 + 10))
        status, body = self.req("GET", f"/api/v1/library/folders/{big['id']}/readme")
        self.assertEqual((status, body["filename"], body["truncated"], len(body["content"])),
                         (200, "README.md", True, 512 * 1024))

        # Invalid UTF-8 bytes are replaced (never breaks JSON).
        bad = self.folder("BadUtf8")
        self.add_md(bad["id"], "README.md", b"hi\xff\xfeok\xc3\xa9")
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bad['id']}/readme"),
                         (200, {"filename": "README.md", "content": "hi\ufffd\ufffdok\u00e9", "truncated": False}))

        # Missing file on disk and trashed-only markdown.
        missing = self.folder("Missing")
        self.add_md(missing["id"], "README.md", b"gone")
        row = self.sql("SELECT file_path FROM library_files WHERE folder_id = ?", (missing["id"],))[0]
        (self.tmp / row["file_path"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{missing['id']}/readme"),
                         (404, {"detail": "Markdown file missing on disk"}))
        trashed = self.folder("Trashed")
        self.add_md(trashed["id"], "README.md", b"old", deleted=True)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{trashed['id']}/readme"),
                         (404, {"detail": "No markdown description in folder"}))

    # -- auth enabled ----------------------------------------------------------

    def test_lookups_and_readme_permissions(self) -> None:
        admin = self.enable_auth()
        alice, alice_id = self.make_user("alice", ["archives:create", "library:upload", "library:read_all",
                                                   "library:update_all"], ip="192.168.88.61")
        bob, bob_id = self.make_user("bob", ["archives:create", "library:upload", "library:read_own",
                                             "library:update_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        bob_arch = self.upload_archive("Bob Archive", token=bob)
        alice_arch = self.upload_archive("Alice Archive", token=alice)

        # Anonymous -> 401; Carol without library read -> 403 generic.
        for path in (f"/api/v1/library/folders/by-archive/{bob_arch['id']}",
                     "/api/v1/library/folders/by-project/1", "/api/v1/library/folders/1/readme"):
            self.assertEqual(self.req("GET", path), (401, {"detail": "Authentication required"}), path)
        for path in (f"/api/v1/library/folders/by-archive/{bob_arch['id']}",
                     "/api/v1/library/folders/by-project/1", "/api/v1/library/folders/1/readme"):
            self.assertEqual(self.req("GET", path, token=carol),
                             (403, {"detail": "Missing permission: library:read_own or library:read_all"}), path)

        bf = self.folder("Bob Folder", token=bob, archive_id=bob_arch["id"])
        afb = self.folder("Alice On Bob Archive", token=alice, archive_id=bob_arch["id"])
        af = self.folder("Alice Private", token=alice, archive_id=alice_arch["id"])
        adm = self.folder("Admin Folder", token=admin, archive_id=alice_arch["id"])
        self.sql("UPDATE library_folders SET project_id = 77 WHERE id IN (?, ?)", (bf["id"], af["id"]))
        self.sql("UPDATE library_folders SET project_id = 77 WHERE id = ?", (adm["id"],))

        # By-archive: Bob cannot see Alice's archive (-> []), and on his own archive
        # only his own folder (Alice's folder isn't visible to read_own).
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/by-archive/{alice_arch['id']}", token=bob),
                         (200, []))
        bob_rows = self.req("GET", f"/api/v1/library/folders/by-archive/{bob_arch['id']}", token=bob)[1]
        self.assertEqual([r["name"] for r in bob_rows], ["Bob Folder"])
        alice_rows = self.req("GET", f"/api/v1/library/folders/by-archive/{bob_arch['id']}", token=alice)[1]
        self.assertEqual([r["name"] for r in alice_rows], ["Alice On Bob Archive", "Bob Folder"])
        admin_rows = self.req("GET", f"/api/v1/library/folders/by-archive/{alice_arch['id']}", token=admin)[1]
        self.assertEqual([r["name"] for r in admin_rows], ["Admin Folder", "Alice Private"])
        # By-project: read_own sees only visible (own/shared/own-file) folders; read_all all.
        self.assertEqual([r["name"] for r in self.req("GET", "/api/v1/library/folders/by-project/77",
                                                       token=bob)[1]], ["Bob Folder"])
        self.assertEqual([r["name"] for r in self.req("GET", "/api/v1/library/folders/by-project/77",
                                                       token=alice)[1]], ["Admin Folder", "Alice Private", "Bob Folder"])
        self.assertEqual([r["name"] for r in self.req("GET", "/api/v1/library/folders/by-project/77",
                                                       token=admin)[1]], ["Admin Folder", "Alice Private", "Bob Folder"])

        # Readme visibility: read_own only considers own markdown files.
        self.add_md(bf["id"], "bob.md", b"bob readme", creator=bob_id)
        self.add_md(bf["id"], "alice.md", b"alice readme", creator=alice_id)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bf['id']}/readme", token=bob),
                         (200, {"filename": "bob.md", "content": "bob readme", "truncated": False}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bf['id']}/readme", token=alice),
                         (200, {"filename": "alice.md", "content": "alice readme", "truncated": False}))
        # Invisible folder (private to Alice) -> 404 Folder not found for Bob.
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{af['id']}/readme", token=bob),
                         (404, {"detail": "Folder not found"}))
        # Alice has no markdown in AF.
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{af['id']}/readme", token=alice),
                         (404, {"detail": "No markdown description in folder"}))

        # API keys: read_all maps can_read_status; key without it fails the ownership gate.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ro = sim.api_keys_create(admin_caller, {
            "name": "folders-ro", "can_read_status": True, "can_manage_library": False})
        self.assertEqual(status, 201)
        status, key_none = sim.api_keys_create(admin_caller, {
            "name": "folders-none", "can_read_status": False, "can_manage_library": True})
        self.assertEqual(status, 201)
        self.assertEqual(len(self.req("GET", f"/api/v1/library/folders/by-archive/{bob_arch['id']}",
                                      token=key_ro["key"])[1]), 2)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bf['id']}/readme", token=key_ro["key"])[0],
                         200)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/by-archive/{bob_arch['id']}",
                                  token=key_none["key"]),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bf['id']}/readme", token=key_none["key"]),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))

        # Auth disabled reopens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(len(self.req("GET", f"/api/v1/library/folders/by-archive/{bob_arch['id']}")[1]), 2)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bf['id']}/readme")[1]["filename"], "alice.md")

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        for path in ("/api/v1/library/folders/by-project/1", "/api/v1/library/folders/by-archive/1",
                     "/api/v1/library/folders/1/readme"):
            self.assertEqual(self.req("GET", path), not_ready, path)


if __name__ == "__main__":
    unittest.main()
