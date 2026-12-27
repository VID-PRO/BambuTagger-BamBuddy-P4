"""Tests for Phase-2c library bulk add-to-queue in the host simulator:
POST /api/v1/library/files/add-to-queue (mirrors components/bam_queue +
api/routes/library.py add_files_to_queue; see docs/LIBRARY.md / QUEUE.md).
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


def make_lib_3mf(plates: list[dict], *, model: str | None = "X1C",
                 gcodes: dict[str, bytes] | None = None, title: str = "Lib Job") -> bytes:
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config>"]
    for plate in plates:
        parts.append("<plate>")
        if plate.get("index") is not None:
            parts.append(f'<metadata key="index" value="{plate["index"]}"/>')
        parts.append(f'<metadata key="prediction" value="{plate.get("prediction", 600)}"/>')
        parts.append(f'<metadata key="weight" value="{plate.get("weight", "5.0")}"/>')
        for filament in plate.get("filaments", []):
            ftype, used = filament[0], filament[1]
            flags = filament[2] if len(filament) > 2 else {}
            attrs = f'type="{ftype}" color="#FF0000" used_g="{used}"'
            for key, val in flags.items():
                attrs += f' {key}="{val}"'
            parts.append(f"<filament {attrs}/>")
        parts.append("</plate>")
    parts.append("</config>")
    settings: dict[str, str] = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title}
    if model is not None:
        settings["printer_model"] = model
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
        zf.writestr("Metadata/plate_1.png", PNG)
        if gcodes is None:
            gcodes = {"Metadata/plate_1.gcode": b"; plate 1\n"}
        for name, data in gcodes.items():
            zf.writestr(name, data)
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


class AddToQueueTestCase(unittest.TestCase):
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

    def printer(self, name: str, model: str, *, active: bool = True) -> dict:
        self._seq += 1
        status, body = sim.printers_create({
            "name": name, "serial_number": f"01P00A{self._seq:09d}", "ip_address": "192.168.88.101",
            "access_code": "12345678", "model": model})
        self.assertEqual(status, 200, body)
        if not active:
            self.sql("UPDATE printers SET is_active = 0 WHERE id = ?", (body["id"],))
        return body

    def upload_lib(self, filename: str, content: bytes, *, clears_plate: bool = False,
                   token: str | None = None) -> dict:
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        query = "?clears_plate=true" if clears_plate else ""
        status, _, raw = self.http.request("POST", f"/api/v1/library/files{query}", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def add(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/files/add-to-queue", payload=payload, token=token)

    def queue_item(self, item_id: int, token: str | None = None) -> dict:
        status, body = self.req("GET", f"/api/v1/queue/{item_id}", token=token)
        self.assertEqual(status, 200, body)
        return body

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def lib_path(self, fid: int) -> str:
        return self.sql("SELECT file_path FROM library_files WHERE id = ?", (fid,))[0]["file_path"]

    def set_setting(self, key: str, value: str) -> None:
        con = sim.db_connect()
        con.execute("INSERT INTO settings (key, value, created_at, updated_at) "
                    "VALUES (?, ?, CURRENT_TIMESTAMP, CURRENT_TIMESTAMP) "
                    "ON CONFLICT(key) DO UPDATE SET value=excluded.value", (key, value))
        con.commit()
        con.close()

    # -- auth disabled ---------------------------------------------------------

    def test_add_to_queue_validation_and_targets(self) -> None:
        x1c = self.printer("X1C Werkstatt", "X1C")
        a1 = self.printer("A1 mini", "A1 mini")
        inactive_h2s = self.printer("H2S Off", "H2S", active=False)
        self.printer("H2D Active", "H2D")

        x1c_file = self.upload_lib("x1c.3mf", make_lib_3mf(
            [{"filaments": [("PLA", "10"), ("PETG", "0", {"directly_used": "true"}), ("ABS", "0")]}],
            model="Bambu Lab X1 Carbon"))
        a1_file = self.upload_lib("a1.gcode.3mf", make_lib_3mf(
            [{"filaments": [("PLA", "4")]}], model="A1 mini"))
        h2s_file = self.upload_lib("h2s.3mf", make_lib_3mf(
            [{"filaments": [("ABS", "7")]}], model="H2S"))
        nomodel = self.upload_lib("nomodel.3mf", make_lib_3mf(
            [{"filaments": [("PLA", "3")]}], model=None))
        unsliced = self.upload_lib("unsliced.3mf", make_lib_3mf(
            [{"filaments": [("PLA", "3")]}], model="X1C", gcodes={}))
        corrupt = self.upload_lib("corrupt.3mf", make_lib_3mf(
            [{"filaments": [("PLA", "3")]}], model="X1C"))
        (self.tmp / self.lib_path(corrupt["id"])).write_bytes(b"notzip")
        missing_disk = self.upload_lib("missing.3mf", make_lib_3mf(
            [{"filaments": [("PLA", "3")]}], model="X1C"))
        (self.tmp / self.lib_path(missing_disk["id"])).unlink()

        for bad in (_MISSING, [], {}, {"file_ids": []}, {"file_ids": "x"}, {"file_ids": None},
                    {"file_ids": [1, "x"]}, {"file_ids": [True]}, {"file_ids": [1], "printer_id": "x"},
                    {"file_ids": [1], "printer_id": True}, {"file_ids": [1], "target_model": 5},
                    {"file_ids": [1], "target_model": True}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.add(payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/files/add-to-queue", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("POST", "/api/v1/library/files/add-to-queue", raw_body=b"[]")[:2],
                         (422, {"detail": "Invalid request"}))
        # Unknown subpath: bodyless so the 404 (body not read) cannot race the
        # local HTTP client on Windows.
        self.assertEqual(self.req("POST", "/api/v1/library/files/add-to-queue/extra")[:2],
                         (404, {"detail": "Not Found"}))
        # Batch-level targeting errors.
        self.assertEqual(self.add({"file_ids": [x1c_file["id"]], "printer_id": x1c["id"],
                                   "target_model": "X1C"}),
                         (400, {"detail": "Cannot specify both printer_id and target_model"}))
        self.assertEqual(self.add({"file_ids": [x1c_file["id"]], "printer_id": 9999}),
                         (400, {"detail": "Printer not found"}))
        self.assertEqual(self.add({"file_ids": [x1c_file["id"]], "target_model": "Bambu Lab Z9"}),
                         (400, {"detail": "No active printers for model: Z9"}))
        self.assertEqual(self.add({"file_ids": [x1c_file["id"]], "target_model": "H2S"}),
                         (400, {"detail": "No active printers for model: H2S"}))  # H2S printer inactive
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue")[0][0], 0)

        # Inferred target model from the file's sliced_for_model + filament types.
        status, res = self.add({"file_ids": [x1c_file["id"], a1_file["id"]]})
        self.assertEqual(status, 200, res)
        self.assertEqual(res["errors"], [])
        self.assertEqual([(a["file_id"], a["filename"]) for a in res["added"]],
                         [(x1c_file["id"], "x1c.3mf"), (a1_file["id"], "a1.gcode.3mf")])
        q1 = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((q1["printer_id"], q1["target_model"], q1["required_filament_types"], q1["plate_id"],
                          q1["library_file_id"], q1["position"], q1["status"], q1["manual_start"],
                          q1["confirm_outcome"], q1["clears_plate"], q1["created_by_id"]),
                         (None, "X1C", ["PETG", "PLA"], None, x1c_file["id"], 1, "pending", False, False, False, None))
        self.assertEqual((q1["bed_levelling"], q1["flow_cali"], q1["nozzle_offset_cali"], q1["vibration_cali"],
                          q1["layer_inspect"], q1["timelapse"]),
                         ("auto", "auto", "auto", True, False, False))
        q2 = self.queue_item(res["added"][1]["queue_item_id"])
        self.assertEqual((q2["target_model"], q2["required_filament_types"], q2["position"]),
                         ("A1 mini", ["PLA"], 2))

        # No active printer for the declared model (and no model at all) -> an
        # unassigned row; plate_id still resolves, filament requirements stay null.
        status, res = self.add({"file_ids": [h2s_file["id"], nomodel["id"]]})
        self.assertEqual(status, 200, res)
        self.assertEqual(res["errors"], [])
        for added in res["added"]:
            item = self.queue_item(added["queue_item_id"])
            self.assertEqual((item["printer_id"], item["target_model"], item["required_filament_types"]),
                             (None, None, None))

        # Explicit printer: printer owns the target, target_model/requirements null.
        status, res = self.add({"file_ids": [x1c_file["id"]], "printer_id": x1c["id"]})
        self.assertEqual(status, 200, res)
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["printer_id"], item["target_model"], item["required_filament_types"],
                          item["printer_name"]), (x1c["id"], None, None, "X1C Werkstatt"))
        # Inactive printer can still be named explicitly (printer row exists).
        status, res = self.add({"file_ids": [h2s_file["id"]], "printer_id": inactive_h2s["id"]})
        self.assertEqual(status, 200, res)
        self.assertEqual(self.queue_item(res["added"][0]["queue_item_id"])["printer_id"], inactive_h2s["id"])

        # Explicit target_model normalized to the active printer's spelling.
        status, res = self.add({"file_ids": [x1c_file["id"]], "target_model": "Bambu Lab X1 Carbon"})
        self.assertEqual(status, 200, res)
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["printer_id"], item["target_model"], item["required_filament_types"]),
                         (None, "X1C", ["PETG", "PLA"]))
        # Empty target_model is not an explicit target (no mutual exclusion).
        status, res = self.add({"file_ids": [x1c_file["id"]], "printer_id": x1c["id"], "target_model": ""})
        self.assertEqual(status, 200, res)

        # Mismatch against an explicit printer / target_model -> per-file error.
        mismatch = ("File was sliced for Bambu Lab X1 Carbon and cannot be dispatched to A1 mini printers")
        status, res = self.add({"file_ids": [x1c_file["id"], a1_file["id"]], "printer_id": a1["id"]})
        self.assertEqual(status, 200, res)
        self.assertEqual([a["file_id"] for a in res["added"]], [a1_file["id"]])
        self.assertEqual(res["errors"], [{"file_id": x1c_file["id"], "filename": "x1c.3mf", "error": mismatch}])
        status, res = self.add({"file_ids": [a1_file["id"]], "target_model": "X1C"})
        self.assertEqual((status, res),
                         (400, {"detail": {"message": "No files could be added to the queue.",
                                           "errors": [{"file_id": a1_file["id"], "filename": "a1.gcode.3mf",
                                                       "error": "File was sliced for A1 mini and cannot be "
                                                                "dispatched to X1C printers"}]}}))

        # Per-file eligibility errors, structured 400 when nothing was added.
        expected_errors = [
            {"file_id": 9999, "filename": "(not found)", "error": "File not found"},
            {"file_id": unsliced["id"], "filename": "unsliced.3mf",
             "error": "unsliced.3mf isn't sliced yet. Slice it first, then print the sliced file."},
            {"file_id": corrupt["id"], "filename": "corrupt.3mf",
             "error": "Not a sliced file. Only .gcode or .gcode.3mf files can be printed."},
            {"file_id": missing_disk["id"], "filename": "missing.3mf", "error": "File not found on disk"},
        ]
        before = self.sql("SELECT COUNT(*) FROM print_queue")[0][0]
        self.assertEqual(self.add({"file_ids": [e["file_id"] for e in expected_errors]}),
                         (400, {"detail": {"message": "No files could be added to the queue.",
                                           "errors": expected_errors}}))
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue")[0][0], before)
        # Partial success keeps the order of added and errors.
        status, res = self.add({"file_ids": [unsliced["id"], x1c_file["id"], corrupt["id"], 9999]})
        self.assertEqual(status, 200, res)
        self.assertEqual([a["file_id"] for a in res["added"]], [x1c_file["id"]])
        self.assertEqual(res["errors"], [expected_errors[1], expected_errors[2], expected_errors[0]])

        # Duplicate ids are processed per occurrence.
        pos_before = self.sql("SELECT COALESCE(MAX(position), 0) FROM print_queue")[0][0]
        status, res = self.add({"file_ids": [x1c_file["id"], x1c_file["id"]]})
        self.assertEqual(status, 200, res)
        self.assertEqual(len(res["added"]), 2)
        self.assertEqual([self.queue_item(a["queue_item_id"])["position"] for a in res["added"]],
                         [pos_before + 1, pos_before + 2])
        # Positions continue from the maximum over every status (not only pending).
        self.sql("INSERT INTO print_queue (status, position) VALUES ('completed', ?)", (pos_before + 10,))
        status, res = self.add({"file_ids": [x1c_file["id"]]})
        self.assertEqual(status, 200, res)
        self.assertEqual(self.queue_item(res["added"][0]["queue_item_id"])["position"], pos_before + 11)

    def test_plate_filaments_variant_override_defaults_and_clears_plate(self) -> None:
        self.printer("X1C Werkstatt", "X1C")
        self.printer("X1E Active", "X1E")

        # Multi-plate file: plate 1 (index 1) uses PLA + PETG support; plate 2 ABS.
        multi = self.upload_lib("multi.3mf", make_lib_3mf(
            [
                {"index": 1, "filaments": [("PLA", "10"), ("PETG", "0", {"used_for_support": "true"}),
                                           ("ABS", "0")]},
                {"index": 2, "filaments": [("ABS", "20")]},
            ],
            model="X1C",
            gcodes={"Metadata/plate_2.gcode": b"; two\n", "Metadata/plate_1.gcode": b"; one\n"}))
        status, res = self.add({"file_ids": [multi["id"]]})
        self.assertEqual(status, 200, res)
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["target_model"], item["plate_id"], item["required_filament_types"]),
                         ("X1C", 1, ["PETG", "PLA"]))
        # With an explicit printer plate still resolves but requirements are not set.
        status, res = self.add({"file_ids": [multi["id"]], "printer_id": item["printer_id"] or 1})
        # (printer_id 1 is the X1C printer created first)
        self.assertEqual(status, 200, res)
        item2 = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item2["target_model"], item2["plate_id"], item2["required_filament_types"]),
                         (None, 1, None))

        # Durable variant_target_model override wins over metadata for inference.
        override = self.upload_lib("override.3mf", make_lib_3mf(
            [{"filaments": [("TPU", "5")]}], model="X1C"))
        self.sql("UPDATE library_files SET variant_target_model = 'X1E' WHERE id = ?", (override["id"],))
        status, res = self.add({"file_ids": [override["id"]]})
        self.assertEqual(status, 200, res)
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["target_model"], item["required_filament_types"]), ("X1E", ["TPU"]))

        # clears_plate inherits the library flag.
        clears = self.upload_lib("clears.3mf", make_lib_3mf([{"filaments": [("PLA", "2")]}]), clears_plate=True)
        status, res = self.add({"file_ids": [clears["id"]]})
        self.assertEqual(status, 200, res)
        self.assertTrue(self.queue_item(res["added"][0]["queue_item_id"])["clears_plate"])

        # Install default print options / confirm_outcome come from settings.
        for key, value in (("default_confirm_outcome", "true"), ("default_bed_levelling", "off"),
                           ("default_flow_cali", "true"), ("default_nozzle_offset_cali", "false"),
                           ("default_vibration_cali", "false"), ("default_layer_inspect", "true"),
                           ("default_timelapse", "true")):
            self.set_setting(key, value)
        plain = self.upload_lib("plain.3mf", make_lib_3mf([{"filaments": [("PLA", "2")]}], model="X1C"))
        status, res = self.add({"file_ids": [plain["id"]]})
        self.assertEqual(status, 200, res)
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["confirm_outcome"], item["bed_levelling"], item["flow_cali"],
                          item["nozzle_offset_cali"], item["vibration_cali"], item["layer_inspect"],
                          item["timelapse"]),
                         (True, "off", "on", "off", False, True, True))
        # Invalid/unparsable tristate falls back to auto; non-"true" booleans false.
        self.set_setting("default_bed_levelling", "weird")
        self.set_setting("default_flow_cali", "0")
        self.set_setting("default_vibration_cali", "1")
        self.set_setting("default_confirm_outcome", "YES")
        status, res = self.add({"file_ids": [plain["id"]]})
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["confirm_outcome"], item["bed_levelling"], item["flow_cali"],
                          item["vibration_cali"]), (False, "auto", "off", False))

        # A single-plate file stores plate_id null.
        single = self.upload_lib("single.3mf", make_lib_3mf([{"index": 1, "filaments": [("ASA", "9")]}]))
        status, res = self.add({"file_ids": [single["id"]]})
        item = self.queue_item(res["added"][0]["queue_item_id"])
        self.assertEqual((item["plate_id"], item["required_filament_types"]), (None, ["ASA"]))

    # -- auth enabled ----------------------------------------------------------

    def test_add_to_queue_permissions(self) -> None:
        admin = self.enable_auth()
        x1c = self.printer("X1C Werkstatt", "X1C")
        a1 = self.printer("A1 mini", "A1 mini")
        alice, _ = self.make_user("alice", ["library:upload", "library:read_all", "library:update_all",
                                            "queue:create", "queue:read_all", "queue:start_unreviewed",
                                            "queue:update_all"], ip="192.168.88.61")
        bob, bob_id = self.make_user("bob", ["library:upload", "library:read_own", "queue:create",
                                             "queue:read_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        content = make_lib_3mf([{"filaments": [("PLA", "5")]}], model="X1C")
        a_file = self.upload_lib("a.3mf", content, token=alice)
        b_x1c = self.upload_lib("b_x1c.3mf", content, token=bob)
        b_a1 = self.upload_lib("b_a1.3mf", make_lib_3mf([{"filaments": [("PLA", "2")]}], model="A1 mini"),
                               token=bob)
        adm = self.upload_lib("adm.3mf", content, token=admin)

        # Anonymous -> 401; Carol lacks queue:create -> 403.
        status, _, raw = self.http.request("POST", "/api/v1/library/files/add-to-queue",
                                           json.dumps({"file_ids": [a_file["id"]]}).encode(),
                                           {"Content-Type": "application/json"})
        self.assertEqual(status, 401)
        self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        self.assertEqual(self.add({"file_ids": [a_file["id"]]}, token=carol),
                         (403, {"detail": "Missing required permissions: queue:create"}))

        # Bob (read_own) sees only his files; ineligible files are "(not found)".
        status, res = self.add({"file_ids": [b_x1c["id"], a_file["id"], adm["id"], 9999]}, token=bob)
        self.assertEqual(status, 200, res)
        self.assertEqual([a["file_id"] for a in res["added"]], [b_x1c["id"]])
        self.assertEqual(res["errors"], [
            {"file_id": a_file["id"], "filename": "(not found)", "error": "File not found"},
            {"file_id": adm["id"], "filename": "(not found)", "error": "File not found"},
            {"file_id": 9999, "filename": "(not found)", "error": "File not found"},
        ])
        item = self.queue_item(res["added"][0]["queue_item_id"], token=bob)
        self.assertEqual((item["created_by_id"], item["manual_start"], item["target_model"]),
                         (bob_id, True, "X1C"))  # no start_unreviewed -> review gate
        # Bob can batch-target a printer/target_model too (no printer scope restrictions).
        status, res = self.add({"file_ids": [b_a1["id"]], "target_model": "X1C"}, token=bob)
        self.assertEqual(status, 400, res)
        self.assertEqual(res["detail"]["message"], "No files could be added to the queue.")
        self.assertEqual(res["detail"]["errors"][0]["error"],
                         "File was sliced for A1 mini and cannot be dispatched to X1C printers")
        status, res = self.add({"file_ids": [b_a1["id"]], "printer_id": a1["id"]}, token=bob)
        self.assertEqual(status, 200, res)
        self.assertEqual(self.queue_item(res["added"][0]["queue_item_id"], token=bob)["printer_id"], a1["id"])
        status, res = self.add({"file_ids": [b_x1c["id"]], "printer_id": 9999}, token=bob)
        self.assertEqual((status, res), (400, {"detail": "Printer not found"}))

        # Alice (library:read_all + start_unreviewed) queues anyone's files, no manual_start.
        status, res = self.add({"file_ids": [a_file["id"], b_x1c["id"], adm["id"]]}, token=alice)
        self.assertEqual(status, 200, res)
        self.assertEqual(len(res["added"]), 3)
        alice_item = self.queue_item(res["added"][0]["queue_item_id"], token=alice)
        self.assertEqual((alice_item["manual_start"], alice_item["target_model"]), (False, "X1C"))

        # API keys: queue:create maps can_queue; library visibility maps can_read_status.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_queue = sim.api_keys_create(admin_caller, {
            "name": "q-key", "can_queue": True, "can_read_status": True, "can_manage_library": True})
        self.assertEqual(status, 201)
        status, key_noread = sim.api_keys_create(admin_caller, {
            "name": "q-key-noread", "can_queue": True, "can_read_status": False, "can_manage_library": False})
        self.assertEqual(status, 201)
        status, key_noqueue = sim.api_keys_create(admin_caller, {
            "name": "q-key-noqueue", "can_queue": False, "can_read_status": True, "can_manage_library": True})
        self.assertEqual(status, 201)
        status, res = self.add({"file_ids": [b_x1c["id"], adm["id"]]}, token=key_queue["key"])
        self.assertEqual(status, 200, res)
        self.assertEqual([a["file_id"] for a in res["added"]], [b_x1c["id"], adm["id"]])
        # API key owner is admin; item created_by_id = owner id, can_queue grants start_unreviewed.
        admin_id = self.sql("SELECT id FROM users WHERE username = 'admin'")[0]["id"]
        item = self.queue_item(res["added"][0]["queue_item_id"], token=admin)
        self.assertEqual((item["created_by_id"], item["manual_start"]), (admin_id, False))
        # Key without can_read_status cannot see library rows it does not own; adm is admin's.
        status, res = self.add({"file_ids": [b_x1c["id"], adm["id"]]}, token=key_noread["key"])
        self.assertEqual(status, 200, res)
        self.assertEqual([a["file_id"] for a in res["added"]], [adm["id"]])
        self.assertEqual(res["errors"], [{"file_id": b_x1c["id"], "filename": "(not found)",
                                          "error": "File not found"}])
        # Key without can_queue is rejected at the gate.
        self.assertEqual(self.add({"file_ids": [a_file["id"]]}, token=key_noqueue["key"]),
                         (403, {"detail": "API key does not have 'can_queue' permission"}))

        # Auth disabled reopens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        status, res = self.add({"file_ids": [b_x1c["id"]]})
        self.assertEqual(status, 200, res)
        self.assertFalse(self.queue_item(res["added"][0]["queue_item_id"])["manual_start"])

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.add({"file_ids": [1]}), (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
