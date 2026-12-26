"""Tests for Phase-2c library folders (tree, CRUD, ownership/shared visibility,
file assignment, cascade delete with queue cleanup) in the host simulator.
Mirrors components/bam_library + upstream library_folder_access.py /
api/routes/library.py folder routes (see docs/LIBRARY.md).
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


def make_3mf(title: str = "Folder Job", printer_model: str | None = "X1C", prediction: int = 1200) -> bytes:
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config><plate>",
             f"<metadata key=\"prediction\" value=\"{prediction}\"/>",
             "<metadata key=\"weight\" value=\"9.5\"/>",
             "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"9.5\"/></plate></config>"]
    settings: dict[str, object] = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title}
    if printer_model is not None:
        settings["printer_model"] = printer_model
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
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


class LibraryFoldersTestCase(unittest.TestCase):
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

    def make_printer(self, name: str = "X1C", serial: str = "SER0001", model: str = "X1C") -> dict:
        status, body = sim.printers_create({"name": name, "serial_number": serial, "ip_address": "192.168.88.101",
                                            "access_code": "12345678", "model": model})
        self.assertEqual(status, 200, body)
        return body

    def upload(self, content: bytes, filename: str = "Lib.3mf", query: str = "", *, token: str | None = None,
               api_key: str | None = None):
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        status, _, raw = self.http.request("POST", f"/api/v1/library/files{query}", body, hdrs)
        return status, json.loads(raw.decode("utf-8"))

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            payload: object = _MISSING, raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", ""):
            return status, json.loads(raw.decode("utf-8"))
        return status, raw

    def mkfolder(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/folders", payload=payload, token=token)

    def tree_names(self, token: str | None = None) -> list:
        status, body = self.req("GET", "/api/v1/library/folders", token=token)
        self.assertEqual(status, 200, body)

        def walk(items: list) -> list:
            return [(i["name"], walk(i["children"])) if i["children"] else i["name"] for i in items]

        def flatten(items: list) -> list:
            out: list = []
            for it in items:
                if isinstance(it, tuple):
                    out.append(it[0])
                    out.extend(flatten(it[1]))
                else:
                    out.append(it)
            return out

        return flatten(walk(body))

    # -- auth disabled ---------------------------------------------------------

    def test_folders_crud_tree_files_and_cascade(self) -> None:
        self.assertEqual(self.req("GET", "/api/v1/library/folders"), (200, []))
        status, models = self.mkfolder({"name": "Models"})
        self.assertEqual(status, 200, models)
        self.assertEqual(set(models), {"id", "name", "parent_id", "project_id", "archive_id", "project_name",
                                       "archive_name", "is_external", "external_path", "external_readonly",
                                       "external_show_hidden", "file_count", "latest_activity_at",
                                       "created_by_id", "shared", "can_write", "can_rename", "can_delete",
                                       "created_at", "updated_at"})
        self.assertEqual((models["name"], models["parent_id"], models["is_external"], models["external_path"],
                          models["external_readonly"], models["external_show_hidden"], models["file_count"],
                          models["created_by_id"], models["shared"], models["can_write"], models["can_rename"],
                          models["can_delete"], models["project_id"], models["archive_id"], models["project_name"],
                          models["archive_name"]),
                         ("Models", None, False, None, False, False, 0, None, True, True, True, True, None, None,
                          None, None))
        self.assertEqual(models["latest_activity_at"], models["updated_at"])
        self.assertIn("T", models["created_at"])
        status, sub = self.mkfolder({"name": "Sub", "parent_id": models["id"]})
        self.assertEqual((status, sub["parent_id"]), (200, models["id"]))
        status, other = self.mkfolder({"name": "Other"})
        self.assertEqual(status, 200)
        self.assertEqual(self.tree_names(), ["Models", "Sub", "Other"])

        # Create validation.
        for bad, code, detail in ((None, 422, "Invalid request"), ({}, 422, "Invalid request"),
                                  ({"name": ""}, 422, "Invalid request"), ({"name": "x" * 256}, 422, "Invalid request"),
                                  ({"name": 5}, 422, "Invalid request"),
                                  ({"name": "X", "parent_id": 999}, 404, "Folder not found"),
                                  ({"name": "X", "parent_id": "1"}, 422, "Invalid request"),
                                  ({"name": "X", "project_id": 3}, 404, "Project not found"),
                                  ({"name": "X", "archive_id": 999}, 404, "Archive not found")):
            self.assertEqual(self.mkfolder(bad), (code, {"detail": detail}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/folders", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        # Files uploaded into folders; folder_name in responses; folder filters.
        status, f_models = self.upload(make_3mf("Models file"), "m.3mf", f"?folder_id={models['id']}")
        self.assertEqual(status, 200, f_models)
        status, f_sub = self.upload(make_3mf("Sub file"), "s.3mf", f"?folder_id={sub['id']}")
        self.assertEqual(status, 200, f_sub)
        status, f_root = self.upload(make_3mf("Root file"), "r.3mf")
        self.assertEqual(status, 200, f_root)
        status, f_root2 = self.upload(make_3mf("Root file 2"), "r2.3mf")
        self.assertEqual(status, 200, f_root2)
        status, row = self.req("GET", f"/api/v1/library/files/{f_models['id']}")
        self.assertEqual((status, row["folder_id"], row["folder_name"]), (200, models["id"], "Models"))
        status, rows = self.req("GET", "/api/v1/library/files")
        self.assertEqual(sorted(r["id"] for r in rows), sorted([f_root["id"], f_root2["id"]]))
        self.assertTrue(all(r["folder_id"] is None and r["folder_name"] is None for r in rows))
        status, rows = self.req("GET", f"/api/v1/library/files?folder_id={models['id']}")
        self.assertEqual([(r["id"], r["folder_id"], r["folder_name"]) for r in rows],
                         [(f_models["id"], models["id"], "Models")])
        status, rows = self.req("GET", "/api/v1/library/files?include_root=false")
        self.assertEqual(len(rows), 4)
        self.assertEqual(next(r for r in rows if r["id"] == f_sub["id"])["folder_name"], "Sub")
        self.assertEqual(self.req("GET", "/api/v1/library/files?folder_id=999")[:2], (200, []))
        # Move files between folders via PUT (and clear with 0).
        status, moved = self.req("PUT", f"/api/v1/library/files/{f_root['id']}",
                                 payload={"folder_id": other["id"]})
        self.assertEqual((status, moved["folder_id"], moved["folder_name"]), (200, other["id"], "Other"))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{f_root['id']}", payload={"folder_id": 0})[1]
                         ["folder_id"], None)
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{f_root['id']}",
                                  payload={"folder_id": 999}),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.upload(make_3mf(), "x.3mf", "?folder_id=999"),
                         (404, {"detail": "Folder not found"}))

        # Empty folder response + file counts; tree bubbling of latest activity.
        status, row = self.req("GET", f"/api/v1/library/folders/{models['id']}")
        self.assertEqual((status, row["file_count"]), (200, 1))
        self.assertEqual(self.req("GET", "/api/v1/library/folders/999"),
                         (404, {"detail": "Folder not found"}))
        con = sim.db_connect()
        try:
            con.execute("UPDATE library_files SET updated_at = '2099-01-01 00:00:00' WHERE id = ?",
                        (f_sub["id"],))
            con.commit()
        finally:
            con.close()
        status, tree = self.req("GET", "/api/v1/library/folders")
        self.assertEqual([t["name"] for t in tree], ["Models", "Other"])
        node_models = tree[0]
        self.assertEqual(set(node_models), {"id", "name", "parent_id", "project_id", "archive_id", "project_name",
                                            "archive_name", "is_external", "external_path", "external_readonly",
                                            "file_count", "latest_activity_at", "created_by_id", "shared",
                                            "can_write", "can_rename", "can_delete", "children"})
        self.assertEqual((node_models["file_count"], len(node_models["children"]),
                          node_models["children"][0]["name"], node_models["children"][0]["file_count"]),
                         (1, 1, "Sub", 1))
        self.assertEqual(node_models["latest_activity_at"], "2099-01-01T00:00:00")
        self.assertEqual(node_models["children"][0]["latest_activity_at"], "2099-01-01T00:00:00")
        self.assertEqual(tree[1]["file_count"], 0)

        # PUT folder: rename, move, cycle checks, unlink.
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{models['id']}",
                                  payload={"name": "Models X"})[1]["name"], "Models X")
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{sub['id']}",
                                  payload={"parent_id": other["id"]})[1]["parent_id"], other["id"])
        status, tree = self.req("GET", "/api/v1/library/folders")
        self.assertEqual([(t["name"], [c["name"] for c in t["children"]]) for t in tree],
                         [("Models X", []), ("Other", ["Sub"])])
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{other['id']}",
                                  payload={"parent_id": sub["id"]}),
                         (400, {"detail": "Cannot move folder into its own subtree"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{other['id']}",
                                  payload={"parent_id": other["id"]}),
                         (400, {"detail": "Folder cannot be its own parent"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{sub['id']}",
                                  payload={"parent_id": 999}),
                         (404, {"detail": "Parent folder not found"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{sub['id']}",
                                  payload={"parent_id": 0})[1]["parent_id"], None)
        for bad, code, detail in (({"name": ""}, 422, "Invalid request"), ({"name": 5}, 422, "Invalid request"),
                                  ({"shared": "yes"}, 422, "Invalid request"),
                                  ({"project_id": 5}, 404, "Project not found"),
                                  ({"archive_id": 999}, 404, "Archive not found"),
                                  ({"parent_id": "x"}, 422, "Invalid request")):
            self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{other['id']}", payload=bad),
                             (code, {"detail": detail}), bad)
        self.assertEqual(self.req("PUT", "/api/v1/library/folders/999", payload={"name": "x"}),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{other['id']}", payload=[1])[:2],
                         (422, {"detail": "Invalid request"}))

        # Archive link: linked -> archive_id + archive_name; soft-deleted -> link suppressed.
        body, ctype = multipart("arc.3mf", make_3mf("Arc Title", None))
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, {"Content-Type": ctype})
        self.assertEqual(status, 200)
        arc = json.loads(raw.decode())
        status, linked = self.req("PUT", f"/api/v1/library/folders/{other['id']}",
                                  payload={"archive_id": arc["id"]})
        self.assertEqual((status, linked["archive_id"], linked["archive_name"]), (200, arc["id"], "Arc Title"))
        self.req("DELETE", f"/api/v1/archives/{arc['id']}")
        status, row = self.req("GET", f"/api/v1/library/folders/{other['id']}")
        self.assertEqual((status, row["archive_id"], row["archive_name"]), (200, None, None))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{other['id']}", payload={"archive_id": 0})[0],
                         200)

        # Delete cascade: folders, files on disk + rows, queue references released.
        printer = self.make_printer()
        status, q_pending = self.req("POST", "/api/v1/queue",
                                     payload={"library_file_id": f_sub["id"], "printer_id": printer["id"]})
        self.assertEqual(status, 200, q_pending)
        status, q_done = self.req("POST", "/api/v1/queue",
                                  payload={"library_file_id": f_sub["id"], "printer_id": printer["id"]})
        self.assertEqual(status, 200, q_done)
        con = sim.db_connect()
        try:
            con.execute("UPDATE print_queue SET status = 'completed' WHERE id = ?", (q_done["id"],))
            con.commit()
        finally:
            con.close()
        sub_full = self.req("GET", f"/api/v1/library/files/{f_sub['id']}")[1]
        sub_file = self.tmp / sub_full["file_path"]
        sub_thumb = self.tmp / sub_full["thumbnail_path"]
        self.assertTrue(sub_file.is_file() and sub_thumb.is_file())
        # sub is currently a root folder; move it back under Models for the cascade check.
        self.req("PUT", f"/api/v1/library/folders/{sub['id']}", payload={"parent_id": models["id"]})
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{models['id']}"),
                         (200, {"status": "success", "message": "Folder deleted"}))
        self.assertFalse(sub_file.exists())
        self.assertFalse(sub_thumb.exists())
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{f_sub['id']}"),
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{models['id']}"),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{sub['id']}"),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.tree_names(), ["Other"])
        self.assertEqual(self.req("GET", f"/api/v1/library/files?folder_id={models['id']}"), (200, []))
        status, q = self.req("GET", f"/api/v1/queue/{q_pending['id']}")
        self.assertEqual((status, q["library_file_id"], q["status"]), (200, None, "cancelled"))
        self.assertIsNotNone(q["completed_at"])
        status, q = self.req("GET", f"/api/v1/queue/{q_done['id']}")
        self.assertEqual((status, q["library_file_id"], q["status"]), (200, None, "completed"))
        # Other folder's files survive; delete folder without children works.
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{f_models['id']}"), (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{f_root['id']}")[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{other['id']}"),
                         (200, {"status": "success", "message": "Folder deleted"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{other['id']}"),
                         (404, {"detail": "Folder not found"}))

    # -- auth enabled ----------------------------------------------------------

    def test_auth_visibility_ownership_shared_and_delete_blockers(self) -> None:
        admin_jwt = self.enable_auth()
        bob_jwt, bob_id = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own",
                                                 "library:delete_own"], ip="192.168.88.61")
        alice_jwt, alice_id = self.make_user("alice", ["library:upload", "library:read_all", "library:update_all",
                                                       "library:delete_all"], ip="192.168.88.62")
        erin_jwt, erin_id = self.make_user("erin", ["library:upload", "library:read_own", "library:update_own",
                                                    "library:delete_own"], ip="192.168.88.63")
        nora_jwt, _ = self.make_user("nora", ["printers:read"], ip="192.168.88.64")

        # Anonymous rejected.
        for method, path, body in (("GET", "/api/v1/library/folders", None),
                                   ("GET", "/api/v1/library/folders/1", None),
                                   ("POST", "/api/v1/library/folders", b"{}"),
                                   ("PUT", "/api/v1/library/folders/1", b"{}"),
                                   ("DELETE", "/api/v1/library/folders/1", None)):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        self.assertEqual(self.req("GET", "/api/v1/library/folders", token=nora_jwt)[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.mkfolder({"name": "X"}, token=nora_jwt),
                         (403, {"detail": "Missing required permissions: library:upload"}))

        # Admin creates private + shared folders; ownership fields reflect the caller.
        status, admin_priv = self.mkfolder({"name": "AdminPriv"}, token=admin_jwt)
        self.assertEqual((status, admin_priv["shared"], admin_priv["created_by_id"], admin_priv["can_write"],
                          admin_priv["can_rename"], admin_priv["can_delete"]), (200, False, 1, True, True, True))
        status, admin_shared = self.mkfolder({"name": "SharedRoot"}, token=admin_jwt)
        self.assertEqual(status, 200)
        status, admin_shared = self.req("PUT", f"/api/v1/library/folders/{admin_shared['id']}",
                                        token=admin_jwt, payload={"shared": True})
        self.assertEqual((status, admin_shared["shared"]), (200, True))

        # Bob (read_own) private folder, subfolder, and a child inside the shared folder.
        status, bob_priv = self.mkfolder({"name": "BobPriv"}, token=bob_jwt)
        self.assertEqual((status, bob_priv["created_by_id"], bob_priv["shared"], bob_priv["can_write"],
                          bob_priv["can_rename"], bob_priv["can_delete"]), (200, bob_id, False, True, True, True))
        status, bob_sub = self.mkfolder({"name": "BobSub", "parent_id": bob_priv["id"]}, token=bob_jwt)
        self.assertEqual((status, bob_sub["parent_id"]), (200, bob_priv["id"]))
        status, bob_in_shared = self.mkfolder({"name": "BobInShared", "parent_id": admin_shared["id"]},
                                              token=bob_jwt)
        self.assertEqual(status, 200, bob_in_shared)
        # Unwritable/invisible parent targets.
        self.assertEqual(self.mkfolder({"name": "Nope", "parent_id": admin_priv["id"]}, token=bob_jwt),
                         (404, {"detail": "Folder not found"}))
        # Admin marks a folder writable-but-not-owned for bob: watch can_* fields.
        status, bob_on_shared = self.req("GET", f"/api/v1/library/folders/{admin_shared['id']}", token=bob_jwt)
        self.assertEqual((status, bob_on_shared["can_write"], bob_on_shared["can_rename"],
                          bob_on_shared["can_delete"]), (200, True, False, False))

        # Visibility: bob sees own, shared (and bob's child), not admin private; nora-free user carol without uploads.
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{admin_priv['id']}", token=bob_jwt),
                         (404, {"detail": "Folder not found"}))
        names = self.tree_names(token=bob_jwt)
        self.assertIn("BobPriv", names)
        self.assertIn("SharedRoot", names)
        self.assertNotIn("AdminPriv", names)
        shared_node = next(n for n in self.req("GET", "/api/v1/library/folders", token=bob_jwt)[1]
                           if n["name"] == "SharedRoot")
        self.assertEqual(sorted(c["name"] for c in shared_node["children"]),
                         ["BobInShared"])  # admin's private children are hidden, own child visible

        # File counts per caller: admin + bob upload into SharedRoot; bob only counts his own file.
        status, a_in_shared = self.upload(make_3mf("Admin file"), "a_shared.3mf",
                                          f"?folder_id={admin_shared['id']}", token=admin_jwt)
        self.assertEqual(status, 200, a_in_shared)
        status, b_in_shared = self.upload(make_3mf("Bob file"), "b_shared.3mf",
                                          f"?folder_id={admin_shared['id']}", token=bob_jwt)
        self.assertEqual(status, 200, b_in_shared)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{admin_shared['id']}", token=admin_jwt)[1]
                         ["file_count"], 2)
        bob_view = self.req("GET", f"/api/v1/library/folders/{admin_shared['id']}", token=bob_jwt)[1]
        self.assertEqual(bob_view["file_count"], 1)
        # Bob's file list in that folder shows only his own file; admin sees both.
        self.assertEqual([r["id"] for r in self.req(
            "GET", f"/api/v1/library/files?folder_id={admin_shared['id']}", token=bob_jwt)[1]],
            [b_in_shared["id"]])
        self.assertEqual(sorted(r["id"] for r in self.req(
            "GET", f"/api/v1/library/files?folder_id={admin_shared['id']}", token=admin_jwt)[1]),
            sorted([a_in_shared["id"], b_in_shared["id"]]))

        # Upload/move folder gates for bob.
        self.assertEqual(self.upload(make_3mf(), "x.3mf", f"?folder_id={admin_priv['id']}", token=bob_jwt),
                         (404, {"detail": "Folder not found"}))
        status, bob_file = self.upload(make_3mf("Bob root"), "bob_root.3mf", token=bob_jwt)
        self.assertEqual((status, self.req("GET", f"/api/v1/library/files/{bob_file['id']}", token=bob_jwt)[1]
                          ["folder_id"]), (200, None))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{bob_file['id']}", token=bob_jwt,
                                  payload={"folder_id": admin_priv["id"]}),
                         (404, {"detail": "Folder not found"}))
        status, moved_bob = self.req("PUT", f"/api/v1/library/files/{bob_file['id']}", token=bob_jwt,
                                     payload={"folder_id": bob_priv["id"]})
        self.assertEqual((status, moved_bob["folder_id"], moved_bob["folder_name"]),
                         (200, bob_priv["id"], "BobPriv"))
        # Bob may not move a file into somebody else's private folder.
        status, moved_bob = self.req("PUT", f"/api/v1/library/files/{bob_file['id']}", token=bob_jwt,
                                     payload={"folder_id": admin_shared["id"]})
        self.assertEqual((status, moved_bob["folder_id"], moved_bob["folder_name"]),
                         (200, admin_shared["id"], "SharedRoot"))

        # Bob's PUT folder restrictions: own rename/move ok, admin/sharing/linking denied.
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{bob_priv['id']}", token=bob_jwt,
                                  payload={"name": "BobPriv2"})[1]["name"], "BobPriv2")
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{bob_priv['id']}", token=bob_jwt,
                                  payload={"parent_id": admin_shared["id"]})[1]["parent_id"],
                         admin_shared["id"])
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{admin_shared['id']}", token=bob_jwt,
                                  payload={"name": "hack"}),
                         (403, {"detail": "Only the folder's owner can change it"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{bob_priv['id']}", token=bob_jwt,
                                  payload={"parent_id": admin_priv["id"]}),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{bob_priv['id']}", token=bob_jwt,
                                  payload={"shared": True}),
                         (403, {"detail": "Sharing folders requires library:update_all"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{bob_priv['id']}", token=bob_jwt,
                                  payload={"project_id": 0}),
                         (403, {"detail": "Linking folders requires library:update_all"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{bob_priv['id']}", token=bob_jwt,
                                  payload={"archive_id": 0}),
                         (403, {"detail": "Linking folders requires library:update_all"}))
        # Bob cannot create a subfolder in a folder that is neither his nor shared (invisible -> 404).
        self.assertEqual(self.mkfolder({"name": "Deep", "parent_id": admin_priv["id"]}, token=bob_jwt),
                         (404, {"detail": "Folder not found"}))
        # Alice (read/update/delete all) sees and edits everything.
        alice_tree = self.req("GET", "/api/v1/library/folders", token=alice_jwt)[1]
        self.assertEqual(sorted(n["name"] for n in alice_tree), ["AdminPriv", "SharedRoot"])
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{admin_priv['id']}", token=alice_jwt,
                                  payload={"name": "AdminPriv2"})[1]["name"], "AdminPriv2")

        # Delete blockers for bob (delete_own).
        # 1) Owned-by-other shared folder -> owner-only message.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{admin_shared['id']}", token=bob_jwt),
                         (403, {"detail": "Only the folder's owner can delete it without library:delete_all"}))
        # 2) Bob's own folder containing an admin file -> other-users-files message.
        status, own_with_admin_file = self.mkfolder({"name": "OwnWithAdminFile"}, token=bob_jwt)
        self.assertEqual(status, 200)
        self.assertEqual(self.upload(make_3mf(), "admin_in_bob.3mf",
                                     f"?folder_id={own_with_admin_file['id']}", token=admin_jwt)[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{own_with_admin_file['id']}", token=bob_jwt),
                         (403, {"detail": "The folder contains files of other users (the folder may contain "
                                          "trashed files); deleting it requires library:delete_all"}))
        # 3) Bob's own folder containing another user's folder (moved there by admin).
        status, erin_folder = self.mkfolder({"name": "ErinFolder"}, token=erin_jwt)
        self.assertEqual(status, 200)
        status, own_with_other_folder = self.mkfolder({"name": "OwnWithFolder"}, token=bob_jwt)
        self.assertEqual(status, 200)
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{erin_folder['id']}", token=admin_jwt,
                                  payload={"parent_id": own_with_other_folder["id"]})[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{own_with_other_folder['id']}", token=bob_jwt),
                         (403, {"detail": "The folder contains folders of other users; deleting it requires "
                                          "library:delete_all"}))
        # 4) Linked folder (admin links an archive into bob's folder) -> linked message.
        body, ctype = multipart("arc2.3mf", make_3mf("Linked Arc", None))
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, {
            "Content-Type": ctype, "Authorization": f"Bearer {admin_jwt}"})
        self.assertEqual(status, 200)
        arc = json.loads(raw.decode())
        status, linked_folder = self.mkfolder({"name": "LinkedFolder"}, token=bob_jwt)
        self.assertEqual(status, 200)
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{linked_folder['id']}", token=admin_jwt,
                                  payload={"archive_id": arc["id"]})[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{linked_folder['id']}", token=bob_jwt),
                         (403, {"detail": "Folders linked to a project or archive can only be deleted by users "
                                          "with library:delete_all"}))
        # 5) Ownerless folder (auth-off creation not possible here; simulate via SQL) -> empty-only rule.
        con = sim.db_connect()
        try:
            cur = con.execute("INSERT INTO library_folders (name, created_by_id, shared) VALUES ('Ownerless', NULL, 1)")
            ownerless_id = int(cur.lastrowid)
            con.execute("INSERT INTO library_folders (name, parent_id, created_by_id, shared) "
                        "VALUES ('OwnerlessChild', ?, NULL, 1)", (ownerless_id,))
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{ownerless_id}", token=bob_jwt),
                         (403, {"detail": "Only empty folders can be deleted without library:delete_all"}))
        # 6) Bob deletes his own folder with his own subfolder + own file -> allowed and cascades.
        status, own_clean = self.mkfolder({"name": "OwnClean"}, token=bob_jwt)
        self.assertEqual(self.upload(make_3mf(), "own.3mf", f"?folder_id={own_clean['id']}", token=bob_jwt)[0], 200)
        status, own_child = self.mkfolder({"name": "OwnChild", "parent_id": own_clean["id"]}, token=bob_jwt)
        self.assertEqual(status, 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{own_clean['id']}", token=bob_jwt),
                         (200, {"status": "success", "message": "Folder deleted"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{own_child['id']}", token=bob_jwt),
                         (404, {"detail": "Folder not found"}))

        # API keys: can_manage_library covers folder upload/update/delete; can_read_status covers tree.
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        status, key_all = sim.api_keys_create(admin_caller, {"name": "fold-key", "can_read_status": True,
                                                             "can_manage_library": True})
        self.assertEqual(status, 201, key_all)
        status, k_folder = self.mkfolder({"name": "KeyFolder"}, token=key_all["key"])
        self.assertEqual((status, k_folder["created_by_id"], k_folder["shared"], k_folder["can_rename"]),
                         (200, admin_caller["user_id"], False, True))
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "fold-ro", "can_read_status": True,
                                                            "can_manage_library": False})
        self.assertEqual(status, 201, key_ro)
        self.assertEqual(self.req("GET", "/api/v1/library/folders", token=key_ro["key"])[0], 200)
        self.assertEqual(self.mkfolder({"name": "Nope"}, token=key_ro["key"]),
                         (403, {"detail": "API key does not have 'can_manage_library' permission"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{k_folder['id']}", token=key_ro["key"],
                                  payload={"name": "x"})[0], 403)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{k_folder['id']}", token=key_ro["key"])[0], 403)
        # Alice (delete_all) deletes admin's shared folder including bob's child; bob's file row goes too.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{admin_shared['id']}", token=alice_jwt),
                         (200, {"status": "success", "message": "Folder deleted"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{b_in_shared['id']}", token=admin_jwt),
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bob_in_shared['id']}", token=bob_jwt),
                         (404, {"detail": "Folder not found"}))

        # Disabling auth re-opens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin_jwt}")[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/library/folders")[0], 200)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.req("GET", "/api/v1/library/folders"), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/folders/1"), not_ready)
        self.assertEqual(self.mkfolder({"name": "X"}), not_ready)
        self.assertEqual(self.req("PUT", "/api/v1/library/folders/1", payload={"name": "X"}), not_ready)
        self.assertEqual(self.req("DELETE", "/api/v1/library/folders/1"), not_ready)
        self.assertEqual(self.upload(make_3mf(), "x.3mf", "?folder_id=1"), not_ready)
        self.assertEqual(sim.library_folders_tree(None), not_ready)
        self.assertEqual(sim.library_folder_get(1, None), not_ready)


if __name__ == "__main__":
    unittest.main()
