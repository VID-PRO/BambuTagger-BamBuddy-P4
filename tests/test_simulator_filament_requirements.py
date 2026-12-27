"""Tests for archive/library filament requirements + mixed filaments (mirrors
components/bam_threemf extract_filament_requirements + api/routes
archives.py/library.py + utils/mixed_filaments.py; schema stays v15 / 30)."""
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
PNG = b"\x89PNG\r\n\x1a\nplate"
_MISSING = object()


def zip_bytes(entries: dict[str, bytes | str]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for name, data in entries.items():
            zf.writestr(name, data)
    return buf.getvalue()


PROJECT = {
    "title": "Filament Job",
    "printer_model": "X1 Carbon",
    "filament_type": ["PLA", "PETG", "ABS", "TPU", "PLA+PETG", "Mix2"],
    "filament_colour": ["#FF0000", "#00FF00", "#0000FF", "#111111", "#888888", "#ABCABC"],
    "filament_is_mixed": ["0", "0", "0", "0", "1", "1"],
    "filament_mixed_components": ["", "", "", "", "1,2", "2,3"],
    "filament_mixed_sublayer_ratios": ["", "", "", "", "0.3500,0.6500", "0.5,0.5"],
    "filament_mixed_gradient": ["0", "0", "0", "0", "1", "0"],
    "filament_mixed_gradient_range": ["", "", "", "", "0.9000,0.1000", ""],
}

SLICE_XML = (
    '<config>'
    '<plate>'
    '<metadata key="index" value="1"/>'
    '<metadata key="prediction" value="3600"/>'
    '<filament id="2" type="PETG" color="#00FF00" used_g="5.04" used_m="1.7" tray_info_idx="GFG99"/>'
    '<filament id="1" type="PLA" color="#FF0000" used_g="7.26" used_m="2.4" tray_info_idx="GFA01"/>'
    '<filament id="3" type="ABS" color="#0000FF" used_g="0" directly_used="TRUE"/>'
    '<filament id="4" type="TPU" color="#111111" used_g="0"/>'
    '<filament type="No Id" used_g="3"/>'
    '<mixed_filament id="5" type="PLA+PETG" color="#888888" components="1,2"/>'
    '</plate>'
    '<plate>'
    '<metadata key="index" value="2"/>'
    '<filament id="1" type="PLA" color="#FF0000" used_g="0" used_for_support=" true "/>'
    '<filament id="2" type="PETG" color="#00FF00" used_g="1.26" used_m="0.5"/>'
    '<mixed_filament id="6" type="Mix2" color="#ABCABC" components="2,3"/>'
    '<mixed_filament id="5" type="Dup" color="#000000" components="2"/>'
    '</plate>'
    '</config>'
)


def full_fixture(*, gcode: bool = True, slice_xml: str = SLICE_XML,
                 project: dict | None = PROJECT, lh_profile: bytes | None = None) -> bytes:
    entries: dict[str, bytes | str] = {"Metadata/project_settings.config": json.dumps(project or {})}
    if slice_xml is not None:
        entries["Metadata/slice_info.config"] = slice_xml
    entries["Metadata/plate_1.png"] = PNG
    if gcode:
        entries["Metadata/plate_1.gcode"] = b"; g1"
        entries["Metadata/plate_2.gcode"] = b"; g2"
    if lh_profile is not None:
        entries["Metadata/layer_heights_profile.txt"] = lh_profile
    return zip_bytes(entries)


PLATE1_FILAMENTS = [
    {"slot_id": 1, "type": "PLA", "color": "#FF0000", "used_grams": 7.3, "used_meters": 2.4,
     "tray_info_idx": "GFA01", "used_in_plate": True},
    {"slot_id": 2, "type": "PETG", "color": "#00FF00", "used_grams": 5.0, "used_meters": 1.7,
     "tray_info_idx": "GFG99", "used_in_plate": True},
    {"slot_id": 3, "type": "ABS", "color": "#0000FF", "used_grams": 0.0, "used_meters": 0,
     "tray_info_idx": "", "used_in_plate": True},
]
MIX5 = {"slot_id": 5, "type": "PLA+PETG", "color": "#888888", "components": [1, 2],
        "ratios": [0.35, 0.65], "gradient": {"start": 0.9, "end": 0.1}}
MIX6 = {"slot_id": 6, "type": "Mix2", "color": "#ABCABC", "components": [2, 3],
        "ratios": [0.5, 0.5], "gradient": None}
PROJECT_FILAMENTS = [
    {"slot_id": 1, "type": "PLA", "color": "#FF0000", "used_grams": 0, "used_meters": 0, "used_in_plate": True},
    {"slot_id": 2, "type": "PETG", "color": "#00FF00", "used_grams": 0, "used_meters": 0, "used_in_plate": True},
    {"slot_id": 3, "type": "ABS", "color": "#0000FF", "used_grams": 0, "used_meters": 0, "used_in_plate": True},
    {"slot_id": 4, "type": "TPU", "color": "#111111", "used_grams": 0, "used_meters": 0, "used_in_plate": True},
]


def multipart(filename: str, content: bytes, boundary: str = "----bamfilreqboundary") -> tuple[bytes, str]:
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


class FilamentRequirementsTestCase(unittest.TestCase):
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
        status, _, raw = self.http.request(method, path, body, hdrs)
        if raw[:1] in (b"{", b"["):
            return status, json.loads(raw.decode("utf-8"))
        return status, raw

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

    def overwrite(self, kind: str, row_id: int, data: bytes) -> None:
        table, col = ("print_archives", "file_path") if kind == "archive" else ("library_files", "file_path")
        rows = self.sql(f"SELECT {col} FROM {table} WHERE id = ?", (row_id,))
        self.assertEqual(len(rows), 1)
        (self.tmp / rows[0][col]).write_bytes(data)

    def reqs(self, kind: str, row_id: int, query: str = "", token: str | None = None):
        base = f"/api/v1/archives/{row_id}" if kind == "archive" else f"/api/v1/library/files/{row_id}"
        suffix = f"?{query}" if query else ""
        return self.req("GET", f"{base}/filament-requirements{suffix}", token=token)

    def plates(self, kind: str, row_id: int, token: str | None = None):
        base = f"/api/v1/archives/{row_id}" if kind == "archive" else f"/api/v1/library/files/{row_id}"
        return self.req("GET", f"{base}/plates", token=token)

    # -- filament requirements -------------------------------------------------

    def test_slice_info_all_plates_plate_filter_and_fallback(self) -> None:
        arch = self.upload_archive("fil.3mf", full_fixture())
        aid = arch["id"]
        status, body = self.reqs("archive", aid)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["archive_id"], aid)
        self.assertEqual(body["filename"], "fil.3mf")
        self.assertEqual(body["plate_id"], None)
        self.assertEqual(body["variable_layer_height"], False)
        self.assertEqual(body["mixed_filaments"], [MIX5, MIX6])
        self.assertEqual(body["filaments"], [
            PLATE1_FILAMENTS[0],
            {"slot_id": 1, "type": "PLA", "color": "#FF0000", "used_grams": 0.0, "used_meters": 0,
             "tray_info_idx": "", "used_in_plate": True},
            PLATE1_FILAMENTS[1],
            {"slot_id": 2, "type": "PETG", "color": "#00FF00", "used_grams": 1.3, "used_meters": 0.5,
             "tray_info_idx": "", "used_in_plate": True},
            PLATE1_FILAMENTS[2],
        ])

        # plate_id=1 -> only plate 1 rows (sorted), only its mixed entry.
        status, body = self.reqs("archive", aid, "plate_id=1")
        self.assertEqual((status, body["plate_id"], body["filaments"], body["mixed_filaments"]),
                         (200, 1, PLATE1_FILAMENTS, [MIX5]))
        # plate_id=2 -> plate 2 rows; duplicate slot 5 on plate 2 uses its own entry.
        status, body = self.reqs("archive", aid, "plate_id=2")
        self.assertEqual(status, 200)
        self.assertEqual(body["plate_id"], 2)
        self.assertEqual(body["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "#FF0000", "used_grams": 0.0, "used_meters": 0,
             "tray_info_idx": "", "used_in_plate": True},
            {"slot_id": 2, "type": "PETG", "color": "#00FF00", "used_grams": 1.3, "used_meters": 0.5,
             "tray_info_idx": "", "used_in_plate": True},
        ])
        self.assertEqual(body["mixed_filaments"], [
            {"slot_id": 5, "type": "Dup", "color": "#000000", "components": [2], "ratios": [],
             "gradient": {"start": 0.9, "end": 0.1}},
            MIX6,
        ])

        # Unknown plate -> slice_info yields no filaments -> project_settings fallback:
        # every physical slot row (zero usage, no tray_info_idx) + all project mixes.
        for raw_plate in ("3", "0", "-1"):
            status, body = self.reqs("archive", aid, f"plate_id={raw_plate}")
            self.assertEqual(status, 200, body)
            self.assertEqual(body["plate_id"], int(raw_plate))
            self.assertEqual(body["filaments"], PROJECT_FILAMENTS, raw_plate)
            self.assertEqual(body["mixed_filaments"], [MIX5, MIX6], raw_plate)

        # Library route: same data with file_id/filename.
        lib = self.upload_lib("fil-lib.3mf", full_fixture())
        lid = lib["id"]
        status, lbody = self.reqs("library", lid)
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody["file_id"], lid)
        self.assertEqual(lbody["filename"], "fil-lib.3mf")
        self.assertNotIn("archive_id", lbody)
        self.assertEqual(lbody["filaments"], self.reqs("archive", aid)[1]["filaments"])
        self.assertEqual(lbody["mixed_filaments"], [MIX5, MIX6])
        status, lbody = self.reqs("library", lid, "plate_id=1")
        self.assertEqual((status, lbody["filaments"], lbody["mixed_filaments"]),
                         (200, PLATE1_FILAMENTS, [MIX5]))
        status, lbody = self.reqs("library", lid, "plate_id=99")
        self.assertEqual((status, lbody["filaments"], lbody["mixed_filaments"]),
                         (200, PROJECT_FILAMENTS, [MIX5, MIX6]))

    def test_full_slots_and_project_only_fallback(self) -> None:
        arch = self.upload_archive("fil.3mf", full_fixture())
        aid = arch["id"]
        # full_slots widens used slots to physical project slots 1..4. Rows are
        # keyed by slot id (last collected row wins, as upstream's dict build):
        # without a plate filter plate 2's rows replace plate 1's for slots 1/2.
        status, body = self.reqs("archive", aid, "full_slots=true")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "#FF0000", "used_grams": 0.0, "used_meters": 0,
             "tray_info_idx": "", "used_in_plate": True},
            {"slot_id": 2, "type": "PETG", "color": "#00FF00", "used_grams": 1.3, "used_meters": 0.5,
             "tray_info_idx": "", "used_in_plate": True},
            PLATE1_FILAMENTS[2],
            {"slot_id": 4, "type": "TPU", "color": "#111111", "used_grams": 0, "used_meters": 0,
             "used_in_plate": False},
        ])
        for truthy in ("1", "yes", "on", "TRUE"):
            status, body = self.reqs("archive", aid, f"full_slots={truthy}")
            self.assertEqual((status, len(body["filaments"])), (200, 4), truthy)
        for falsy in ("0", "false", "no", "off"):
            status, body = self.reqs("archive", aid, f"full_slots={falsy}")
            self.assertEqual((status, len(body["filaments"])), (200, 5), falsy)
        # Without full_slots a plate filter returns only the used rows.
        status, body = self.reqs("archive", aid, "plate_id=1&full_slots=false")
        self.assertEqual(body["filaments"], PLATE1_FILAMENTS)
        # With full_slots unused project slots are added with used_in_plate=false.
        status, body = self.reqs("archive", aid, "plate_id=1&full_slots=true")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["filaments"], PLATE1_FILAMENTS + [
            {"slot_id": 4, "type": "TPU", "color": "#111111", "used_grams": 0, "used_meters": 0,
             "used_in_plate": False},
        ])
        # full_slots with a slice_info row beyond the project's declared slots appends it.
        entries = {"Metadata/project_settings.config": json.dumps(
            {"filament_type": ["PLA"], "filament_colour": ["#FF0000"]}),
            "Metadata/slice_info.config": ('<config><plate><metadata key="index" value="1"/>'
                                           '<filament id="4" type="PETG" color="#00FF00" used_g="2.5"/>'
                                           '</plate></config>')}
        lib = self.upload_lib("extra.3mf", zip_bytes(entries))
        status, body = self.reqs("library", lib["id"], "full_slots=1&plate_id=1")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "#FF0000", "used_grams": 0, "used_meters": 0,
             "used_in_plate": False},
            {"slot_id": 4, "type": "PETG", "color": "#00FF00", "used_grams": 2.5, "used_meters": 0,
             "tray_info_idx": "", "used_in_plate": True},
        ])

        # Project-only (no slice_info): fallback fills physical project slots + mixes.
        project_only = zip_bytes({"Metadata/project_settings.config": json.dumps(PROJECT),
                                  "Metadata/plate_1.png": PNG})
        arc = self.upload_archive("proj.3mf", project_only)
        status, body = self.reqs("archive", arc["id"])
        self.assertEqual(status, 200, body)
        self.assertEqual(body["filaments"], PROJECT_FILAMENTS)
        self.assertEqual(body["mixed_filaments"], [MIX5, MIX6])
        self.assertEqual(body["variable_layer_height"], False)
        status, body = self.reqs("archive", arc["id"], "plate_id=1")
        self.assertEqual(body["filaments"], PROJECT_FILAMENTS)
        self.assertEqual(body["mixed_filaments"], [MIX5, MIX6])
        # No project settings at all -> empty defaults.
        empty = zip_bytes({"3D/3dmodel.model": "<model/>"})
        arc2 = self.upload_archive("empty.3mf", empty)
        self.assertEqual(self.reqs("archive", arc2["id"]),
                         (200, {"archive_id": arc2["id"], "filename": "empty.3mf", "plate_id": None,
                                "filaments": [], "mixed_filaments": [], "variable_layer_height": False}))
        # Project filaments with non-string entries and missing colours.
        odd_project = zip_bytes({"Metadata/project_settings.config": json.dumps(
            {"filament_type": ["PLA", 7, None], "filament_colour": "#FF0000",
             "filament_is_mixed": ["0", 1, "0"]})})
        arc3 = self.upload_archive("odd.3mf", odd_project)
        status, body = self.reqs("archive", arc3["id"])
        self.assertEqual(status, 200, body)
        self.assertEqual(body["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "", "used_grams": 0, "used_meters": 0,
             "used_in_plate": True},
            {"slot_id": 3, "type": "", "color": "", "used_grams": 0, "used_meters": 0,
             "used_in_plate": True},
        ])

    def test_layer_height_profile_and_non_3mf_library(self) -> None:
        for profile, expected in ((None, False), (b"   \r\n\t", False), (b" \n0.2,1.0,0.1 ", True)):
            arc = self.upload_archive("lh.3mf", full_fixture(lh_profile=profile))
            status, body = self.reqs("archive", arc["id"], "plate_id=1")
            self.assertEqual((status, body["variable_layer_height"]), (200, expected), profile)
            lib = self.upload_lib("lh.3mf", full_fixture(lh_profile=profile))
            status, body = self.reqs("library", lib["id"], "plate_id=1")
            self.assertEqual((status, body["variable_layer_height"]), (200, expected), profile)

        # Library non-3MF filename: visible + disk check first, then early minimal shape
        # echoing plate_id (int or null) without parsing the zip.
        lib = self.upload_lib("lh.3mf", full_fixture(lh_profile=b"data"))
        self.sql("UPDATE library_files SET filename = 'model.stl' WHERE id = ?", (lib["id"],))
        for query, plate in (("", None), ("plate_id=2", 2), ("plate_id=-1&full_slots=1", -1)):
            suffix = f"?{query}" if query else ""
            self.assertEqual(self.req("GET", f"/api/v1/library/files/{lib['id']}/filament-requirements{suffix}"),
                             (200, {"file_id": lib["id"], "filename": "model.stl", "plate_id": plate,
                                    "filaments": [], "mixed_filaments": [], "variable_layer_height": False}))
        # Invalid zip bytes still return the minimal shape for non-3mf names.
        self.overwrite("library", lib["id"], b"not a zip")
        self.assertEqual(self.reqs("library", lib["id"], "plate_id=2")[1]["filaments"], [])
        # ...while a .3mf filename with invalid zip bytes falls back to empty defaults (200).
        lib2 = self.upload_lib("broken.3mf", full_fixture())
        self.overwrite("library", lib2["id"], b"not a zip")
        self.assertEqual(self.reqs("library", lib2["id"]),
                         (200, {"file_id": lib2["id"], "filename": "broken.3mf", "plate_id": None,
                                "filaments": [], "mixed_filaments": [], "variable_layer_height": False}))
        arc = self.upload_archive("broken.3mf", full_fixture())
        self.overwrite("archive", arc["id"], b"not a zip")
        self.assertEqual(self.reqs("archive", arc["id"]),
                         (200, {"archive_id": arc["id"], "filename": "broken.3mf", "plate_id": None,
                                "filaments": [], "mixed_filaments": [], "variable_layer_height": False}))

    def test_malformed_slice_info_partial_rows_and_query_validation(self) -> None:
        # Malformed XML: mixed slots reset to [], layer-height still read, no fallback.
        arc = self.upload_archive("bad.3mf", full_fixture(slice_xml="<config><plate></config>",
                                                          lh_profile=b"0.2"))
        status, body = self.reqs("archive", arc["id"])
        self.assertEqual((status, body["filaments"], body["mixed_filaments"], body["variable_layer_height"]),
                         (200, [], [], True))
        # Invalid UTF-8 slice_info behaves like a parse failure (mixed reset, no fallback).
        arc_u = self.upload_archive("badu.3mf", full_fixture(slice_xml=b"<config><plate>\xff</plate></config>"))
        status, body = self.reqs("archive", arc_u["id"])
        self.assertEqual((status, body["filaments"], body["mixed_filaments"]), (200, [], []))

        # Bad filament id after a valid row: previously appended rows survive
        # (unsorted, no fallback), mixed entries were read independently.
        bad_id = ('<config><plate><metadata key="index" value="1"/>'
                  '<filament id="2" type="PETG" color="#0" used_g="1.26"/>'
                  '<filament id="x" type="PLA" color="#1" used_g="2"/>'
                  '<filament id="1" type="ABS" color="#2" used_g="1"/>'
                  '<mixed_filament id="5" type="Mix" color="#9" components="1,2"/>'
                  '</plate></config>')
        arc2 = self.upload_archive("badid.3mf", full_fixture(slice_xml=bad_id))
        status, body = self.reqs("archive", arc2["id"])
        self.assertEqual(status, 200)
        self.assertEqual(body["filaments"], [
            {"slot_id": 2, "type": "PETG", "color": "#0", "used_grams": 1.3, "used_meters": 0,
             "tray_info_idx": "", "used_in_plate": True},
        ])
        self.assertEqual(body["mixed_filaments"], [dict(MIX5, type="Mix", color="#9")])

        # Bad non-empty used_m on a used filament aborts the same way; empty used_m -> 0.
        bad_m = ('<config><plate><metadata key="index" value="1"/>'
                 '<filament id="1" type="PLA" color="#0" used_g="2" used_m=""/>'
                 '<filament id="2" type="PETG" color="#1" used_g="1" used_m="oops"/>'
                 '<filament id="3" type="ABS" color="#2" used_g="1"/>'
                 '</plate></config>')
        arc3 = self.upload_archive("badm.3mf", full_fixture(slice_xml=bad_m))
        status, body = self.reqs("archive", arc3["id"])
        self.assertEqual(status, 200)
        self.assertEqual(body["filaments"], [
            {"slot_id": 1, "type": "PLA", "color": "#0", "used_grams": 2.0, "used_meters": 0,
             "tray_info_idx": "", "used_in_plate": True},
        ])
        # Non-numeric plate index is ignored (plate filter never matches -> project fallback).
        bad_index = ('<config><plate><metadata key="index" value="x"/>'
                     '<filament id="1" type="PLA" color="#0" used_g="2"/></plate></config>')
        arc4 = self.upload_archive("badidx.3mf", full_fixture(slice_xml=bad_index))
        status, body = self.reqs("archive", arc4["id"], "plate_id=1")
        self.assertEqual((status, body["filaments"]), (200, PROJECT_FILAMENTS))

        # Query validation: bad plate_id / full_slots -> 422 Invalid request.
        lib = self.upload_lib("q.3mf", full_fixture())
        for kind, row_id in (("archive", arc["id"]), ("library", lib["id"])):
            for query in ("plate_id=abc", "plate_id=1.5", "plate_id=", "plate_id=%201",
                          "full_slots=maybe", "full_slots=2", "full_slots="):
                self.assertEqual(self.reqs(kind, row_id, query),
                                 (422, {"detail": "Invalid request"}), (kind, query))
            # Unknown / missing rows + disk-missing files.
            self.assertEqual(self.reqs(kind, 99999),
                             (404, {"detail": "Archive not found" if kind == "archive" else "File not found"}))
        rows = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (arc["id"],))
        (self.tmp / rows[0]["file_path"]).unlink()
        self.assertEqual(self.reqs("archive", arc["id"]),
                         (404, {"detail": "Archive file not found"}))
        rows = self.sql("SELECT file_path FROM library_files WHERE id = ?", (lib["id"],))
        (self.tmp / rows[0]["file_path"]).unlink()
        self.assertEqual(self.reqs("library", lib["id"]),
                         (404, {"detail": "File not found on disk"}))
        # Missing SD card.
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.reqs("archive", arc["id"]), not_ready)
        self.assertEqual(self.reqs("library", lib["id"]), not_ready)

    # -- permissions -----------------------------------------------------------

    def test_permissions_and_api_keys(self) -> None:
        admin = self.enable_auth()
        alice, alice_id = self.make_user("alice", ["archives:create", "archives:read_all",
                                                   "library:upload", "library:read_all"], ip="192.168.88.61")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own",
                                             "library:upload", "library:read_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        bob_arch = self.upload_archive("bob.3mf", full_fixture(), token=bob)
        alice_arch = self.upload_archive("alice.3mf", full_fixture(), token=alice)
        bob_lib = self.upload_lib("boblib.3mf", full_fixture(), token=bob)
        alice_lib = self.upload_lib("alicelib.3mf", full_fixture(), token=alice)
        bob_paths = ((f"/api/v1/archives/{bob_arch['id']}/filament-requirements?plate_id=1"),
                     f"/api/v1/library/files/{bob_lib['id']}/filament-requirements?plate_id=1")
        alice_paths = ((f"/api/v1/archives/{alice_arch['id']}/filament-requirements?plate_id=1"),
                       f"/api/v1/library/files/{alice_lib['id']}/filament-requirements?plate_id=1")

        def forbidden(path: str):
            return (403, {"detail": "Missing permission: archives:read_own or archives:read_all"
                                  if "/archives/" in path else
                                  "Missing permission: library:read_own or library:read_all"})

        for path in bob_paths + alice_paths:
            self.assertEqual(self.req("GET", path), (401, {"detail": "Authentication required"}), path)
            self.assertEqual(self.req("GET", path, token=carol), forbidden(path), path)
        # Bob read_own: own data only; Alice (read_all) sees Bob's too.
        for path in bob_paths:
            status, body = self.req("GET", path, token=bob)
            self.assertEqual((status, body["filaments"]), (200, PLATE1_FILAMENTS), path)
            status, body = self.req("GET", path, token=alice)
            self.assertEqual((status, body["filaments"]), (200, PLATE1_FILAMENTS), path)
        for path in alice_paths:
            self.assertEqual(self.req("GET", path, token=bob),
                             (404, {"detail": "Archive not found" if "/archives/" in path
                                     else "File not found"}), path)
            status, body = self.req("GET", path, token=alice)
            self.assertEqual((status, body["filaments"]), (200, PLATE1_FILAMENTS), path)
        # API keys: read scope maps can_read_status; key without it fails ownership gate.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {
            "name": "filreq-ro", "can_read_status": True, "can_manage_library": False})
        self.assertEqual(status, 201)
        status, key_none = sim.api_keys_create(admin_caller, {
            "name": "filreq-none", "can_read_status": False, "can_manage_library": True})
        self.assertEqual(status, 201)
        for path in bob_paths:
            status, body = self.req("GET", path, token=key_ok["key"])
            self.assertEqual((status, body["filaments"]), (200, PLATE1_FILAMENTS), path)
            self.assertEqual(self.req("GET", path, token=key_none["key"]), forbidden(path), path)
        self.assertTrue(alice_id > 0 and bob_id > 0)
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        for path in alice_paths:
            self.assertEqual(self.req("GET", path)[1]["filaments"], PLATE1_FILAMENTS)

    # -- plates mixed filaments ------------------------------------------------

    def test_plates_mixed_filaments_sliced_unsliced_and_malformed(self) -> None:
        # Sliced archive: per-plate <mixed_filament> entries from slice_info.
        arch = self.upload_archive("mixed.3mf", full_fixture(gcode=True))
        status, body = self.plates("archive", arch["id"])
        self.assertEqual(status, 200, body)
        self.assertEqual(body["has_mixed_filaments"], True)
        self.assertEqual(body["is_multi_plate"], True)
        # Fixture only has plate_1.gcode + plate_2.gcode and one thumbnail; two plates.
        by_idx = {p["index"]: p for p in body["plates"]}
        self.assertEqual(by_idx[1]["mixed_filaments"], [MIX5])
        self.assertEqual(by_idx[2]["mixed_filaments"], [
            {"slot_id": 5, "type": "Dup", "color": "#000000", "components": [2], "ratios": [],
             "gradient": {"start": 0.9, "end": 0.1}},
            MIX6,
        ])
        self.assertEqual(by_idx[1]["bed_type"], None)
        # Library plates expose the same mixed lists (no bed_type key).
        lib = self.upload_lib("mixed.3mf", full_fixture(gcode=True))
        status, lbody = self.plates("library", lib["id"])
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody["has_mixed_filaments"], True)
        lby = {p["index"]: p for p in lbody["plates"]}
        self.assertEqual(lby[1]["mixed_filaments"], [MIX5])
        self.assertEqual(lby[2]["mixed_filaments"], by_idx[2]["mixed_filaments"])
        self.assertNotIn("bed_type", lby[1])

        # Unsliced project: has_mixed_filaments from project_settings; every plate
        # falls back to all project mixes (3MF paint_color scoping not parsed).
        unsliced = zip_bytes({
            "Metadata/project_settings.config": json.dumps(PROJECT),
            "Metadata/plate_1.json": json.dumps({"bbox_objects": [{"name": "A"}]}),
            "Metadata/plate_2.png": PNG,
        })
        arc2 = self.upload_archive("unsliced.3mf", unsliced)
        status, body = self.plates("archive", arc2["id"])
        self.assertEqual(status, 200, body)
        self.assertEqual((body["has_mixed_filaments"], [p["index"] for p in body["plates"]]),
                         (True, [1, 2]))
        for p in body["plates"]:
            self.assertEqual(p["mixed_filaments"], [MIX5, MIX6], p["index"])

        # Malformed slice_info: full shape keeps has_mixed_filaments from project
        # settings even though the plate payload aborts to [].
        bad = self.upload_archive("bad.3mf", full_fixture(slice_xml="<config><plate></config>"))
        status, body = self.plates("archive", bad["id"])
        self.assertEqual(status, 200, body)
        self.assertEqual((body["plates"], body["has_mixed_filaments"], body["has_gcode"], body["is_multi_plate"]),
                         ([], True, True, False))
        # Early-minimal shape (no plate metadata at all) keeps its 5-key form.
        none = self.upload_archive("none.3mf", zip_bytes({
            "Metadata/project_settings.config": json.dumps(PROJECT)}))
        self.assertEqual(self.plates("archive", none["id"]),
                         (200, {"archive_id": none["id"], "filename": "none.3mf", "plates": [],
                                "is_multi_plate": False, "build_volume": None}))
        # No mixes in project settings and no mixed entries -> false/empty as before.
        plain = self.upload_archive("plain.3mf", full_fixture(
            slice_xml='<config><plate><metadata key="index" value="1"/></plate></config>',
            project={"title": "Plain"}))
        status, body = self.plates("archive", plain["id"])
        self.assertEqual((body["has_mixed_filaments"], [p["mixed_filaments"] for p in body["plates"]]),
                         (False, [[], []]))


if __name__ == "__main__":
    unittest.main()
