"""Tests for plate metadata extras: embedded presets, build volume, design
overrides and per-slot filament setting overrides (mirrors components/
bam_threemf extract_plates + services/design_settings.py +
services/filament_setting_overrides.py; see docs/ARCHIVES.md)."""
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

PNG = b"\x89PNG\r\n\x1a\nplate"


def zip_bytes(entries: dict[str, bytes | str]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for name, data in entries.items():
            zf.writestr(name, data)
    return buf.getvalue()


def extras_project() -> dict:
    return {
        "title": "Extras",
        "printer_settings_id": "  Bambu Lab X1 Carbon 0.4 nozzle  ",
        "print_settings_id": ["0.20mm Standard @BBL X1C", "ignored"],
        "printable_area": ["0x0", "350x0", "350x320", "0x320"],
        "printable_height": "300",
        "different_settings_to_system": [
            "wall_loops;layer_height;inner_wall_speed;sparse_infill_density;enable_support;"
            "missing_key;outer_wall_speed;fan_speed;prime_tower_width;initial_layer_print_height",
            "nozzle_temperature;filament_flow_ratio;filament_type;filament_max_volumetric_speed;"
            "filament_retraction_length;nozzle_temperature_initial_layer;filament_colour",
            "nozzle_temperature;filament_flow_ratio;filament_type;filament_max_volumetric_speed;"
            "filament_retraction_length;nozzle_temperature_initial_layer;filament_colour",
            "machine_start_gcode;bed_custom_model",
        ],
        "filament_settings_id": ["Generic PLA", "Generic PETG"],
        "wall_loops": "5",
        "layer_height": "0.1",
        "inner_wall_speed": "200",
        "sparse_infill_density": "100%",
        "enable_support": True,
        "outer_wall_speed": "150",
        "fan_speed": 100,
        "prime_tower_width": "35",
        "initial_layer_print_height": "0.2",
        "nozzle_temperature": ["220", "240"],
        "nozzle_temperature_initial_layer": ["215", "235"],
        "filament_flow_ratio": ["0.98", "1.0"],
        "filament_max_volumetric_speed": ["12", "nil"],
        "filament_retraction_length": ["0.8", "21"],
        "filament_type": ["PLA", "PETG"],
        "filament_colour": ["#FF0000", "#00FF00"],
        "machine_start_gcode": "G28",
    }


def expected_design_overrides() -> list[dict]:
    return [
        {"key": "enable_support", "value": True, "printer_coupled": False, "preset_defining": False},
        {"key": "fan_speed", "value": 100, "printer_coupled": True, "preset_defining": False},
        {"key": "initial_layer_print_height", "value": "0.2", "printer_coupled": False,
         "preset_defining": True},
        {"key": "inner_wall_speed", "value": "200", "printer_coupled": True, "preset_defining": False},
        {"key": "layer_height", "value": "0.1", "printer_coupled": False, "preset_defining": True},
        {"key": "outer_wall_speed", "value": "150", "printer_coupled": True, "preset_defining": False},
        {"key": "prime_tower_width", "value": "35", "printer_coupled": True, "preset_defining": False},
        {"key": "sparse_infill_density", "value": "100%", "printer_coupled": False,
         "preset_defining": False},
        {"key": "wall_loops", "value": "5", "printer_coupled": False, "preset_defining": False},
    ]


EXPECTED_FILAMENT_OVERRIDES = [
    {"nozzle_temperature": "220", "filament_flow_ratio": "0.98", "filament_max_volumetric_speed": "12",
     "filament_retraction_length": "0.8", "nozzle_temperature_initial_layer": "215"},
    {"nozzle_temperature": "240", "filament_flow_ratio": "1.0",
     "nozzle_temperature_initial_layer": "235"},
]


def extras_3mf(project: dict | str | None = None, *, plate: bool = True,
               slice_xml: str | None = None) -> bytes:
    entries: dict[str, bytes | str] = {}
    if project is not None:
        entries["Metadata/project_settings.config"] = project if isinstance(project, str) else json.dumps(project)
    if plate:
        entries["Metadata/plate_1.png"] = PNG
    if slice_xml is not None:
        entries["Metadata/slice_info.config"] = slice_xml
    return zip_bytes(entries)


def multipart(filename: str, content: bytes, boundary: str = "----bamextrasboundary") -> tuple[bytes, str]:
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


class PlateExtrasTestCase(unittest.TestCase):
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

    def upload_archive(self, filename: str, content: bytes) -> dict:
        self._seq += 1
        body, ctype = multipart(filename, content)
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body,
                                           {"Content-Type": ctype, "Content-Length": str(len(body))})
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def upload_lib(self, filename: str, content: bytes) -> dict:
        self._seq += 1
        body, ctype = multipart(filename, content)
        status, _, raw = self.http.request("POST", "/api/v1/library/files", body,
                                           {"Content-Type": ctype, "Content-Length": str(len(body))})
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def get(self, path: str):
        status, _, raw = self.http.request("GET", path)
        return status, json.loads(raw.decode())

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def test_extras_full_response_archive_and_library(self) -> None:
        data = extras_3mf(extras_project(), slice_xml='<config><plate><metadata key="index" value="1"/>'
                                                       '</plate></config>')
        arch = self.upload_archive("extras.3mf", data)
        status, body = self.get(f"/api/v1/archives/{arch['id']}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["embedded_printer"], "Bambu Lab X1 Carbon 0.4 nozzle")
        self.assertEqual(body["embedded_process"], "0.20mm Standard @BBL X1C")
        self.assertEqual(body["build_volume"], {"x": 350, "y": 320, "z": 300})
        self.assertEqual(body["design_overrides"], expected_design_overrides())
        self.assertEqual(body["design_filament_setting_overrides"], EXPECTED_FILAMENT_OVERRIDES)
        self.assertEqual(len(body["plates"]), 1)

        lib = self.upload_lib("extras.3mf", data)
        status, lbody = self.get(f"/api/v1/library/files/{lib['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody["embedded_printer"], "Bambu Lab X1 Carbon 0.4 nozzle")
        self.assertEqual(lbody["embedded_process"], "0.20mm Standard @BBL X1C")
        self.assertEqual(lbody["build_volume"], {"x": 350, "y": 320, "z": 300})
        self.assertEqual(lbody["design_overrides"], expected_design_overrides())
        self.assertEqual(lbody["design_filament_setting_overrides"], EXPECTED_FILAMENT_OVERRIDES)
        self.assertNotIn("has_gcode", lbody)

    def test_early_minimal_carries_build_volume(self) -> None:
        # No plate metadata at all -> 5-key early-minimal shape, but build_volume
        # is already computed from project_settings.config.
        data = extras_3mf(extras_project(), plate=False)
        arch = self.upload_archive("minimal.3mf", data)
        status, body = self.get(f"/api/v1/archives/{arch['id']}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"archive_id": arch["id"], "filename": "minimal.3mf", "plates": [],
                                "is_multi_plate": False, "build_volume": {"x": 350, "y": 320, "z": 300}})
        lib = self.upload_lib("minimal.3mf", data)
        self.assertEqual(self.get(f"/api/v1/library/files/{lib['id']}/plates"),
                         (200, {"file_id": lib["id"], "filename": "minimal.3mf", "plates": [],
                                "is_multi_plate": False, "build_volume": {"x": 350, "y": 320, "z": 300}}))
        # No platform area/height -> build_volume null in the minimal shape.
        none_bv = self.upload_archive("nobv.3mf", extras_3mf({"title": "No BV"}, plate=False))
        self.assertEqual(self.get(f"/api/v1/archives/{none_bv['id']}/plates")[1]["build_volume"], None)

    def test_build_volume_rules(self) -> None:
        cases = [
            ({"printable_area": ["0x0", "350x0", "350x320", "0x320"], "printable_height": "300"},
             {"x": 350, "y": 320, "z": 300}),
            # Decimals and negative origins; corners with invalid/non-string parts are skipped.
            ({"printable_area": ["-10.5x-2.5", "200.5x0", "bad", 5, "1x2x3", "200.5x100.5"],
              "printable_height": 210},
             {"x": 211, "y": 103, "z": 210}),
            # Area only -> default z 256; height only -> default x/y 256.
            ({"printable_area": ["0x0", "180x180"]}, {"x": 180, "y": 180, "z": 256}),
            ({"printable_height": ["250", "999"]}, {"x": 256, "y": 256, "z": 250}),
            # Degenerate zero-width area and zero height -> null.
            ({"printable_area": ["0x0", "0x0", "0x100", "0x100"], "printable_height": "0"}, None),
            # Valid area survives bad height (default z 256); height-only bad area defaults x/y.
            ({"printable_area": ["0x0", "100x0", "100x100", "0x100"], "printable_height": "nan"},
             {"x": 100, "y": 100, "z": 256}),
            ({"printable_area": ["0x0", "100x0", "100x100", "0x100"], "printable_height": True},
             {"x": 100, "y": 100, "z": 256}),
            ({"printable_area": "not-a-list", "printable_height": None}, None),
            # A single corner yields zero width/depth (no area) even though xs is non-empty.
            ({"printable_area": ["0x0"]}, None),
        ]
        for i, (project, expected) in enumerate(cases):
            project = {**project, "title": f"BV{i}"}
            arch = self.upload_archive(f"bv{i}.3mf", extras_3mf(project, plate=False))
            body = self.get(f"/api/v1/archives/{arch['id']}/plates")[1]
            self.assertEqual(body["build_volume"], expected, i)
            lib = self.upload_lib(f"bv{i}.3mf", extras_3mf(project, plate=False))
            self.assertEqual(self.get(f"/api/v1/library/files/{lib['id']}/plates")[1]["build_volume"],
                             expected, i)

    def test_embedded_presets_fallbacks_and_invalid_configs(self) -> None:
        cases = [
            ({"printer_settings_id": ["", "  P1S 0.4  ", "second"], "print_settings_id": " 0.16mm "},
             ("P1S 0.4", "0.16mm")),
            ({"printer_settings_id": "   ", "print_settings_id": ["", 7, "Proc"]}, (None, "Proc")),
            ({"printer_settings_id": 5, "print_settings_id": []}, (None, None)),
            ({}, (None, None)),
        ]
        for i, (project, expected) in enumerate(cases):
            arch = self.upload_archive(f"ep{i}.3mf", extras_3mf(project, plate=True,
                                                                 slice_xml="<config/>"))
            body = self.get(f"/api/v1/archives/{arch['id']}/plates")[1]
            self.assertEqual((body["embedded_printer"], body["embedded_process"]), expected, i)
        # Invalid JSON and non-object project_settings -> nulls / empty extras, still 200.
        for label, raw in (("invalid", "{not json"), ("array", '["x"]'), ("number", "5")):
            arch = self.upload_archive(f"{label}.3mf", extras_3mf(raw, plate=True, slice_xml="<config/>"))
            status, body = self.get(f"/api/v1/archives/{arch['id']}/plates")
            self.assertEqual(status, 200, (label, body))
            self.assertEqual((body["embedded_printer"], body["embedded_process"], body["build_volume"],
                              body["design_overrides"], body["design_filament_setting_overrides"]),
                             (None, None, None, [], []), label)
            self.assertEqual(len(body["plates"]), 1, label)

    def test_design_override_layout_and_classification(self) -> None:
        # Layout mismatch (len(changed) != len(filament_settings_id) + 2) disables
        # both override lists when filament_settings_id is a list.
        mismatch = {
            "different_settings_to_system": ["wall_loops", "nozzle_temperature", "x"],
            "filament_settings_id": ["A", "B"],
            "wall_loops": "3",
        }
        m_arch = self.upload_archive("m2.3mf", extras_3mf(mismatch, plate=True, slice_xml="<config/>"))
        body = self.get(f"/api/v1/archives/{m_arch['id']}/plates")[1]
        self.assertEqual((body["design_overrides"], body["design_filament_setting_overrides"]), ([], []))

        # Missing/non-list filament_settings_id: design overrides still read changed[0].
        loose = {
            "different_settings_to_system": ["Enable_Support;velocity;Layer_Height;accel;PRIME_TOWER;wall_loops", "a", "b"],
            "filament_settings_id": "not-a-list",
            "Enable_Support": "1",
            "velocity": "2",
            "Layer_Height": "0.2",
            "accel": "3",
            "PRIME_TOWER": "4",
            "wall_loops": "5",
        }
        l_arch = self.upload_archive("loose.3mf", extras_3mf(loose, plate=True, slice_xml="<config/>"))
        body = self.get(f"/api/v1/archives/{l_arch['id']}/plates")[1]
        self.assertEqual(body["design_overrides"], [
            {"key": "Enable_Support", "value": "1", "printer_coupled": False, "preset_defining": False},
            {"key": "Layer_Height", "value": "0.2", "printer_coupled": False, "preset_defining": False},
            # key.lower() is matched for the substring rules; "PRIME_TOWER" -> "prime_tower".
            {"key": "PRIME_TOWER", "value": "4", "printer_coupled": True, "preset_defining": False},
            {"key": "accel", "value": "3", "printer_coupled": False, "preset_defining": False},
            {"key": "velocity", "value": "2", "printer_coupled": False, "preset_defining": False},
            {"key": "wall_loops", "value": "5", "printer_coupled": False, "preset_defining": False},
        ])
        self.assertEqual(body["design_filament_setting_overrides"], [])

        # Layout valid count 0 (filament_settings_id []): both lists empty.
        zero = {"different_settings_to_system": ["layer_height", "printer"], "filament_settings_id": [],
                "layer_height": "0.1"}
        z_arch = self.upload_archive("zero.3mf", extras_3mf(zero, plate=True, slice_xml="<config/>"))
        body = self.get(f"/api/v1/archives/{z_arch['id']}/plates")[1]
        self.assertEqual(len(body["design_overrides"]), 1)
        self.assertEqual(body["design_filament_setting_overrides"], [])

        # Scalar/temperature/fan classification edge cases.
        flags = {
            "different_settings_to_system": [
                "default_acceleration;travel_acceleration;enable_wrapping_detection;precise_z_height;"
                "independent_support_layer_height;chamber_temperature;temperature;fan_speed;"
                "fan_speed_2;speed_mode;part_fan;bed_temperature;texture_utg;prime_tower;max_speed;"
                "layer_height;initial_layer_print_height;x_acceleration;acceleration",
                "p", "x"],
            "filament_settings_id": ["A"],
            **{k: "v" for k in [
                "default_acceleration", "travel_acceleration", "enable_wrapping_detection", "precise_z_height",
                "independent_support_layer_height", "chamber_temperature", "temperature", "fan_speed",
                "fan_speed_2", "speed_mode", "part_fan", "bed_temperature", "texture_utg", "prime_tower",
                "max_speed", "layer_height", "initial_layer_print_height", "x_acceleration", "acceleration"]},
        }
        f_arch = self.upload_archive("flags.3mf", extras_3mf(flags, plate=True, slice_xml="<config/>"))
        got = {o["key"]: o["printer_coupled"] for o in
               self.get(f"/api/v1/archives/{f_arch['id']}/plates")[1]["design_overrides"]}
        self.assertEqual(got, {
            "acceleration": True, "bed_temperature": True, "chamber_temperature": True,
            "default_acceleration": True, "enable_wrapping_detection": True, "fan_speed": True,
            "fan_speed_2": True, "independent_support_layer_height": True,
            "initial_layer_print_height": False, "layer_height": False, "max_speed": True,
            "part_fan": False, "precise_z_height": True, "prime_tower": True, "speed_mode": True,
            "temperature": False, "texture_utg": False, "travel_acceleration": True,
            "x_acceleration": True,
        })

    def test_filament_setting_overrides_validation_and_dual_nozzle(self) -> None:
        def run(project: dict) -> list[dict]:
            arch = self.upload_archive("fo.3mf", extras_3mf(project, plate=True, slice_xml="<config/>"))
            status, body = self.get(f"/api/v1/archives/{arch['id']}/plates")
            self.assertEqual(status, 200, body)
            return body["design_filament_setting_overrides"]

        # Validation matrix for one slot: strings/numbers/bool/out-of-range/"nil"/int float.
        keys = ["nozzle_temperature", "nozzle_temperature_initial_layer", "filament_flow_ratio",
                "filament_retraction_length", "filament_max_volumetric_speed"]
        changed_keys = ";".join(keys)
        project = {
            "different_settings_to_system": ["", changed_keys, "x"],
            "filament_settings_id": ["A"],
            "nozzle_temperature": ["219.0"],  # float integral -> integer normalisation -> "219"
            "nozzle_temperature_initial_layer": ["164.5"],  # non-integral -> rejected
            "filament_flow_ratio": [0.99],  # numeric -> "0.99"
            "filament_retraction_length": [0],  # 0 allowed -> "0"
            "filament_max_volumetric_speed": ["0"],  # exclusive min -> rejected
        }
        self.assertEqual(run(project), [{"nozzle_temperature": "219", "filament_flow_ratio": "0.99",
                                         "filament_retraction_length": "0"}])
        project2 = {
            "different_settings_to_system": ["", changed_keys, "x"],
            "filament_settings_id": ["A"],
            "nozzle_temperature": ["220.5"],  # non-integral integer setting
            "nozzle_temperature_initial_layer": ["1_000"],  # python digit underscore rejected by _DECIMAL
            "filament_flow_ratio": ["0"],  # exclusive min
            "filament_retraction_length": ["1e1"],  # exponent -> 10.0 -> "10.0"
            "filament_max_volumetric_speed": ["1e3"],  # above 200
        }
        self.assertEqual(run(project2), [{"filament_retraction_length": "10.0"}])
        project3 = {
            "different_settings_to_system": ["", changed_keys, "x"],
            "filament_settings_id": ["A"],
            "nozzle_temperature": [True],  # bool rejected
            "nozzle_temperature_initial_layer": ["360.0"],  # integral float, inclusive max -> "360"
            "filament_flow_ratio": ["2.0"],  # inclusive max accepted -> "2.0"
            "filament_retraction_length": ["nan"],  # non-finite
            "filament_max_volumetric_speed": ["200.0"],  # inclusive max accepted -> "200.0"
        }
        self.assertEqual(run(project3), [{"nozzle_temperature_initial_layer": "360",
                                          "filament_flow_ratio": "2.0",
                                          "filament_max_volumetric_speed": "200.0"}])

        # Two slots: arrays of length 2 fill both slots; a length-1 array fits
        # neither layout (and no filament_self_index) so that key is omitted.
        project4 = {
            "different_settings_to_system": ["", changed_keys, changed_keys, "x"],
            "filament_settings_id": ["A", "B"],
            "nozzle_temperature": ["220", "240"],
            "nozzle_temperature_initial_layer": ["215"],
            "filament_flow_ratio": ["0.9", "0.95"],
            "filament_retraction_length": ["0.8", "0.6"],
            "filament_max_volumetric_speed": ["12", "15"],
        }
        got4 = run(project4)
        self.assertEqual(got4, [
            {"nozzle_temperature": "220", "filament_flow_ratio": "0.9", "filament_retraction_length": "0.8",
             "filament_max_volumetric_speed": "12"},
            {"nozzle_temperature": "240", "filament_flow_ratio": "0.95", "filament_retraction_length": "0.6",
             "filament_max_volumetric_speed": "15"},
        ])

        # Dual-nozzle layout via filament_self_index + filament_extruder_variant:
        # first variant nil -> second usable; slot 2 takes its own entries.
        dual = {
            "different_settings_to_system": ["", "nozzle_temperature;filament_flow_ratio",
                                             "nozzle_temperature;filament_flow_ratio", "x"],
            "filament_settings_id": ["A", "B"],
            "filament_extruder_variant": ["Direct Drive Standard", "Direct Drive High Flow",
                                          "Direct Drive Standard", "Direct Drive High Flow"],
            "filament_self_index": [1, 1, 2, 2],
            "nozzle_temperature": ["nil", "230", "240", "nil"],
            "filament_flow_ratio": ["0.95", "1.1", "0.9", "0.92"],
        }
        out = run(dual)
        self.assertEqual(out, [{"nozzle_temperature": "230", "filament_flow_ratio": "0.95"},
                               {"nozzle_temperature": "240", "filament_flow_ratio": "0.9"}])
        # Self-index owners as strings also match (str(owner) == str(slot+1)).
        dual_str = dict(dual, filament_self_index=["1", "1", "2", "2"])
        self.assertEqual(run(dual_str), out)
        # A shared / missing self-index selection drops values for unmatched keys.
        dual_missing = {k: v for k, v in dual.items() if k != "filament_self_index"}
        self.assertEqual(run(dual_missing), [{}, {}])

    def test_malformed_slice_info_keeps_extras_and_invalid_zip_defaults(self) -> None:
        data = extras_3mf(extras_project(), slice_xml="<config><plate></config>")
        arch = self.upload_archive("malf.3mf", data)
        status, body = self.get(f"/api/v1/archives/{arch['id']}/plates")
        self.assertEqual(status, 200, body)
        self.assertEqual((body["plates"], body["is_multi_plate"], body["has_gcode"]), ([], False, False))
        self.assertEqual(body["embedded_printer"], "Bambu Lab X1 Carbon 0.4 nozzle")
        self.assertEqual(body["embedded_process"], "0.20mm Standard @BBL X1C")
        self.assertEqual(body["build_volume"], {"x": 350, "y": 320, "z": 300})
        self.assertEqual(body["design_overrides"], expected_design_overrides())
        self.assertEqual(body["design_filament_setting_overrides"], EXPECTED_FILAMENT_OVERRIDES)
        lib = self.upload_lib("malf.3mf", data)
        status, lbody = self.get(f"/api/v1/library/files/{lib['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual(lbody["plates"], [])
        self.assertEqual(lbody["embedded_printer"], "Bambu Lab X1 Carbon 0.4 nozzle")
        self.assertEqual(lbody["design_overrides"], expected_design_overrides())

        # Invalid zip still returns the full shape with default extras.
        lib2 = self.upload_lib("bad.3mf", extras_3mf(extras_project(), plate=True, slice_xml="<config/>"))
        rows = self.sql("SELECT file_path FROM library_files WHERE id = ?", (lib2["id"],))
        (self.tmp / rows[0]["file_path"]).write_bytes(b"not a zip")
        status, lbody = self.get(f"/api/v1/library/files/{lib2['id']}/plates")
        self.assertEqual(status, 200, lbody)
        self.assertEqual((lbody["plates"], lbody["embedded_printer"], lbody["embedded_process"],
                          lbody["build_volume"], lbody["design_overrides"],
                          lbody["design_filament_setting_overrides"]),
                         ([], None, None, None, [], []))
        # Non-3mf library filename returns the minimal shape with build_volume null.
        lib3 = self.upload_lib("looks.3mf", extras_3mf(extras_project(), plate=True, slice_xml="<config/>"))
        self.sql("UPDATE library_files SET filename = 'x.stl' WHERE id = ?", (lib3["id"],))
        self.assertEqual(self.get(f"/api/v1/library/files/{lib3['id']}/plates"),
                         (200, {"file_id": lib3["id"], "filename": "x.stl", "plates": [],
                                "is_multi_plate": False, "build_volume": None}))


if __name__ == "__main__":
    unittest.main()
