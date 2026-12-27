"""Tests for Phase-2c print archives (3MF upload, metadata, thumbnail, ownership)
in the host simulator. Mirrors components/bam_archives/bam_archives.cpp +
bam_threemf.cpp and upstream routes/archives.py (subset; see docs/ARCHIVES.md).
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
PNG = b"\x89PNG\r\n\x1a\n" + b"\x00\x00\x00\rIHDR" + b"fake-thumbnail-bytes"
_MISSING = object()


def make_3mf(*, title: str | None = "Benchy", prediction: str | int = 3600, weight: str | None = "12.345",
             filaments: list[tuple[str, str, str]] | None = None, printer_model: str | None = "X1 Carbon",
             layer: object = 0.2, nozzle: object = 0.4, bed: str | None = "Cool Plate",
             thumb: bytes | None = PNG, thumb_name: str = "Metadata/plate_1.png",
             settings_raw: str | None = None, slice_raw: str | None = None,
             extra: dict[str, bytes] | None = None) -> bytes:
    if filaments is None:
        filaments = [("PLA", "#FF0000", "10.1"), ("PETG", "#00FF00", "2.3")]
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        if slice_raw is not None:
            zf.writestr("Metadata/slice_info.config", slice_raw)
        else:
            parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config>"]
            if prediction is not None:
                acc = prediction if isinstance(prediction, str) else str(prediction)
                if "|" in acc:
                    for one in acc.split("|"):
                        parts.append(f"<plate><metadata key=\"prediction\" value=\"{one}\"/>")
                        if bed:
                            parts.append(f"<metadata key=\"bed_type\" value=\"{bed}\"/>")
                        for ftype, color, used in filaments:
                            parts.append(f"<filament type=\"{ftype}\" color=\"{color}\" used_g=\"{used}\"/>")
                        parts.append("</plate>")
                    parts.append("</config>")
                    zf.writestr("Metadata/slice_info.config", "".join(parts).encode("utf-8"))
                    parts = None
                else:
                    parts.append(f"<plate><metadata key=\"prediction\" value=\"{acc}\"/>")
            else:
                parts.append("<plate>")
            if parts is not None:
                if bed:
                    parts.append(f"<metadata key=\"bed_type\" value=\"{bed}\"/>")
                if weight is not None:
                    parts.append(f"<metadata key=\"weight\" value=\"{weight}\"/>")
                for ftype, color, used in filaments:
                    parts.append(f"<filament type=\"{ftype}\" color=\"{color}\" used_g=\"{used}\"/>")
                parts.append("</plate></config>")
                zf.writestr("Metadata/slice_info.config", "".join(parts).encode("utf-8"))
        if settings_raw is not None:
            zf.writestr("Metadata/project_settings.config", settings_raw)
        else:
            settings: dict[str, object] = {"layer_height": layer, "nozzle_diameter": nozzle}
            if title is not None:
                settings["title"] = title
            if printer_model is not None:
                settings["printer_model"] = printer_model
            zf.writestr("Metadata/project_settings.config", json.dumps(settings))
        if thumb is not None:
            zf.writestr(thumb_name, thumb)
        for name, data in (extra or {}).items():
            zf.writestr(name, data)
        if not zf.namelist():
            zf.writestr("empty.txt", b"")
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


class ArchivesTestCase(unittest.TestCase):
    def setUp(self) -> None:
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

    def auth_headers(self, token: str | None = None) -> dict[str, str]:
        return {"Authorization": f"Bearer {token}"} if token else {}

    def json_body(self, raw: bytes) -> object:
        return json.loads(raw.decode("utf-8"))

    def upload(self, content: bytes, filename: str = "job.3mf", query: str = "", *,
               token: str | None = None, api_key: str | None = None, headers: dict[str, str] | None = None):
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        hdrs.update(headers or {})
        status, _, raw = self.http.request("POST", f"/api/v1/archives/upload{query}", body, hdrs)
        return status, self.json_body(raw)

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            payload: object = _MISSING, raw_body: bytes | None = None, headers: dict[str, str] | None = None):
        hdrs = dict(headers or {})
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs.setdefault("Content-Type", "application/json")
        status, rh, raw = self.http.request(method, path, body, hdrs)
        parsed = self.json_body(raw) if "application/json" in rh.get("content-type", "") else raw
        return status, parsed, rh

    def make_printer(self, name: str = "X1C", serial: str = "SER0001") -> dict:
        status, body = sim.printers_create({"name": name, "serial_number": serial, "ip_address": "192.168.88.101",
                                            "access_code": "12345678", "model": "X1 Carbon"})
        self.assertEqual(status, 200, body)
        return body

    def make_user(self, username: str, permissions: list[str], role: str = "user", ip: str = "192.168.88.60") -> str:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": role,
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip)

    # -- 3MF extraction (mirrors bam_threemf.cpp) --------------------------------

    def test_3mf_metadata_extraction(self) -> None:
        meta = sim._archive_parse_3mf(make_3mf(title="  Benchy &amp; Co\t", prediction=3600, weight="12.345"))
        self.assertIsNotNone(meta)
        self.assertEqual(meta["print_name"], "Benchy &amp; Co")
        self.assertEqual(meta["print_time_seconds"], 3600)
        self.assertTrue(meta["has_time"])
        self.assertEqual(meta["filament_used_grams"], 12.35)
        self.assertTrue(meta["has_grams"])
        self.assertEqual(meta["filament_type"], "PLA,PETG")
        self.assertEqual(meta["filament_color"], "#FF0000,#00FF00")
        self.assertEqual(meta["sliced_for_model"], "X1 Carbon")
        self.assertEqual(meta["bed_type"], "Cool Plate")
        self.assertEqual((meta["layer_height"], meta["has_layer"]), (0.2, True))
        self.assertEqual((meta["nozzle_diameter"], meta["has_nozzle"]), (0.4, True))
        self.assertEqual(meta["thumbnail_png"], PNG)

        # No weight metadata -> sum of filament used_g; probes for two plates add up.
        meta = sim._archive_parse_3mf(make_3mf(weight=None, filaments=[("PLA", "#111111", "1.25"),
                                                                      ("PLA", "#222222", "2.5")]))
        self.assertEqual(meta["filament_used_grams"], 3.75)
        self.assertEqual(meta["filament_type"], "PLA")
        self.assertEqual(meta["filament_color"], "#111111,#222222")
        meta = sim._archive_parse_3mf(make_3mf(prediction="1200|600", weight=None))
        self.assertEqual(meta["print_time_seconds"], 1800)
        self.assertEqual(meta["filament_used_grams"], 24.8)

        # Slicer XML entities + control chars in the title; list/scalar settings.
        meta = sim._archive_parse_3mf(make_3mf(
            title=None,
            slice_raw="<config><plate><metadata key=\"curr_bed_type\" value=\"Textured PEI &amp; Plate\"/>"
                      "<metadata key=\"prediction\" value=\"0\"/><metadata key=\"weight\" value=\"0\"/></plate></config>",
            settings_raw=json.dumps({"title": "\x01 Hi\x7f there \x02", "layer_height": ["0.28", "0.2"],
                                     "nozzle_diameter": "0.6", "printer_model": ""})))
        self.assertEqual(meta["print_name"], "Hi there")
        self.assertEqual(meta["bed_type"], "Textured PEI & Plate")
        self.assertEqual((meta["has_time"], meta["print_time_seconds"]), (False, 0))
        self.assertEqual((meta["has_grams"], meta["filament_used_grams"]), (True, 0.0))
        self.assertEqual((meta["layer_height"], meta["has_layer"]), (0.28, True))
        self.assertEqual((meta["nozzle_diameter"], meta["has_nozzle"]), (0.6, True))
        self.assertEqual(meta["sliced_for_model"], "")

        # Thumbnail fallbacks: Metadata/thumbnail.png, plate_2 ignored, non-PNG ignored.
        meta = sim._archive_parse_3mf(make_3mf(thumb_name="Metadata/thumbnail.png"))
        self.assertEqual(meta["thumbnail_png"], PNG)
        meta = sim._archive_parse_3mf(make_3mf(thumb_name="Metadata/plate_2.png"))
        self.assertIsNone(meta["thumbnail_png"])
        meta = sim._archive_parse_3mf(make_3mf(thumb=b"not a png at all"))
        self.assertIsNone(meta["thumbnail_png"])

        # Sliced-less 3MF: valid archive, metadata defaults.
        meta = sim._archive_parse_3mf(make_3mf(prediction=None, weight=None, filaments=[]))
        self.assertFalse(meta["has_time"])
        self.assertFalse(meta["has_grams"])
        self.assertEqual(meta["filament_type"], "")

        # Invalid / empty zip containers are rejected.
        self.assertIsNone(sim._archive_parse_3mf(b"not a zip"))
        empty = io.BytesIO()
        with zipfile.ZipFile(empty, "w"):
            pass
        self.assertIsNone(sim._archive_parse_3mf(empty.getvalue()))
        # Extra ZIP entries are ignored.
        self.assertIsNotNone(sim._archive_parse_3mf(make_3mf(extra={"Other/readme.txt": b"hi"})))

    # -- auth disabled: full anonymous CRUD --------------------------------------

    def test_upload_list_get_patch_favorite_delete_http(self) -> None:
        printer = self.make_printer("X1C", "SER0001")
        printer2 = self.make_printer("A1", "SER0002")
        content = make_3mf(title="  Benchy  ", prediction="3600", weight="12.345")
        status, a = self.upload(content, "Benchy File.3mf")
        self.assertEqual(status, 200, a)
        self.assertEqual(a["print_name"], "Benchy")
        self.assertEqual((a["filename"], a["file_size"], a["file_path"]), ("Benchy File.3mf", len(content),
                         f"archives/archive_{a['file_path'].split('_')[-1]}"))
        self.assertTrue(a["file_path"].startswith("archives/archive_") and a["file_path"].endswith(".3mf"))
        self.assertEqual(a["content_hash"], hashlib.sha256(content).hexdigest())
        self.assertEqual(a["print_time_seconds"], 3600)
        self.assertEqual(a["filament_used_grams"], 12.35)
        self.assertEqual((a["filament_type"], a["filament_color"]), ("PLA,PETG", "#FF0000,#00FF00"))
        self.assertEqual((a["layer_height"], a["nozzle_diameter"], a["bed_type"], a["sliced_for_model"]),
                         (0.2, 0.4, "Cool Plate", "X1 Carbon"))
        self.assertTrue(a["thumbnail_path"].startswith("archives/archive_") and a["thumbnail_path"].endswith(".png"))
        self.assertEqual((a["status"], a["quantity"], a["is_favorite"]), ("completed", 1, False))
        self.assertIsNone(a["printer_id"])
        self.assertIsNone(a["created_by_id"])
        self.assertIsNone(a["tags"])
        self.assertIsNone(a["cost"])
        self.assertEqual((a["run_count"], a["duplicate_count"], a["timelapse_count"]), (0, 0, 0))
        self.assertIn("T", a["created_at"])
        self.assertTrue((self.tmp / a["file_path"]).is_file())
        self.assertTrue((self.tmp / a["thumbnail_path"]).is_file())
        self.assertEqual((self.tmp / a["thumbnail_path"]).read_bytes(), PNG)

        # prefer_filename_for_name + missing metadata title + uppercase extension.
        status, b = self.upload(content, "My Job.3MF", "?prefer_filename_for_name=true")
        self.assertEqual((status, b["print_name"], b["filename"]), (200, "My Job", "My Job.3MF"))
        status, c = self.upload(make_3mf(title=None, printer_model=None), "sub/dir/Model One.3mf")
        self.assertEqual((status, c["print_name"], c["filename"], c["sliced_for_model"],
                          c["print_time_seconds"]), (200, "Model One", "Model One.3mf", None, 3600))
        # Basename strips directories; query params on upload.
        status, d = self.upload(make_3mf(title=None), "C:\\fake\\dir\\plain.3mf", f"?printer_id={printer['id']}")
        self.assertEqual((status, d["print_name"], d["filename"], d["printer_id"]),
                         (200, "plain", "plain.3mf", printer["id"]))
        # A 3MF without a thumbnail has null thumbnail_path and 404 on thumbnail.
        status, e = self.upload(make_3mf(title="No Thumb", thumb=None), "nothumb.3mf")
        self.assertEqual((status, e["thumbnail_path"]), (200, None))
        status, body, _ = self.req("GET", f"/api/v1/archives/{e['id']}/thumbnail")
        self.assertEqual((status, body), (404, {"detail": "Thumbnail not found"}))

        # Upload validation.
        status, body = self.upload(content, "not_a_3mf.txt")
        self.assertEqual((status, body), (400, {"detail": "File must be a .3mf file"}))
        status, body = self.upload(b"not a zip at all", "fake.3mf")
        self.assertEqual((status, body), (400, {"detail": "Failed to archive file"}))
        status, body = self.upload(content, "job.3mf", "?printer_id=9999")
        self.assertEqual((status, body), (400, {"detail": "Printer not found"}))
        status, body = self.upload(content, "job.3mf", "?printer_id=abc")
        self.assertEqual((status, body), (422, {"detail": "Invalid request"}))
        status, body = self.upload(content, "job.3mf", "?prefer_filename_for_name=maybe")
        self.assertEqual((status, body), (422, {"detail": "Invalid request"}))
        status, body = self.upload(content, "job.3mf", "?printer_id=-1")
        self.assertEqual((status, body), (422, {"detail": "Invalid request"}))
        # Missing file field / wrong part name -> 400.
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", b"xx", {
            "Content-Type": "multipart/form-data; boundary=b", "Content-Length": "2"})
        self.assertEqual((status, self.json_body(raw)), (400, {"detail": "Invalid request body"}))
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", b"", {
            "Content-Type": "multipart/form-data; boundary=b", "Content-Length": "0"})
        self.assertEqual((status, self.json_body(raw)), (400, {"detail": "Invalid request body"}))
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", b"{}", {"Content-Type": "application/json"})
        self.assertEqual((status, self.json_body(raw)), (400, {"detail": "Invalid request body"}))

        # List: newest first, filters and pagination.
        status, items, _ = self.req("GET", "/api/v1/archives")
        self.assertEqual(status, 200)
        self.assertEqual([i["id"] for i in items], [e["id"], d["id"], c["id"], b["id"], a["id"]])
        status, items, _ = self.req("GET", "/api/v1/archives/?limit=1&offset=1")
        self.assertEqual((status, [i["id"] for i in items]), (200, [d["id"]]))
        status, items, _ = self.req("GET", f"/api/v1/archives?printer_id={printer['id']}")
        self.assertEqual((status, [i["id"] for i in items]), (200, [d["id"]]))
        for query in ("limit=0", "limit=10001", "limit=x", "offset=-1", "printer_id=0", "printer_id=abc"):
            status, body, _ = self.req("GET", f"/api/v1/archives?{query}")
            self.assertEqual((status, body), (422, {"detail": "Invalid request"}), query)

        # Get.
        status, got, _ = self.req("GET", f"/api/v1/archives/{a['id']}")
        self.assertEqual((status, got), (200, a))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999")[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/abc")[:2], (404, {"detail": "Not Found"}))

        # PATCH: fields, null handling, validation.
        status, patched, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}", payload={
            "print_name": "  New Name\t", "tags": "bench,pla", "notes": "first note", "cost": 4.5,
            "quantity": 3, "status": "failed", "failure_reason": "spaghetti", "external_url": "",
            "user_verdict": "good", "user_verdict_source": "api", "is_favorite": True,
            "filament_used_grams": 25.5, "printer_id": printer2["id"]})
        self.assertEqual(status, 200, patched)
        self.assertEqual((patched["print_name"], patched["tags"], patched["notes"], patched["cost"],
                          patched["quantity"], patched["status"], patched["failure_reason"],
                          patched["external_url"], patched["user_verdict"], patched["user_verdict_source"],
                          patched["is_favorite"], patched["filament_used_grams"], patched["printer_id"]),
                         ("New Name", "bench,pla", "first note", 4.5, 3, "failed", "spaghetti", None, "good",
                          "api", True, 25.5, printer2["id"]))
        # Nulls are ignored for non-nullable columns; nullable columns clear.
        status, patched2, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}", payload={
            "print_name": None, "tags": None, "notes": None, "cost": None, "failure_reason": None,
            "user_verdict": None, "user_verdict_source": None, "status": None, "quantity": None,
            "is_favorite": None, "printer_id": None, "filament_used_grams": None})
        self.assertEqual(status, 200, patched2)
        self.assertEqual((patched2["print_name"], patched2["tags"], patched2["notes"], patched2["cost"],
                          patched2["failure_reason"], patched2["user_verdict"], patched2["user_verdict_source"],
                          patched2["status"], patched2["quantity"], patched2["is_favorite"],
                          patched2["printer_id"], patched2["filament_used_grams"]),
                         (None, None, None, None, None, None, None, "failed", 3, True, None, None))
        # Empty strings are stored as empty strings for the nullable text columns.
        status, patched3, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}",
                                       payload={"print_name": "", "tags": "", "notes": "", "status": "completed",
                                                "external_url": "https://example.test/model", "is_favorite": False})
        self.assertEqual(status, 200, patched3)
        self.assertEqual((patched3["print_name"], patched3["tags"], patched3["notes"], patched3["status"],
                          patched3["external_url"], patched3["is_favorite"], patched3["cost"]),
                         ("", "", "", "completed", "https://example.test/model", False, None))
        for bad in ({"status": "bogus"}, {"status": ""}, {"status": 5}, {"user_verdict": "maybe"},
                    {"user_verdict_source": "web"}, {"cost": -1}, {"cost": 1000001}, {"cost": "4"},
                    {"filament_used_grams": -0.1}, {"filament_used_grams": 100001},
                    {"quantity": 10001}, {"quantity": -1}, {"quantity": 1.5}, {"is_favorite": "yes"},
                    {"print_name": "x" * 4001}, {"failure_reason": "f" * 101}, {"external_url": "u" * 501},
                    {"printer_id": 0}, {"printer_id": "1"}, {"project_id": 0}):
            status, body, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}", payload=bad)
            self.assertEqual((status, body), (422, {"detail": "Invalid request"}), bad)
        # Bodies over the 16 KB JSON limit are rejected before validation.
        for big in ({"tags": "t" * 100001}, {"notes": "n" * 20000}):
            status, body, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}", payload=big)
            self.assertEqual((status, body), (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a['id']}", payload={"printer_id": 9999})[:2],
                         (400, {"detail": "Printer not found"}))
        self.assertEqual(self.req("PATCH", "/api/v1/archives/9999", payload={"notes": "x"})[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a['id']}", payload=[1, 2])[:2],
                         (422, {"detail": "Invalid request"}))
        status, body, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}", raw_body=b"{nope",
                                   headers={"Content-Type": "application/json"})
        self.assertEqual((status, body), (400, {"detail": "Invalid JSON body"}))

        # Favorite toggles.
        for expected in (True, False, True):
            status, fav, _ = self.req("POST", f"/api/v1/archives/{b['id']}/favorite")
            self.assertEqual((status, fav["is_favorite"]), (200, expected))
        self.assertEqual(self.req("POST", "/api/v1/archives/9999/favorite")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{b['id']}/bogus")[:2],
                         (404, {"detail": "Not Found"}))

        # Download (attachment / inline) and thumbnail.
        status, body, hdrs = self.req("GET", f"/api/v1/archives/{a['id']}/download")
        self.assertEqual((status, body), (200, content))
        self.assertEqual(hdrs["content-type"], "application/vnd.ms-package.3dmanufacturing-3dmodel+xml")
        self.assertEqual(hdrs["content-disposition"], 'attachment; filename="Benchy File.3mf"')
        status, body, hdrs = self.req("GET", f"/api/v1/archives/{a['id']}/download?inline=true")
        self.assertEqual((status, body), (200, content))
        self.assertTrue(hdrs["content-disposition"].startswith("inline; filename="))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/download?inline=wat")[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/download")[:2],
                         (404, {"detail": "Archive not found"}))
        status, body, hdrs = self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail")
        self.assertEqual((status, body), (200, PNG))
        self.assertEqual(hdrs["content-type"], "image/png")
        self.assertEqual(hdrs["cache-control"], "no-cache, must-revalidate")
        self.assertRegex(hdrs["etag"], r'^"\d+"$')
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/thumbnail")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/unknown")[:2], (404, {"detail": "Not Found"}))

        # Soft delete removes files and hides the row; purge hard-deletes the row.
        status, body, _ = self.req("DELETE", f"/api/v1/archives/{a['id']}")
        self.assertEqual((status, body), (200, {"status": "deleted", "purged_from_stats": False}))
        self.assertFalse((self.tmp / a["file_path"]).exists())
        self.assertFalse((self.tmp / a["thumbnail_path"]).exists())
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/download")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}?purge_stats=true")[:2],
                         (200, {"status": "deleted", "purged_from_stats": True}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{c['id']}?purge_stats=maybe")[:2],
                         (422, {"detail": "Invalid request"}))
        status, items, _ = self.req("GET", "/api/v1/archives")
        self.assertEqual([i["id"] for i in items], [e["id"], d["id"], c["id"]])
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT COUNT(*) FROM print_archives").fetchone()[0], 4)
            self.assertEqual(con.execute("SELECT deleted_at FROM print_archives WHERE id = ?",
                                         (a["id"],)).fetchone()[0] is not None, True)
            self.assertIsNone(con.execute("SELECT 1 FROM print_archives WHERE id = ?", (b["id"],)).fetchone())
        finally:
            con.close()

    # -- auth enabled: ownership + permissions -----------------------------------

    def test_ownership_and_permissions_http(self) -> None:
        admin_jwt = self.enable_auth()
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        printer = self.make_printer("X1C", "SER0001")

        bob_jwt = self.make_user("bob", ["printers:read", "archives:create", "archives:read_own",
                                         "archives:update_own", "archives:delete_own"], ip="192.168.88.61")
        alice_jwt = self.make_user("alice", ["archives:create", "archives:read_all", "archives:update_all",
                                             "archives:delete_all"], ip="192.168.88.62")
        carol_jwt = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        content_a = make_3mf(title="Admin Part")
        content_b = make_3mf(title="Bob Part")

        # Anonymous callers are rejected when auth is enabled.
        for method, path, body in (("GET", "/api/v1/archives", None),
                                   ("GET", "/api/v1/archives/1", None),
                                   ("GET", "/api/v1/archives/1/download", None),
                                   ("GET", "/api/v1/archives/1/thumbnail", None),
                                   ("POST", "/api/v1/archives/1/favorite", None),
                                   ("PATCH", "/api/v1/archives/1", b"{}"),
                                   ("DELETE", "/api/v1/archives/1", None)):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(self.json_body(raw), {"detail": "Authentication required"}, (method, path))

        # Admin upload: created_by_id = admin; API-key creator is NULL.
        status, a = self.upload(content_a, "admin.3mf", token=admin_jwt)
        self.assertEqual(status, 200, a)
        self.assertEqual((a["created_by_id"], a["print_name"]), (admin_caller["user_id"], "Admin Part"))
        # Bob uploads his own archive.
        status, b = self.upload(content_b, "bob.3mf", token=bob_jwt)
        self.assertEqual((status, b["created_by_id"], b["print_name"]), (200, b["created_by_id"], "Bob Part"))
        self.assertIsNotNone(b["created_by_id"])
        self.assertNotEqual(b["created_by_id"], a["created_by_id"])

        # Bob only sees and touches his own archive.
        status, items, _ = self.req("GET", "/api/v1/archives", token=bob_jwt)
        self.assertEqual((status, [i["id"] for i in items]), (200, [b["id"]]))
        for method, path, payload in (("GET", f"/api/v1/archives/{a['id']}", _MISSING),
                                      ("GET", f"/api/v1/archives/{a['id']}/download", _MISSING),
                                      ("GET", f"/api/v1/archives/{a['id']}/thumbnail", _MISSING),
                                      ("PATCH", f"/api/v1/archives/{a['id']}", {"notes": "hack"}),
                                      ("POST", f"/api/v1/archives/{a['id']}/favorite", _MISSING)):
            status, body, _ = self.req(method, path, token=bob_jwt, payload=payload)
            self.assertEqual((status, body), (404, {"detail": "Archive not found"}), (method, path))
        status, body, _ = self.req("DELETE", f"/api/v1/archives/{a['id']}", token=bob_jwt)
        self.assertEqual((status, body), (403, {"detail": "You can only delete your own archives"}))
        # Bob's own archive: patch/favorite/download/thumbnail/delete allowed.
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{b['id']}", token=bob_jwt,
                                  payload={"notes": "mine"})[0], 200)
        self.assertEqual(self.req("POST", f"/api/v1/archives/{b['id']}/favorite", token=bob_jwt)[0], 200)
        status, data, _ = self.req("GET", f"/api/v1/archives/{b['id']}/download", token=bob_jwt)
        self.assertEqual((status, data), (200, content_b))
        status, data, _ = self.req("GET", f"/api/v1/archives/{b['id']}/thumbnail", token=bob_jwt)
        self.assertEqual((status, data), (200, PNG))

        # Media-token thumbnail gate: tokens minted by API key (empty user) fail 401;
        # bob's token sees only his row; alice's token sees all; carol lacks permissions.
        status, m_admin, _ = sim.auth_media_token(f"Bearer {admin_jwt}")
        self.assertEqual(status, 200, m_admin)
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob_jwt}")
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice_jwt}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol_jwt}")
        status, data, hdrs = self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token={m_admin['token']}")
        self.assertEqual((status, data), (200, PNG))
        self.assertRegex(hdrs["etag"], r'^"\d+"$')
        status, data, _ = self.req("GET", f"/api/v1/archives/{b['id']}/thumbnail?token={m_bob['token']}")
        self.assertEqual((status, data), (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token={m_bob['token']}")[:2],
                         (404, {"detail": "Archive not found"}))
        status, data, _ = self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token={m_alice['token']}")
        self.assertEqual((status, data), (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token=")[0], 401)

        # API-key minted media tokens are rejected on thumbnail (no user principal).
        status, key_all = sim.api_keys_create(admin_caller, {"name": "all", "can_read_status": True,
                                                             "can_manage_archives": True})
        self.assertEqual(status, 201, key_all)
        status, km, _ = sim.auth_media_token(None, key_all["key"])
        self.assertEqual(status, 200, km)
        self.assertEqual(km["token"][:1], km["token"][:1])
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail?token={km['token']}")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))

        # Alice (read/update/delete ALL) can see and modify everything.
        status, items, _ = self.req("GET", "/api/v1/archives", token=alice_jwt)
        self.assertEqual((status, sorted(i["id"] for i in items)), (200, sorted([a["id"], b["id"]])))
        status, updated, _ = self.req("PATCH", f"/api/v1/archives/{a['id']}", token=alice_jwt,
                                      payload={"tags": "by-alice"})
        self.assertEqual((status, updated["tags"], updated["created_by_id"]), (200, "by-alice", a["created_by_id"]))
        # Carol holds neither archive permission.
        for path in ("/api/v1/archives", "/api/v1/archives/1", "/api/v1/archives/1/download"):
            status, body, _ = self.req("GET", path, token=carol_jwt)
            self.assertEqual((status, body), (403, {"detail": "Missing permission: archives:read_own or "
                                                              "archives:read_all"}), path)
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a['id']}/favorite", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: archives:delete_own or archives:delete_all"}))
        status, body = self.upload(content_a, "carol.3mf", token=carol_jwt)
        self.assertEqual((status, body), (403, {"detail": "Missing required permissions: archives:create"}))

        # API key with the mapped flags sees all, uploads ownerless rows.
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        self.assertEqual(status, 201, key_ro)
        status, items, _ = self.req("GET", "/api/v1/archives", api_key=key_ro["key"])
        self.assertEqual((status, len(items)), (200, 2))
        status, body = self.upload(content_a, "key.3mf", api_key=key_ro["key"])
        self.assertEqual(status, 403, body)
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a['id']}", api_key=key_ro["key"],
                                  payload={"notes": "x"})[0], 403)
        status, k = self.upload(content_a, "key.3mf", api_key=key_all["key"])
        self.assertEqual((status, k["created_by_id"]), (200, None))
        status, items, _ = self.req("GET", "/api/v1/archives", api_key=key_all["key"])
        self.assertEqual((status, len(items)), (200, 3))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{k['id']}", api_key=key_all["key"],
                                  payload={"notes": "keyed"})[0], 200)
        # Bearer API key works the same way.
        status, items, _ = self.req("GET", "/api/v1/archives", token=key_ro["key"])
        self.assertEqual((status, len(items)), (200, 3))

        # Alice can delete admin's row; bob deletes his own.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}", token=alice_jwt)[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}", token=bob_jwt)[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives", token=admin_jwt)[1][0]["id"], k["id"])

        # Disabling auth re-opens anonymous access and the thumbnail gate.
        status, _, _ = sim.auth_disable(f"Bearer {admin_jwt}")
        self.assertEqual(status, 200)
        status, data, _ = self.req("GET", f"/api/v1/archives/{k['id']}/thumbnail")
        self.assertEqual((status, data), (200, PNG))
        status, items, _ = self.req("GET", "/api/v1/archives")
        self.assertEqual((status, [i["id"] for i in items]), (200, [k["id"]]))

    def test_sd_missing_and_io_errors(self) -> None:
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("GET", "/api/v1/archives/1")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        status, body = self.upload(make_3mf(), "job.3mf")
        self.assertEqual((status, body), (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("GET", "/api/v1/archives/1/download")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("GET", "/api/v1/archives/1/thumbnail")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        # Storage API functions report the same 503.
        for result in (sim.archives_list(False, None, None, 50, 0),
                       sim.archives_get(1),
                       sim.archives_update(1, {}),
                       sim.archives_favorite(1),
                       sim.archives_delete(1, False)):
            self.assertEqual(result, (503, {"detail": sim.STORAGE_NOT_READY}))
        sim.STATE["sd_mounted"] = True
        status, a = self.upload(make_3mf(), "job.3mf")
        self.assertEqual(status, 200, a)
        # Missing file on disk -> 404 with distinct messages.
        (self.tmp / a["thumbnail_path"]).unlink()
        status, body, _ = self.req("GET", f"/api/v1/archives/{a['id']}/thumbnail")
        self.assertEqual((status, body), (404, {"detail": "Thumbnail file not found"}))
        (self.tmp / a["file_path"]).unlink()
        status, body, _ = self.req("GET", f"/api/v1/archives/{a['id']}/download")
        self.assertEqual((status, body), (404, {"detail": "File not found"}))


if __name__ == "__main__":
    unittest.main()
