"""Tests for Phase-2c library stats + bulk operations in the host simulator:
GET /api/v1/library/stats, POST /api/v1/library/files/move and
POST /api/v1/library/bulk-delete. Mirrors components/bam_library +
api/routes/library.py (see docs/LIBRARY.md).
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


def make_3mf(title: str = "Bulk Job", model: str | None = "X1C", gcode: bool = False,
             payload_pad: int = 0) -> bytes:
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config><plate>",
             "<metadata key=\"prediction\" value=\"600\"/>",
             "<metadata key=\"weight\" value=\"5.0\"/>",
             "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"5.0\"/></plate></config>"]
    settings: dict[str, str] = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title}
    if model is not None:
        settings["printer_model"] = model
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
        zf.writestr("Metadata/plate_1.png", PNG)
        if gcode:
            zf.writestr("Metadata/plate_1.gcode", "; test\nG28\n")
        if payload_pad:
            zf.writestr("3D/3dmodel.model", "x" * payload_pad)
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


class LibraryBulkTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
            raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def upload(self, filename: str, *, folder_id: int | None = None, gcode: bool = False,
               pad: int = 0, token: str | None = None) -> tuple[int, dict]:
        body, ctype = multipart(filename, make_3mf(gcode=gcode, payload_pad=pad))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        suffix = f"?folder_id={folder_id}" if folder_id else ""
        status, _, raw = self.http.request("POST", f"/api/v1/library/files{suffix}", body, hdrs)
        return status, json.loads(raw.decode())

    def file(self, filename: str = None, token: str | None = None, **kw) -> dict:
        self._seq += 1
        status, body = self.upload(filename or f"f{self._seq}.3mf", token=token, **kw)
        self.assertEqual(status, 200, body)
        return body

    def folder(self, name: str, parent_id: int | None = None, token: str | None = None, **extra) -> dict:
        payload = {"name": name, **extra}
        if parent_id is not None:
            payload["parent_id"] = parent_id
        status, body = self.req("POST", "/api/v1/library/folders", payload=payload, token=token)
        self.assertEqual(status, 200, body)
        return body

    def stats(self, token: str | None = None):
        return self.req("GET", "/api/v1/library/stats", token=token)

    def move(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/files/move", payload=payload, token=token)

    def bulk(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/bulk-delete", payload=payload, token=token)

    def row(self, fid: int, query: str = "?include_root=false", token: str | None = None) -> dict:
        status, rows = self.req("GET", f"/api/v1/library/files{query}", token=token)
        self.assertEqual(status, 200, rows)
        return next(r for r in rows if r["id"] == fid)

    # -- auth disabled ---------------------------------------------------------

    def test_stats(self) -> None:
        status, body = self.stats()
        self.assertEqual(status, 200, body)
        self.assertEqual(set(body), {"total_files", "total_folders", "total_size_bytes", "files_by_type",
                                     "total_prints", "disk_free_bytes", "disk_total_bytes", "disk_used_bytes"})
        self.assertEqual((body["total_files"], body["total_folders"], body["total_size_bytes"],
                          body["files_by_type"], body["total_prints"]), (0, 0, 0, {}, 0))
        self.assertGreater(body["disk_total_bytes"], 0)
        self.assertEqual(body["disk_used_bytes"], body["disk_total_bytes"] - body["disk_free_bytes"])
        self.assertEqual(self.req("GET", "/api/v1/library/stats/")[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/library/stats/extra"), (404, {"detail": "Not Found"}))

        f1 = self.folder("F1")
        f2 = self.folder("F1 child", parent_id=f1["id"])
        self.folder("F2")
        root = self.file("root.3mf")
        sliced = self.file("sliced.3mf", gcode=True, pad=300)
        in_f1 = self.file("in_f1.3mf", folder_id=f1["id"])
        in_f2 = self.file("in_f2.3mf", folder_id=f2["id"], gcode=True)
        trashed = self.file("trashed.3mf", folder_id=f1["id"])
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{trashed['id']}")[0], 200)
        # print_count is maintained by the queue/dispatch side; set it directly.
        con = sim.db_connect()
        con.execute("UPDATE library_files SET print_count = 2 WHERE id = ?", (root["id"],))
        con.execute("UPDATE library_files SET print_count = 5 WHERE id = ?", (in_f2["id"],))
        con.commit()
        con.close()
        expected_size = sum(int(r["file_size"]) for r in (root, sliced, in_f1, in_f2))
        status, body = self.stats()
        self.assertEqual(status, 200)
        self.assertEqual(body["total_files"], 4)
        self.assertEqual(body["total_folders"], 3)
        self.assertEqual(body["total_size_bytes"], expected_size)
        self.assertEqual(body["files_by_type"], {"gcode.3mf": 2, "3mf": 2})
        self.assertEqual(body["total_prints"], 7)

    def test_move_flow(self) -> None:
        f1 = self.folder("MoveTarget")
        f2 = self.folder("Deep", parent_id=f1["id"])
        a = self.file("a.3mf")
        b = self.file("b.3mf")
        c = self.file("c.3mf")
        trash = self.file("trash.3mf")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{trash['id']}")[0], 200)

        for bad in (_MISSING, {}, {"file_ids": "x"}, {"file_ids": None}, {"file_ids": [1, "x"]},
                    {"file_ids": [True]}, {"file_ids": [1], "folder_id": "x"}, {"file_ids": [1], "folder_id": True}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.move(payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/files/move", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("POST", "/api/v1/library/files/move", raw_body=b"[]")[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.move({"file_ids": [a["id"]], "folder_id": 9999}),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.move({"file_ids": [a["id"]], "folder_id": 0}),
                         (404, {"detail": "Folder not found"}))

        # Move to a folder; response shape and persisted state.
        self.assertEqual(self.move({"file_ids": [a["id"], b["id"]], "folder_id": f1["id"]}),
                         (200, {"status": "success", "moved": 2, "skipped": 0, "skipped_reasons": []}))
        self.assertEqual((self.row(a["id"])["folder_id"], self.row(a["id"])["folder_name"]), (f1["id"], "MoveTarget"))
        self.assertEqual(self.row(b["id"])["folder_id"], f1["id"])
        self.assertEqual(self.stats()[1]["total_files"], 3)  # stats unaffected by moves
        # Unknown ids are ignored; missing/trashed rows too; duplicates are moved again.
        self.assertEqual(self.move({"file_ids": [9999, trash["id"]], "folder_id": f2["id"]}),
                         (200, {"status": "success", "moved": 0, "skipped": 0, "skipped_reasons": []}))
        self.assertEqual(self.move({"file_ids": [a["id"], a["id"]], "folder_id": f2["id"]}),
                         (200, {"status": "success", "moved": 2, "skipped": 0, "skipped_reasons": []}))
        self.assertEqual(self.row(a["id"])["folder_id"], f2["id"])
        # Move to root with explicit null or omitted folder_id.
        self.assertEqual(self.move({"file_ids": [a["id"]], "folder_id": None}),
                         (200, {"status": "success", "moved": 1, "skipped": 0, "skipped_reasons": []}))
        self.assertIsNone(self.row(a["id"])["folder_id"])
        self.assertEqual(self.move({"file_ids": [b["id"]]}),
                         (200, {"status": "success", "moved": 1, "skipped": 0, "skipped_reasons": []}))
        self.assertIsNone(self.row(b["id"])["folder_id"])
        # Empty list is valid (moves nothing) and trailing slash alias works.
        self.assertEqual(self.req("POST", "/api/v1/library/files/move/", payload={"file_ids": []}),
                         (200, {"status": "success", "moved": 0, "skipped": 0, "skipped_reasons": []}))
        # Unknown subpath: bodyless so the 404 (body not read) cannot race the
        # local HTTP client on Windows.
        self.assertEqual(self.req("POST", "/api/v1/library/files/move/extra"),
                         (404, {"detail": "Not Found"}))
        # Folder counts follow the move.
        status, tree = self.req("GET", "/api/v1/library/folders")
        self.assertEqual(status, 200)
        by_name = {f["name"]: f for f in tree}
        self.assertEqual(by_name["MoveTarget"]["file_count"], 0)
        self.assertEqual(by_name["MoveTarget"]["children"][0]["name"], "Deep")
        self.assertEqual(by_name["MoveTarget"]["children"][0]["file_count"], 0)
        # Move c into Deep then check counts via folder GET.
        self.assertEqual(self.move({"file_ids": [c["id"]], "folder_id": f2["id"]})[0], 200)
        deep = self.req("GET", f"/api/v1/library/folders/{f2['id']}")[1]
        self.assertEqual(deep["file_count"], 1)

    def test_bulk_delete_flow(self) -> None:
        f1 = self.folder("Parent")
        f2 = self.folder("Child", parent_id=f1["id"])
        f3 = self.folder("Other")
        keep = self.file("keep.3mf")
        del1 = self.file("del1.3mf")
        del2 = self.file("del2.3mf")
        in_parent = self.file("in_parent.3mf", folder_id=f1["id"])
        in_child = self.file("in_child.3mf", folder_id=f2["id"], gcode=True)
        in_other = self.file("in_other.3mf", folder_id=f3["id"])
        trashed_in_other = self.file("trashed_other.3mf", folder_id=f3["id"])
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{trashed_in_other['id']}")[0], 200)
        # Queue rows referencing subtree files: pending on in_parent/in_child and
        # a completed row on in_parent; all lose the link, pending are cancelled.
        con = sim.db_connect()
        con.execute("INSERT INTO print_queue (library_file_id, archive_id, status, position) "
                    "VALUES (?, NULL, 'pending', 1)", (in_parent["id"],))
        con.execute("INSERT INTO print_queue (library_file_id, archive_id, status, position) "
                    "VALUES (?, NULL, 'pending', 2)", (in_child["id"],))
        con.execute("INSERT INTO print_queue (library_file_id, archive_id, status, position) "
                    "VALUES (?, NULL, 'completed', 3)", (in_parent["id"],))
        con.commit()
        con.close()

        # Validation and defaults.
        self.assertEqual(self.bulk({}), (200, {"deleted_files": 0, "deleted_folders": 0}))
        self.assertEqual(self.req("POST", "/api/v1/library/bulk-delete/", payload={}),
                         (200, {"deleted_files": 0, "deleted_folders": 0}))
        for bad in (_MISSING, [], {"file_ids": "x"}, {"file_ids": None}, {"folder_ids": "x"},
                    {"folder_ids": None}, {"file_ids": [1, "x"]}, {"folder_ids": [True]},
                    {"file_ids": [1], "folder_ids": {}}):
            payload = {} if bad is _MISSING else bad
            if payload == {}:
                continue  # {} is valid
            self.assertEqual(self.bulk(payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/bulk-delete", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))
        # Unknown subpath: bodyless so the 404 (body not read) cannot race the
        # local HTTP client on Windows.
        self.assertEqual(self.req("POST", "/api/v1/library/bulk-delete/extra"),
                         (404, {"detail": "Not Found"}))

        # Files: unknown ignored, managed files soft-deleted to trash.
        self.assertEqual(self.bulk({"file_ids": [del1["id"], del2["id"], 9999, del1["id"],
                                                trashed_in_other["id"]]}),
                         (200, {"deleted_files": 2, "deleted_folders": 0}))
        status, rows = self.req("GET", "/api/v1/library/files?include_root=false")
        self.assertEqual(status, 200)
        ids = {r["id"] for r in rows}
        self.assertNotIn(del1["id"], ids)
        self.assertIn(keep["id"], ids)
        status, trash = self.req("GET", "/api/v1/library/trash")
        trashed_ids = {r["id"] for r in trash["items"]}
        self.assertIn(del1["id"], trashed_ids)
        self.assertIn(trashed_in_other["id"], trashed_ids)
        # Soft-deleted files keep queue links (no release on soft delete).
        # Bulk delete folder solely holding a trashed file: active count 0 but the
        # trashed row + folder are removed too.
        status, resp = self.bulk({"folder_ids": [f3["id"]]})
        self.assertEqual(resp, {"deleted_files": 1, "deleted_folders": 1})  # in_other active
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{f3['id']}"),
                         (404, {"detail": "Folder not found"}))
        status, trash = self.req("GET", "/api/v1/library/trash")
        self.assertNotIn(trashed_in_other["id"], {r["id"] for r in trash["items"]})
        # The trashed in_other row is gone with the folder; folder cascade removed it.
        # Parent subtree: deleted_files counts only DIRECT active files of Parent
        # (the child's active file is cascade-deleted but not counted, as upstream),
        # child folder is removed as part of the cascade, deleted_folders counts 1.
        con = sim.db_connect()
        child_row = con.execute("SELECT file_path, thumbnail_path FROM library_files WHERE id = ?",
                                (in_child["id"],)).fetchone()
        con.close()
        self.assertTrue((sim.SIM_DATA / child_row["file_path"]).exists())
        self.assertTrue((sim.SIM_DATA / child_row["thumbnail_path"]).exists())
        self.assertEqual(self.bulk({"folder_ids": [f1["id"], f1["id"], 9999]}),
                         (200, {"deleted_files": 1, "deleted_folders": 1}))
        # Subtree files + bytes + thumbnails are gone; the child folder too.
        self.assertFalse((sim.SIM_DATA / child_row["file_path"]).exists())
        self.assertFalse((sim.SIM_DATA / child_row["thumbnail_path"]).exists())
        status, files = self.req("GET", "/api/v1/library/files?include_root=false")
        self.assertEqual({r["id"] for r in files}, {keep["id"]})
        status, tree = self.req("GET", "/api/v1/library/folders")
        self.assertEqual((status, tree), (200, []))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{in_parent['id']}"),
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{f2['id']}"),
                         (404, {"detail": "Folder not found"}))
        # Queue rows: pending → cancelled with the file name, completed stays
        # completed; every row lost its library link.
        con = sim.db_connect()
        qrows = con.execute("SELECT status, error_message, library_file_id FROM print_queue ORDER BY position").fetchall()
        con.close()
        self.assertEqual([(q["status"], q["library_file_id"]) for q in qrows],
                         [("cancelled", None), ("cancelled", None), ("completed", None)])
        self.assertEqual(qrows[0]["error_message"], f"'{in_parent['filename']}' was deleted from the library")
        self.assertEqual(qrows[1]["error_message"], f"'{in_child['filename']}' was deleted from the library")
        # Remaining stats reflect only the kept file.
        status, body = self.stats()
        self.assertEqual((status, body["total_files"], body["total_folders"],
                          body["total_size_bytes"]), (200, 1, 0, int(keep["file_size"])))

    # -- auth enabled ----------------------------------------------------------

    def test_permissions_and_scoping(self) -> None:
        admin = self.enable_auth()
        alice, _alice_id = self.make_user("alice", ["library:upload", "library:read_all", "library:update_all",
                                                    "library:delete_all"], ip="192.168.88.61")
        bob, _bob_id = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own",
                                              "library:delete_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")

        # Anonymous → 401 everywhere.
        for method, path, body in (("GET", "/api/v1/library/stats", None),
                                   ("POST", "/api/v1/library/files/move", b"{}"),
                                   ("POST", "/api/v1/library/bulk-delete", b"{}")):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        # Carol has none of the library permissions.
        self.assertEqual(self.stats(token=carol),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.move({"file_ids": []}, token=carol),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.bulk({}, token=carol),
                         (403, {"detail": "Missing permission: library:delete_own or library:delete_all"}))

        bf = self.folder("Bob folder", token=bob)
        af = self.folder("Alice folder", token=alice)
        sf = self.folder("Shared folder", token=admin)
        self.assertEqual(self.req("PUT", f"/api/v1/library/folders/{sf['id']}", payload={"shared": True},
                                  token=admin)[0], 200)
        b1 = self.file("b1.3mf", folder_id=bf["id"], token=bob)
        b2 = self.file("b2.3mf", token=bob)
        b3 = self.file("b3.3mf", gcode=True, token=bob)
        a1 = self.file("a1.3mf", folder_id=af["id"], token=alice)
        a2 = self.file("a2.3mf", gcode=True, token=alice)
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{a2['id']}", payload={"folder_id": bf["id"]},
                                  token=alice)[0], 200)  # alice's file inside bob's folder

        # Stats scoping: bob sees only his active files and folders visible to him
        # (own folder, shared folder, Alice's folder only because bob can't see it
        # even though it holds no bob file; BF is visible because Bob owns it and
        # holds Alice's file). Alice/admin see everything.
        status, bob_stats = self.stats(token=bob)
        self.assertEqual(status, 200, bob_stats)
        self.assertEqual((bob_stats["total_files"], bob_stats["total_size_bytes"],
                          bob_stats["files_by_type"]),
                         (3, int(b1["file_size"]) + int(b2["file_size"]) + int(b3["file_size"]),
                          {"3mf": 2, "gcode.3mf": 1}))
        # Visible folders for bob: BF (own) + SF (shared); AF not visible.
        self.assertEqual(bob_stats["total_folders"], 2)
        status, alice_stats = self.stats(token=alice)
        self.assertEqual(status, 200, alice_stats)
        self.assertEqual((alice_stats["total_files"], alice_stats["total_folders"],
                          alice_stats["files_by_type"]),
                         (5, 3, {"3mf": 3, "gcode.3mf": 2}))
        status, admin_stats = self.stats(token=admin)
        self.assertEqual((status, admin_stats["total_files"], admin_stats["total_folders"]), (200, 5, 3))

        # Move: own-only bob can use his own folder and shared folder but not AF.
        self.assertEqual(self.move({"file_ids": [b2["id"]], "folder_id": af["id"]}, token=bob),
                         (404, {"detail": "Folder not found"}))
        self.assertEqual(self.move({"file_ids": [b2["id"], a1["id"]], "folder_id": sf["id"]}, token=bob),
                         (200, {"status": "success", "moved": 1, "skipped": 1, "skipped_reasons": [
                             {"file_id": a1["id"], "code": "not_owner", "reason": "not the file owner"}]}))
        self.assertEqual(self.row(b2["id"], token=bob)["folder_id"], sf["id"])
        self.assertEqual(self.row(a1["id"], token=alice)["folder_id"], af["id"])
        # Missing files are neither moved nor skipped; bob can move into his folder.
        self.assertEqual(self.move({"file_ids": [9999], "folder_id": bf["id"]}, token=bob),
                         (200, {"status": "success", "moved": 0, "skipped": 0, "skipped_reasons": []}))
        # Alice (update_all) can move any file into any existing folder.
        self.assertEqual(self.move({"file_ids": [b1["id"]], "folder_id": af["id"]}, token=alice),
                         (200, {"status": "success", "moved": 1, "skipped": 0, "skipped_reasons": []}))
        self.assertEqual(self.row(b1["id"], token=alice)["folder_id"], af["id"])
        self.assertEqual(self.move({"file_ids": [b1["id"]], "folder_id": 9999}, token=alice),
                         (404, {"detail": "Folder not found"}))

        # Bulk delete: bob cannot touch Alice's file, folder or Alice's file inside
        # his own folder (blocker); he can delete his own empty folder and files.
        emp = self.folder("Bob empty", token=bob)
        self.assertEqual(self.bulk({"file_ids": [b3["id"], a1["id"]], "folder_ids": [af["id"], emp["id"]]},
                                   token=bob),
                         (200, {"deleted_files": 1, "deleted_folders": 1}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{b3['id']}", token=bob)[0], 404)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a1['id']}", token=alice)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{af['id']}", token=alice)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{emp['id']}", token=bob)[0], 404)
        # BF holds Alice's a2 -> blocker skips it for bob; SF is not Bob's -> skipped.
        self.assertEqual(self.bulk({"folder_ids": [bf["id"], sf["id"]]}, token=bob),
                         (200, {"deleted_files": 0, "deleted_folders": 0}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{bf['id']}", token=bob)[0], 200)
        # Bob can delete his empty folder BF after Alice moves her file out.
        self.assertEqual(self.move({"file_ids": [a2["id"]], "folder_id": sf["id"]}, token=alice)[0], 200)
        self.assertEqual(self.bulk({"folder_ids": [bf["id"]]}, token=bob),
                         (200, {"deleted_files": 0, "deleted_folders": 1}))
        # Alice (delete_all) deletes SF including Bob's files (a2 active direct + b2).
        self.assertEqual(self.bulk({"folder_ids": [sf["id"]]}, token=alice),
                         (200, {"deleted_files": 2, "deleted_folders": 1}))
        self.assertEqual(self.req("GET", f"/api/v1/library/folders/{sf['id']}", token=admin)[0], 404)
        # Bob's stats now show only b1 (moved to AF by alice): own files stay
        # visible in list/stats and make AF visible to bob.
        status, bob_after = self.stats(token=bob)
        self.assertEqual((status, bob_after["total_files"], bob_after["total_folders"]), (200, 1, 1))

        # API keys: can_manage_library gates move/bulk, can_read_status gates stats.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_rw = sim.api_keys_create(admin_caller, {
            "name": "bulk-rw", "can_read_status": True, "can_manage_library": True})
        self.assertEqual(status, 201)
        status, key_ro = sim.api_keys_create(admin_caller, {
            "name": "bulk-ro", "can_read_status": True, "can_manage_library": False})
        self.assertEqual(status, 201)
        status, key_u = sim.api_keys_create(admin_caller, {
            "name": "bulk-up", "can_read_status": False, "can_manage_library": True})
        self.assertEqual(status, 201)
        mk = self.file("keyfile.3mf", token=admin)
        kf = self.folder("Key folder", token=admin)
        self.assertEqual(self.stats(token=key_rw["key"])[0], 200)
        self.assertEqual(self.stats(token=key_ro["key"])[0], 200)
        self.assertEqual(self.stats(token=key_u["key"]),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.move({"file_ids": [mk["id"]], "folder_id": kf["id"]}, token=key_rw["key"])[0], 200)
        self.assertEqual(self.move({"file_ids": [mk["id"]]}, token=key_ro["key"]),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.bulk({"file_ids": [mk["id"]]}, token=key_ro["key"]),
                         (403, {"detail": "Missing permission: library:delete_own or library:delete_all"}))
        self.assertEqual(self.bulk({"file_ids": [mk["id"]]}, token=key_rw["key"]),
                         (200, {"deleted_files": 1, "deleted_folders": 0}))
        self.assertEqual(self.bulk({}, token=key_u["key"])[0], 200)

        # Auth disabled reopens anonymous access (mk was trashed by the key above).
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.stats()[0], 200)
        anon = self.file("anon.3mf")
        self.assertEqual(self.move({"file_ids": [anon["id"]], "folder_id": kf["id"]})[1]["moved"], 1)
        self.assertEqual(self.bulk({})[0], 200)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.stats(), not_ready)
        self.assertEqual(self.move({"file_ids": []}), not_ready)
        self.assertEqual(self.bulk({}), not_ready)


if __name__ == "__main__":
    unittest.main()
