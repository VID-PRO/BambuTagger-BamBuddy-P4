"""Tests for Phase-2c library files core (3MF upload, list, get, PUT, soft
delete, download, thumbnail) and queue integration via library_file_id in the
host simulator. Mirrors components/bam_library + components/bam_queue and
upstream models/library.py + api/routes/library.py (subset; docs/LIBRARY.md).
"""
from __future__ import annotations

import hashlib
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
INVALID_ZIP = ("This .3mf file isn't a valid ZIP container. 3MF files are ZIP archives - either the file is "
               "corrupted or it's raw gcode renamed to .3mf. Re-export from your slicer using its "
               "'Export Plate Sliced File' action.")
_MISSING = object()


def make_3mf(title: str = "Lib Model", printer_model: str | None = "X1C",
             filaments: list[tuple[str, str, str]] | None = None, prediction: int = 1800,
             weight: str = "12.5", thumb: bytes | None = PNG) -> bytes:
    if filaments is None:
        filaments = [("PLA", "#FF0000", "10.0"), ("PETG", "#00FF00", "2.5")]
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config><plate>",
             f"<metadata key=\"prediction\" value=\"{prediction}\"/>",
             f"<metadata key=\"weight\" value=\"{weight}\"/>"]
    for ftype, color, used in filaments:
        parts.append(f"<filament type=\"{ftype}\" color=\"{color}\" used_g=\"{used}\"/>")
    parts.append("</plate></config>")
    settings: dict[str, object] = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title}
    if printer_model is not None:
        settings["printer_model"] = printer_model
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
        if thumb is not None:
            zf.writestr("Metadata/plate_1.png", thumb)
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


class LibraryTestCase(unittest.TestCase):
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

    def make_printer(self, name: str, serial: str, model: str) -> dict:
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

    # -- auth disabled: full flow -----------------------------------------------

    def test_upload_list_get_update_delete_http(self) -> None:
        content = make_3mf("Benchy Embedded Title")
        status, up = self.upload(content, "Benchy.3mf")
        self.assertEqual(status, 200, up)
        file_id = up["id"]
        self.assertEqual(set(up), {"id", "filename", "file_type", "file_size", "thumbnail_path", "duplicate_of",
                                   "metadata"})
        self.assertEqual((up["filename"], up["file_type"], up["file_size"], up["duplicate_of"]),
                         ("Benchy.3mf", "3mf", len(content), None))
        self.assertTrue(up["thumbnail_path"].startswith("library/library_") and up["thumbnail_path"].endswith(".png"))
        self.assertEqual(up["metadata"], {
            "print_time_seconds": 1800, "filament_used_grams": 12.5, "filament_type": "PLA,PETG",
            "filament_color": "#FF0000,#00FF00", "layer_height": 0.2, "nozzle_diameter": 0.4,
            "sliced_for_model": "X1C"})
        self.assertTrue((self.tmp / up["thumbnail_path"]).is_file())

        # Duplicate upload: duplicate_of points at the existing active row.
        status, dup = self.upload(content, "Benchy Copy.3mf")
        self.assertEqual((status, dup["duplicate_of"], dup["metadata"]), (200, file_id, up["metadata"]))
        other = make_3mf("Other", None, [("ABS", "#000000", "30.0")], prediction=600, weight="30.0", thumb=None)
        status, third = self.upload(other, "Other.3mf")
        self.assertEqual((status, third["duplicate_of"], third["thumbnail_path"]), (200, None, None))
        self.assertNotIn("sliced_for_model", third["metadata"])
        self.assertEqual(third["metadata"], {
            "print_time_seconds": 600, "filament_used_grams": 30.0, "filament_type": "ABS",
            "filament_color": "#000000", "layer_height": 0.2, "nozzle_diameter": 0.4})

        # GET single: full FileResponse-compatible shape.
        status, got = self.req("GET", f"/api/v1/library/files/{file_id}")
        self.assertEqual(status, 200, got)
        self.assertEqual(got["id"], file_id)
        self.assertEqual((got["folder_id"], got["folder_name"], got["project_id"], got["project_name"],
                          got["is_external"]), (None, None, None, None, False))
        self.assertEqual((got["filename"], got["file_type"], got["file_size"], got["file_hash"]),
                         ("Benchy.3mf", "3mf", len(content), hashlib.sha256(content).hexdigest()))
        self.assertTrue(got["file_path"].startswith("library/library_") and got["file_path"].endswith(".3mf"))
        self.assertEqual(got["thumbnail_path"], up["thumbnail_path"])
        self.assertEqual(got["metadata"], up["metadata"])
        self.assertEqual((got["print_count"], got["last_printed_at"], got["notes"], got["external_url"],
                          got["clears_plate"], got["photos"], got["source_url"]), (0, None, None, None, False, [],
                                                                                  None))
        self.assertEqual(got["duplicate_count"], 1)
        self.assertEqual(len(got["duplicates"]), 1)
        self.assertEqual((got["duplicates"][0]["id"], got["duplicates"][0]["filename"],
                          got["duplicates"][0]["folder_id"], got["duplicates"][0]["folder_name"]),
                         (dup["id"], "Benchy Copy.3mf", None, None))
        self.assertIn("T", got["duplicates"][0]["created_at"])
        self.assertEqual((got["created_by_id"], got["created_by_username"]), (None, None))
        self.assertIn("T", got["created_at"])
        self.assertIn("T", got["updated_at"])
        self.assertEqual((got["print_name"], got["print_time_seconds"], got["filament_used_grams"],
                          got["sliced_for_model"]), (None, 1800, 12.5, "X1C"))

        # List: FileListResponse shape, newest first.
        status, items = self.req("GET", "/api/v1/library/files")
        self.assertEqual(status, 200)
        self.assertEqual([i["id"] for i in items], [third["id"], dup["id"], file_id])
        item = items[-1]
        self.assertEqual((item["id"], item["folder_id"], item["is_external"], item["filename"], item["file_type"],
                          item["file_size"], item["thumbnail_path"], item["print_count"], item["duplicate_count"],
                          item["created_by_id"], item["created_by_username"], item["fs_modified_at"],
                          item["print_name"], item["print_time_seconds"], item["filament_used_grams"],
                          item["sliced_for_model"], item["tags"], item["variant_group_id"], item["variant_count"],
                          item["folder_name"], item["external_url"], item["clears_plate"], item["has_notes"],
                          item["photo_count"]),
                         (file_id, None, False, "Benchy.3mf", "3mf", len(content), up["thumbnail_path"], 0, 1,
                          None, None, None, None, 1800, 12.5, "X1C", [], None, 0, None, None, False, False, 0))
        self.assertIn("T", item["created_at"])
        self.assertEqual(items[0]["thumbnail_path"], None)

        # List filters.
        def ids(query: str) -> list[int]:
            status, rows = self.req("GET", f"/api/v1/library/files{query}")
            self.assertEqual(status, 200, rows)
            return [r["id"] for r in rows]

        self.assertEqual(ids("?include_root=false"), [third["id"], dup["id"], file_id])
        self.assertEqual(ids("?folder_id=1"), [])
        self.assertEqual(ids("?internal_only=true"), [third["id"], dup["id"], file_id])
        self.assertEqual(ids("?external_only=true"), [])
        for query in ("?folder_id=abc", "?include_root=maybe", "?internal_only=yes&external_only=true",
                      "?internal_only=1&external_only=1"):
            if "internal" in query:
                self.assertEqual(self.req("GET", f"/api/v1/library/files{query}")[:2],
                                 (400, {"detail": "internal_only and external_only are mutually exclusive"}))
            else:
                self.assertEqual(self.req("GET", f"/api/v1/library/files{query}")[0], 422, query)

        # Upload validation.
        for name, payload, code, detail in (
            ("Bad<Name>.3mf", content, 400, "Filename contains characters not allowed on printer SD cards"),
            ("CON.3mf", content, 400, "Filename contains characters not allowed on printer SD cards"),
            ("LPT1.backup.3mf", content, 400, "Filename contains characters not allowed on printer SD cards"),
            ("file.stl", content, 400, "Only .3mf files are supported yet"),
            ("fake.3mf", b"not a zip at all", 400, INVALID_ZIP),
            ("bad.3mf", b"PK\x03\x04junk-data", 400, INVALID_ZIP),
        ):
            status, body = self.upload(payload, name)
            self.assertEqual((status, body), (code, {"detail": detail}), name)
        status, body = self.upload(content, "X.3mf", "?folder_id=1")
        self.assertEqual((status, body), (404, {"detail": "Folder not found"}))
        status, body = self.upload(content, "X.3mf", "?folder_id=abc")
        self.assertEqual((status, body), (422, {"detail": "Invalid request"}))
        status, body = self.upload(content, "X.3mf", "?clears_plate=maybe")
        self.assertEqual((status, body), (422, {"detail": "Invalid request"}))
        # clears_plate upload flag (auth disabled -> no permission needed).
        status, cleared = self.upload(other, "Clear.3mf", "?clears_plate=true")
        self.assertEqual(status, 200, cleared)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{cleared['id']}")[1]["clears_plate"], True)
        status, body = self.http.request("POST", "/api/v1/library/files", b"xx", {
            "Content-Type": "application/json", "Content-Length": "2"})[0], None
        self.assertEqual(status, 400)

        # PUT update.
        status, updated = self.req("PUT", f"/api/v1/library/files/{file_id}", payload={
            "filename": "Renamed.3mf", "notes": "my notes", "external_url": "  https://example.test/model  ",
            "clears_plate": True, "folder_id": 0, "project_id": 0})
        self.assertEqual(status, 200, updated)
        self.assertEqual((updated["filename"], updated["notes"], updated["external_url"], updated["clears_plate"]),
                         ("Renamed.3mf", "my notes", "https://example.test/model", True))
        self.assertEqual((updated["metadata"], updated["duplicate_count"]), (up["metadata"], 1))
        status, cleared2 = self.req("PUT", f"/api/v1/library/files/{file_id}",
                                    payload={"notes": "", "external_url": "   ", "clears_plate": False,
                                             "filename": None, "folder_id": None})
        self.assertEqual(status, 200, cleared2)
        self.assertEqual((cleared2["notes"], cleared2["external_url"], cleared2["clears_plate"],
                          cleared2["filename"]), (None, None, False, "Renamed.3mf"))
        status, listed = self.req("GET", "/api/v1/library/files?include_root=false")
        row = next(i for i in listed if i["id"] == file_id)
        self.assertEqual((row["has_notes"], row["external_url"], row["clears_plate"], row["filename"]),
                         (False, None, False, "Renamed.3mf"))
        status, noted = self.req("PUT", f"/api/v1/library/files/{file_id}", payload={"notes": "has note"})
        row = next(i for i in self.req("GET", "/api/v1/library/files?include_root=false")[1] if i["id"] == file_id)
        self.assertEqual((row["has_notes"], noted["notes"]), (True, "has note"))
        for bad, code, detail in (
            ({"filename": "a/b.3mf"}, 400, "Filename contains characters not allowed on printer SD cards"),
            ({"filename": ""}, 422, "Invalid request"),
            ({"filename": "x" * 256}, 422, "Invalid request"),
            ({"filename": 5}, 422, "Invalid request"),
            ({"folder_id": 5}, 404, "Folder not found"),
            ({"folder_id": "1"}, 422, "Invalid request"),
            ({"project_id": 7}, 404, "Project not found"),
            ({"project_id": "x"}, 422, "Invalid request"),
            ({"notes": 5}, 422, "Invalid request"),
            ({"external_url": "ftp://example.test"}, 422, "Invalid request"),
            ({"external_url": "javascript:alert(1)"}, 422, "Invalid request"),
            ({"external_url": "x" * 501}, 422, "Invalid request"),
            ({"clears_plate": "yes"}, 422, "Invalid request"),
        ):
            status, body = self.req("PUT", f"/api/v1/library/files/{file_id}", payload=bad)
            self.assertEqual((status, body), (code, {"detail": detail}), bad)
        self.assertEqual(self.req("PUT", "/api/v1/library/files/9999", payload={"notes": "x"})[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{file_id}", payload=[1])[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{file_id}", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        # Download + thumbnail.
        status, data = self.req("GET", f"/api/v1/library/files/{file_id}/download")
        self.assertEqual((status, data), (200, content))
        status, rh, data = self.http.request("GET", f"/api/v1/library/files/{file_id}/download")
        self.assertEqual(rh["content-type"], "application/octet-stream")
        self.assertEqual(rh["content-disposition"], 'attachment; filename="Renamed.3mf"')
        status, data = self.req("GET", f"/api/v1/library/files/{file_id}/thumbnail")
        self.assertEqual((status, data), (200, PNG))
        status, rh, _ = self.http.request("GET", f"/api/v1/library/files/{file_id}/thumbnail")
        self.assertEqual(rh["content-type"], "image/png")
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{third['id']}/thumbnail")[:2],
                         (404, {"detail": "Thumbnail not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files/9999")[:2], (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files/9999/download")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files/9999/thumbnail")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files/abc")[:2], (404, {"detail": "Not Found"}))

        # Soft delete -> trash; hidden from all active routes; duplicate detection ignores trashed rows.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{file_id}")[:2],
                         (200, {"status": "success", "message": "File moved to trash", "trashed": True}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{file_id}")[:2], (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{file_id}/download")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{file_id}/thumbnail")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{file_id}")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{file_id}", payload={"notes": "x"})[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(ids("?include_root=false"), [cleared["id"], third["id"], dup["id"]])
        # The remaining active copy has no more duplicates; a fresh upload finds no duplicate_of either.
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{dup['id']}")[1]["duplicate_count"], 0)
        status, again = self.upload(content, "Again.3mf")
        self.assertEqual((status, again["duplicate_of"]), (200, dup["id"]))
        # Files stay on disk after soft delete (trash keeps bytes until purge).
        self.assertTrue((self.tmp / got["file_path"]).is_file())
        # Missing bytes on disk.
        cleared_full = self.req("GET", f"/api/v1/library/files/{cleared['id']}")[1]
        (self.tmp / cleared_full["file_path"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{cleared['id']}/download")[:2],
                         (404, {"detail": "File not found on disk"}))
        (self.tmp / dup["thumbnail_path"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{dup['id']}/thumbnail")[:2],
                         (404, {"detail": "Thumbnail not found"}))

    # -- auth enabled: ownership + permissions -----------------------------------

    def test_ownership_permissions_and_media_tokens(self) -> None:
        admin_jwt = self.enable_auth()
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        bob_jwt, bob_id = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own",
                                                 "library:delete_own"], ip="192.168.88.61")
        alice_jwt, alice_id = self.make_user("alice", ["library:upload", "library:read_all", "library:update_all",
                                                       "library:delete_all", "printers:clear_plate"],
                                             ip="192.168.88.62")
        carol_jwt, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        content = make_3mf("Bob Lib")

        # Anonymous is rejected when auth is enabled.
        for method, path, body in (("GET", "/api/v1/library/files", None), ("GET", "/api/v1/library/files/1", None),
                                   ("GET", "/api/v1/library/files/1/download", None),
                                   ("GET", "/api/v1/library/files/1/thumbnail", None),
                                   ("POST", "/api/v1/library/files", b"{}"),
                                   ("PUT", "/api/v1/library/files/1", b"{}"),
                                   ("DELETE", "/api/v1/library/files/1", None)):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})

        # Permission gates.
        self.assertEqual(self.upload(content, "c.3mf", token=carol_jwt)[:2],
                         (403, {"detail": "Missing required permissions: library:upload"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        # Uploads: bob owns his row, alice's clears_plate needs printers:clear_plate.
        status, b_file = self.upload(content, "bob.3mf", token=bob_jwt)
        self.assertEqual(status, 200, b_file)
        self.assertIsNone(b_file["duplicate_of"])
        status, b_row = self.req("GET", f"/api/v1/library/files/{b_file['id']}", token=bob_jwt)
        self.assertEqual((b_row["created_by_id"], b_row["created_by_username"]), (bob_id, "bob"))
        self.assertEqual(self.upload(content, "c.3mf", "?clears_plate=true", token=bob_jwt)[:2],
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        status, a_up = self.upload(make_3mf("Alice Lib"), "alice.3mf", "?clears_plate=true", token=alice_jwt)
        self.assertEqual(status, 200, a_up)
        a_id = a_up["id"]
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}", token=alice_jwt)[1]["clears_plate"], True)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}", token=alice_jwt)[1]["created_by_id"],
                         alice_id)

        # Bob sees only his own file; hidden rows answer 404 File not found.
        self.assertEqual([i["id"] for i in self.req("GET", "/api/v1/library/files", token=bob_jwt)[1]],
                         [b_file["id"]])
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}", token=bob_jwt)[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}/download", token=bob_jwt)[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{a_id}", token=bob_jwt,
                                  payload={"notes": "hack"})[:2],
                         (403, {"detail": "You can only update your own files"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{a_id}", token=bob_jwt)[:2],
                         (403, {"detail": "You can only delete your own files"}))
        # Bob edits his own file, but still cannot switch clears_plate on himself.
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{b_file['id']}", token=bob_jwt,
                                  payload={"notes": "mine"})[1]["notes"], "mine")
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{b_file['id']}", token=bob_jwt,
                                  payload={"clears_plate": True})[:2],
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        # Alice (update_all) can edit and delete bob's file; read_all lists everything.
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{b_file['id']}", token=alice_jwt)[0], 200)
        self.assertEqual([i["id"] for i in self.req("GET", "/api/v1/library/files", token=alice_jwt)[1]],
                         [a_id, b_file["id"]])
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{b_file['id']}", token=alice_jwt,
                                  payload={"clears_plate": True})[1]["clears_plate"], True)

        # Media-token thumbnail gate.
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob_jwt}")
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice_jwt}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol_jwt}")
        status, data = self.req("GET", f"/api/v1/library/files/{b_file['id']}/thumbnail?token={m_bob['token']}")
        self.assertEqual((status, data), (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}/thumbnail?token={m_bob['token']}")[:2],
                         (404, {"detail": "File not found"}))
        status, data = self.req("GET", f"/api/v1/library/files/{a_id}/thumbnail?token={m_alice['token']}")
        self.assertEqual((status, data), (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}/thumbnail?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}/thumbnail?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{a_id}/thumbnail?token=")[0], 401)
        # Bob deletes his own file via API; alice deletes her own.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{b_file['id']}", token=bob_jwt),
                         (200, {"status": "success", "message": "File moved to trash", "trashed": True}))

        # API keys: can_manage_library (upload/update/delete) + can_read_status (read).
        status, key_all = sim.api_keys_create(admin_caller, {"name": "lib-key", "can_read_status": True,
                                                             "can_manage_library": True,
                                                             "can_control_printer": False})
        self.assertEqual(status, 201, key_all)
        status, k_up = self.upload(content, "key.3mf", api_key=key_all["key"])
        self.assertEqual(status, 200, k_up)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{k_up['id']}", api_key=key_all["key"])[1]
                         ["created_by_id"], admin_caller["user_id"])
        self.assertEqual(self.upload(content, "key2.3mf", "?clears_plate=true", api_key=key_all["key"])[:2],
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{k_up['id']}", api_key=key_all["key"],
                                  payload={"notes": "keyed"})[0], 200)
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "lib-ro", "can_read_status": True,
                                                            "can_manage_library": False})
        self.assertEqual(status, 201, key_ro)
        self.assertEqual(len(self.req("GET", "/api/v1/library/files", api_key=key_ro["key"])[1]), 2)
        self.assertEqual(self.upload(content, "ro.3mf", api_key=key_ro["key"])[:2],
                         (403, {"detail": "API key does not have 'can_manage_library' permission"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{k_up['id']}", api_key=key_ro["key"])[0], 403)
        # API-key minted media tokens are rejected on thumbnail routes.
        status, km, _ = sim.auth_media_token(None, key_all["key"])
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{k_up['id']}/thumbnail?token={km['token']}")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))

        # Disabling auth re-opens anonymous access.
        status, _, _ = sim.auth_disable(f"Bearer {admin_jwt}")
        self.assertEqual(status, 200)
        self.assertEqual(len(self.req("GET", "/api/v1/library/files")[1]), 2)

    # -- queue integration via library_file_id -----------------------------------

    def test_library_file_queue_integration(self) -> None:
        x1c = self.make_printer("X1C Werkstatt", "SER0001", "X1C")
        x1c2 = self.make_printer("X1C Regal", "SER0002", "X1C")
        a1 = self.make_printer("A1 mini", "SER0003", "A1 mini")
        lib_content = make_3mf("Lib Model", "X1C", [("PETG", "#00FF00", "3.0"), ("PLA", "#FF0000", "4.0")],
                               prediction=1800, weight="7.0")
        status, lib = self.upload(lib_content, "Lib.3mf")
        self.assertEqual(status, 200, lib)
        lib_row = self.req("GET", f"/api/v1/library/files/{lib['id']}")[1]

        status, item = self.req("POST", "/api/v1/queue", payload={"library_file_id": lib["id"],
                                                                   "printer_id": x1c["id"]})
        self.assertEqual(status, 200, item)
        self.assertEqual((item["archive_id"], item["library_file_id"], item["archive_deleted"],
                          item["archive_name"], item["archive_thumbnail"]), (None, lib["id"], False, None, None))
        self.assertEqual((item["library_file_name"], item["library_file_thumbnail"]),
                         ("Lib.3mf", lib["thumbnail_path"]))
        self.assertEqual((item["printer_name"], item["print_time_seconds"], item["filament_used_grams"],
                          item["filament_type"], item["filament_color"], item["layer_height"],
                          item["nozzle_diameter"], item["sliced_for_model"], item["bed_type"], item["clears_plate"]),
                         ("X1C Werkstatt", 1800, 7.0, "PETG,PLA", "#00FF00,#FF0000", 0.2, 0.4, "X1C", None, False))
        self.assertEqual(lib_row["print_time_seconds"], 1800)

        # G-code gate uses the library metadata.
        self.assertEqual(self.req("POST", "/api/v1/queue", payload={"library_file_id": lib["id"],
                                                                     "printer_id": a1["id"]})[:2],
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        self.assertEqual(self.req("POST", "/api/v1/queue", payload={"library_file_id": lib["id"],
                                                                     "target_model": "A1 Mini"})[:2],
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        status, model_item = self.req("POST", "/api/v1/queue", payload={"library_file_id": lib["id"],
                                                                        "target_model": "X1C"})
        self.assertEqual(status, 200, model_item)
        self.assertEqual((model_item["target_model"], model_item["printer_id"], model_item["archive_id"],
                          model_item["library_file_id"], model_item["required_filament_types"]),
                         ("X1C", None, None, lib["id"], ["PETG", "PLA"]))
        # PATCH G-code gate on a library-file item.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{item['id']}",
                                  payload={"printer_id": a1["id"]}),
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{item['id']}",
                                  payload={"printer_id": None, "target_model": "A1 mini"}),
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        status, moved = self.req("PATCH", f"/api/v1/queue/{item['id']}",
                                 payload={"printer_id": x1c2["id"], "label": "lib job"})
        self.assertEqual((status, moved["printer_id"], moved["printer_name"], moved["label"]),
                         (200, x1c2["id"], "X1C Regal", "lib job"))
        self.assertEqual((moved["library_file_id"], moved["library_file_name"], moved["print_time_seconds"]),
                         (lib["id"], "Lib.3mf", 1800))

        # clears_plate inherited from the library file unless the request is explicit.
        status, lib_clear = self.upload(make_3mf("Clearer"), "Clearer.3mf", "?clears_plate=true")
        self.assertEqual(status, 200, lib_clear)
        status, inherited = self.req("POST", "/api/v1/queue", payload={"library_file_id": lib_clear["id"],
                                                                        "printer_id": x1c["id"]})
        self.assertEqual((status, inherited["clears_plate"]), (200, True))
        status, explicit = self.req("POST", "/api/v1/queue", payload={"library_file_id": lib_clear["id"],
                                                                       "printer_id": x1c["id"],
                                                                       "clears_plate": False})
        self.assertEqual((status, explicit["clears_plate"]), (200, False))
        status, inherited2 = self.req("POST", "/api/v1/queue", payload={"library_file_id": lib_clear["id"],
                                                                         "printer_id": x1c["id"],
                                                                         "clears_plate": True})
        self.assertEqual((status, inherited2["clears_plate"]), (200, True))

        # Missing / trashed library files answer 404 Library file not found.
        self.assertEqual(self.req("POST", "/api/v1/queue", payload={"library_file_id": 9999,
                                                                     "printer_id": x1c["id"]})[:2],
                         (404, {"detail": "Library file not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{lib_clear['id']}")[0], 200)
        self.assertEqual(self.req("POST", "/api/v1/queue", payload={"library_file_id": lib_clear["id"],
                                                                     "printer_id": x1c["id"]})[:2],
                         (404, {"detail": "Library file not found"}))
        # Existing queue rows keep pointing at the (soft-deleted) library row.
        status, gone = self.req("GET", f"/api/v1/queue/{inherited['id']}")
        self.assertEqual((status, gone["library_file_id"], gone["library_file_name"]),
                         (200, lib_clear["id"], "Clearer.3mf"))

        # Both archive_id and library_file_id: the archive wins.
        body, ctype = multipart("arc.3mf", make_3mf("Archive Job", "X1C"))
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, {"Content-Type": ctype})
        self.assertEqual(status, 200)
        arc = json.loads(raw.decode())
        status, both = self.req("POST", "/api/v1/queue", payload={"archive_id": arc["id"],
                                                                   "library_file_id": lib["id"],
                                                                   "printer_id": x1c["id"]})
        self.assertEqual((status, both["archive_id"], both["library_file_id"], both["archive_name"],
                          both["library_file_name"], both["print_time_seconds"]),
                         (200, arc["id"], None, "Archive Job", None, 1800))

        # Auth enabled: library file visibility (read_all or own) gates queueing.
        admin_jwt = self.enable_auth()
        alice_jwt, _alice_id = self.make_user("alice", ["library:upload", "library:read_all", "library:update_own"],
                                             ip="192.168.88.62")
        bob_jwt, bob_id = self.make_user("bob", ["queue:create", "library:upload", "library:read_own",
                                                 "library:update_own", "printers:read"], ip="192.168.88.61")
        dave_jwt, _ = self.make_user("dave", ["queue:create", "library:read_all"], ip="192.168.88.64")
        status, a_lib = self.upload(make_3mf("Alice Lib", "X1C"), "alib.3mf", token=alice_jwt)
        self.assertEqual(status, 200, a_lib)
        status, b_up = self.upload(make_3mf("Bob Lib", "X1C"), "blib.3mf", token=bob_jwt)
        self.assertEqual(status, 200, b_up)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{b_up['id']}", token=bob_jwt)[1]["created_by_id"],
                         bob_id)
        status, b_q = self.req("POST", "/api/v1/queue", token=bob_jwt,
                               payload={"library_file_id": b_up["id"], "printer_id": x1c["id"]})
        self.assertEqual((status, b_q["created_by_id"], b_q["library_file_name"]), (200, bob_id, "blib.3mf"))
        self.assertEqual(self.req("POST", "/api/v1/queue", token=bob_jwt,
                                  payload={"library_file_id": a_lib["id"], "printer_id": x1c["id"]})[:2],
                         (404, {"detail": "Library file not found"}))
        status, d_q = self.req("POST", "/api/v1/queue", token=dave_jwt,
                               payload={"library_file_id": a_lib["id"], "printer_id": x1c["id"]})
        self.assertEqual((status, d_q["library_file_name"]), (200, "alib.3mf"))

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.req("GET", "/api/v1/library/files"), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/files/1"), not_ready)
        self.assertEqual(self.upload(make_3mf(), "x.3mf"), not_ready)
        self.assertEqual(self.req("PUT", "/api/v1/library/files/1", payload={"notes": "x"}), not_ready)
        self.assertEqual(self.req("DELETE", "/api/v1/library/files/1"), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/files/1/download"), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/files/1/thumbnail"), not_ready)
        self.assertEqual(sim.library_files_list(False, None, True, False, False, None), not_ready)
        self.assertEqual(sim.library_file_get(1), not_ready)


if __name__ == "__main__":
    unittest.main()
