"""Tests for Phase-2c print queue core (create/list/get/patch/delete/cancel/
reorder) in the host simulator. Mirrors components/bam_queue/bam_queue.cpp and
upstream models/print_queue.py + api/routes/print_queue.py (subset; see
docs/QUEUE.md).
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
_MISSING = object()


def make_3mf(title: str = "Job", printer_model: str | None = "X1C", filaments: list[tuple[str, str, str]] | None = None,
             prediction: int = 3600, weight: str = "12.5") -> bytes:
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
        zf.writestr("Metadata/plate_1.png", b"\x89PNG\r\n\x1a\nfake-png")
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


class QueueTestCase(unittest.TestCase):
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

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> str:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip)

    def make_printer(self, name: str, serial: str, model: str) -> dict:
        status, body = sim.printers_create({"name": name, "serial_number": serial, "ip_address": "192.168.88.101",
                                            "access_code": "12345678", "model": model})
        self.assertEqual(status, 200, body)
        return body

    def upload(self, content: bytes, filename: str, token: str | None = None) -> dict:
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        data = json.loads(raw.decode("utf-8"))
        self.assertEqual(status, 200, data)
        return data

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
        parsed = json.loads(raw.decode("utf-8")) if "application/json" in rh.get("content-type", "") else raw
        return status, parsed

    def create(self, body: object, token: str | None = None, api_key: str | None = None, query: str = ""):
        return self.req("POST", f"/api/v1/queue{query}", payload=body, token=token, api_key=api_key)

    # -- pure helpers (mirrors bam_queue.cpp) -----------------------------------

    def test_model_gcode_and_parsing_helpers(self) -> None:
        norm = sim._queue_normalize_model
        self.assertEqual(norm("Bambu Lab X1 Carbon"), "X1C")
        self.assertEqual(norm(" C11 "), "P1P")
        self.assertEqual(norm("BL-P001"), "X1C")
        self.assertEqual(norm("Bambu Lab Custom 9000"), "Custom 9000")
        self.assertEqual(norm("X1 Carbon"), "X1 Carbon")
        self.assertEqual(norm(""), "")
        self.assertEqual(norm(None), "")

        mismatch = sim._queue_gcode_mismatch
        self.assertIsNone(mismatch("X1C", "X1 Carbon"))
        self.assertIsNone(mismatch("X1C", "X1E"))
        self.assertIsNone(mismatch("Bambu Lab P1S", "C11"))
        self.assertIsNone(mismatch("", "X1C"))
        self.assertIsNone(mismatch("X1C", ""))
        self.assertIsNone(mismatch("A1", "A1"))
        self.assertEqual(mismatch("X1C", "A1 mini"),
                         "File was sliced for X1C and cannot be dispatched to A1 mini printers")
        self.assertEqual(mismatch("A1", "A1 mini"),
                         "File was sliced for A1 and cannot be dispatched to A1 mini printers")

        parse = sim._queue_parse_scheduled
        self.assertEqual(parse("2026-12-27T10:00:00Z"), "2026-12-27 10:00:00")
        self.assertEqual(parse("2026-12-27 10:00:00"), "2026-12-27 10:00:00")
        self.assertEqual(parse("2026-12-27T10:00:00+02:00"), "2026-12-27 08:00:00")
        self.assertEqual(parse("2026-12-27T23:30:00-01:30"), "2026-12-28 01:00:00")
        self.assertEqual(parse("2026-12-27T10:00:00.987Z"), "2026-12-27 10:00:00")
        for bad in ("2026-12-27", "2026-13-01T00:00:00Z", "2026-12-27T24:00:00Z", "x", 5, None,
                    "2026-12-27T10:00:00+25:00", "2026-12-27T10:00:00Zjunk"):
            self.assertIsNone(parse(bad), bad)

        tri = sim._q_tristate
        self.assertEqual((tri(True), tri(False), tri(0), tri(1), tri(2), tri(7)),
                         ("on", "off", "off", "on", "auto", "auto"))
        self.assertEqual((tri("true"), tri("FALSE"), tri(" 1 "), tri("auto"), tri(" On ")),
                         ("on", "off", "on", "auto", "on"))
        self.assertIsNone(tri("bogus"))
        self.assertIsNone(tri(1.5))
        self.assertIsNone(tri(None))

    # -- auth disabled: full HTTP flow ------------------------------------------

    def test_http_crud_and_validation(self) -> None:
        x1c = self.make_printer("X1C Werkstatt", "SER0001", "X1C")
        x1c2 = self.make_printer("X1C Regal", "SER0002", "X1C")
        a1 = self.make_printer("A1 mini", "SER0003", "A1 mini")
        arch_x1c = self.upload(make_3mf("Benchy", "X1C"), "benchy.3mf")
        arch_a1 = self.upload(make_3mf("Small Part", "A1 mini", [("PETG", "#00FF00", "3.0"), ("PLA", "#FF0000", "4.0")],
                                       prediction=1200, weight="7.0"), "small.3mf")
        arch_any = self.upload(make_3mf("Generic", None), "generic.3mf")
        self.assertEqual((arch_x1c["sliced_for_model"], arch_a1["sliced_for_model"], arch_any["sliced_for_model"]),
                         ("X1C", "A1 mini", None))

        # Create for a specific printer: defaults + archive enrichment.
        status, q1 = self.create({"archive_id": arch_x1c["id"], "printer_id": x1c["id"], "plate_id": 2,
                                  "ams_mapping": [5, -1, 2], "label": "  Order 42  ",
                                  "preheat_override": "on", "preheat_chamber_target_override": 55,
                                  "filament_overrides": [{"slot_id": 1, "type": "ABS", "color": "#000000"}],
                                  "scheduled_time": "2026-12-27T10:00:00+02:00", "quantity": 1,
                                  "bed_levelling": True, "flow_cali": 0, "vibration_cali": False, "use_ams": False,
                                  "unknown_field": "ignored", "clears_plate": False})
        self.assertEqual(status, 200, q1)
        expected = {
            "id": q1["id"], "printer_id": x1c["id"], "target_model": None, "target_location": None,
            "required_filament_types": None,
            "filament_overrides": [{"slot_id": 1, "type": "ABS", "color": "#000000"}],
            "waiting_reason": None, "gate_failed_models": [], "archive_id": arch_x1c["id"],
            "library_file_id": None, "cost_center_id": None, "cost_center_name": None, "estimated_cost": None,
            "position": 1, "scheduled_time": "2026-12-27T08:00:00Z", "require_previous_success": False,
            "auto_off_after": False, "manual_start": False, "filament_short": False, "skip_filament_check": False,
            "ams_mapping": [5, -1, 2], "plate_id": 2, "bed_levelling": "on", "flow_cali": "off",
            "vibration_cali": False, "layer_inspect": False, "timelapse": False, "use_ams": False,
            "nozzle_offset_cali": "auto", "confirm_outcome": False, "clears_plate": False,
            "preheat_override": "on", "preheat_chamber_target_override": 55, "preheat_note": None,
            "label": "Order 42", "status": "pending", "started_at": None, "completed_at": None,
            "error_message": None, "archive_deleted": False, "archive_name": "Benchy",
            "archive_thumbnail": arch_x1c["thumbnail_path"], "library_file_name": None,
            "library_file_thumbnail": None, "printer_name": "X1C Werkstatt", "print_time_seconds": 3600,
            "filament_used_grams": 12.5, "filament_type": "PLA,PETG", "filament_color": "#FF0000,#00FF00",
            "layer_height": 0.2, "nozzle_diameter": 0.4, "sliced_for_model": "X1C", "bed_type": None,
            "archive_has_slicer_ams_mapping": False, "slicer_ams_mapping": None, "created_by_id": None,
            "created_by_username": None, "batch_id": None, "batch_name": None, "variants": [],
            "been_jumped": False, "gcode_injection": False, "cleanup_library_after_dispatch": False,
            "nozzle_mapping": None, "nozzle_rack_choice": None, "color_substitutions": None,
        }
        expected["created_at"] = q1["created_at"]
        self.assertRegex(q1["created_at"], r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
        self.assertEqual(q1, expected)

        # Model-based job: target_model normalizes and stores the active printer's spelling.
        status, q2 = self.create({"archive_id": arch_a1["id"], "target_model": "A1 Mini",
                                  "target_location": "Regal", "filament_overrides": [], "ams_mapping": []})
        self.assertEqual(status, 200, q2)
        self.assertEqual((q2["printer_id"], q2["target_model"], q2["target_location"], q2["printer_name"]),
                         (None, "A1 mini", "Regal", None))
        self.assertEqual((q2["required_filament_types"], q2["filament_overrides"], q2["ams_mapping"], q2["position"]),
                         (["PETG", "PLA"], None, None, 2))
        self.assertEqual((q2["print_time_seconds"], q2["filament_used_grams"]), (1200, 7.0))

        # insert_at_top with quantity 2 shifts pending positions and creates two rows.
        status, q3 = self.create({"archive_id": arch_any["id"], "printer_id": x1c["id"], "quantity": 2,
                                  "insert_at_top": True, "manual_start": True, "skip_filament_check": True})
        self.assertEqual(status, 200, q3)
        self.assertEqual((q3["position"], q3["manual_start"], q3["skip_filament_check"], q3["archive_name"]),
                         (1, True, True, "Generic"))
        self.assertIsNone(q3["sliced_for_model"])
        # The second copy is the next row id.
        status, list_ = self.req("GET", "/api/v1/queue")
        self.assertEqual(status, 200)
        self.assertEqual([(i["id"], i["position"]) for i in list_],
                         [(q3["id"], 1), (q3["id"] + 1, 2), (q1["id"], 3), (q2["id"], 4)])

        # insert_position 2 with quantity 1 inserts between the copies.
        status, q4 = self.create({"archive_id": arch_x1c["id"], "printer_id": x1c["id"], "insert_position": 2,
                                  "plate_id": 0, "preheat_chamber_target_override": 0})
        self.assertEqual(status, 200, q4)
        self.assertEqual((q4["position"], q4["plate_id"], q4["preheat_chamber_target_override"]), (2, None, 0))
        # quantity 0 clamps to 1; insert_position beyond the end appends.
        status, q5 = self.create({"archive_id": arch_x1c["id"], "printer_id": x1c["id"], "quantity": 0,
                                  "insert_position": 999, "preheat_chamber_target_override": 65})
        self.assertEqual((status, q5["position"], q5["preheat_chamber_target_override"]), (200, 6, 65))
        status, items = self.req("GET", "/api/v1/queue")
        self.assertEqual([i["id"] for i in items], [q3["id"], q4["id"], q3["id"] + 1, q1["id"], q2["id"], q5["id"]])
        self.assertEqual([i["position"] for i in items], [1, 2, 3, 4, 5, 6])

        # List filters.
        def ids(query: str) -> list[int]:
            status, rows = self.req("GET", f"/api/v1/queue{query}")
            self.assertEqual(status, 200, rows)
            return [r["id"] for r in rows]

        self.assertEqual(ids(f"?printer_id={x1c['id']}"), [q3["id"], q4["id"], q3["id"] + 1, q1["id"], q5["id"]])
        self.assertEqual(ids(f"?printer_id={x1c2['id']}"), [])
        self.assertEqual(ids(f"?printer_id={a1['id']}"), [q2["id"]])  # unassigned "Any A1 mini" job
        self.assertEqual(ids("?printer_id=-1"), [q2["id"]])
        self.assertEqual(ids("?target_model=A1%20Mini"), [q2["id"]])
        self.assertEqual(ids("?target_model=nope"), [])
        self.assertEqual(ids("?status=pending"), [q3["id"], q4["id"], q3["id"] + 1, q1["id"], q2["id"], q5["id"]])
        self.assertEqual(ids("?status=cancelled"), [])
        self.assertEqual(ids("?status="), [])
        for query in ("?printer_id=abc", "?printer_id=", "?status=pending, ,cancelled&status=cancelled"):
            if query.startswith("?printer_id"):
                self.assertEqual(self.req("GET", f"/api/v1/queue{query}")[0], 422, query)

        # Get (q1 shifted by the three later insertions).
        status, got_q1 = self.req("GET", f"/api/v1/queue/{q1['id']}")
        self.assertEqual(status, 200)
        self.assertEqual(got_q1["position"], q1["position"] + 3)
        self.assertEqual({k: v for k, v in got_q1.items() if k != "position"},
                         {k: v for k, v in q1.items() if k != "position"})
        self.assertEqual(self.req("GET", "/api/v1/queue/9999"), (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("GET", "/api/v1/queue/abc"), (404, {"detail": "Not Found"}))

        # PATCH: clear and change fields, null handling.
        status, patched = self.req("PATCH", f"/api/v1/queue/{q1['id']}", payload={
            "printer_id": x1c2["id"], "target_location": "Lager", "position": 9,
            "scheduled_time": None, "label": None, "plate_id": None, "ams_mapping": [-1, 3],
            "filament_overrides": None, "bed_levelling": "auto", "flow_cali": "on",
            "nozzle_offset_cali": "off", "vibration_cali": True, "layer_inspect": True, "timelapse": True,
            "use_ams": True, "confirm_outcome": True, "clears_plate": True, "gcode_injection": True,
            "require_previous_success": True, "auto_off_after": True, "skip_filament_check": True,
            "preheat_override": "inherit", "preheat_chamber_target_override": None})
        self.assertEqual(status, 200, patched)
        self.assertEqual({k: patched[k] for k in (
            "printer_id", "printer_name", "target_location", "position", "scheduled_time", "label", "plate_id",
            "ams_mapping", "filament_overrides", "bed_levelling", "flow_cali", "nozzle_offset_cali", "vibration_cali",
            "layer_inspect", "timelapse", "use_ams", "confirm_outcome", "clears_plate", "gcode_injection",
            "require_previous_success", "auto_off_after", "skip_filament_check", "preheat_override",
            "preheat_chamber_target_override")}, {
            "printer_id": x1c2["id"], "printer_name": "X1C Regal", "target_location": "Lager", "position": 9,
            "scheduled_time": None, "label": None, "plate_id": None, "ams_mapping": [-1, 3],
            "filament_overrides": None, "bed_levelling": "auto", "flow_cali": "on", "nozzle_offset_cali": "off",
            "vibration_cali": True, "layer_inspect": True, "timelapse": True, "use_ams": True,
            "confirm_outcome": True, "clears_plate": True, "gcode_injection": True,
            "require_previous_success": True, "auto_off_after": True, "skip_filament_check": True,
            "preheat_override": "inherit", "preheat_chamber_target_override": None})
        # Explicit nulls are ignored for non-nullable columns.
        status, same = self.req("PATCH", f"/api/v1/queue/{q1['id']}", payload={
            "vibration_cali": None, "position": None, "use_ams": None, "manual_start": None,
            "preheat_override": None, "bed_levelling": None, "gcode_injection": None, "label": None})
        self.assertEqual(status, 200, same)
        self.assertEqual((same["vibration_cali"], same["position"], same["use_ams"], same["preheat_override"],
                          same["bed_levelling"], same["gcode_injection"], same["label"]),
                         (True, 9, True, "inherit", "auto", True, None))
        # label "" clears; ams_mapping [] clears; filament_overrides [] clears.
        status, cleared = self.req("PATCH", f"/api/v1/queue/{q4['id']}", payload={
            "label": "   ", "ams_mapping": [], "filament_overrides": [], "target_location": ""})
        self.assertEqual(status, 200, cleared)
        self.assertEqual((cleared["label"], cleared["ams_mapping"], cleared["filament_overrides"],
                          cleared["target_location"]), (None, None, None, ""))

        # Moving a printer-bound job to a model clears ams_mapping and skip check.
        status, moved = self.req("PATCH", f"/api/v1/queue/{q1['id']}", payload={
            "printer_id": None, "target_model": "Bambu Lab X1 Carbon", "ams_mapping": [4], "timelapse": True})
        self.assertEqual(status, 200, moved)
        self.assertEqual((moved["printer_id"], moved["printer_name"], moved["target_model"], moved["ams_mapping"],
                          moved["skip_filament_check"]), (None, None, "X1C", None, False))
        # target_model null clears; back to a printer.
        status, back = self.req("PATCH", f"/api/v1/queue/{q1['id']}",
                                payload={"target_model": None, "printer_id": x1c["id"], "ams_mapping": [1, 2]})
        self.assertEqual((status, back["target_model"], back["printer_id"], back["ams_mapping"]),
                         (200, None, x1c["id"], [1, 2]))
        self.assertEqual(self.req("PATCH", "/api/v1/queue/9999", payload={"label": "x"})[:2],
                         (404, {"detail": "Queue item not found"}))

        # PATCH semantic errors (400): printer/model validation, mutual exclusion, G-code gate.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}",
                                  payload={"printer_id": 9999, "target_model": None}),
                         (400, {"detail": "Printer not found"}))
        # A model-targeted item + printer_id is the mutual-exclusion error before any lookup.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}", payload={"printer_id": 9999}),
                         (400, {"detail": "Cannot specify both printer_id and target_model"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}", payload={"printer_id": 0}),
                         (400, {"detail": "Printer not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}", payload={"target_model": "Bambu Lab H2D"}),
                         (400, {"detail": "No active printers for model: H2D"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}",
                                  payload={"printer_id": x1c["id"], "target_model": "X1C"}),
                         (400, {"detail": "Cannot specify both printer_id and target_model"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}",
                                  payload={"printer_id": x1c["id"], "target_model": None}),
                         (400, {"detail": "File was sliced for A1 mini and cannot be dispatched to X1C printers"}))
        # q1 is X1C-sliced: cannot move to the A1 mini printer or an A1 mini model target.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q1['id']}", payload={"printer_id": a1["id"]}),
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q1['id']}",
                                  payload={"printer_id": None, "target_model": "A1 mini"}),
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        for bad in ({"vibration_cali": "yes"}, {"bed_levelling": "maybe"}, {"preheat_override": "sometimes"},
                    {"preheat_chamber_target_override": 66}, {"preheat_chamber_target_override": -1},
                    {"scheduled_time": "soon"}, {"label": "x" * 101}, {"ams_mapping": "1"},
                    {"ams_mapping": [1, "2"]}, {"filament_overrides": {"slot_id": 1}},
                    {"filament_overrides": [{"slot_id": 0}]}, {"target_location": "x" * 101},
                    {"target_model": "x" * 51}, {"plate_id": "2"}, {"position": 1.5}, {"printer_id": "1"}):
            status, body = self.req("PATCH", f"/api/v1/queue/{q2['id']}", payload=bad)
            self.assertEqual((status, body), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2['id']}", payload=[1])[:2],
                         (422, {"detail": "Invalid request"}))
        status, body = self.req("PATCH", f"/api/v1/queue/{q2['id']}", raw_body=b"{nope")
        self.assertEqual((status, body), (400, {"detail": "Invalid JSON body"}))

        # Create validation.
        self.assertEqual(self.create({})[:2], (400, {"detail": "Either archive_id or library_file_id must be provided"}))
        self.assertEqual(self.create({"archive_id": 0})[:2],
                         (400, {"detail": "Either archive_id or library_file_id must be provided"}))
        self.assertEqual(self.create({"library_file_id": 3})[:2],
                         (400, {"detail": "Library files are not supported yet"}))
        self.assertEqual(self.create({"archive_id": 9999})[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "printer_id": 9999})[:2],
                         (400, {"detail": "Printer not found"}))
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "printer_id": x1c["id"],
                                      "target_model": "X1C"})[:2],
                         (400, {"detail": "Cannot specify both printer_id and target_model"}))
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "target_model": "Bambu Lab H2D"})[:2],
                         (400, {"detail": "No active printers for model: H2D"}))
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "printer_id": a1["id"]}),
                         (400, {"detail": "File was sliced for X1C and cannot be dispatched to A1 mini printers"}))
        self.assertEqual(self.create({"archive_id": arch_a1["id"], "target_model": "X1C"}),
                         (400, {"detail": "File was sliced for A1 mini and cannot be dispatched to X1C printers"}))
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "project_id": 7})[:2],
                         (404, {"detail": "Project not found"}))
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "batch_id": 7})[:2],
                         (404, {"detail": "Batch not found"}))
        for bad in ({"archive_id": arch_x1c["id"], "quantity": 101}, {"archive_id": arch_x1c["id"], "quantity": "2"},
                    {"archive_id": arch_x1c["id"], "preheat_override": "never"},
                    {"archive_id": arch_x1c["id"], "preheat_chamber_target_override": 66},
                    {"archive_id": arch_x1c["id"], "scheduled_time": "tomorrow"},
                    {"archive_id": arch_x1c["id"], "label": "x" * 101},
                    {"archive_id": arch_x1c["id"], "ams_mapping": [-1, "x"]},
                    {"archive_id": arch_x1c["id"], "filament_overrides": "nope"},
                    {"archive_id": arch_x1c["id"], "printer_id": x1c["id"], "bed_levelling": "sometimes"},
                    {"archive_id": arch_x1c["id"], "printer_id": x1c["id"], "manual_start": 1},
                    {"archive_id": arch_x1c["id"], "printer_id": x1c["id"], "plate_id": "1"},
                    {"archive_id": "1"}, {"archive_id": arch_x1c["id"], "target_location": "x" * 101},
                    {"archive_id": arch_x1c["id"], "target_model": "x" * 51}):
            status, body = self.create(bad)
            self.assertEqual((status, body), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/queue", raw_body=b"[1]")[:2], (422, {"detail": "Invalid request"}))

        # Reorder: updates pending items only, unknown ids ignored, unique positions required.
        status, other = self.create({"archive_id": arch_any["id"], "printer_id": x1c["id"]})
        self.assertEqual(status, 200, other)
        status, body = self.req("POST", "/api/v1/queue/reorder", payload={"items": [
            {"id": other["id"], "position": 1}, {"id": q2["id"], "position": 2}, {"id": 9999, "position": 3}]})
        self.assertEqual((status, body), (200, {"message": "Reordered 3 items"}))
        status, items = self.req("GET", "/api/v1/queue")
        self.assertEqual([(i["id"], i["position"]) for i in items],
                         [(q3["id"], 1), (other["id"], 1), (q2["id"], 2), (q4["id"], 2), (q3["id"] + 1, 3),
                          (q5["id"], 6), (q1["id"], 9)])
        for bad in (None, {}, {"items": "x"}, {"items": [{"id": 1}]}, {"items": [{"id": 1, "position": "a"}]},
                    {"items": [{"id": 1, "position": 1}, {"id": 2, "position": 1}]}):
            self.assertEqual(self.req("POST", "/api/v1/queue/reorder", payload=bad)[0], 422, bad)

        # Cancel pending -> cancelled; further cancel/patch fail; delete removes.
        status, body = self.req("POST", f"/api/v1/queue/{q4['id']}/cancel")
        self.assertEqual((status, body), (200, {"message": "Queue item cancelled"}))
        status, cancelled = self.req("GET", f"/api/v1/queue/{q4['id']}")
        self.assertEqual((cancelled["status"], cancelled["completed_at"] is not None), ("cancelled", True))
        self.assertRegex(cancelled["completed_at"], r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
        self.assertEqual(self.req("POST", f"/api/v1/queue/{q4['id']}/cancel")[:2],
                         (400, {"detail": "Cannot cancel item with status 'cancelled'"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q4['id']}", payload={"label": "x"})[:2],
                         (400, {"detail": "Can only update pending items"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/9999/cancel")[:2],
                         (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{q4['id']}/start")[:2], (404, {"detail": "Not Found"}))
        # Reorder keeps cancelled rows untouched (position stays 2).
        self.req("POST", "/api/v1/queue/reorder", payload={"items": [{"id": q4["id"], "position": 99}]})
        self.assertEqual(self.req("GET", f"/api/v1/queue/{q4['id']}")[1]["position"], 2)
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{q4['id']}"),
                         (200, {"message": "Queue item deleted", "deleted": True}))
        self.assertEqual(self.req("GET", f"/api/v1/queue/{q4['id']}")[:2], (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{q4['id']}")[:2], (404, {"detail": "Queue item not found"}))
        # printing items cannot be deleted or cancelled.
        con = sim.db_connect()
        try:
            con.execute("UPDATE print_queue SET status = 'printing' WHERE id = ?", (other["id"],))
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{other['id']}")[:2],
                         (400, {"detail": "Cannot delete item that is currently printing"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{other['id']}/cancel")[:2],
                         (400, {"detail": "Cannot cancel item with status 'printing'"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{other['id']}", payload={"label": "x"})[:2],
                         (400, {"detail": "Can only update pending items"}))

        # Soft-deleted archive: queue row stays, archive fields suppressed.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{arch_x1c['id']}")[0], 200)
        status, orphan = self.req("GET", f"/api/v1/queue/{q1['id']}")
        self.assertEqual(status, 200)
        self.assertEqual((orphan["archive_deleted"], orphan["archive_name"], orphan["archive_thumbnail"],
                          orphan["print_time_seconds"], orphan["filament_used_grams"], orphan["filament_type"],
                          orphan["sliced_for_model"]), (True, None, None, None, None, None, None))
        self.assertEqual((orphan["printer_name"], orphan["filament_color"]), ("X1C Werkstatt", None))
        # Deleting the archive for a soft-deleted-archive queue item is not possible; creating
        # from it fails with 404.
        self.assertEqual(self.create({"archive_id": arch_x1c["id"], "printer_id": x1c["id"]})[:2],
                         (404, {"detail": "Archive not found"}))
        # Hard-deleting an archive cascades to its queue rows.
        status, body = self.req("DELETE", f"/api/v1/archives/{arch_a1['id']}?purge_stats=true")
        self.assertEqual(status, 200, body)
        self.assertEqual(self.req("GET", f"/api/v1/queue/{q2['id']}")[:2], (404, {"detail": "Queue item not found"}))

    # -- auth enabled: ownership + permissions -----------------------------------

    def test_ownership_and_permissions_http(self) -> None:
        admin_jwt = self.enable_auth()
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        x1c = self.make_printer("X1C Werkstatt", "SER0001", "X1C")
        x1c2 = self.make_printer("X1C Regal", "SER0002", "X1C")
        admin_archive = self.upload(make_3mf("Admin Job", "X1C"), "admin.3mf", admin_jwt)

        bob_jwt = self.make_user("bob", ["printers:read", "archives:create", "archives:read_own",
                                         "archives:reprint_own", "queue:create", "queue:read_own", "queue:update_own",
                                         "queue:delete_own"], ip="192.168.88.61")
        alice_jwt = self.make_user("alice", ["archives:read_all", "archives:reprint_all", "queue:create",
                                             "queue:read_all", "queue:update_all", "queue:delete_all", "queue:reorder",
                                             "queue:start_unreviewed", "printers:clear_plate"], ip="192.168.88.62")
        carol_jwt = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        dave_jwt = self.make_user("dave", ["queue:create"], ip="192.168.88.64")
        bob_archive = self.upload(make_3mf("Bob Job", "X1C"), "bob.3mf", bob_jwt)
        bob_id = next(u["id"] for u in sim.users_list()[1] if u["username"] == "bob")
        self.assertEqual(bob_archive["created_by_id"], bob_id)

        # Anonymous is rejected when auth is enabled.
        for method, path, body in (("GET", "/api/v1/queue", None), ("GET", "/api/v1/queue/1", None),
                                   ("POST", "/api/v1/queue", b"{}"), ("PATCH", "/api/v1/queue/1", b"{}"),
                                   ("DELETE", "/api/v1/queue/1", None), ("POST", "/api/v1/queue/1/cancel", None),
                                   ("POST", "/api/v1/queue/reorder", b"{}")):
            status, _, raw = self.http.request(method, path, body, {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"}, (method, path))

        # Permissions: queue:create / read / reorder gates.
        self.assertEqual(self.create({"archive_id": admin_archive["id"]}, token=carol_jwt)[:2],
                         (403, {"detail": "Missing required permissions: queue:create"}))
        self.assertEqual(self.req("GET", "/api/v1/queue", token=carol_jwt)[:2],
                         (403, {"detail": "Missing permission: queue:read_own or queue:read_all"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/reorder", token=bob_jwt,
                                  payload={"items": [{"id": 1, "position": 1}]})[:2],
                         (403, {"detail": "Missing required permissions: queue:update_all"}))
        # Archive gates for queue creation: reprint permission (403) and visibility (404).
        self.assertEqual(self.create({"archive_id": admin_archive["id"]}, token=dave_jwt)[:2],
                         (404, {"detail": "Archive not found"}))
        dave2_jwt = self.make_user("dave2", ["queue:create", "archives:read_all"], ip="192.168.88.65")
        self.assertEqual(self.create({"archive_id": admin_archive["id"]}, token=dave2_jwt)[:2],
                         (403, {"detail": "Permission archives:reprint_own or archives:reprint_all required"}))
        self.assertEqual(self.create({"archive_id": bob_archive["id"]}, token=dave_jwt)[:2],
                         (404, {"detail": "Archive not found"}))

        # Bob queues his own archive: review required -> manual_start forced true; created_by bob.
        status, b_item = self.create({"archive_id": bob_archive["id"], "printer_id": x1c["id"], "manual_start": False},
                                     token=bob_jwt)
        self.assertEqual(status, 200, b_item)
        self.assertEqual((b_item["manual_start"], b_item["created_by_id"], b_item["created_by_username"],
                          b_item["archive_name"]), (True, bob_id, "bob", "Bob Job"))
        # Bob cannot queue admin's archive (invisible -> 404).
        self.assertEqual(self.create({"archive_id": admin_archive["id"], "printer_id": x1c["id"]}, token=bob_jwt)[:2],
                         (404, {"detail": "Archive not found"}))
        # Admin and alice queue admin's archive; no review required for admin.
        status, a_item = self.create({"archive_id": admin_archive["id"], "printer_id": x1c2["id"]}, token=admin_jwt)
        self.assertEqual((status, a_item["manual_start"]), (200, False))
        self.assertEqual(a_item["created_by_username"], "admin")
        status, al_item = self.create({"archive_id": admin_archive["id"], "target_model": "X1C",
                                       "clears_plate": True}, token=alice_jwt)
        self.assertEqual((status, al_item["manual_start"], al_item["clears_plate"], al_item["required_filament_types"]),
                         (200, False, True, ["PETG", "PLA"]))

        # Bob only sees his own item; GET on others' rows is a hidden 404.
        self.assertEqual([i["id"] for i in self.req("GET", "/api/v1/queue", token=bob_jwt)[1]], [b_item["id"]])
        self.assertEqual(self.req("GET", f"/api/v1/queue/{a_item['id']}", token=bob_jwt)[:2],
                         (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/queue/{b_item['id']}", token=alice_jwt)[0], 200)

        # Bob's own item: update/label ok, but clearing manual_start needs review authority,
        # and clears_plate needs printers:clear_plate.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{b_item['id']}", token=bob_jwt,
                                  payload={"label": "mine"})[1]["label"], "mine")
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{b_item['id']}", token=bob_jwt,
                                  payload={"manual_start": False})[:2],
                         (403, {"detail": "This job waits for review: someone who can manage all queue jobs has to start it"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{b_item['id']}", token=bob_jwt,
                                  payload={"clears_plate": True})[:2],
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        self.assertEqual(self.create({"archive_id": bob_archive["id"], "printer_id": x1c["id"],
                                      "clears_plate": True}, token=bob_jwt)[:2],
                         (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        # Bob cannot touch admin's item: PATCH/DELETE/cancel -> 403 own-only messages.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{a_item['id']}", token=bob_jwt, payload={"label": "x"})[:2],
                         (403, {"detail": "You can only update your own queue items"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{a_item['id']}", token=bob_jwt)[:2],
                         (403, {"detail": "You can only delete your own queue items"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{a_item['id']}/cancel", token=bob_jwt)[:2],
                         (403, {"detail": "You can only cancel your own queue items"}))
        # Alice (update_all) may clear bob's review gate.
        status, released = self.req("PATCH", f"/api/v1/queue/{b_item['id']}", token=alice_jwt,
                                    payload={"manual_start": False})
        self.assertEqual((status, released["manual_start"]), (200, False))
        # Reorder: alice ok, bob 403.
        self.assertEqual(self.req("POST", "/api/v1/queue/reorder", token=alice_jwt,
                                  payload={"items": [{"id": al_item["id"], "position": 1},
                                                     {"id": a_item["id"], "position": 2}]})[:2],
                         (200, {"message": "Reordered 2 items"}))
        # Bob can cancel and delete his own.
        self.assertEqual(self.req("POST", f"/api/v1/queue/{b_item['id']}/cancel", token=bob_jwt),
                         (200, {"message": "Queue item cancelled"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{b_item['id']}", token=bob_jwt),
                         (200, {"message": "Queue item deleted", "deleted": True}))
        # Alice (delete_all) may delete admin's item.
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{a_item['id']}", token=alice_jwt)[0], 200)

        # API keys: can_queue maps queue:create/update_all/delete_all and archives:reprint_all.
        status, key_all = sim.api_keys_create(admin_caller, {"name": "queue-key", "can_read_status": True,
                                                             "can_queue": True, "can_control_printer": True})
        self.assertEqual(status, 201, key_all)
        status, k_item = self.create({"archive_id": admin_archive["id"], "printer_id": x1c["id"],
                                      "clears_plate": True}, api_key=key_all["key"])
        self.assertEqual(status, 200, k_item)
        self.assertEqual((k_item["created_by_id"], k_item["manual_start"], k_item["clears_plate"]), (admin_caller["user_id"], False, True))
        self.assertEqual(len(self.req("GET", "/api/v1/queue", api_key=key_all["key"])[1]), 2)
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{k_item['id']}", api_key=key_all["key"],
                                  payload={"label": "keyed"})[0], 200)
        # Read-only key sees the queue but cannot create or reorder.
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "ro-key", "can_read_status": True,
                                                            "can_queue": False, "can_control_printer": False})
        self.assertEqual(status, 201, key_ro)
        status, listing = self.req("GET", "/api/v1/queue", api_key=key_ro["key"])
        self.assertEqual((status, [i["id"] for i in listing]), (200, [al_item["id"], k_item["id"]]))
        self.assertEqual(self.create({"archive_id": admin_archive["id"], "printer_id": x1c["id"]},
                                     api_key=key_ro["key"])[:2],
                         (403, {"detail": "API key does not have 'can_queue' permission"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/reorder", api_key=key_ro["key"],
                                  payload={"items": []})[0], 403)

        # Disabling auth re-opens anonymous access.
        status, _, _ = sim.auth_disable(f"Bearer {admin_jwt}")
        self.assertEqual(status, 200)
        self.assertEqual(len(self.req("GET", "/api/v1/queue")[1]), 2)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.req("GET", "/api/v1/queue"), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/queue/1"), not_ready)
        self.assertEqual(self.req("POST", "/api/v1/queue", payload={"archive_id": 1}), not_ready)
        self.assertEqual(self.req("PATCH", "/api/v1/queue/1", payload={}), not_ready)
        self.assertEqual(self.req("DELETE", "/api/v1/queue/1"), not_ready)
        self.assertEqual(self.req("POST", "/api/v1/queue/1/cancel"), not_ready)
        self.assertEqual(self.req("POST", "/api/v1/queue/reorder", payload={"items": []}), not_ready)
        self.assertEqual(sim.queue_list(False, None, None, None, None), not_ready)
        self.assertEqual(sim.queue_get(1), not_ready)


if __name__ == "__main__":
    unittest.main()
