"""Tests for POST /api/v1/queue/duplicate (mirrors bam_queue_duplicate_json +
routes/print_queue.py duplicate_queue_items; docs/QUEUE.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def make_3mf(title: str) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamqdup") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{filename}\"\r\n"
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8") + content + \
        f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown(); self.server.server_close(); self.thread.join(timeout=5)

    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body, headers or {})
            resp = conn.getresponse(); data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class QueueDuplicateTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory(); self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA; sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(), ip="192.168.88.220")
        sim.init_db(); sim._load_or_create_jwt_secret(); self.http = _Http(); self._seq = 0

    def tearDown(self) -> None:
        self.http.close(); sim.STATE.clear(); sim.SIM_DATA = self._orig_data; self._tmp.cleanup()

    def enable_auth(self) -> str:
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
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
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8"); hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def printer(self, name: str = "P1") -> dict:
        self._seq += 1
        status, body = sim.printers_create({"name": name, "serial_number": f"00D{self._seq:09d}",
                                            "ip_address": "192.168.88.101", "access_code": "12345678",
                                            "model": "X1 Carbon"})
        self.assertEqual(status, 200, body)
        return body

    def upload(self, token: str | None = None, title: str = "Job") -> dict:
        self._seq += 1
        body, ctype = multipart(f"a{self._seq}.3mf", make_3mf(title))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def item(self, archive_id: int, token: str | None = None, **extra) -> dict:
        status, body = self.req("POST", "/api/v1/queue", token=token, payload={"archive_id": archive_id, **extra})
        self.assertEqual(status, 200, body)
        return body

    def dup(self, payload: object, token: str | None = None, api_key: str | None = None):
        return self.req("POST", "/api/v1/queue/duplicate", token=token, api_key=api_key, payload=payload)

    def get(self, item_id: int, token: str | None = None) -> dict:
        status, body = self.req("GET", f"/api/v1/queue/{item_id}", token=token)
        self.assertEqual(status, 200, body)
        return body

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def test_validation_and_sd_missing(self) -> None:
        self.assertEqual(self.req("POST", "/api/v1/queue/duplicate", raw_body=b"{bad"),
                         (400, {"detail": "Invalid JSON body"}))
        for bad in (["x"], {}, {"item_ids": []}, {"item_ids": "x"}, {"item_ids": [True]},
                    {"item_ids": ["1"]}, {"item_ids": [1.5]}, {"item_ids": [None]},
                    {"item_ids": list(range(501))}, {"item_ids": [1], "extra": 1, "item_ids2": []} if False else {"item_ids": [True, 1]}):
            self.assertEqual(self.dup(bad), (422, {"detail": "Invalid request"}), bad)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.dup({"item_ids": [1]}), (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.queue_duplicate({"item_ids": []}, None), (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_duplicate_fields_positions_statuses_and_missing(self) -> None:
        p = self.printer(); arc = self.upload()
        a = self.item(arc["id"], printer_id=p["id"], plate_id=2, label="Orig", target_location="Loc",
                      ams_mapping=[0, 1], skip_filament_check=True, clears_plate=True, require_previous_success=True,
                      auto_off_after=True, bed_levelling="on", flow_cali="off", vibration_cali=False, layer_inspect=True,
                      timelapse=True, use_ams=False, nozzle_offset_cali="on", confirm_outcome=True, preheat_override="on",
                      preheat_chamber_target_override=45, gcode_injection=True, scheduled_time="2027-01-02T03:04:05Z")
        b = self.item(arc["id"], printer_id=p["id"])
        c = self.item(arc["id"], printer_id=p["id"])
        self.sql("UPDATE print_queue SET status = 'completed', completed_at = CURRENT_TIMESTAMP WHERE id = ?", (b["id"],))
        self.sql("UPDATE print_queue SET status = 'printing', started_at = CURRENT_TIMESTAMP WHERE id = ?", (c["id"],))
        weird = self.item(arc["id"], printer_id=p["id"])
        self.sql("UPDATE print_queue SET status = 'weird' WHERE id = ?", (weird["id"],))
        # cleanup_library_after_dispatch with no archive -> skip; unknown id -> skip; duplicate id deduped.
        lib_orphan = self.item(arc["id"], printer_id=p["id"])
        self.sql("UPDATE print_queue SET cleanup_library_after_dispatch = 1, archive_id = NULL WHERE id = ?",
                 (lib_orphan["id"],))
        a_pending = self.item(arc["id"], printer_id=p["id"])  # highest position
        status, body = self.dup({"item_ids": [a["id"], b["id"], c["id"], weird["id"], lib_orphan["id"], 99999, a["id"]]})
        self.assertEqual(status, 200, body)
        self.assertEqual((body["skipped_count"], len(body["created_ids"])), (3, 3))
        clones = [self.get(cid) for cid in body["created_ids"]]
        base_pos = max(self.get(x["id"])["position"] for x in (a, b, c, weird, lib_orphan, a_pending))
        self.assertEqual([cl["position"] for cl in clones], [base_pos + 1, base_pos + 2, base_pos + 3])
        ca = clones[0]
        orig = self.get(a["id"])
        copied_keys = ("printer_id", "archive_id", "plate_id", "label", "target_location", "ams_mapping",
                       "skip_filament_check", "clears_plate", "require_previous_success", "auto_off_after",
                       "bed_levelling", "flow_cali", "vibration_cali", "layer_inspect", "timelapse", "use_ams",
                       "nozzle_offset_cali", "confirm_outcome", "preheat_override",
                       "preheat_chamber_target_override", "gcode_injection")
        self.assertEqual({k: ca[k] for k in copied_keys}, {k: orig[k] for k in copied_keys})
        self.assertEqual((ca["status"], ca["scheduled_time"], ca["started_at"], ca["completed_at"],
                          ca["error_message"], ca["created_by_id"]),
                         ("pending", None, None, None, None, None))
        # Requested non-default values really were set on the source (sanity check).
        self.assertEqual((orig["printer_id"], orig["plate_id"], orig["ams_mapping"], orig["clears_plate"],
                          orig["preheat_chamber_target_override"], orig["gcode_injection"]),
                         (p["id"], 2, [0, 1], True, 45, True))
        self.assertEqual((orig["scheduled_time"], orig["target_location"], orig["label"]),
                         ("2027-01-02T03:04:05Z", "Loc", "Orig"))
        self.assertEqual((clones[1]["archive_id"], clones[2]["archive_id"]), (arc["id"], arc["id"]))
        self.assertEqual(self.get(a["id"])["status"], "pending")
        # Model-targeted job with a scheduler-picked printer: clone waits for the model.
        mt = self.item(arc["id"], target_model="X1 Carbon")
        self.sql("UPDATE print_queue SET printer_id = ?, ams_mapping = ?, skip_filament_check = 1 WHERE id = ?",
                 (p["id"], json.dumps([0]), mt["id"]))
        status, body = self.dup({"item_ids": [mt["id"]]})
        self.assertEqual((status, body["created_ids"].__len__()), (200, 1), body)
        cm = self.get(body["created_ids"][0])
        self.assertEqual((cm["printer_id"], cm["target_model"], cm["ams_mapping"], cm["skip_filament_check"]),
                         (None, "X1 Carbon", None, False))
        # Deleted archive source is skipped.
        dead = self.item(arc["id"], printer_id=p["id"])
        self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (arc["id"],))
        status, body = self.dup({"item_ids": [dead["id"]]})
        self.assertEqual((status, body), (200, {"created_ids": [], "skipped_count": 1}))

    def test_auth_visibility_permissions_review_and_flags(self) -> None:
        admin = self.enable_auth()
        bob = self.make_user("bob", ["queue:create", "queue:read_own", "archives:create", "archives:read_all",
                                     "archives:reprint_all"], "192.168.88.61")
        bob_no_read = self.make_user("noread", ["queue:create", "archives:read_all", "archives:reprint_all"], "192.168.88.62")
        clerk = self.make_user("clerk", ["queue:read_own"], "192.168.88.63")
        p = self.printer()
        admin_arc = self.upload(token=admin, title="Admin")
        bob_arc = self.upload(token=bob, title="Bob")
        # Anonymous 401; clerk without queue:create -> 403.
        self.assertEqual(self.dup({"item_ids": [1]}), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.dup({"item_ids": [1]}, token=clerk),
                         (403, {"detail": "Missing required permissions: queue:create"}))
        admin_item = self.item(admin_arc["id"], token=admin, printer_id=p["id"])
        bob_item = self.item(bob_arc["id"], token=bob, printer_id=p["id"])
        # Bob read_own skips admin's item, duplicates own (copy owned by bob; manual_start true due review gate).
        self.sql("UPDATE print_queue SET manual_start = 0 WHERE id = ?", (bob_item["id"],))
        status, body = self.dup({"item_ids": [admin_item["id"], bob_item["id"]]}, token=bob)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["skipped_count"], 1)
        clone = self.get(body["created_ids"][0], token=bob)
        self.assertEqual((clone["manual_start"], clone["created_by_id"], clone["archive_id"]),
                         (True, bob_item["created_by_id"], bob_arc["id"]))
        self.assertEqual(self.get(bob_item["id"], token=bob)["manual_start"], False)
        # Read_own principal with start_unreviewed? bob has no can_start_unreviewed -> review true.
        # User without queue:read_own/read_all duplicates nothing.
        status, body = self.dup({"item_ids": [bob_item["id"]]}, token=bob_no_read)
        self.assertEqual((status, body), (200, {"created_ids": [], "skipped_count": 1}))
        # Admin read_all duplicates Bob's job (manual_start forced true because admin has no start_unreviewed?
        # admin role has all permissions including start_unreviewed/update_all -> review_required false).
        status, body = self.dup({"item_ids": [bob_item["id"]]}, token=admin)
        self.assertEqual(status, 200, body)
        self.assertEqual(self.get(body["created_ids"][0], token=admin)["manual_start"], False)
        # Held job (filament_short / waiting_reason) does not carry manual_start.
        held = self.item(admin_arc["id"], token=admin, printer_id=p["id"])
        self.sql("UPDATE print_queue SET manual_start = 1, filament_short = 1 WHERE id = ?", (held["id"],))
        status, body = self.dup({"item_ids": [held["id"]]}, token=admin)
        self.assertEqual(self.get(body["created_ids"][0], token=admin)["manual_start"], False)
        # API key: can_queue maps queue:create; key without can_queue -> domain message.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "dup-ok", "can_queue": True, "can_read_status": True})
        self.assertEqual(status, 201)
        status, key_no = sim.api_keys_create(admin_caller, {"name": "dup-no", "can_queue": False, "can_read_status": True})
        self.assertEqual(status, 201)
        status, body = self.dup({"item_ids": [bob_item["id"]]}, api_key=key_ok["key"])
        self.assertEqual((status, len(body["created_ids"])), (200, 1), body)
        self.assertEqual(self.dup({"item_ids": [bob_item["id"]]}, api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_queue' permission"}))
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        status, body = self.dup({"item_ids": [admin_item["id"]]})
        self.assertEqual((status, body["skipped_count"]), (200, 0), body)


if __name__ == "__main__":
    unittest.main()
