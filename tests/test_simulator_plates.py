"""Tests for Phase-2c plates + plate thumbnails: GET /api/v1/archives/{id}/plates,
/library/files/{id}/plates and /plate-thumbnail/{index} (mirrors
components/bam_threemf extract_plates/extract_plate_thumbnail + api/routes
archives.py/library.py; see docs/LIBRARY.md / docs/ARCHIVES.md)."""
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
PNG1 = b"\x89PNG\r\n\x1a\nplate-one"
PNG2 = b"\x89PNG\r\n\x1a\nplate-two"
_MISSING = object()


def zip_bytes(entries: dict[str, bytes | str]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for name, data in entries.items():
            zf.writestr(name, data)
    return buf.getvalue()


def base_entries(title: str = "Plate Job") -> dict[str, bytes | str]:
    return {
        "Metadata/project_settings.config": json.dumps(
            {"title": title, "printer_model": "X1 Carbon", "layer_height": 0.2}),
    }


def multipart(filename: str, content: bytes, boundary: str = "----bamplateboundary") -> tuple[bytes, str]:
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


class PlatesTestCase(unittest.TestCase):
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

    def request(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
                headers: dict[str, str] | None = None):
        hdrs = dict(headers or {})
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = None
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, {"headers": rh, "json": json.loads(raw.decode())}
        return status, {"headers": rh, "bytes": raw}

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING):
        status, out = self.request(method, path, token=token, payload=payload)
        return status, out["json"] if "json" in out else out["bytes"]

    def upload_archive(self, filename: str, content: bytes, token: str | None = None) -> dict:
        self._seq += 1
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def upload_lib(self, filename: str, content: bytes, token: str | None = None) -> dict:
        self._seq += 1
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/library/files", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def overwrite_archive_file(self, archive_id: int, data: bytes) -> None:
        rows = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (archive_id,))
        self.assertEqual(len(rows), 1)
        path = self.tmp / rows[0]["file_path"]
        path.write_bytes(data)

    def overwrite_library_file(self, file_id: int, data: bytes) -> None:
        rows = self.sql("SELECT file_path FROM library_files WHERE id = ?", (file_id,))
        self.assertEqual(len(rows), 1)
        path = self.tmp / rows[0]["file_path"]
        path.write_bytes(data)

    def multi_plate_zip(self) -> bytes:
        entries = base_entries("Multi Plate")
        entries.update({
            "Metadata/plate_1.gcode": b"; gcode one",
            "Metadata/plate_2.gcode": b"; gcode two",
            "Metadata/plate_3.gcode": b"; gcode three",
            "Metadata/plate_1.png": PNG1,
            "Metadata/plate_2.png": PNG2,
            "Metadata/model_settings.config": (
                '<config>'
                '<object id="1"><metadata key="name" value="Benchy Body"/></object>'
                '<object id="2"><metadata key="name" value="Cabin"/></object>'
                '<plate>'
                '<metadata key="plater_id" value="1"/>'
                '<metadata key="plater_name" value="Custom One"/>'
                '<model_instance><metadata key="object_id" value="1"/></model_instance>'
                '<model_instance><metadata key="object_id" value="2"/></model_instance>'
                '</plate>'
                '<plate>'
                '<metadata key="plater_id" value="2"/>'
                '<metadata key="plater_name" value="   "/>'
                '<model_instance><metadata key="object_id" value="2"/></model_instance>'
                '<model_instance><metadata key="object_id" value="99"/></model_instance>'
                '</plate>'
                '<plate>'
                '<metadata key="plater_id" value="3"/>'
                '<model_instance><metadata key="object_id" value="1"/></model_instance>'
                '</plate>'
                '</config>'),
            "Metadata/slice_info.config": (
                '<config>'
                '<plate>'
                '<metadata key="index" value="1"/>'
                '<metadata key="prediction" value="3600"/>'
                '<metadata key="weight" value="12.36"/>'
                '<metadata key="curr_bed_type" value="Textured PEI Plate"/>'
                '<filament id="2" type="PETG" color="#00FF00" used_g="5.04" used_m="1.7" tray_info_idx="GFG99"/>'
                '<filament id="1" type="PLA" color="#FF0000" used_g="7.26" used_m="2.4" tray_info_idx="GFA01"/>'
                '<filament id="3" type="ABS" color="#0000FF" used_g="0" directly_used="TRUE"/>'
                '<filament id="4" type="TPU" color="#111111" used_g="0"/>'
                '<object name="Benchy Body"/>'
                '<object name="Cabin"/>'
                '<object name="Benchy Body"/>'
                '</plate>'
                '<plate>'
                '<metadata key="index" value="2"/>'
                '<filament id="1" type="PLA" color="#FF0000" used_g="0" used_for_support=" true "/>'
                '<object name="Only Obj"/>'
                '</plate>'
                '</config>'),
        })
        return zip_bytes(entries)

    # -- plates ----------------------------------------------------------------

    def test_multi_plate_archive_and_library(self) -> None:
        arch = self.upload_archive("multi.3mf", self.multi_plate_zip())
        aid = arch["id"]
        status, body = self.req("GET", f"/api/v1/archives/{aid}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["archive_id"], aid)
        self.assertEqual(body["filename"], "multi.3mf")
        self.assertEqual(body["is_multi_plate"], True)
        self.assertEqual(body["has_mixed_filaments"], False)
        self.assertEqual(body["has_gcode"], True)
        self.assertEqual(body["embedded_printer"], None)
        self.assertEqual(body["embedded_process"], None)
        self.assertEqual(body["design_overrides"], [])
        self.assertEqual(body["design_filament_setting_overrides"], [])
        self.assertEqual(body["build_volume"], None)
        self.assertEqual([p["index"] for p in body["plates"]], [1, 2, 3])
        p1, p2, p3 = body["plates"]
        self.assertEqual(p1["name"], "Custom One")
        self.assertEqual(p1["objects"], ["Benchy Body", "Cabin"])
        self.assertEqual(p1["object_count"], 2)
        self.assertEqual(p1["has_thumbnail"], True)
        self.assertEqual(p1["thumbnail_url"], f"/api/v1/archives/{aid}/plate-thumbnail/1")
        self.assertEqual(p1["print_time_seconds"], 3600)
        self.assertEqual(p1["filament_used_grams"], 12.36)
        self.assertEqual(p1["bed_type"], "Textured PEI Plate")
        self.assertEqual(p1["mixed_filaments"], [])
        self.assertEqual(p1["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "#FF0000", "tray_info_idx": "GFA01",
             "used_grams": 7.3, "used_meters": 2.4},
            {"slot_id": 2, "type": "PETG", "color": "#00FF00", "tray_info_idx": "GFG99",
             "used_grams": 5.0, "used_meters": 1.7},
            {"slot_id": 3, "type": "ABS", "color": "#0000FF", "tray_info_idx": "",
             "used_grams": 0.0, "used_meters": 0.0},
        ])
        self.assertEqual(p2["name"], "Only Obj")
        self.assertEqual(p2["objects"], ["Only Obj"])
        self.assertEqual(p2["has_thumbnail"], True)
        self.assertEqual(p2["thumbnail_url"], f"/api/v1/archives/{aid}/plate-thumbnail/2")
        self.assertEqual(p2["print_time_seconds"], None)
        self.assertEqual(p2["filament_used_grams"], None)
        self.assertEqual(p2["bed_type"], None)
        self.assertEqual(p2["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "#FF0000", "tray_info_idx": "",
             "used_grams": 0.0, "used_meters": 0.0},
        ])
        # Plate 3: no slice_info entry -> model_settings object ids, name from objects[0].
        self.assertEqual(p3["name"], "Benchy Body")
        self.assertEqual(p3["objects"], ["Benchy Body"])
        self.assertEqual(p3["has_thumbnail"], False)
        self.assertEqual(p3["thumbnail_url"], None)
        self.assertEqual(p3["print_time_seconds"], None)
        self.assertEqual(p3["filament_used_grams"], None)
        self.assertEqual(p3["filaments"], [])
        self.assertEqual(p3["bed_type"], None)

        # Same 3MF uploaded as library file: same plate list without archive-only
        # keys (bed_type per plate, has_gcode).
        lib = self.upload_lib("multi.3mf", self.multi_plate_zip())
        lid = lib["id"]
        status, lbody = self.req("GET", f"/api/v1/library/files/{lid}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody["file_id"], lid)
        self.assertEqual(lbody["filename"], "multi.3mf")
        self.assertEqual(lbody["is_multi_plate"], True)
        self.assertEqual(lbody["has_mixed_filaments"], False)
        self.assertNotIn("has_gcode", lbody)
        self.assertEqual(lbody["embedded_printer"], None)
        self.assertEqual(lbody["embedded_process"], None)
        self.assertEqual(lbody["design_overrides"], [])
        self.assertEqual(lbody["design_filament_setting_overrides"], [])
        self.assertEqual(lbody["build_volume"], None)
        self.assertEqual(len(lbody["plates"]), 3)
        for lp, ap in zip(lbody["plates"], body["plates"]):
            self.assertNotIn("bed_type", lp)
            expect = {k: v for k, v in ap.items() if k != "bed_type"}
            expect["thumbnail_url"] = (f"/api/v1/library/files/{lid}/plate-thumbnail/{ap['index']}"
                                       if ap["has_thumbnail"] else None)
            self.assertEqual(lp, expect, lp["index"])
        self.assertEqual(lib["file_type"], "gcode.3mf")

    def test_fallback_plate_indices_names_and_objects(self) -> None:
        entries = base_entries("Fallback")
        entries.update({
            "Metadata/plate_1.json": json.dumps({"bbox_objects": [
                {"name": "Dragon"}, {"name": "Dragon"}, {"name": "Base"}]}),
            "Metadata/plate_1_small.png": b"small-ignored",
            "Metadata/plate_1_no_light.png": b"nolight-ignored",
            "Metadata/plate_2.png": PNG2,
            "Metadata/plate_3.json": json.dumps({"bbox_objects": [{"name": "From Json"}]}),
            "Metadata/plate_3.png": PNG1,
            "Metadata/plate_4.png": b"\x89PNG\r\n\x1a\nfour",
            "Metadata/plate_x.png": b"non-numeric ignored",
            "Metadata/model_settings.config": (
                '<config><plate><metadata key="plater_id" value="4"/>'
                '<model_instance><metadata key="object_id" value="7"/></model_instance>'
                '</plate></config>'),
            "Metadata/slice_info.config": (
                '<config>'
                '<plate><metadata key="index" value="3"/><metadata key="weight" value="3.3"/>'
                '<object name="Slice Obj"/></plate>'
                '<plate><metadata key="index" value="99"/><object name="Unused"/></plate>'
                '</config>'),
        })
        arch = self.upload_archive("fallback.3mf", zip_bytes(entries))
        aid = arch["id"]
        status, body = self.req("GET", f"/api/v1/archives/{aid}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["has_gcode"], False)
        self.assertEqual(body["is_multi_plate"], True)
        self.assertEqual([p["index"] for p in body["plates"]], [1, 2, 3, 4])
        p1, p2, p3, p4 = body["plates"]
        self.assertEqual((p1["name"], p1["objects"], p1["object_count"]), ("Dragon", ["Dragon", "Base"], 2))
        self.assertEqual((p1["has_thumbnail"], p1["thumbnail_url"]), (False, None))
        self.assertEqual(p2, {"index": 2, "name": None, "objects": [], "object_count": 0,
                              "has_thumbnail": True, "thumbnail_url": f"/api/v1/archives/{aid}/plate-thumbnail/2",
                              "print_time_seconds": None, "filament_used_grams": None, "filaments": [],
                              "mixed_filaments": [], "bed_type": None})
        self.assertEqual((p3["name"], p3["objects"]), ("Slice Obj", ["Slice Obj"]))
        self.assertEqual((p3["has_thumbnail"], p3["filament_used_grams"]), (True, 3.3))
        self.assertEqual((p4["name"], p4["objects"], p4["object_count"]), ("Object 7", ["Object 7"], 1))
        self.assertEqual((p4["has_thumbnail"], p4["thumbnail_url"]),
                         (True, f"/api/v1/archives/{aid}/plate-thumbnail/4"))

        lib = self.upload_lib("fallback.3mf", zip_bytes(entries))
        status, lbody = self.req("GET", f"/api/v1/library/files/{lib['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertNotIn("has_gcode", lbody)
        self.assertEqual([p["index"] for p in lbody["plates"]], [1, 2, 3, 4])
        self.assertNotIn("bed_type", lbody["plates"][0])

        # A single plate answers is_multi_plate=false.
        one = zip_bytes({**base_entries("One"), "Metadata/plate_1.gcode": b"; one"})
        single = self.upload_archive("single.3mf", one)
        status, sbody = self.req("GET", f"/api/v1/archives/{single['id']}/plates")
        self.assertEqual(status, 200)
        self.assertEqual((sbody["is_multi_plate"], len(sbody["plates"])), (False, 1))
        self.assertEqual((sbody["plates"][0]["index"], sbody["plates"][0]["name"]), (1, None))

    def test_early_minimal_invalid_corrupt_and_non_3mf(self) -> None:
        minimal_keys = {"archive_id", "filename", "plates", "is_multi_plate", "build_volume"}
        # Valid zip without any plate metadata -> upstream early minimal shape.
        no_plates = self.upload_archive("noplates.3mf", zip_bytes(base_entries("No Plates")))
        status, body = self.req("GET", f"/api/v1/archives/{no_plates['id']}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(set(body), minimal_keys)
        self.assertEqual(body, {"archive_id": no_plates["id"], "filename": "noplates.3mf", "plates": [],
                                "is_multi_plate": False, "build_volume": None})
        lib_np = self.upload_lib("noplates.3mf", zip_bytes(base_entries("No Plates")))
        status, lbody = self.req("GET", f"/api/v1/library/files/{lib_np['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody, {"file_id": lib_np["id"], "filename": "noplates.3mf", "plates": [],
                                 "is_multi_plate": False, "build_volume": None})
        # Non-numeric plate gcode name still counts as "gcode present" upstream:
        # no JSON/PNG fallback and no indices -> early minimal shape.
        weird = zip_bytes({**base_entries("Weird"), "Metadata/plate_x.gcode": b"; x",
                           "Metadata/plate_1.png": PNG1})
        wa = self.upload_archive("weird.3mf", weird)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{wa['id']}/plates"),
                         (200, {"archive_id": wa["id"], "filename": "weird.3mf", "plates": [],
                                "is_multi_plate": False, "build_volume": None}))

        # Invalid zip on disk -> full shape with empty plates (archive keeps has_gcode).
        bad_arch = self.upload_archive("bad.3mf", self.multi_plate_zip())
        self.overwrite_archive_file(bad_arch["id"], b"this is not a zip archive")
        status, body = self.req("GET", f"/api/v1/archives/{bad_arch['id']}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"archive_id": bad_arch["id"], "filename": "bad.3mf", "plates": [],
                                "is_multi_plate": False, "has_mixed_filaments": False, "has_gcode": False,
                                "embedded_printer": None, "embedded_process": None, "design_overrides": [],
                                "design_filament_setting_overrides": [], "build_volume": None})
        bad_lib = self.upload_lib("bad.3mf", self.multi_plate_zip())
        self.overwrite_library_file(bad_lib["id"], b"this is not a zip archive")
        status, lbody = self.req("GET", f"/api/v1/library/files/{bad_lib['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody, {"file_id": bad_lib["id"], "filename": "bad.3mf", "plates": [],
                                 "is_multi_plate": False, "has_mixed_filaments": False,
                                 "embedded_printer": None, "embedded_process": None, "design_overrides": [],
                                 "design_filament_setting_overrides": [], "build_volume": None})

        # Malformed slice_info.config aborts the plates payload (full shape, plates=[]);
        # the archive's has_gcode still reflects the numbered gcode members.
        for label, slice_xml in (
                ("malformed", "<config><plate></config>"),
                ("bad-utf8", b"<config><plate>\xff</plate></config>"),
                ("bad-filament-id", '<config><plate><metadata key="index" value="1"/>'
                                    '<filament id="abc" used_g="2.5"/></plate></config>'),
                ("bad-used-m", '<config><plate><metadata key="index" value="1"/>'
                               '<filament id="1" used_g="2.5" used_m="oops"/></plate></config>'),
                ("json-root", '["not", "xml"]')):
            data = slice_xml if isinstance(slice_xml, bytes) else slice_xml.encode("utf-8")
            entries = base_entries("Corrupt")
            entries.update({"Metadata/plate_1.gcode": b"; g", "Metadata/slice_info.config": data})
            a = self.upload_archive(f"{label}.3mf", zip_bytes(entries))
            status, body = self.req("GET", f"/api/v1/archives/{a['id']}/plates")
            self.assertEqual(status, 200, (label, body))
            self.assertEqual((body["plates"], body["has_gcode"], body["is_multi_plate"]), ([], True, False), label)
            self.assertIn("embedded_printer", body)
            self.assertIn("design_filament_setting_overrides", body)
            lb = self.upload_lib(f"{label}.3mf", zip_bytes(entries))
            status, lbody = self.req("GET", f"/api/v1/library/files/{lb['id']}/plates")
            self.assertEqual(status, 200, (label, lbody))
            self.assertEqual((lbody["plates"], lbody["is_multi_plate"]), ([], False), label)
            self.assertNotIn("has_gcode", lbody)

        # Malformed model_settings / plate JSON are optional and skipped; valid fits remain.
        entries = base_entries("Optional")
        entries.update({
            "Metadata/plate_1.gcode": b"; g",
            "Metadata/model_settings.config": "<config><plate>",
            "Metadata/plate_1.json": "{not json",
        })
        opt = self.upload_archive("opt.3mf", zip_bytes(entries))
        status, body = self.req("GET", f"/api/v1/archives/{opt['id']}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(len(body["plates"]), 1)
        self.assertEqual((body["plates"][0]["name"], body["plates"][0]["objects"]), (None, []))

        # Library non-3mf filename: minimal shape and no plates; thumbnail lookup
        # still reads the 3mf zip contents (upstream has no filename check there).
        lib = self.upload_lib("model.3mf", self.multi_plate_zip())
        self.sql("UPDATE library_files SET filename = 'model.stl' WHERE id = ?", (lib["id"],))
        status, lbody = self.req("GET", f"/api/v1/library/files/{lib['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody, {"file_id": lib["id"], "filename": "model.stl", "plates": [],
                                 "is_multi_plate": False, "build_volume": None})
        status, out = self.request("GET", f"/api/v1/library/files/{lib['id']}/plate-thumbnail/1")
        self.assertEqual((status, out["bytes"]), (200, PNG1))
        # Non-3mf without plate zip bytes -> 404 thumbnail.
        lib2 = self.upload_lib("plain.3mf", zip_bytes(base_entries("Plain")))
        self.sql("UPDATE library_files SET filename = 'plain.stl' WHERE id = ?", (lib2["id"],))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{lib2['id']}/plate-thumbnail/1"),
                         (404, {"detail": "Thumbnail for plate 1 not found"}))

    # -- plate thumbnails ------------------------------------------------------

    def test_plate_thumbnails_and_missing_disks(self) -> None:
        arch = self.upload_archive("multi.3mf", self.multi_plate_zip())
        aid = arch["id"]
        lib = self.upload_lib("multi.3mf", self.multi_plate_zip())
        lid = lib["id"]
        for base, kind, first, second in (
                (f"/api/v1/archives/{aid}", "archive", PNG1, PNG2),
                (f"/api/v1/library/files/{lid}", "library", PNG1, PNG2)):
            status, out = self.request("GET", f"{base}/plate-thumbnail/1")
            self.assertEqual((status, out["headers"].get("content-type"), out["bytes"]),
                             (200, "image/png", first), kind)
            status, out = self.request("GET", f"{base}/plate-thumbnail/2")
            self.assertEqual((status, out["headers"].get("content-type"), out["bytes"]),
                             (200, "image/png", second), kind)
            for idx in ("3", "0", "-1", "99"):
                self.assertEqual(self.req("GET", f"{base}/plate-thumbnail/{idx}"),
                                 (404, {"detail": f"Thumbnail for plate {idx} not found"}), (kind, idx))
            for bad in ("abc", "1.5", "1x"):
                self.assertEqual(self.req("GET", f"{base}/plate-thumbnail/{bad}"),
                                 (404, {"detail": "Not Found"}), (kind, bad))

        # Missing archive/library row.
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/plates"), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/plate-thumbnail/1"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files/9999/plates"), (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", "/api/v1/library/files/9999/plate-thumbnail/1"),
                         (404, {"detail": "File not found"}))

        # File vanished on disk.
        row = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (aid,))[0]
        (self.tmp / row["file_path"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/plates"),
                         (404, {"detail": "Archive file not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/plate-thumbnail/1"),
                         (404, {"detail": "Archive file not found"}))
        row = self.sql("SELECT file_path FROM library_files WHERE id = ?", (lid,))[0]
        (self.tmp / row["file_path"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{lid}/plates"),
                         (404, {"detail": "File not found on disk"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{lid}/plate-thumbnail/1"),
                         (404, {"detail": "File not found on disk"}))

        # Missing SD card.
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        for path in ("/api/v1/archives/1/plates", "/api/v1/archives/1/plate-thumbnail/1",
                     "/api/v1/library/files/1/plates", "/api/v1/library/files/1/plate-thumbnail/1"):
            self.assertEqual(self.req("GET", path), not_ready, path)

    # -- permissions + media tokens --------------------------------------------

    def test_permissions_and_media_tokens(self) -> None:
        admin = self.enable_auth()
        alice, alice_id = self.make_user("alice", ["archives:create", "archives:read_all",
                                                   "library:upload", "library:read_all"], ip="192.168.88.61")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own",
                                             "library:upload", "library:read_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        bob_arch = self.upload_archive("bob.3mf", self.multi_plate_zip(), token=bob)
        alice_arch = self.upload_archive("alice.3mf", self.multi_plate_zip(), token=alice)
        bob_lib = self.upload_lib("boblib.3mf", self.multi_plate_zip(), token=bob)
        alice_lib = self.upload_lib("alicelib.3mf", self.multi_plate_zip(), token=alice)
        bob_paths = (f"/api/v1/archives/{bob_arch['id']}/plates",
                     f"/api/v1/library/files/{bob_lib['id']}/plates")
        alice_paths = (f"/api/v1/archives/{alice_arch['id']}/plates",
                       f"/api/v1/library/files/{alice_lib['id']}/plates")
        thumb_bob = (f"/api/v1/archives/{bob_arch['id']}/plate-thumbnail/1",
                     f"/api/v1/library/files/{bob_lib['id']}/plate-thumbnail/1")
        thumb_alice = (f"/api/v1/archives/{alice_arch['id']}/plate-thumbnail/1",
                       f"/api/v1/library/files/{alice_lib['id']}/plate-thumbnail/1")

        def forbidden(path: str):
            return (403, {"detail": "Missing permission: archives:read_own or archives:read_all"
                                  if "/archives/" in path else
                                  "Missing permission: library:read_own or library:read_all"})

        def not_found(path: str):
            return (404, {"detail": "Archive not found" if "/archives/" in path else "File not found"})

        # Anonymous -> 401 auth required; Carol without read perms -> generic 403.
        for path in bob_paths + alice_paths + thumb_bob + thumb_alice:
            self.assertEqual(self.req("GET", path), (401, {"detail": "Authentication required"}), path)
        for path in bob_paths + thumb_bob:
            self.assertEqual(self.req("GET", path, token=carol), forbidden(path), path)
        # Invalid media token query -> 401.
        for path in thumb_bob + thumb_alice:
            self.assertEqual(self.req("GET", f"{path}?token=bogus"),
                             (401, {"detail": "Valid media token required. Obtain one from "
                                              "POST /api/v1/auth/media-token"}), path)

        # Bob (read_own) can read his own plates; Alice's are invisible -> 404.
        for path in bob_paths:
            status, body = self.req("GET", path, token=bob)
            self.assertEqual((status, len(body["plates"])), (200, 3), path)
        for path in alice_paths:
            self.assertEqual(self.req("GET", path, token=bob), not_found(path), path)
        # Alice (read_all) sees Bob's plates too.
        for path in bob_paths:
            status, body = self.req("GET", path, token=alice)
            self.assertEqual((status, len(body["plates"])), (200, 3), path)

        # Media tokens: minted via POST /api/v1/auth/media-token (JWT login).
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        self.assertEqual(status, 200)
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        self.assertEqual(status, 200)
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(status, 200)
        for path in thumb_bob:
            status, out = self.request("GET", f"{path}?token={m_bob['token']}")
            self.assertEqual((status, out["headers"].get("content-type"), out["bytes"]),
                             (200, "image/png", PNG1), path)
            # Alice's read_all token reaches Bob's archive thumbnail.
            status, out = self.request("GET", f"{path}?token={m_alice['token']}")
            self.assertEqual((status, out["bytes"]), (200, PNG1), path)
        for path in thumb_alice:
            self.assertEqual(self.req("GET", f"{path}?token={m_bob['token']}"), not_found(path), path)
        for path in thumb_bob:
            self.assertEqual(self.req("GET", f"{path}?token={m_carol['token']}"), forbidden(path), path)

        # JWT header works for plate lists too (already covered above); API keys:
        # read_all scope maps can_read_status; a key without it fails the ownership gate.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {
            "name": "plates-ro", "can_read_status": True, "can_manage_library": False})
        self.assertEqual(status, 201)
        status, key_none = sim.api_keys_create(admin_caller, {
            "name": "plates-none", "can_read_status": False, "can_manage_library": True})
        self.assertEqual(status, 201)
        for path in bob_paths:
            status, body = self.req("GET", path, token=key_ok["key"])
            self.assertEqual((status, len(body["plates"])), (200, 3), path)
            self.assertEqual(self.req("GET", path, token=key_none["key"]), forbidden(path), path)

        # Auth disabled reopens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        for path in alice_paths:
            status, body = self.req("GET", path)
            self.assertEqual((status, len(body["plates"])), (200, 3), path)
        status, out = self.request("GET", thumb_alice[0])
        self.assertEqual((status, out["bytes"]), (200, PNG1))


if __name__ == "__main__":
    unittest.main()
