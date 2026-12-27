"""Printer-scope enforcement on the print queue (upstream #1727): queue,
history/todo, item routes, reorder/resume, create/update/bulk/duplicate, archive
and batch scope checks, model-target restriction for limited API keys."""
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
from test_simulator_queue import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
U1_PERMISSIONS = ["queue:create", "queue:read_all", "queue:update_all", "queue:update_own",
                  "queue:delete_all", "archives:read_all", "archives:reprint_all", "library:read_all"]
MODEL_DETAIL = ("A caller limited to certain printers must queue to a specific printer, "
                "not to any printer of a model")


class QueueScopeTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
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
        self.p1 = self.make_printer("Alpha", "00QS000001", "X1C")
        self.p2 = self.make_printer("Bravo", "00QS000002", "X1C")
        self.p3 = self.make_printer("Charlie", "00QS000003", "P1S")
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD)
        st, admin_list = sim.users_list()
        self.admin_id = int(admin_list[0]["id"])
        self.admin_caller = sim.authorize(f"Bearer {self.admin_token}", None, ())["caller"]
        st, group = sim.groups_create({"name": "TeamA", "permissions": U1_PERMISSIONS,
                                       "restrict_printers": True, "printer_ids": [self.p1]})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": "u1", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        self.u1_token = self.login("u1", USER_PASSWORD, "192.168.88.61")
        st, key = sim.api_keys_create(self.admin_caller, {"name": "p1key", "printer_ids": [self.p1]})
        self.assertEqual(st, 201, key)
        self.key = key["key"]
        # Archives: a_x1c (printer Alpha), a_hidden (printer Bravo only),
        # a_run (printer Bravo, but a run on Alpha -> visible to u1).
        self.a_x1c = self.upload(make_3mf("X1C Job", "X1C"), "x1c.3mf")["id"]
        self.a_hidden = self.upload(make_3mf("Hidden Job", "X1C"), "hidden.3mf")["id"]
        self.a_run = self.upload(make_3mf("Run Job", "X1C"), "run.3mf")["id"]
        self.sql("UPDATE print_archives SET printer_id = ? WHERE id = ?", (self.p1, self.a_x1c))
        self.sql("UPDATE print_archives SET printer_id = ? WHERE id = ?", (self.p2, self.a_hidden))
        self.sql("UPDATE print_archives SET printer_id = ? WHERE id = ?", (self.p2, self.a_run))
        self.sql("INSERT INTO print_log_entries (archive_id, printer_id, printer_name, print_name, status, "
                 "created_by_id) VALUES (?, ?, 'Alpha', 'Run Job', 'completed', ?)",
                 (self.a_run, self.p1, self.admin_id))

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object = None, raw: bytes | None = None,
            token: str | None = None, api_key: str | None = None, ctype: str | None = None):
        hdrs: dict[str, str] = {}
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        if ctype:
            hdrs["Content-Type"] = ctype
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_printer(self, name: str, serial: str, model: str) -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial, "ip_address": "192.168.88.101",
                                        "access_code": "12345678", "model": model})
        self.assertEqual(st, 200, body)
        return int(body["id"])

    def upload(self, content: bytes, filename: str) -> dict:
        body, ctype = multipart(filename, content)
        st, data, _ = self.req("POST", "/api/v1/archives/upload", raw=body,
                               token=self.admin_token, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return cur.rowcount
        finally:
            con.close()

    def sql_rows(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            return con.execute(statement, params).fetchall()
        finally:
            con.close()

    def add(self, body: dict, *, token: str | None = None, api_key: str | None = None) -> dict:
        st, data, _ = self.req("POST", "/api/v1/queue", payload=body, token=token or self.admin_token,
                               api_key=api_key)
        self.assertEqual(st, 200, data)
        return data

    def ids(self, body: list[dict]) -> set[int]:
        return {int(i["id"]) for i in body}

    def test_queue_list_history_todo_items_and_create_scope(self) -> None:
        q1 = self.add({"archive_id": self.a_x1c, "printer_id": self.p1})["id"]
        q2 = self.add({"archive_id": self.a_hidden, "printer_id": self.p2})["id"]
        q3 = self.add({"archive_id": self.a_x1c, "target_model": "X1C", "manual_start": True})["id"]
        q4 = self.add({"archive_id": self.a_x1c, "printer_id": self.p1})["id"]
        q5 = self.add({"archive_id": self.a_hidden, "printer_id": self.p2})["id"]
        self.sql("UPDATE print_queue SET status = 'completed', completed_at = CURRENT_TIMESTAMP WHERE id IN (?, ?)",
                 (q4, q5))

        st, mine, _ = self.req("GET", "/api/v1/queue", token=self.u1_token)
        self.assertEqual((st, self.ids(mine)), (200, {q1, q3, q4}))
        st, allq, _ = self.req("GET", "/api/v1/queue", token=self.admin_token)
        self.assertEqual(self.ids(allq), {q1, q2, q3, q4, q5})
        st, keyq, _ = self.req("GET", "/api/v1/queue", api_key=self.key)
        self.assertEqual((st, self.ids(keyq)), (200, {q1, q3, q4}))
        # Filtering by an out-of-scope printer still matches unassigned X1C model jobs.
        st, filtered, _ = self.req("GET", f"/api/v1/queue?printer_id={self.p2}", token=self.u1_token)
        self.assertEqual((st, self.ids(filtered)), (200, {q3}))

        # Single item routes: out-of-scope ids look missing.
        self.assertEqual(self.req("GET", f"/api/v1/queue/{q2}", token=self.u1_token)[:2],
                         (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q2}", token=self.u1_token,
                                  payload={"label": "x"})[:2],
                         (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/{q2}", token=self.u1_token)[:2],
                         (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{q2}/cancel", token=self.u1_token,
                                  payload={})[:2], (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{q2}/start", token=self.u1_token,
                                  payload={})[:2], (404, {"detail": "Queue item not found"}))
        st, patched, _ = self.req("PATCH", f"/api/v1/queue/{q1}", token=self.u1_token,
                                  payload={"label": "mine"})
        self.assertEqual((st, patched["label"]), (200, "mine"))
        # Reassigning to an out-of-scope printer -> 404 Printer not found.
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/{q1}", token=self.u1_token,
                                  payload={"printer_id": self.p2})[:2],
                         (404, {"detail": "Printer not found"}))

        # History list + clear: non-strict scope keeps NULL-printer items, drops Bravo.
        st, hist, _ = self.req("GET", "/api/v1/queue/history", token=self.u1_token)
        self.assertEqual((st, self.ids(hist["items"]), hist["total"]), (200, {q4}, 1))
        st, admin_hist, _ = self.req("GET", "/api/v1/queue/history", token=self.admin_token)
        self.assertEqual((admin_hist["total"], self.ids(admin_hist["items"])), (2, {q4, q5}))
        st, cleared, _ = self.req("POST", "/api/v1/queue/history/clear", token=self.u1_token, payload={})
        self.assertEqual((st, cleared), (200, {"cleared": 1, "kept": 0}))
        remaining = {int(r["id"]) for r in self.sql_rows("SELECT id FROM print_queue")}
        self.assertIn(q5, remaining)
        self.assertNotIn(q4, remaining)

        # Todo: only in-scope pinned printers; model group lists only in-scope printers;
        # a restricted API key may not start a model job.
        st, todo, _ = self.req("GET", "/api/v1/queue/todo", token=self.u1_token)
        self.assertEqual(st, 200, todo)
        groups = todo["groups"]
        group_printer_ids = [g["printer_id"] for g in groups]
        self.assertNotIn(self.p2, group_printer_ids)
        self.assertEqual(set(group_printer_ids), {None}, todo)
        model_group = next(g for g in groups if g["printer_id"] is None)
        model_jobs = [j for e in model_group["entries"] for j in e["jobs"] if j["id"] == q3]
        self.assertTrue(model_jobs and model_jobs[0]["can_start"] is True)
        st, key_todo, _ = self.req("GET", "/api/v1/queue/todo", api_key=self.key)
        key_model = next(g for g in key_todo["groups"] if g["printer_id"] is None)
        key_jobs = [j for e in key_model["entries"] for j in e["jobs"] if j["id"] == q3]
        self.assertTrue(key_jobs and key_jobs[0]["can_start"] is False)

        # Reorder silently ignores out-of-scope items.
        st, _, _ = self.req("POST", "/api/v1/queue/reorder", token=self.u1_token,
                            payload={"items": [{"id": q1, "position": 7}, {"id": q2, "position": 8}]})
        self.assertEqual(st, 200)
        positions = {int(r["id"]): int(r["position"]) for r in self.sql_rows(
            "SELECT id, position FROM print_queue WHERE id IN (?, ?)", (q1, q2))}
        self.assertEqual(positions, {q1: 7, q2: 2})

        # Create: printer/archive/batch/model scope.
        self.assertEqual(self.req("POST", "/api/v1/queue", token=self.u1_token,
                                  payload={"archive_id": self.a_x1c, "printer_id": self.p2})[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue", token=self.u1_token,
                                  payload={"archive_id": self.a_hidden, "printer_id": self.p1})[:2],
                         (404, {"detail": "Archive not found"}))
        st, created_run, _ = self.req("POST", "/api/v1/queue", token=self.u1_token,
                                      payload={"archive_id": self.a_run, "printer_id": self.p1})
        self.assertEqual(st, 200, created_run)
        st, model_created, _ = self.req("POST", "/api/v1/queue", token=self.u1_token,
                                        payload={"archive_id": self.a_x1c, "target_model": "X1C"})
        self.assertEqual(st, 200, model_created)
        # Limited API key: specific in-scope printer ok, out-of-scope 404, model job refused.
        st, key_created, _ = self.req("POST", "/api/v1/queue", api_key=self.key,
                                      payload={"archive_id": self.a_x1c, "printer_id": self.p1})
        self.assertEqual(st, 200, key_created)
        self.assertEqual(self.req("POST", "/api/v1/queue", api_key=self.key,
                                  payload={"archive_id": self.a_x1c, "printer_id": self.p2})[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue", api_key=self.key,
                                  payload={"archive_id": self.a_x1c, "target_model": "X1C"})[:2],
                         (400, {"detail": MODEL_DETAIL}))
        self.assertEqual(self.req("POST", "/api/v1/queue", api_key=self.key,
                                  payload={"archive_id": self.a_hidden, "printer_id": self.p1})[:2],
                         (404, {"detail": "Archive not found"}))

        # Bulk update: out-of-scope item untouched, out-of-scope printer 404.
        self.assertEqual(self.req("PATCH", "/api/v1/queue/bulk", token=self.u1_token,
                                  payload={"item_ids": [q1], "printer_id": self.p2})[:2],
                         (404, {"detail": "Printer not found"}))
        st, bulk, _ = self.req("PATCH", "/api/v1/queue/bulk", token=self.u1_token,
                               payload={"item_ids": [q1, q2], "label": "bulk"})
        self.assertEqual(st, 200, bulk)
        self.assertEqual(bulk["updated_count"], 1)
        labels = {int(r["id"]): r["label"] for r in self.sql_rows(
            "SELECT id, label FROM print_queue WHERE id IN (?, ?)", (q1, q2))}
        self.assertEqual(labels, {q1: "bulk", q2: None})

        # Duplicate: out-of-scope skipped; restricted API key skips model jobs.
        st, dup, _ = self.req("POST", "/api/v1/queue/duplicate", token=self.u1_token,
                              payload={"item_ids": [q1, q2, q3]})
        self.assertEqual((st, len(dup["created_ids"]), dup["skipped_count"]), (200, 2, 1))
        st, key_dup, _ = self.req("POST", "/api/v1/queue/duplicate", api_key=self.key,
                                  payload={"item_ids": [q1, q3]})
        self.assertEqual((st, len(key_dup["created_ids"]), key_dup["skipped_count"]), (200, 1, 1))

        # Resume after failure / model resume are scoped too.
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 0 WHERE id IN (?, ?)",
                 (q2, model_created["id"]))
        self.assertEqual(self.req("POST", f"/api/v1/queue/printer/{self.p2}/resume", token=self.u1_token,
                                  payload={})[:2], (404, {"detail": "Printer not found"}))
        st, resumed, _ = self.req("POST", f"/api/v1/queue/printer/{self.p1}/resume", token=self.u1_token,
                                  payload={})
        self.assertEqual((st, resumed), (200, {"acknowledged": 0, "restored": 0}))
        st, rm, _ = self.req("POST", "/api/v1/queue/model/X1C/resume", token=self.u1_token, payload={})
        self.assertEqual((st, rm), (200, {"acknowledged": 0, "printers": 1}))

    def test_queue_batches_scope(self) -> None:
        q1 = self.add({"archive_id": self.a_x1c, "printer_id": self.p1})["id"]
        q2 = self.add({"archive_id": self.a_hidden, "printer_id": self.p2})["id"]
        # Batch mixing Alpha + Bravo: invisible/404 to u1 everywhere.
        st, batch_mixed, _ = self.req("POST", "/api/v1/queue/batches", token=self.admin_token,
                                      payload={"name": "Mixed", "item_ids": [q1, q2]})
        self.assertEqual(st, 200, batch_mixed)
        b_mixed = batch_mixed["id"]
        # Second pending Alpha item in a batch only on Alpha.
        q3 = self.add({"archive_id": self.a_x1c, "printer_id": self.p1})["id"]
        st, batch_p1, _ = self.req("POST", "/api/v1/queue/batches", token=self.admin_token,
                                   payload={"name": "AlphaOnly", "item_ids": [q3]})
        self.assertEqual(st, 200, batch_p1)
        b_p1 = batch_p1["id"]

        st, mine, _ = self.req("GET", "/api/v1/queue/batches", token=self.u1_token)
        self.assertEqual((st, [b["id"] for b in mine]), (200, [b_p1]))
        st, admin_b, _ = self.req("GET", "/api/v1/queue/batches", token=self.admin_token)
        self.assertEqual({b["id"] for b in admin_b}, {b_mixed, b_p1})
        self.assertEqual(self.req("GET", f"/api/v1/queue/batches/{b_mixed}", token=self.u1_token)[:2],
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/queue/batches/{b_mixed}", token=self.u1_token,
                                  payload={"name": "x"})[:2], (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{b_mixed}/ungroup", token=self.u1_token,
                                  payload={})[:2], (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/queue/batches/{b_mixed}", token=self.u1_token)[:2],
                         (404, {"detail": "Batch not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/batches/{b_mixed}/dispatch", token=self.u1_token,
                                  payload={})[:2], (404, {"detail": "Batch not found"}))
        st, got_p1, _ = self.req("GET", f"/api/v1/queue/batches/{b_p1}", token=self.u1_token)
        self.assertEqual((st, got_p1["name"]), (200, "AlphaOnly"))
        st, patched, _ = self.req("PATCH", f"/api/v1/queue/batches/{b_p1}", token=self.u1_token,
                                  payload={"notes": "ok"})
        self.assertEqual((st, patched["notes"]), (200, "ok"))

        # Creating from queue items by u1 assigns only in-scope items; hidden archive 404.
        q4 = self.add({"archive_id": self.a_x1c, "printer_id": self.p1})["id"]
        q5 = self.add({"archive_id": self.a_hidden, "printer_id": self.p2})["id"]
        st, own_batch, _ = self.req("POST", "/api/v1/queue/batches", token=self.u1_token,
                                    payload={"name": "Mine", "item_ids": [q4, q5]})
        self.assertEqual(st, 200, own_batch)
        assigned = {int(r["id"]): r["batch_id"] for r in self.sql_rows(
            "SELECT id, batch_id FROM print_queue WHERE id IN (?, ?)", (q4, q5))}
        self.assertEqual(assigned, {q4: own_batch["id"], q5: None})
        self.assertEqual(self.req("POST", "/api/v1/queue/batches", token=self.u1_token,
                                  payload={"name": "Hidden", "archive_id": self.a_hidden})[:2],
                         (404, {"detail": "Archive not found"}))
        st, batch_run, _ = self.req("POST", "/api/v1/queue/batches", token=self.u1_token,
                                    payload={"name": "Run", "archive_id": self.a_run})
        self.assertEqual(st, 200, batch_run)
        # Dispatch of the in-scope batch succeeds (no plates -> unchanged).
        st, disp, _ = self.req("POST", f"/api/v1/queue/batches/{b_p1}/dispatch", token=self.u1_token,
                               payload={})
        self.assertEqual(st, 200, disp)


if __name__ == "__main__":
    unittest.main()
