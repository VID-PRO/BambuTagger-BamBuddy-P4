"""Tests for PATCH /api/v1/queue/bulk in the host simulator (mirrors
components/bam_queue bam_queue_bulk_update_json + routes/print_queue.py;
see docs/QUEUE.md)."""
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


def make_3mf(title: str, model: str | None = None) -> bytes:
    buf = io.BytesIO()
    settings = {"title": title}
    if model is not None:
        settings["printer_model"] = model
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamqbulk") -> tuple[bytes, str]:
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


class QueueBulkTestCase(unittest.TestCase):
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
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def printer(self, name: str, model: str) -> dict:
        self._seq += 1
        status, body = sim.printers_create({
            "name": name, "serial_number": f"00M{self._seq:010d}", "ip_address": "192.168.88.101",
            "access_code": "12345678", "model": model})
        self.assertEqual(status, 200, body)
        return body

    def upload(self, title: str, model: str | None = None, token: str | None = None) -> dict:
        self._seq += 1
        body, ctype = multipart(f"a{self._seq}.3mf", make_3mf(title, model))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw)
        self.assertEqual(json.loads(raw.decode())["print_name"], title)
        return json.loads(raw.decode())

    def item(self, archive_id: int, token: str | None = None, **extra) -> dict:
        status, body = self.req("POST", "/api/v1/queue", token=token, payload={"archive_id": archive_id, **extra})
        self.assertEqual(status, 200, body)
        return body

    def bulk(self, payload: object, token: str | None = None, api_key: str | None = None):
        return self.req("PATCH", "/api/v1/queue/bulk", token=token, api_key=api_key, payload=payload)

    def get_item(self, item_id: int, token: str | None = None) -> dict:
        status, body = self.req("GET", f"/api/v1/queue/{item_id}", token=token)
        self.assertEqual(status, 200, body)
        return body

    # -- tests -----------------------------------------------------------------

    def test_validation_and_empty_requests(self) -> None:
        p = self.printer("P1", "X1 Carbon")
        arc = self.upload("Job", "X1 Carbon")
        it = self.item(arc["id"], printer_id=p["id"])
        base = {"item_ids": [it["id"]], "require_previous_success": True}
        self.assertEqual(self.req("PATCH", "/api/v1/queue/bulk", raw_body=b"{bad"),
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.bulk(["x"]), (422, {"detail": "Invalid request"}))
        for bad in ({}, {"item_ids": "x", "label": "a", "manual_start": "yes"},
                    {"item_ids": [True], "label": "a"}, {"item_ids": ["1"], "label": "a"},
                    {"item_ids": [1.5], "label": "a"},
                    {"item_ids": [None], "label": "a"}):
            self.assertEqual(self.bulk(bad), (422, {"detail": "Invalid request"}), bad)
        # Empty ids / no fields (schema validation runs first: invalid field wins).
        self.assertEqual(self.bulk({"item_ids": [], "manual_start": "x"}),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.bulk({"item_ids": []}), (400, {"detail": "No item IDs provided"}))
        self.assertEqual(self.bulk({"item_ids": [it["id"]]}), (400, {"detail": "No fields to update"}))
        self.assertEqual(self.bulk({"item_ids": [it["id"]], "target_model": "X1C", "plate_id": 1}),
                         (400, {"detail": "No fields to update"}))
        # Explicit null for NOT NULL columns is dropped; nullable cleared fields count.
        self.assertEqual(self.bulk({"item_ids": [it["id"]], "manual_start": None, "bed_levelling": None,
                                    "clears_plate": None, "gcode_injection": None}),
                         (400, {"detail": "No fields to update"}))
        # Nullable label:null counts as a field and clears the label.
        self.assertEqual(self.bulk({"item_ids": [it["id"]], "label": None})[0], 200)
        bad_fields = [
            {"manual_start": "true"}, {"manual_start": 1}, {"clears_plate": "x"}, {"require_previous_success": 0},
            {"bed_levelling": "bogus"}, {"bed_levelling": [1]},
            {"nozzle_offset_cali": "maybe"}, {"preheat_override": "maybe"}, {"preheat_override": 1},
            {"preheat_chamber_target_override": -1}, {"preheat_chamber_target_override": 66},
            {"preheat_chamber_target_override": 1.5}, {"preheat_chamber_target_override": "5"},
            {"preheat_chamber_target_override": True}, {"scheduled_time": "nope"},
            {"scheduled_time": 123}, {"label": 123}, {"label": "x" * 101},
            {"printer_id": "5"}, {"printer_id": 1.5}, {"printer_id": True},
            {"cost_center_id": "x"}, {"cost_center_id": 1.5}, {"cost_center_id": True},
            {"estimated_cost": "x"}, {"estimated_cost": True}, {"estimated_cost": []},
        ]
        for fields in bad_fields:
            self.assertEqual(self.bulk({"item_ids": [it["id"]], **fields}),
                             (422, {"detail": "Invalid request"}), fields)
        # Unknown / non-bulk-schema fields are ignored even when invalid types.
        self.assertEqual(self.bulk({**base, "position": "x", "ams_mapping": "x"})[0], 200)
        # Printer lookup happens after ids/fields checks, before rows.
        self.assertEqual(self.bulk({"item_ids": [9999], "printer_id": 9999}),
                         (400, {"detail": "Printer not found"}))
        for pid in (0, -3):
            self.assertEqual(self.bulk({"item_ids": [9999], "printer_id": pid}),
                             (400, {"detail": "Printer not found"}))

    def test_apply_fields_dedupe_missing_and_non_pending(self) -> None:
        p = self.printer("P1", "X1 Carbon")
        arc = self.upload("Job", "X1 Carbon")
        a = self.item(arc["id"], printer_id=p["id"], label=" orig ")
        b = self.item(arc["id"], printer_id=p["id"])
        c = self.item(arc["id"], printer_id=p["id"])
        d = self.item(arc["id"], printer_id=p["id"])
        self.assertEqual(self.req("POST", f"/api/v1/queue/{d['id']}/cancel")[0], 200)
        payload = {
            "item_ids": [a["id"], a["id"], b["id"], c["id"], d["id"], 99999],
            "require_previous_success": True, "auto_off_after": True, "manual_start": True,
            "bed_levelling": "true", "flow_cali": 0, "vibration_cali": False, "layer_inspect": True,
            "timelapse": True, "use_ams": False, "nozzle_offset_cali": True, "confirm_outcome": True,
            "clears_plate": True, "preheat_override": "on", "preheat_chamber_target_override": 55,
            "gcode_injection": True, "scheduled_time": "2027-01-02T03:04:05Z", "label": "  Bulk label  ",
        }
        status, body = self.bulk(payload)
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"updated_count": 3, "skipped_count": 1,
                                "message": "Updated 3 items, skipped 1 non-pending/not-owned"})
        for it in (a, b, c):
            row = self.get_item(it["id"])
            self.assertEqual({k: row[k] for k in (
                "require_previous_success", "auto_off_after", "manual_start", "bed_levelling", "flow_cali",
                "vibration_cali", "layer_inspect", "timelapse", "use_ams", "nozzle_offset_cali", "confirm_outcome",
                "clears_plate", "preheat_override", "preheat_chamber_target_override", "gcode_injection",
                "scheduled_time", "label")}, {
                "require_previous_success": True, "auto_off_after": True, "manual_start": True,
                "bed_levelling": "on", "flow_cali": "off", "vibration_cali": False, "layer_inspect": True,
                "timelapse": True, "use_ams": False, "nozzle_offset_cali": "on", "confirm_outcome": True,
                "clears_plate": True, "preheat_override": "on", "preheat_chamber_target_override": 55,
                "gcode_injection": True, "scheduled_time": "2027-01-02T03:04:05Z", "label": "Bulk label",
            }, it["id"])
        self.assertEqual(self.get_item(d["id"])["require_previous_success"], False)
        # Nullable fields clear; tri-state coercion for auto/int/strings; label "" clears.
        status, body = self.bulk({"item_ids": [a["id"]], "scheduled_time": None,
                                  "preheat_chamber_target_override": None, "label": "",
                                  "bed_levelling": "auto", "flow_cali": "on", "nozzle_offset_cali": "false"})
        self.assertEqual((status, body["updated_count"]), (200, 1), body)
        row = self.get_item(a["id"])
        self.assertEqual((row["scheduled_time"], row["preheat_chamber_target_override"], row["label"],
                          row["bed_levelling"], row["flow_cali"], row["nozzle_offset_cali"]),
                         (None, None, None, "auto", "on", "off"))
        # Billing fields count as update fields and are accepted (stored null in this slice).
        status, body = self.bulk({"item_ids": [b["id"]], "cost_center_id": 5, "estimated_cost": "1.25"})
        self.assertEqual(status, 200, body)
        row = self.get_item(b["id"])
        self.assertEqual((row["cost_center_id"], row["estimated_cost"]), (None, None))
        # Only nonexistent ids: no rows -> 0/0 with plain message.
        self.assertEqual(self.bulk({"item_ids": [9999], "label": "x"}),
                         (200, {"updated_count": 0, "skipped_count": 0, "message": "Updated 0 items"}))

    def test_printer_rebind_mismatch_clear_and_same_printer(self) -> None:
        p1 = self.printer("X1", "X1 Carbon")
        p2 = self.printer("A1", "A1 Mini")
        arc_x1 = self.upload("X1 Job", "X1 Carbon")
        arc_plain = self.upload("Plain Job")
        # A: X1-sliced on P1 -> moving to P2 (A1 Mini) mismatches, stays untouched.
        a = self.item(arc_x1["id"], printer_id=p1["id"], target_location="Shelf", ams_mapping=[0],
                      skip_filament_check=True)
        # B: model-targeted plain job (no printer) -> rebinding to P2 clears target fields/ams.
        b = self.item(arc_plain["id"], target_model="X1 Carbon", target_location="L2", ams_mapping=[1],
                      skip_filament_check=True)
        # C: plain job on P1 -> rebinds to P2, clears resolved values.
        c = self.item(arc_plain["id"], printer_id=p1["id"], target_location="L3", ams_mapping=[0],
                      skip_filament_check=True)
        # D: cancelled X1 job -> skipped, not mismatched.
        d = self.item(arc_x1["id"], printer_id=p1["id"])
        self.assertEqual(self.req("POST", f"/api/v1/queue/{d['id']}/cancel")[0], 200)
        status, body = self.bulk({"item_ids": [a["id"], b["id"], c["id"], d["id"]], "printer_id": p2["id"],
                                  "label": "Moved"})
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"updated_count": 2, "skipped_count": 2,
                                "message": "Updated 2 items, skipped 1 non-pending/not-owned, skipped 1 sliced "
                                           "for a model A1 Mini can't run"})
        ra, rb, rc, rd = (self.get_item(x["id"]) for x in (a, b, c, d))
        self.assertEqual((ra["printer_id"], ra["label"], ra["target_location"], ra["ams_mapping"],
                          ra["skip_filament_check"]), (p1["id"], a["label"], "Shelf", [0], True))
        for row, old in ((rb, b), (rc, c)):
            self.assertEqual((row["printer_id"], row["target_model"], row["target_location"], row["ams_mapping"],
                              row["skip_filament_check"], row["label"]),
                             (p2["id"], None, None, None, False, "Moved"), old["id"])
        self.assertEqual((rd["printer_id"], rd["status"]), (p1["id"], "cancelled"))

        # Same printer_id is not a rebind: no mismatch even if sliced for another
        # model, and resolved values stay; label still updates.
        odd = self.item(arc_x1["id"], printer_id=p1["id"], target_location="L4", ams_mapping=[0],
                        skip_filament_check=True)
        con = sim.db_connect()
        try:
            con.execute("UPDATE print_queue SET printer_id = ? WHERE id = ?", (p2["id"], odd["id"]))
            con.commit()
        finally:
            con.close()
        status, body = self.bulk({"item_ids": [odd["id"]], "printer_id": p2["id"], "label": "Same"})
        self.assertEqual((status, body["updated_count"], body["skipped_count"]), (200, 1, 0), body)
        ro = self.get_item(odd["id"])
        self.assertEqual((ro["printer_id"], ro["target_location"], ro["ams_mapping"], ro["skip_filament_check"],
                          ro["label"]), (p2["id"], "L4", [0], True, "Same"))

        # Explicit printer_id null clears the printer and printer-resolved values
        # when the item had a printer; a model-targeted item without printer keeps
        # its target_model (not a rebind).
        status, body = self.bulk({"item_ids": [rc["id"], rb["id"]], "printer_id": None})
        self.assertEqual((status, body["updated_count"], body["skipped_count"]), (200, 2, 0), body)
        rc2, rb2 = self.get_item(c["id"]), self.get_item(b["id"])
        self.assertEqual((rc2["printer_id"], rc2["target_model"], rc2["target_location"], rc2["ams_mapping"]), 
                         (None, None, None, None))
        self.assertEqual((rb2["printer_id"], rb2["target_model"], rb2["target_location"]), (None, None, None))
        # Model-targeted item with target_model and no printer: explicit null keeps target_model.
        mt = self.item(arc_plain["id"], target_model="X1 Carbon")
        status, body = self.bulk({"item_ids": [mt["id"]], "printer_id": None, "label": "Keep model"})
        self.assertEqual((status, body["updated_count"]), (200, 1), body)
        rmt = self.get_item(mt["id"])
        self.assertEqual((rmt["printer_id"], rmt["target_model"], rmt["label"]), (None, "X1 Carbon", "Keep model"))

    def test_auth_ownership_review_clear_plate_and_api_keys(self) -> None:
        admin = self.enable_auth()
        bob = self.make_user("bob", ["queue:create", "queue:update_own", "queue:read_own", "archives:read_all",
                                     "archives:reprint_all"], "192.168.88.61")
        editor = self.make_user("editor", ["queue:create", "queue:update_all", "queue:read_all",
                                           "printers:clear_plate", "archives:read_all",
                                           "archives:reprint_all"], "192.168.88.62")
        editor_noclear = self.make_user("editor2", ["queue:create", "queue:update_all", "queue:read_all",
                                                    "queue:start_unreviewed", "archives:read_all",
                                                    "archives:reprint_all"], "192.168.88.63")
        bob_start = self.make_user("bobstart", ["queue:create", "queue:update_own", "queue:read_own",
                                                "queue:start_unreviewed", "archives:read_all",
                                                "archives:reprint_all"], "192.168.88.64")
        clerk = self.make_user("clerk", ["queue:read_own"], "192.168.88.65")
        p = self.printer("P1", "X1 Carbon")
        arc = self.upload("Job", "X1 Carbon", token=admin)

        # Anonymous 401, clerk without update permission 403.
        self.assertEqual(self.bulk({"item_ids": [1], "label": "x"}), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.bulk({"item_ids": [1], "label": "x"}, token=clerk),
                         (403, {"detail": "Missing permission: queue:update_own or queue:update_all"}))

        # Bob (own-only) updates own item; editor's item is skipped; cancelled own skipped.
        mine = self.item(arc["id"], token=bob, printer_id=p["id"])
        theirs = self.item(arc["id"], token=editor, printer_id=p["id"])
        cancelled = self.item(arc["id"], token=bob, printer_id=p["id"])
        self.assertEqual(self.req("POST", f"/api/v1/queue/{cancelled['id']}/cancel", token=bob)[0], 200)
        status, body = self.bulk({"item_ids": [mine["id"], theirs["id"], cancelled["id"]], "label": "Bob"},
                                 token=bob)
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"updated_count": 1, "skipped_count": 2,
                                "message": "Updated 1 items, skipped 2 non-pending/not-owned"})
        self.assertEqual(self.get_item(mine["id"], token=bob)["label"], "Bob")
        self.assertEqual(self.get_item(theirs["id"], token=editor)["label"], None)

        # Review gate: bob lacks queue:start_unreviewed -> manual_start true->false skipped;
        # bobstart (has start_unreviewed) updates his own manual_start job.
        admin_item = self.item(arc["id"], token=editor, printer_id=p["id"])
        self.assertEqual(self.bulk({"item_ids": [admin_item["id"]], "manual_start": True}, token=editor)[0], 200)
        status, body = self.bulk({"item_ids": [admin_item["id"]], "manual_start": False}, token=bob)
        self.assertEqual((status, body["updated_count"], body["skipped_count"]), (200, 0, 1), body)
        self.assertEqual(self.get_item(admin_item["id"], token=editor)["manual_start"], True)
        bs_item = self.item(arc["id"], token=bob_start, printer_id=p["id"])
        self.assertEqual(self.bulk({"item_ids": [bs_item["id"]], "manual_start": True}, token=bob_start)[0], 200)
        status, body = self.bulk({"item_ids": [bs_item["id"]], "manual_start": False}, token=bob_start)
        self.assertEqual((status, body["updated_count"], body["skipped_count"]), (200, 1, 0), body)
        self.assertEqual(self.get_item(bs_item["id"], token=bob_start)["manual_start"], False)
        # manual_start already false + manual_start false needs no start permission.
        self.assertEqual(self.bulk({"item_ids": [mine["id"]], "manual_start": False}, token=editor)[0], 200)
        self.assertEqual(self.get_item(mine["id"], token=bob)["manual_start"], False)
        self.assertEqual(self.bulk({"item_ids": [mine["id"]], "manual_start": False}, token=bob)[1]["updated_count"], 1)

        # clears_plate pre-check: editor lacks printers:clear_plate -> 403 before any
        # change; rows already clears_plate true are a no-op (allowed); a row that is
        # ineligible (other owner for own-only) is ignored by the pre-check.
        before = self.get_item(theirs["id"], token=editor)["label"]
        status, body = self.bulk({"item_ids": [theirs["id"]], "clears_plate": True, "label": "Nope"},
                                 token=editor_noclear)
        self.assertEqual((status, body), (403, {"detail": "Setting clears_plate requires printers:clear_plate"}))
        self.assertEqual(self.get_item(theirs["id"], token=editor)["label"], before)
        # Own-only caller targeting someone else's false row: precheck ignores it -> skip in loop.
        status, body = self.bulk({"item_ids": [theirs["id"]], "clears_plate": True}, token=bob)
        self.assertEqual((status, body["updated_count"], body["skipped_count"]), (200, 0, 1), body)
        self.assertEqual(self.bulk({"item_ids": [theirs["id"]], "clears_plate": True, "label": "Clear"},
                                   token=editor)[1]["updated_count"], 1)
        self.assertEqual(self.get_item(theirs["id"], token=editor)["clears_plate"], True)
        # Already true -> switching-on check is false -> editor2 without clear_plate allowed.
        status, body = self.bulk({"item_ids": [theirs["id"]], "clears_plate": True, "label": "Noop"}, token=editor_noclear)
        self.assertEqual((status, body["updated_count"]), (200, 1), body)

        # API keys: scope can_queue maps queue:update; key without it fails the gate.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "qbulk-ok", "can_queue": True,
                                                            "can_read_status": True})
        self.assertEqual(status, 201)
        status, key_no = sim.api_keys_create(admin_caller, {"name": "qbulk-no", "can_queue": False,
                                                            "can_read_status": True})
        self.assertEqual(status, 201)
        status, body = self.bulk({"item_ids": [theirs["id"]], "label": "Key"}, api_key=key_ok["key"])
        self.assertEqual((status, body["updated_count"]), (200, 1), body)
        self.assertEqual(self.get_item(theirs["id"], token=editor)["label"], "Key")
        self.assertEqual(self.bulk({"item_ids": [theirs["id"]], "label": "No"}, api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: queue:update_own or queue:update_all"}))
        # Auth disabled reopens anonymous bulk updates.
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        status, body = self.bulk({"item_ids": [theirs["id"]], "label": "Anon"})
        self.assertEqual((status, body["updated_count"]), (200, 1), body)
        self.assertEqual(self.get_item(theirs["id"])["label"], "Anon")

    def test_sd_missing(self) -> None:
        p = self.printer("P1", "X1 Carbon")
        arc = self.upload("Job", "X1 Carbon")
        it = self.item(arc["id"], printer_id=p["id"])
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.bulk({"item_ids": [it["id"]], "label": "x"}),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        # Direct queue service also refuses storage, while pure body validation
        # still answers before touching the database.
        self.assertEqual(sim.queue_bulk_update({"item_ids": [it["id"]], "label": "x"}, None, True),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.queue_bulk_update({"item_ids": [it["id"]]}, None, True),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
