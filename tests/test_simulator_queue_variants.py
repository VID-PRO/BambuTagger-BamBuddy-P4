"""Tests for cross-model queue variants (schema v22 print_queue_variants):
queue create `variants` validation/resolution, mirrored first target model,
per-item variant rows (also for quantity >1), response summaries, filament
requirements/time estimates and library-read ownership gate."""
from __future__ import annotations
import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class QueueVariantsTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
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
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = None,
            raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode()
            headers["Content-Type"] = "application/json"
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, body, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode())
        return status, data

    def make_printer(self, name: str, serial: str, model: str, active: int = 1) -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial,
                                        "ip_address": "192.168.88.101", "access_code": "12345678",
                                        "model": model})
        self.assertEqual(st, 200, body)
        if not active:
            con = sim.db_connect()
            try:
                con.execute("UPDATE printers SET is_active = 0 WHERE id = ?", (body["id"],))
                con.commit()
            finally:
                con.close()
        return int(body["id"])

    def upload_lib(self, title: str, printer_model: str | None, token: str | None = None,
                   filaments: list[tuple[str, str, str]] | None = None) -> dict:
        body, ctype = multipart("v.3mf", make_3mf(title, printer_model=printer_model,
                                                  filaments=filaments))
        headers = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        import http.client
        conn = http.client.HTTPConnection("127.0.0.1", self.http.port, timeout=20)
        try:
            conn.request("POST", "/api/v1/library/files", body=body, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            self.assertEqual(resp.status, 200, data)
            return json.loads(data.decode())
        finally:
            conn.close()

    def test_variant_resolution_responses_and_errors(self) -> None:
        self.make_printer("X1C", "VS01", "X1C")
        self.make_printer("P1S", "VS02", "P1S")
        f1 = self.upload_lib("Variant One", "X1C", filaments=[("PLA", "#FF0000", "10")])
        f2 = self.upload_lib("Variant Two", "P1S", filaments=[("PETG", "#00FF00", "12")])
        f3 = self.upload_lib("Legacy No Model", None)
        f1b = self.upload_lib("Variant X1C Twin", "X1C")
        f_h2d = self.upload_lib("H2D Only One", "H2D")
        f_a1 = self.upload_lib("A1 Only Two", "A1")
        # Successful cross-model job: two active models, one explicitly-targeted legacy.
        st, item = self.req("POST", "/api/v1/queue", payload={"variants": [
            {"library_file_id": f1["id"]},
            {"library_file_id": f2["id"], "plate_id": 1, "ams_mapping": [1, 2],
             "filament_overrides": [{"slot_id": 1, "type": "ABS"}]},
            {"library_file_id": f3["id"], "target_model": "A1"},
        ]})
        self.assertEqual(st, 200, item)
        self.assertEqual((item["printer_id"], item["archive_id"], item["library_file_id"],
                          item["target_model"], item["print_time_seconds"]),
                         (None, None, None, "X1C", 1800))
        self.assertEqual([(v["library_file_id"], v["filename"], v["target_model"], v["position"],
                           v["clears_plate"], v["required_filament_types"], v["filament_overrides"],
                           v["plate_id"]) for v in item["variants"]],
                         [(f1["id"], f1["filename"], "X1C", 0, False, ["PLA"], None, None),
                          (f2["id"], f2["filename"], "P1S", 1, False, ["ABS"],
                           [{"slot_id": 1, "type": "ABS"}], 1),
                          (f3["id"], f3["filename"], "A1", 2, False, ["PETG", "PLA"], None, None)])
        st, got = self.req("GET", f"/api/v1/queue/{item['id']}")
        self.assertEqual(st, 200)
        self.assertEqual(got["variants"], item["variants"])
        listing = self.req("GET", "/api/v1/queue")[1]
        self.assertEqual(listing[0]["variants"], item["variants"])
        # Duplicate clones the queue row and every candidate row with fresh positions.
        st, dup = self.req("POST", "/api/v1/queue/duplicate", payload={"item_ids": [item["id"]]})
        self.assertEqual(st, 200)
        self.assertEqual((len(dup["created_ids"]), dup["skipped_count"]), (1, 0))
        st, clone = self.req("GET", f"/api/v1/queue/{dup['created_ids'][0]}")
        self.assertEqual(st, 200)
        self.assertEqual((clone["variants"], clone["target_model"], clone["print_time_seconds"],
                          clone["status"], clone["printer_id"]),
                         (item["variants"], "X1C", 1800, "pending", None))
        self.assertEqual(self.req("GET", f"/api/v1/queue/{item['id']}")[1]["variants"], item["variants"])
        # Quantity >1 creates independent variant rows per item and an auto batch named after file 1.
        st, multi = self.req("POST", "/api/v1/queue", payload={
            "variants": [{"library_file_id": f1["id"]}, {"library_file_id": f2["id"]}], "quantity": 2})
        self.assertEqual(st, 200, multi)
        self.assertIsNotNone(multi["batch_id"])
        batch = self.req("GET", f"/api/v1/queue/batches/{multi['batch_id']}")[1]
        self.assertEqual((batch["name"], batch["quantity"], batch["pending_count"]),
                         ("v \u00d72", 2, 2))
        rows = self.req("GET", "/api/v1/queue")[1]
        variant_items = [r for r in rows if r["batch_id"] == multi["batch_id"]]
        self.assertEqual(len(variant_items), 2)
        for row in variant_items:
            self.assertEqual(len(row["variants"]), 2)
            self.assertEqual((row["target_model"], row["print_time_seconds"]), ("X1C", 1800))
        # Validation errors.
        def create(payload):
            return self.req("POST", "/api/v1/queue", payload=payload)
        up = "\u2014"
        self.assertEqual(create({"variants": "x"}), (422, {"detail": "Invalid request"}))
        self.assertEqual(create({"variants": [{}]}), (422, {"detail": "Invalid request"}))
        self.assertEqual(create({"variants": [{"library_file_id": True}]}),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"], "ams_mapping": ["x"]}]}),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"]}], "printer_id": 1}),
                         (400, {"detail": f"Cannot specify both printer_id and variants {up} pick a printer or "
                                          "offer alternatives"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"]}], "library_file_id": f1["id"]}),
                         (400, {"detail": f"Cannot combine variants with archive_id or library_file_id {up} the "
                                          "variants are the files"}))
        self.assertEqual(create({"variants": []}),
                         (400, {"detail": "Either archive_id or library_file_id must be provided"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"]},
                                              {"library_file_id": f1["id"]}]}),
                         (400, {"detail": "The same file cannot be listed twice as a variant"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"]},
                                              {"library_file_id": 9999}]}),
                         (404, {"detail": "Library file not found: 9999"}))
        self.assertEqual(create({"variants": [{"library_file_id": f3["id"]}]}),
                         (400, {"detail": f"{f3['filename']} does not say which printer it was sliced for "
                                          f"{up} set its target model explicitly"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"]},
                                              {"library_file_id": f1b["id"]}]}),
                         (400, {"detail": f"{f1b['filename']} and {f1['filename']} are both for X1C {up} "
                                          "variants must target different printers"}))
        self.assertEqual(create({"variants": [{"library_file_id": f1["id"], "target_model": "A1"}]}),
                         (400, {"detail": f"{f1['filename']} was sliced for X1C and cannot be dispatched to A1 "
                                          "printers"}))
        self.assertEqual(create({"variants": [{"library_file_id": f_h2d["id"]},
                                              {"library_file_id": f_a1["id"]}]}),
                         (400, {"detail": "No active printers for any of: h2d, a1"}))

    def test_variant_library_read_ownership(self) -> None:
        self.make_printer("X1C", "VS11", "X1C")
        self.make_printer("P1S", "VS12", "P1S")
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        st, login, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(st, 200)
        admin = login["access_token"]
        f_admin = self.upload_lib("Admin Slice", "X1C", admin)
        st, g = sim.groups_create({"name": "g-bob", "permissions": ["queue:create", "queue:read_own",
                                                                   "library:upload", "library:read_own"]})
        self.assertEqual(st, 201)
        st, _ = sim.users_create({"username": "bob", "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201)
        st, login, _ = sim.auth_login({"username": "bob", "password": USER_PASSWORD}, "192.168.88.61")
        self.assertEqual(st, 200)
        bob = login["access_token"]
        f_bob = self.upload_lib("Bob Slice", "P1S", bob)
        self.assertEqual(self.req("POST", "/api/v1/queue", token=bob, payload={"variants": [
            {"library_file_id": f_admin["id"]}]}),
            (404, {"detail": f"Library file not found: {f_admin['id']}"}))
        st, ok = self.req("POST", "/api/v1/queue", token=bob, payload={"variants": [
            {"library_file_id": f_bob["id"]}, {"library_file_id": f_admin["id"]}]})
        self.assertEqual(st, 404)
        st, ok = self.req("POST", "/api/v1/queue", token=admin, payload={"variants": [
            {"library_file_id": f_bob["id"]}, {"library_file_id": f_admin["id"]}]})
        self.assertEqual((st, ok["target_model"], len(ok["variants"])), (200, "P1S", 2))
        self.assertEqual([v["library_file_id"] for v in ok["variants"]], [f_bob["id"], f_admin["id"]])
        # Duplicate checks every candidate library file and clones variants.
        st, bob_own = self.req("POST", "/api/v1/queue", token=bob, payload={"variants": [
            {"library_file_id": f_bob["id"]}]})
        self.assertEqual(st, 200)
        st, bob_dup = self.req("POST", "/api/v1/queue/duplicate", token=bob,
                               payload={"item_ids": [bob_own["id"]]})
        self.assertEqual(st, 200)
        self.assertEqual((len(bob_dup["created_ids"]), bob_dup["skipped_count"]), (1, 0))
        st, bob_clone = self.req("GET", f"/api/v1/queue/{bob_dup['created_ids'][0]}", token=bob)
        self.assertEqual([v["library_file_id"] for v in bob_clone["variants"]], [f_bob["id"]])
        # Admin's variant item includes admin's file Bob may not read -> skipped.
        st, bob_skip = self.req("POST", "/api/v1/queue/duplicate", token=bob,
                                payload={"item_ids": [ok["id"]]})
        self.assertEqual((st, bob_skip), (200, {"created_ids": [], "skipped_count": 1}))


if __name__ == "__main__":
    unittest.main()
