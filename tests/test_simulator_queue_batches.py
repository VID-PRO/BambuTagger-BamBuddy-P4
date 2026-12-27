"""Tests for print batch endpoints (schema v21 print_batches /
print_batch_plates): create/update/list/get/delete/ungroup/dispatch, progress,
plate targets, external link uniqueness, source and ownership gates and queue
batch binding / quantity auto-batching."""
from __future__ import annotations
import http.client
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
from test_simulator_archives import _Http, multipart  # noqa: E402
from test_simulator_queue import make_3mf  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class QueueBatchesTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            payload: object = None, raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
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

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("b.3mf", make_3mf(title))
        headers = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        conn = http.client.HTTPConnection("127.0.0.1", self.http.port, timeout=20)
        try:
            conn.request("POST", "/api/v1/archives/upload", body=body, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            self.assertEqual(resp.status, 200, data)
            return json.loads(data.decode())
        finally:
            conn.close()

    def make_printer(self, name: str, serial: str, model: str = "X1C") -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial,
                                        "ip_address": "192.168.88.101", "access_code": "12345678",
                                        "model": model})
        self.assertEqual(st, 200, body)
        return int(body["id"])

    def create_queue(self, payload: dict, token: str | None = None, api_key: str | None = None):
        return self.req("POST", "/api/v1/queue", token=token, api_key=api_key, payload=payload)

    def test_batch_crud_progress_dispatch_ungroup_and_auto_batch(self) -> None:
        aid = self.upload("Batch Job")["id"]
        p1 = self.make_printer("Printer One", "BS01")
        st, q1 = self.create_queue({"archive_id": aid, "printer_id": p1, "plate_id": 1,
                                    "ams_mapping": [1, 2], "skip_filament_check": True, "label": "order-1"})
        self.assertEqual(st, 200, q1)
        q1 = q1
        st, q2 = self.create_queue({"archive_id": aid, "printer_id": p1, "plate_id": 1,
                                    "ams_mapping": [1, 2], "skip_filament_check": True, "label": "order-2"})
        self.assertEqual(st, 200, q2)
        st, q3 = self.create_queue({"archive_id": aid, "target_model": "X1C", "plate_id": 2,
                                    "manual_start": True})
        self.assertEqual(st, 200, q3)
        # Empty batch: GET works, list omits it; defaults complete.
        st, empty = self.req("POST", "/api/v1/queue/batches", payload={"name": "  Empty Order  "})
        self.assertEqual(st, 200, empty)
        self.assertEqual(empty["name"], "Empty Order")
        self.assertEqual((empty["quantity"], empty["status"], empty["archive_id"], empty["library_file_id"],
                          empty["created_by_id"], empty["created_by_username"], empty["has_targets"],
                          empty["target_count"], empty["remaining_count"], empty["dispatchable_count"],
                          empty["actual_cost"], empty["estimated_remaining_cost"], empty["filament_used_grams"],
                          empty["print_time_seconds"], empty["plates"], empty["completed_at"]),
                         (1, "active", None, None, None, None, False, 0, 0, 0, None, None, None, 0, [], None))
        self.assertRegex(empty["created_at"], r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
        self.assertEqual(self.req("GET", "/api/v1/queue/batches")[1], [])
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{empty['id']}"), (200, empty))
        # Create validation.
        for payload, expected in (
            ({}, (422, {"detail": "Invalid request"})),
            ({"name": 5}, (422, {"detail": "Invalid request"})),
            ({"name": "   "}, (400, {"detail": "Batch name is required"})),
            ({"name": "x", "plates": []}, (400, {"detail": "plates must contain at least one plate"})),
            ({"name": "x", "plates": [{"plate_id": 1, "quantity_target": 0}]},
             (400, {"detail": "Order must request at least one print"})),
            ({"name": "x", "plates": [{"plate_id": 1}, {"plate_id": 1}]},
             (400, {"detail": "Duplicate plate in order: 1"})),
            ({"name": "x", "plates": [{}, {"plate_id": None}]},
             (400, {"detail": "Duplicate plate in order: whole file"})),
            ({"name": "x", "plates": [{"quantity_target": 1000}]}, (422, {"detail": "Invalid request"})),
            ({"name": "x", "plates": [{"plate_id": True}]}, (422, {"detail": "Invalid request"})),
            ({"name": "x", "project_id": 5}, (404, {"detail": "Project not found"})),
            ({"name": "x", "archive_id": 9999}, (404, {"detail": "Archive not found"})),
            ({"name": "x", "library_file_id": 9999}, (404, {"detail": "Library file not found"})),
            ({"name": "x", "external_source": "shop"}, (422, {"detail": "Invalid request"})),
            ({"name": "x", "external_source": "Bad Source", "external_ref": "r"},
             (422, {"detail": "Invalid request"})),
            ({"name": "x", "external_source": "shop", "external_ref": "r" * 256},
             (422, {"detail": "Invalid request"})),
            ({"name": "x", "item_ids": [True]}, (422, {"detail": "Invalid request"})),
            ({"name": "x", "due_date": "bad"}, (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req("POST", "/api/v1/queue/batches", payload=payload), expected, payload)
        st, ext = self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Ext", "external_source": "shop", "external_ref": "order-123", "notes": "hello",
            "due_date": "2026-05-01T12:00:00", "plates": [{"plate_id": 1, "quantity_target": 1}]})
        self.assertEqual(st, 200, ext)
        self.assertEqual((ext["external_source"], ext["external_ref"], ext["notes"], ext["due_date"]),
                         ("shop", "order-123", "hello", "2026-05-01T12:00:00Z"))
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Ext2", "external_source": "shop", "external_ref": "order-123"}),
            (409, {"detail": "A batch for this external_source and external_ref already exists"}))
        # Grouped batch with plate targets and existing pending items.
        st, batch = self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Order B", "archive_id": aid, "item_ids": [q1["id"], q2["id"], q3["id"], 9999],
            "plates": [{"plate_id": 1, "plate_name": "Plate One", "quantity_target": 3, "sort_order": 0},
                       {"plate_id": 2, "quantity_target": 1, "sort_order": 1}]})
        self.assertEqual(st, 200, batch)
        bid = batch["id"]
        self.assertEqual((batch["quantity"], batch["archive_id"], batch["has_targets"], batch["target_count"],
                          batch["remaining_count"], batch["dispatchable_count"], batch["pending_count"],
                          batch["print_time_seconds"]),
                         (3, aid, True, 4, 1, 1, 3, 3 * 3600))
        self.assertEqual([(p["plate_id"], p["plate_name"], p["quantity_target"], p["dispatched"],
                           p["remaining"], p["pending_count"], p["can_dispatch"], p["print_time_seconds"])
                          for p in batch["plates"]],
                         [(1, "Plate One", 3, 2, 1, 2, True, 2 * 3600),
                          (2, None, 1, 1, 0, 1, False, 3600)])
        # Existing queue responses now carry batch_id/batch_name.
        st, item = self.req("GET", f"/api/v1/queue/{q1['id']}")
        self.assertEqual((st, item["batch_id"], item["batch_name"]), (200, bid, "Order B"))
        # List includes targeted empty order and grouped order, newest first.
        listing = self.req("GET", "/api/v1/queue/batches")[1]
        self.assertEqual({b["id"] for b in listing}, {ext["id"], bid})
        self.assertEqual([b["id"] for b in self.req("GET", "/api/v1/queue/batches?external_source=shop")[1]],
                         [ext["id"]])
        self.assertEqual([b["id"] for b in self.req(
            "GET", "/api/v1/queue/batches?external_source=shop&external_ref=order-123")[1]], [ext["id"]])
        self.assertEqual(self.req("GET", "/api/v1/queue/batches?external_source=shop&external_ref=no")[1], [])
        self.assertEqual({b["id"] for b in self.req("GET", "/api/v1/queue/batches?status=active")[1]},
                         {ext["id"], bid})
        # Dispatch batch B: plate 1 owes one run, cloned from newest plate-1 item (q2).
        st, dispatched = self.req("POST", f"/api/v1/queue/batches/{bid}/dispatch", payload={})
        self.assertEqual(st, 200, dispatched)
        self.assertEqual((dispatched["remaining_count"], dispatched["dispatchable_count"],
                          dispatched["status"]), (0, 0, "active"))
        clone_rows = self.sql("SELECT * FROM print_queue WHERE batch_id = ? ORDER BY id", (bid,))
        self.assertEqual(len(clone_rows), 4)
        clone = clone_rows[-1]
        self.assertEqual((clone["id"], clone["position"], clone["status"], clone["printer_id"],
                          clone["target_model"], clone["plate_id"], clone["ams_mapping"],
                          clone["skip_filament_check"], clone["label"], clone["manual_start"],
                          clone["cleanup_library_after_dispatch"], clone["scheduled_time"],
                          clone["created_by_id"], clone["print_time_seconds"]),
                         (clone["id"], 4, "pending", p1, None, 1, "[1,2]", 1, "order-2", 0, 0, None,
                          None, 3600))
        # Dispatch again when nothing remains is a no-op.
        st, again = self.req("POST", f"/api/v1/queue/batches/{bid}/dispatch", payload={})
        self.assertEqual((st, len(self.sql("SELECT id FROM print_queue WHERE batch_id = ?", (bid,)))),
                         (200, 4))
        # Stranded order plates return the copy-settings error; cancelled batch rejects dispatch.
        st, targetless = self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Order A", "plates": [{"plate_id": 1, "plate_name": "Plate One", "quantity_target": 2},
                                          {"plate_id": 2, "quantity_target": 1, "sort_order": 1}]})
        self.assertEqual(st, 200, targetless)
        self.assertEqual((targetless["remaining_count"], targetless["dispatchable_count"],
                          [p["can_dispatch"] for p in targetless["plates"]]), (3, 0, [False, False]))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{targetless['id']}/dispatch",
                                  payload={"only_plate": True, "plate_id": 2}),
                         (400, {"detail": "Plate 2 has no queued or finished run to copy settings from. "
                                          "Queue the plate once from the file, then dispatch the rest from here."}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{targetless['id']}/dispatch", payload={}),
                         (400, {"detail": "Plate One, Plate 2 have no queued or finished run to copy settings "
                                          "from. Queue the plate once from the file, then dispatch the rest "
                                          "from here."}))
        st, cancelled = self.req("PATCH", f"/api/v1/queue/batches/{targetless['id']}",
                                 payload={"status": "cancelled"})
        self.assertEqual((st, cancelled["status"]), (200, "cancelled"))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{targetless['id']}/dispatch", payload={}),
                         (400, {"detail": "Cannot dispatch a cancelled batch"}))
        # Model-targeted clone drops printer-resolved values.
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO print_queue (archive_id, printer_id, target_model, ams_mapping, "
                "skip_filament_check, plate_id, position, status, manual_start) "
                "VALUES (?, ?, 'X1C', '[9]', 1, 5, 5, 'pending', 1)", (aid, p1))
            model_item = int(cur.lastrowid)
            con.commit()
        finally:
            con.close()
        st, model_batch = self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Model Order", "item_ids": [model_item],
            "plates": [{"plate_id": 5, "quantity_target": 2}]})
        self.assertEqual(st, 200, model_batch)
        st, model_dispatched = self.req("POST", f"/api/v1/queue/batches/{model_batch['id']}/dispatch",
                                        payload={"limit": 1})
        self.assertEqual((st, model_dispatched["remaining_count"]), (200, 0))
        clone2 = self.sql("SELECT * FROM print_queue WHERE batch_id = ? ORDER BY id DESC LIMIT 1",
                          (model_batch["id"],))[0]
        self.assertEqual((clone2["printer_id"], clone2["target_model"], clone2["ams_mapping"],
                          clone2["skip_filament_check"], clone2["manual_start"], clone2["plate_id"]),
                         (None, "X1C", None, 0, 1, 5))
        # Progress counts and per-run actuals (log entries joined through queue_item_id).
        self.sql("UPDATE print_queue SET status = 'completed', print_time_seconds = 100 WHERE id = ?",
                 (q1["id"],))
        self.sql("UPDATE print_queue SET status = 'failed', print_time_seconds = 50 WHERE id = ?",
                 (q2["id"],))
        self.sql("UPDATE print_queue SET status = 'printing', print_time_seconds = 25 WHERE id = ?",
                 (q3["id"],))
        con = sim.db_connect()
        try:
            con.execute("INSERT INTO print_log_entries (queue_item_id, archive_id, status, cost, energy_cost, "
                        "wear_cost, filament_used_grams) VALUES (?, ?, 'completed', 1.5, 0.5, 0.25, 10.0)",
                        (q1["id"], aid))
            con.execute("INSERT INTO print_log_entries (queue_item_id, archive_id, status) "
                        "VALUES (?, ?, 'failed')", (q2["id"], aid))
            con.commit()
        finally:
            con.close()
        st, progress = self.req("GET", f"/api/v1/queue/batches/{bid}")
        self.assertEqual(st, 200, progress)
        p1_out, p2_out = progress["plates"]
        self.assertEqual((p1_out["pending_count"], p1_out["printing_count"], p1_out["completed_count"],
                          p1_out["failed_count"], p1_out["dispatched"], p1_out["remaining"],
                          p1_out["actual_cost"], p1_out["estimated_remaining_cost"],
                          p1_out["filament_used_grams"], p1_out["print_time_seconds"]),
                         (1, 0, 1, 1, 2, 1, 2.25, 2.25, 10.0, 100 + 50 + 3600))
        self.assertEqual((p2_out["printing_count"], p2_out["remaining"], p2_out["actual_cost"],
                          p2_out["filament_used_grams"], p2_out["print_time_seconds"]),
                         (1, 0, None, None, 25))
        self.assertEqual((progress["pending_count"], progress["printing_count"], progress["completed_count"],
                          progress["failed_count"], progress["cancelled_count"], progress["skipped_count"],
                          progress["target_count"], progress["remaining_count"], progress["dispatchable_count"],
                          progress["actual_cost"], progress["estimated_remaining_cost"],
                          progress["filament_used_grams"], progress["print_time_seconds"]),
                         (1, 1, 1, 1, 0, 0, 4, 1, 1, 2.25, 2.25, 10.0, 3775))
        # Patch header, targets, refresh status; bad values.
        st, patched = self.req("PATCH", f"/api/v1/queue/batches/{bid}", payload={
            "name": "  Renamed  ", "notes": None, "project_id": None, "due_date": "2026-06-01T01:02:03",
            "plates": [{"plate_id": 1, "quantity_target": 4, "sort_order": 0},
                       {"plate_id": 2, "plate_name": "Second", "quantity_target": 0, "sort_order": 2}]})
        self.assertEqual(st, 200, patched)
        self.assertEqual((patched["name"], patched["notes"], patched["due_date"], patched["quantity"],
                          patched["has_targets"], patched["target_count"], patched["remaining_count"]),
                         ("Renamed", None, "2026-06-01T01:02:03Z", 4, True, 4, 2))
        self.assertEqual([(p["plate_id"], p["plate_name"], p["quantity_target"], p["remaining"])
                          for p in patched["plates"]],
                         [(1, "Plate One", 4, 2), (2, "Second", 0, 0)])
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{bid}", payload={"name": " "}),
                         (400, {"detail": "Batch name is required"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{bid}", payload={"status": "done"}),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{bid}", payload={"plates": []}),
                         (400, {"detail": "plates must contain at least one plate"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{bid}", payload={"project_id": 7}),
                         (404, {"detail": "Project not found"}))
        self.assertEqual(self.req("PATCH", "/api/v1/queue/batches/9999", payload={"name": "x"}),
                         (404, {"detail": "Batch not found"}))
        # Completed/reopened transitions: a targeted order whose pending items are completed.
        st, done_batch = self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Done Order", "plates": [{"plate_id": None, "quantity_target": 1}]})
        con = sim.db_connect()
        try:
            cur = con.execute("INSERT INTO print_queue (archive_id, plate_id, position, status, batch_id) "
                              "VALUES (?, NULL, 9, 'completed', ?)", (aid, done_batch["id"]))
            con.commit()
        finally:
            con.close()
        st, refreshed = self.req("PATCH", f"/api/v1/queue/batches/{done_batch['id']}", payload={})
        self.assertEqual((st, refreshed["status"], refreshed["completed_count"], refreshed["remaining_count"]),
                         (200, "completed", 1, 0))
        self.assertIsNotNone(refreshed["completed_at"])
        st, reopened = self.req("PATCH", f"/api/v1/queue/batches/{done_batch['id']}", payload={
            "plates": [{"plate_id": None, "quantity_target": 2}]})
        self.assertEqual((st, reopened["status"], reopened["completed_at"], reopened["remaining_count"]),
                         (200, "active", None, 1))
        # All-cancelled grouping becomes cancelled on refresh.
        st, group_cancel = self.req("POST", "/api/v1/queue/batches", payload={"name": "GrpCancel"})
        con = sim.db_connect()
        try:
            item_id = int(con.execute(
                "INSERT INTO print_queue (archive_id, position, status, batch_id) "
                "VALUES (?, 10, 'cancelled', ?)", (aid, group_cancel["id"])).lastrowid)
            con.commit()
        finally:
            con.close()
        st, gc = self.req("PATCH", f"/api/v1/queue/batches/{group_cancel['id']}", payload={})
        self.assertEqual((st, gc["status"], gc["cancelled_count"]), (200, "cancelled", 1))
        # Cancel batch: pending items become cancelled; others untouched.
        st, cancel_body = self.req("DELETE", f"/api/v1/queue/batches/{bid}")
        self.assertEqual((st, cancel_body), (200, {"message": "Batch cancelled, 1 pending items cancelled"}))
        states = {int(r["id"]): r["status"] for r in self.sql(
            "SELECT id, status FROM print_queue WHERE batch_id = ?", (bid,))}
        self.assertEqual((states[q1["id"]], states[q2["id"]], states[q3["id"]], states[clone["id"]]),
                         ("completed", "failed", "printing", "cancelled"))
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{bid}")[1]["status"], "cancelled")
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/batches/{bid}"),
                         (200, {"message": "Batch cancelled, 0 pending items cancelled"}))
        self.assertEqual(self.req("DELETE", "/api/v1/queue/batches/9999"),
                         (404, {"detail": "Batch not found"}))
        # Ungroup clears batch_id and deletes the batch when everything was ungrouped.
        st, ug_source = self.create_queue({"archive_id": aid, "printer_id": p1})
        self.assertEqual(st, 200, ug_source)
        st, ug_batch = self.req("POST", "/api/v1/queue/batches", payload={
            "name": "Ungroup Me", "item_ids": [ug_source["id"]]})
        ugid = ug_batch["id"]
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{ugid}/ungroup"),
                         (200, {"ungrouped_count": 1, "message": "Ungrouped 1 item(s)"}))
        self.assertIsNone(self.req("GET", f"/api/v1/queue/{ug_source['id']}")[1]["batch_name"])
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{ugid}"),
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/batches/9999/ungroup"),
                         (404, {"detail": "Batch not found"}))
        # Queue create: explicit batch binding, auto-batch for quantity > 1, errors.
        st, bind_batch = self.req("POST", "/api/v1/queue/batches", payload={"name": "Bind Target"})
        self.assertEqual(st, 200, bind_batch)
        st, bound = self.create_queue({"archive_id": aid, "printer_id": p1, "batch_id": bind_batch["id"]})
        self.assertEqual((st, bound["batch_id"], bound["batch_name"]), (200, bind_batch["id"], "Bind Target"))
        st, q_multi = self.create_queue({"archive_id": aid, "printer_id": p1, "quantity": 3})
        self.assertEqual(st, 200, q_multi)
        auto_bid = q_multi["batch_id"]
        auto = self.req("GET", f"/api/v1/queue/batches/{auto_bid}")[1]
        self.assertEqual((auto["name"], auto["quantity"], auto["archive_id"], auto["created_by_id"],
                          auto["pending_count"], len(self.sql(
                              "SELECT id FROM print_queue WHERE batch_id = ?", (auto_bid,)))),
                         ("Batch Job \u00d73", 3, aid, None, 3, 3))
        self.assertEqual(q_multi["batch_name"], "Batch Job \u00d73")
        self.assertEqual(self.create_queue({"archive_id": aid, "batch_id": 9999}),
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.create_queue({"archive_id": aid, "batch_id": 0}),
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.create_queue({"archive_id": aid, "batch_id": targetless["id"]}),
                         (400, {"detail": "Cannot add items to a non-active batch"}))
        # Dispatch request validation / batch GET errors / storage 503.
        for payload in ({"limit": 0}, {"limit": 1000}, {"plate_id": True}, {"only_plate": "yes"}):
            self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{bid}/dispatch", payload=payload),
                             (422, {"detail": "Invalid request"}), payload)
        self.assertEqual(self.req("POST", "/api/v1/queue/batches/9999/dispatch", payload={}),
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("GET", "/api/v1/queue/batches/9999"),
                         (404, {"detail": "Batch not found"}))
        sim.STATE["sd_mounted"] = False
        # Bodyless: the storage gate answers 503 before reading a body, which
        # races the local HTTP client on Windows when a body is sent.
        for method, path in (("GET", "/api/v1/queue/batches"),
                             ("POST", "/api/v1/queue/batches"),
                             ("GET", f"/api/v1/queue/batches/{bid}"),
                             ("PATCH", f"/api/v1/queue/batches/{bid}"),
                             ("DELETE", f"/api/v1/queue/batches/{bid}"),
                             ("POST", f"/api/v1/queue/batches/{bid}/dispatch"),
                             ("POST", f"/api/v1/queue/batches/{bid}/ungroup")):
            try:
                got = self.req(method, path)
            except Exception as exc:  # noqa: BLE001
                self.fail(f"{method} {path}: {exc!r}")
            self.assertEqual(got, (503, {"detail": sim.STORAGE_NOT_READY}), (method, path))

    def test_batch_permissions_ownership_and_sources(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        admin_id = int(admin_caller["user_id"])
        dave = self.make_user("dave", ["queue:create", "queue:read_own", "queue:update_own",
                                       "archives:read_all"], "192.168.88.61")
        bob = self.make_user("bob", ["queue:read_own", "queue:update_own", "queue:delete_own"],
                             "192.168.88.62")
        alice = self.make_user("alice", ["queue:create", "queue:read_all", "queue:update_all",
                                         "queue:update_own", "queue:delete_all", "archives:read_all",
                                         "archives:reprint_all"], "192.168.88.63")
        carol = self.make_user("carol", ["queue:create", "queue:update_all"], "192.168.88.64")
        erin = self.make_user("erin", ["queue:create", "archives:read_all", "archives:reprint_all"],
                              "192.168.88.65")
        dave_id = self.user_id("dave")
        archive = self.upload("Admin Batch Job", admin)
        aid = archive["id"]
        p1 = self.make_printer("Auth Printer", "BS11")
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", payload={"name": "x"}),
                         (401, {"detail": "Authentication required"}))
        # queue:create gates create and dispatch; queue:update_own gates patch/ungroup;
        # queue:delete_all gates delete.
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=bob, payload={"name": "x"}),
                         (403, {"detail": "Missing required permissions: queue:create"}))
        st, dave_batch = self.req("POST", "/api/v1/queue/batches", token=dave, payload={"name": "Dave Order"})
        self.assertEqual((st, dave_batch["created_by_id"], dave_batch["created_by_username"]),
                         (200, dave_id, "dave"))
        did = dave_batch["id"]
        # Source checks: archive read without reprint -> 403; hidden archive -> 404.
        bob_archive = self.upload("Bob source", admin)  # owned by admin, bob cannot read? bob lacks archives:read_*
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=dave, payload={
            "name": "x", "archive_id": aid}),
            (403, {"detail": "Permission archives:reprint_own or archives:reprint_all required"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=bob, payload={
            "name": "x"}), (403, {"detail": "Missing required permissions: queue:create"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=carol, payload={
            "name": "x", "archive_id": aid}), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=alice, payload={
            "name": "x", "archive_id": aid})[0], 200)
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=dave, payload={
            "name": "x", "library_file_id": 9999}), (404, {"detail": "Library file not found"}))
        # Read visibility: dave sees only his own batch; bob cannot read dave's; alice reads all.
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{did}", token=dave)[1]["id"], did)
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{did}", token=alice)[1]["id"], did)
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{did}", token=carol),
                         (403, {"detail": "Missing permission: queue:read_own or queue:read_all"}))
        bob_list = self.req("GET", "/api/v1/queue/batches", token=bob)[1]
        self.assertEqual(bob_list, [])
        dave_list = self.req("GET", "/api/v1/queue/batches", token=dave)[1]
        self.assertTrue(all(b["created_by_id"] == dave_id for b in dave_list))
        # Patch: direct update_own gate; ownership needs update_all.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{did}", token=carol,
                                  payload={"name": "x"}),
                         (403, {"detail": "Missing required permissions: queue:update_own"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{did}", token=bob,
                                  payload={"name": "x"}),
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{did}", token=dave,
                                  payload={"notes": "mine"})[1]["notes"], "mine")
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{did}", token=alice,
                                  payload={"notes": "all"})[1]["notes"], "all")
        # Delete: direct delete_all gate (bob lacks), then cancels pending items.
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/batches/{did}", token=bob),
                         (403, {"detail": "Missing required permissions: queue:delete_all"}))
        # Ungroup: update_own gate + ownership requirement.
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{did}/ungroup", token=carol),
                         (403, {"detail": "Missing required permissions: queue:update_own"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{did}/ungroup", token=bob),
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{did}/ungroup", token=alice),
                         (200, {"ungrouped_count": 0, "message": "Ungrouped 0 item(s)"}))
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{did}", token=dave),
                         (404, {"detail": "Batch not found"}))
        # Queue binding respects batch ownership/status and clones source gates on dispatch.
        st, admin_batch = self.req("POST", "/api/v1/queue/batches", token=admin, payload={
            "name": "Admin Order", "archive_id": aid,
            "plates": [{"plate_id": 1, "quantity_target": 2}]})
        self.assertEqual(st, 200, admin_batch)
        abid = admin_batch["id"]
        self.assertEqual(self.req("POST", "/api/v1/queue", token=dave, payload={
            "archive_id": aid, "printer_id": p1, "batch_id": abid}),
            (403, {"detail": "Permission archives:reprint_own or archives:reprint_all required"}))
        self.assertEqual(self.req("POST", "/api/v1/queue", token=erin, payload={
            "archive_id": aid, "printer_id": p1, "batch_id": abid}),
            (404, {"detail": "Batch not found"}))
        st, q_erin = self.req("POST", "/api/v1/queue", token=erin, payload={
            "archive_id": aid, "printer_id": p1})
        self.assertEqual((st, q_erin["batch_id"]), (200, None))
        st, q_admin = self.req("POST", "/api/v1/queue", token=admin, payload={
            "archive_id": aid, "printer_id": p1, "batch_id": abid, "plate_id": 1})
        self.assertEqual((st, q_admin["batch_id"], q_admin["batch_name"]), (200, abid, "Admin Order"))
        st, q_admin2 = self.req("POST", "/api/v1/queue", token=alice, payload={
            "archive_id": aid, "printer_id": p1, "batch_id": abid, "plate_id": 1})
        self.assertEqual((st, q_admin2["batch_id"]), (200, abid))
        # Dispatch gate queue:create; dave has it but cannot use admin batch source (reprint denied).
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{abid}/dispatch", token=bob,
                                  payload={}),
                         (403, {"detail": "Missing required permissions: queue:create"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{abid}/dispatch", token=dave,
                                  payload={}),
                         (404, {"detail": "Batch not found"}))
        st, dispatched = self.req("POST", f"/api/v1/queue/batches/{abid}/dispatch", token=admin, payload={})
        self.assertEqual((st, dispatched["remaining_count"]), (200, 0))
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/batches/{abid}", token=alice),
                         (200, {"message": "Batch cancelled, 2 pending items cancelled"}))
        self.assertEqual(self.req("POST", "/api/v1/queue", token=admin, payload={
            "archive_id": aid, "printer_id": p1, "batch_id": abid}),
            (400, {"detail": "Cannot add items to a non-active batch"}))
        # API key scopes: can_read_status reads, can_queue creates/dispatches/patches/deletes.
        st, key_ro = sim.api_keys_create(admin_caller, {"name": "b-ro", "can_read_status": True,
                                                        "can_queue": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/queue/batches", api_key=key_ro["key"])[0], 200)
        for method, path, payload in (("POST", "/api/v1/queue/batches", {"name": "k"}),
                                      ("PATCH", f"/api/v1/queue/batches/{abid}", {"notes": "k"}),
                                      ("DELETE", f"/api/v1/queue/batches/{abid}", None),
                                      ("POST", f"/api/v1/queue/batches/{abid}/dispatch", {}),
                                      ("POST", f"/api/v1/queue/batches/{abid}/ungroup", None)):
            st, body = self.req(method, path, api_key=key_ro["key"], payload=payload)
            self.assertEqual((st, body),
                             (403, {"detail": "API key does not have 'can_queue' permission"}),
                             (method, path, st, body))
        st, key_rw = sim.api_keys_create(admin_caller, {"name": "b-rw", "can_read_status": True,
                                                        "can_queue": True})
        self.assertEqual(st, 201)
        st, key_batch = self.req("POST", "/api/v1/queue/batches", api_key=key_rw["key"],
                                 payload={"name": "Key Order"})
        self.assertEqual((st, key_batch["created_by_id"]), (200, admin_id))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{key_batch['id']}",
                                  api_key=key_rw["key"], payload={"notes": "ok"})[1]["notes"], "ok")
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/batches/{key_batch['id']}",
                                  api_key=key_rw["key"]),
                         (200, {"message": "Batch cancelled, 0 pending items cancelled"}))
        self.assertEqual(self.req("POST", "/api/v1/queue", api_key=key_rw["key"], payload={
            "archive_id": aid, "batch_id": 9999}), (404, {"detail": "Batch not found"}))
        unused = bob_archive  # noqa: F841

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip)

    def user_id(self, username: str) -> int:
        return int(next(u["id"] for u in sim.users_list()[1] if u["username"] == username))


if __name__ == "__main__":
    unittest.main()
