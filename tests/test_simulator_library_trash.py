"""Tests for Phase-2c library trash bin + admin purge in the host simulator.
Mirrors components/bam_library trash/purge endpoints, services/library_trash.py
and api/routes/library_trash.py (see docs/LIBRARY.md).
"""
from __future__ import annotations

import calendar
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


def make_3mf(title: str = "Trash Job", payload_pad: int = 0) -> bytes:
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config><plate>",
             "<metadata key=\"prediction\" value=\"600\"/>",
             "<metadata key=\"weight\" value=\"5.0\"/>",
             "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"5.0\"/></plate></config>"]
    settings = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title,
                "printer_model": "X1C", "padding": "x" * payload_pad}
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


class TrashTestCase(unittest.TestCase):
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

    def make_printer(self) -> dict:
        status, body = sim.printers_create({"name": "X1C", "serial_number": "SER0001",
                                            "ip_address": "192.168.88.101", "access_code": "12345678",
                                            "model": "X1C"})
        self.assertEqual(status, 200, body)
        return body

    def upload(self, content: bytes, filename: str = "Lib.3mf", query: str = "", token: str | None = None,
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

    def full(self, file_id: int, token: str | None = None) -> dict:
        status, body = self.req("GET", f"/api/v1/library/files/{file_id}", token=token)
        self.assertEqual(status, 200, body)
        return body

    def add_days(self, iso: str, days: int) -> str:
        epoch = calendar.timegm(time.strptime(iso[:19].replace("T", " "), "%Y-%m-%d %H:%M:%S"))
        return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(epoch + days * 86400))

    # -- auth disabled ---------------------------------------------------------

    def test_trash_restore_hard_delete_empty_settings_and_purge(self) -> None:
        self.assertEqual(self.req("GET", "/api/v1/library/trash"),
                         (200, {"items": [], "total": 0, "retention_days": 30}))
        status, folder = self.req("POST", "/api/v1/library/folders", payload={"name": "Folder"})
        self.assertEqual(status, 200)
        a = self.upload(make_3mf("A"), "a.3mf", f"?folder_id={folder['id']}")[1]
        b = self.upload(make_3mf("B"), "b.3mf")[1]
        c = self.upload(make_3mf("C"), "c.3mf")[1]
        a_full, b_full = self.full(a["id"]), self.full(b["id"])
        a_file = self.tmp / a_full["file_path"]
        a_thumb = self.tmp / a_full["thumbnail_path"]
        b_file = self.tmp / b_full["file_path"]

        # Soft delete two files -> they show up in the trash (newest deleted first).
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{a['id']}")[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{b['id']}")[0], 200)
        status, trash = self.req("GET", "/api/v1/library/trash")
        self.assertEqual(status, 200, trash)
        self.assertEqual((trash["total"], trash["retention_days"], len(trash["items"])), (2, 30, 2))
        self.assertEqual([i["id"] for i in trash["items"]], [b["id"], a["id"]])
        item_a = trash["items"][1]
        self.assertEqual(set(item_a), {"id", "filename", "file_size", "thumbnail_path", "folder_id", "folder_name",
                                       "created_by_id", "created_by_username", "deleted_at", "auto_purge_at"})
        self.assertEqual((item_a["filename"], item_a["file_size"], item_a["thumbnail_path"], item_a["folder_id"],
                          item_a["folder_name"], item_a["created_by_id"], item_a["created_by_username"]),
                         ("a.3mf", a["file_size"], a_full["thumbnail_path"], folder["id"], "Folder", None, None))
        self.assertEqual(item_a["auto_purge_at"], self.add_days(item_a["deleted_at"], 30))
        self.assertEqual((trash["items"][0]["folder_id"], trash["items"][0]["folder_name"]), (None, None))
        self.assertTrue(a_file.is_file() and a_thumb.is_file() and b_file.is_file())
        # Pagination + validation.
        self.assertEqual(self.req("GET", "/api/v1/library/trash?limit=1&offset=0")[1]["items"][0]["id"], b["id"])
        self.assertEqual(self.req("GET", "/api/v1/library/trash?limit=1&offset=1")[1]["items"][0]["id"], a["id"])
        self.assertEqual(self.req("GET", "/api/v1/library/trash?offset=1")[1]["total"], 2)
        for query in ("?limit=0", "?limit=501", "?limit=x", "?offset=-1", "?offset=x"):
            self.assertEqual(self.req("GET", f"/api/v1/library/trash{query}"), (422, {"detail": "Invalid request"}))

        # Restore.
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{c['id']}/restore"),
                         (404, {"detail": "Trashed file not found"}))
        self.assertEqual(self.req("POST", "/api/v1/library/trash/9999/restore"),
                         (404, {"detail": "Trashed file not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{a['id']}/restore"),
                         (200, {"status": "success", "id": a["id"]}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a['id']}")[0], 200)
        self.assertEqual([i["id"] for i in self.req("GET", "/api/v1/library/trash")[1]["items"]], [b["id"]])
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{a['id']}/restore")[:2],
                         (404, {"detail": "Trashed file not found"}))

        # Hard delete one trashed file: row + bytes + thumbnail removed; active file untouched.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{a['id']}"),
                         (404, {"detail": "Trashed file not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{b['id']}"), (200, {"status": "success"}))
        self.assertFalse(b_file.exists())
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{b['id']}"),
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/trash")[1], {"items": [], "total": 0, "retention_days": 30})
        self.assertTrue(a_file.is_file() and a_thumb.is_file())

        # Queue references: pending/skipped rows are cancelled with the file name,
        # completed rows keep their status; all lose library_file_id.
        printer = self.make_printer()
        d = self.upload(make_3mf("D"), "d.3mf")[1]
        q_pending = self.req("POST", "/api/v1/queue",
                             payload={"library_file_id": d["id"], "printer_id": printer["id"]})[1]
        q_done = self.req("POST", "/api/v1/queue",
                          payload={"library_file_id": d["id"], "printer_id": printer["id"]})[1]
        q_skipped = self.req("POST", "/api/v1/queue",
                             payload={"library_file_id": d["id"], "printer_id": printer["id"]})[1]
        con = sim.db_connect()
        try:
            con.execute("UPDATE print_queue SET status = 'completed' WHERE id = ?", (q_done["id"],))
            con.execute("UPDATE print_queue SET status = 'skipped' WHERE id = ?", (q_skipped["id"],))
            con.commit()
        finally:
            con.close()
        self.req("DELETE", f"/api/v1/library/files/{d['id']}")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{d['id']}"), (200, {"status": "success"}))
        for qid, expected_status in ((q_pending["id"], "cancelled"), (q_skipped["id"], "cancelled"),
                                     (q_done["id"], "completed")):
            status, q = self.req("GET", f"/api/v1/queue/{qid}")
            self.assertEqual((status, q["status"], q["library_file_id"]), (200, expected_status, None))
            if expected_status == "cancelled":
                self.assertEqual(q["error_message"], "'d.3mf' was deleted from the library")
                self.assertIsNotNone(q["completed_at"])
            else:
                self.assertIsNone(q["error_message"])

        # Empty trash: only trashed rows are purged, active rows stay.
        e = self.upload(make_3mf("E"), "e.3mf")[1]
        f = self.upload(make_3mf("F", payload_pad=5000), "f.3mf")[1]
        e_full, f_full = self.full(e["id"]), self.full(f["id"])
        self.req("DELETE", f"/api/v1/library/files/{e['id']}")
        self.req("DELETE", f"/api/v1/library/files/{f['id']}")
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash"), (200, {"deleted": 2}))
        self.assertFalse((self.tmp / e_full["file_path"]).exists())
        self.assertFalse((self.tmp / e_full["thumbnail_path"]).exists())
        self.assertFalse((self.tmp / f_full["file_path"]).exists())
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{e['id']}")[0], 404)
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash"), (200, {"deleted": 0}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a['id']}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{c['id']}")[0], 200)

        # Trash settings (defaults, save, validation, retention affects auto_purge_at).
        self.assertEqual(self.req("GET", "/api/v1/library/trash/settings"),
                         (200, {"retention_days": 30, "auto_purge_enabled": False, "auto_purge_days": 90,
                                "auto_purge_include_never_printed": True}))
        status, saved = self.req("PUT", "/api/v1/library/trash/settings",
                                 payload={"retention_days": 7, "auto_purge_enabled": True, "auto_purge_days": 14,
                                          "auto_purge_include_never_printed": False})
        self.assertEqual((status, saved), (200, {"retention_days": 7, "auto_purge_enabled": True,
                                                 "auto_purge_days": 14,
                                                 "auto_purge_include_never_printed": False}))
        self.assertEqual(self.req("GET", "/api/v1/library/trash/settings"), (200, saved))
        h = self.upload(make_3mf("H"), "h.3mf")[1]
        self.req("DELETE", f"/api/v1/library/files/{h['id']}")
        trash = self.req("GET", "/api/v1/library/trash")[1]
        self.assertEqual((trash["retention_days"], trash["total"]), (7, 1))
        self.assertEqual(trash["items"][0]["auto_purge_at"], self.add_days(trash["items"][0]["deleted_at"], 7))
        self.req("DELETE", "/api/v1/library/trash")
        # Omitted optional fields reset to their Pydantic defaults.
        self.assertEqual(self.req("PUT", "/api/v1/library/trash/settings", payload={"retention_days": 365}),
                         (200, {"retention_days": 365, "auto_purge_enabled": False, "auto_purge_days": 90,
                                "auto_purge_include_never_printed": True}))
        for bad, code, detail in ((None, 422, "Invalid request"), ({}, 422, "Invalid request"),
                                  ({"retention_days": 0}, 422, "Invalid request"),
                                  ({"retention_days": 366}, 422, "Invalid request"),
                                  ({"retention_days": 30, "auto_purge_days": 6}, 422, "Invalid request"),
                                  ({"retention_days": 30, "auto_purge_days": 3651}, 422, "Invalid request"),
                                  ({"retention_days": 30, "auto_purge_enabled": "yes"}, 422, "Invalid request"),
                                  ({"retention_days": 30, "auto_purge_include_never_printed": 1}, 422,
                                   "Invalid request")):
            self.assertEqual(self.req("PUT", "/api/v1/library/trash/settings", payload=bad),
                             (code, {"detail": detail}), bad)
        self.assertEqual(self.req("PUT", "/api/v1/library/trash/settings", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        # Admin purge preview/execute.
        p1 = self.upload(make_3mf("P1", payload_pad=100), "p1.3mf")[1]
        p2 = self.upload(make_3mf("P2", payload_pad=200), "p2.3mf")[1]
        p3 = self.upload(make_3mf("P3"), "p3.3mf")[1]
        p4 = self.upload(make_3mf("P4"), "p4.3mf")[1]
        con = sim.db_connect()
        try:
            con.execute("UPDATE library_files SET last_printed_at = '2020-01-01 00:00:00', "
                        "created_at = '2019-12-01 00:00:00' WHERE id = ?", (p1["id"],))
            con.execute("UPDATE library_files SET last_printed_at = NULL, created_at = '2020-01-02 00:00:00' "
                        "WHERE id = ?", (p2["id"],))
            con.execute("UPDATE library_files SET last_printed_at = datetime('now', '-1 day'), "
                        "created_at = '2020-01-03 00:00:00' WHERE id = ?", (p3["id"],))
            con.execute("UPDATE library_files SET last_printed_at = '2020-01-01 00:00:00', "
                        "created_at = '2019-12-01 00:00:00', deleted_at = '2020-01-05 00:00:00' WHERE id = ?",
                        (p4["id"],))
            con.commit()
        finally:
            con.close()
        status, preview = self.req("GET", "/api/v1/library/purge/preview?older_than_days=30")
        self.assertEqual(status, 200, preview)
        self.assertEqual((preview["count"], preview["total_bytes"], preview["sample_filenames"],
                          preview["older_than_days"], preview["include_never_printed"]),
                         (2, p1["file_size"] + p2["file_size"], ["p1.3mf", "p2.3mf"], 30, True))
        preview = self.req("GET", "/api/v1/library/purge/preview?older_than_days=30&include_never_printed=false")[1]
        self.assertEqual((preview["count"], preview["sample_filenames"], preview["include_never_printed"]),
                         (1, ["p1.3mf"], False))
        for query in ("", "?older_than_days=0", "?older_than_days=3651", "?older_than_days=abc",
                      "?older_than_days=30&include_never_printed=maybe"):
            self.assertEqual(self.req("GET", f"/api/v1/library/purge/preview{query}"),
                             (422, {"detail": "Invalid request"}), query)
        self.assertEqual(self.req("POST", "/api/v1/library/purge", payload={"older_than_days": 30}),
                         (200, {"moved_to_trash": 2}))
        self.assertEqual(self.req("POST", "/api/v1/library/purge", payload={"older_than_days": 30}),
                         (200, {"moved_to_trash": 0}))
        trash_ids = sorted(i["id"] for i in self.req("GET", "/api/v1/library/trash")[1]["items"])
        self.assertEqual(trash_ids, sorted([p1["id"], p2["id"], p4["id"]]))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{p1['id']}")[0], 404)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{p3['id']}")[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/library/purge/preview?older_than_days=30")[1]["count"], 0)
        self.assertEqual(self.req("POST", "/api/v1/library/purge",
                                  payload={"older_than_days": 30, "include_never_printed": False}),
                         (200, {"moved_to_trash": 0}))
        for bad in (None, {}, {"older_than_days": 0}, {"older_than_days": 3651}, {"older_than_days": "30"},
                    {"older_than_days": 30, "include_never_printed": "yes"}, []):
            self.assertEqual(self.req("POST", "/api/v1/library/purge", payload=bad),
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/purge", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

    # -- auth enabled ----------------------------------------------------------

    def test_trash_scopes_and_purge_permissions(self) -> None:
        admin_jwt = self.enable_auth()
        bob_jwt, bob_id = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own",
                                                 "library:delete_own"], ip="192.168.88.61")
        carol_jwt, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.62")

        # Anonymous rejected everywhere.
        for method, path, body in (("GET", "/api/v1/library/trash", None),
                                   ("DELETE", "/api/v1/library/trash", None),
                                   ("POST", "/api/v1/library/trash/1/restore", None),
                                   ("DELETE", "/api/v1/library/trash/1", None),
                                   ("GET", "/api/v1/library/trash/settings", None),
                                   ("PUT", "/api/v1/library/trash/settings", b"{}"),
                                   ("GET", "/api/v1/library/purge/preview?older_than_days=30", None),
                                   ("POST", "/api/v1/library/purge", b"{}")):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        self.assertEqual(self.req("GET", "/api/v1/library/trash", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: library:delete_own or library:delete_all"}))
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: library:delete_own or library:delete_all"}))

        # Bob trashes two of his files; admin trashes one of his.
        b1 = self.upload(make_3mf("B1"), "b1.3mf", token=bob_jwt)[1]
        b2 = self.upload(make_3mf("B2"), "b2.3mf", token=bob_jwt)[1]
        a1 = self.upload(make_3mf("A1"), "a1.3mf", token=admin_jwt)[1]
        for fid, tok in ((b1["id"], bob_jwt), (b2["id"], bob_jwt), (a1["id"], admin_jwt)):
            self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}", token=tok)[0], 200)
        # Bob only sees his own trash; admin (delete_all) sees everyone's.
        status, bob_trash = self.req("GET", "/api/v1/library/trash", token=bob_jwt)
        self.assertEqual((status, bob_trash["total"], [i["id"] for i in bob_trash["items"]]),
                         (200, 2, [b2["id"], b1["id"]]))
        self.assertTrue(all(i["created_by_id"] == bob_id and i["created_by_username"] == "bob"
                            for i in bob_trash["items"]))
        status, admin_trash = self.req("GET", "/api/v1/library/trash", token=admin_jwt)
        self.assertEqual((status, admin_trash["total"]),
                         (200, 3))
        self.assertEqual([i["id"] for i in admin_trash["items"]], [a1["id"], b2["id"], b1["id"]])
        # Bob cannot restore/hard-delete admin's trashed row -> 403 own-only message.
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{a1['id']}/restore", token=bob_jwt),
                         (403, {"detail": "You can only manage your own trashed files"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{a1['id']}", token=bob_jwt),
                         (403, {"detail": "You can only manage your own trashed files"}))
        # Admin can restore bob's row; admin can hard-delete bob's other row.
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{b1['id']}/restore", token=admin_jwt),
                         (200, {"status": "success", "id": b1["id"]}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{b1['id']}", token=bob_jwt)[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{b2['id']}", token=admin_jwt),
                         (200, {"status": "success"}))
        # Bob trashes b1 again; emptying his trash removes only his row, admin's stays.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{b1['id']}", token=bob_jwt)[0], 200)
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash", token=bob_jwt),
                         (200, {"deleted": 1}))
        self.assertEqual([i["id"] for i in self.req("GET", "/api/v1/library/trash", token=bob_jwt)[1]["items"]], [])
        self.assertEqual([i["id"] for i in self.req("GET", "/api/v1/library/trash", token=admin_jwt)[1]["items"]],
                         [a1["id"]])
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash", token=admin_jwt), (200, {"deleted": 1}))
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: library:delete_own or library:delete_all"}))

        # Purge settings/preview/execute are admin-only (library:purge).
        for method, path, payload in (("GET", "/api/v1/library/trash/settings", _MISSING),
                                      ("PUT", "/api/v1/library/trash/settings", {"retention_days": 10}),
                                      ("GET", "/api/v1/library/purge/preview?older_than_days=30", _MISSING),
                                      ("POST", "/api/v1/library/purge", {"older_than_days": 30})):
            status, body = self.req(method, path, token=bob_jwt, payload=payload)
            self.assertEqual((status, body), (403, {"detail": "Missing required permissions: library:purge"}),
                             (method, path))
            status, body = self.req(method, path, token=carol_jwt, payload=payload)
            self.assertEqual(status, 403, (method, path))
        self.assertEqual(self.req("GET", "/api/v1/library/trash/settings", token=admin_jwt)[0], 200)
        self.assertEqual(self.req("PUT", "/api/v1/library/trash/settings", token=admin_jwt,
                                  payload={"retention_days": 14})[1]["retention_days"], 14)
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash/9999", token=bob_jwt)[:2],
                         (404, {"detail": "Trashed file not found"}))

        # API keys: delete_all scope needs can_manage_library; purge is not in
        # the scope map, so keys can never call purge/settings.
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        status, key_all = sim.api_keys_create(admin_caller, {"name": "trash-key", "can_read_status": True,
                                                             "can_manage_library": True})
        self.assertEqual(status, 201, key_all)
        k_file = self.upload(make_3mf("K"), "k.3mf", api_key=key_all["key"])[1]
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{k_file['id']}", token=key_all["key"])[0], 200)
        status, key_trash = self.req("GET", "/api/v1/library/trash", token=key_all["key"])
        self.assertEqual((status, key_trash["total"], key_trash["items"][0]["id"]), (200, 1, k_file["id"]))
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{k_file['id']}/restore", token=key_all["key"]),
                         (200, {"status": "success", "id": k_file["id"]}))
        for method, path, payload in (("GET", "/api/v1/library/trash/settings", _MISSING),
                                      ("GET", "/api/v1/library/purge/preview?older_than_days=30", _MISSING),
                                      ("POST", "/api/v1/library/purge", {"older_than_days": 30})):
            self.assertEqual(self.req(method, path, token=key_all["key"], payload=payload),
                             (403, {"detail": "API keys cannot be used for administrative operations"}))
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "trash-ro", "can_read_status": True,
                                                            "can_manage_library": False})
        self.assertEqual(status, 201, key_ro)
        # Ownership gates report the generic own/all message when a key lacks the mapped scope flag.
        self.assertEqual(self.req("GET", "/api/v1/library/trash", token=key_ro["key"]),
                         (403, {"detail": "Missing permission: library:delete_own or library:delete_all"}))

        # Disabling auth re-opens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin_jwt}")[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/library/trash")[0], 200)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.req("GET", "/api/v1/library/trash"), not_ready)
        self.assertEqual(self.req("POST", "/api/v1/library/trash/1/restore"), not_ready)
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash/1"), not_ready)
        self.assertEqual(self.req("DELETE", "/api/v1/library/trash"), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/trash/settings"), not_ready)
        self.assertEqual(self.req("PUT", "/api/v1/library/trash/settings", payload={"retention_days": 30}), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/purge/preview?older_than_days=30"), not_ready)
        self.assertEqual(self.req("POST", "/api/v1/library/purge", payload={"older_than_days": 30}), not_ready)


if __name__ == "__main__":
    unittest.main()
