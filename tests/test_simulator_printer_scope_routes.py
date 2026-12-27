"""Printer-scope enforcement on print log, maintenance and inventory AMS
assignments (upstream #1727): non-strict row visibility for print log entries
(NULL printer stays visible), strict filtering for maintenance log exports and
assignment listings, per-id 404s for out-of-scope printers/items/entries,
scope-limited move/unassign/clear behavior."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
U1_PERMISSIONS = [
    "archives:read_all", "archives:update_all", "archives:delete_all",
    "maintenance:read", "maintenance:update", "maintenance:create", "maintenance:delete",
    "inventory:read", "inventory:update", "inventory:view_assignments",
]


class PrinterScopeRoutesTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=1, ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        self.printers = []
        for idx, name in enumerate(("Alpha", "Bravo", "Charlie"), start=1):
            st, body = sim.printers_create({
                "name": name, "serial_number": f"00SR00000{idx}", "ip_address": f"192.168.88.{110 + idx}",
                "access_code": "12345678",
            })
            self.assertEqual(st, 200, body)
            self.printers.append(int(body["id"]))
        self.p1, self.p2, self.p3 = self.printers
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD)
        st, admin_list = sim.users_list()
        self.admin_id = int(admin_list[0]["id"])
        st, group = sim.groups_create({"name": "TeamA", "permissions": U1_PERMISSIONS,
                                       "restrict_printers": True, "printer_ids": [self.p1]})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": "u1", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        self.u1_id = int(user["id"])
        self.u1_token = self.login("u1", USER_PASSWORD, "192.168.88.61")
        self.admin_caller = sim.authorize(f"Bearer {self.admin_token}", None, ())["caller"]

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object | None = None,
            token: str | None = None, api_key: str | None = None):
        hdrs: dict[str, str] = {}
        raw = None
        if payload is not None:
            raw = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, raw, hdrs)
        ctype = rh.get("content-type", "")
        if "application/json" in ctype and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def sql_rows(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            return con.execute(statement, params).fetchall()
        finally:
            con.close()

    # ---- print log ---------------------------------------------------------

    def test_print_log_scope(self) -> None:
        (self.tmp / "thumbs").mkdir()
        (self.tmp / "thumbs" / "a.png").write_bytes(b"PNGDATA")
        e1 = self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_by_id, "
                      "thumbnail_path, created_at) VALUES (?, 'Alpha', 'A', 'completed', ?, 'thumbs/a.png', "
                      "CURRENT_TIMESTAMP)", (self.p1, self.admin_id))
        e2 = self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_by_id, "
                      "thumbnail_path, created_at) VALUES (?, 'Bravo', 'B', 'completed', ?, 'thumbs/a.png', "
                      "CURRENT_TIMESTAMP)", (self.p2, self.admin_id))
        e3 = self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_by_id, "
                      "created_at) VALUES (?, 'Charlie', 'C', 'completed', ?, CURRENT_TIMESTAMP)",
                      (self.p3, self.admin_id))
        e4 = self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_by_id, "
                      "thumbnail_path, created_at) VALUES (NULL, 'Gone', 'D', 'completed', ?, 'thumbs/a.png', "
                      "CURRENT_TIMESTAMP)", (self.admin_id,))
        self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_at) "
                 "VALUES (?, 'Alpha', 'Open', 'running', CURRENT_TIMESTAMP)", (self.p1,))

        st, log, _ = self.req("GET", "/api/v1/print-log", token=self.u1_token)
        self.assertEqual(st, 200, log)
        self.assertEqual([i["id"] for i in log["items"]], [e4, e1])  # newest first; only Alpha + NULL
        self.assertEqual(log["total"], 2)
        st, admin_log, _ = self.req("GET", "/api/v1/print-log", token=self.admin_token)
        self.assertEqual([i["id"] for i in admin_log["items"]], [e4, e3, e2, e1])
        st, filtered, _ = self.req("GET", f"/api/v1/print-log?printer_id={self.p2}", token=self.u1_token)
        self.assertEqual((st, filtered["items"], filtered["total"]), (200, [], 0))
        st, filtered, _ = self.req("GET", f"/api/v1/print-log?printer_id={self.p2}", token=self.admin_token)
        self.assertEqual([i["id"] for i in filtered["items"]], [e2])

        # Thumbnails: out-of-scope printer -> 404, NULL-printer entry stays visible.
        st, body, rh = self.req("GET", f"/api/v1/print-log/{e1}/thumbnail", token=self.u1_token)
        self.assertEqual((st, body), (200, b"PNGDATA"))
        for hidden in (e2, e3):
            self.assertEqual(self.req("GET", f"/api/v1/print-log/{hidden}/thumbnail", token=self.u1_token)[:2],
                             (404, {"detail": "Thumbnail not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/print-log/{e4}/thumbnail", token=self.u1_token)[0], 200)
        # API key scoped to Bravo sees only e2 (and its thumbnail).
        st, key = sim.api_keys_create(self.admin_caller, {"name": "bravo", "printer_ids": [self.p2]})
        self.assertEqual(st, 201, key)
        st, key_log, _ = self.req("GET", "/api/v1/print-log", api_key=key["key"])
        # Non-strict scope keeps entries with no printer (deleted-printer history).
        self.assertEqual([i["id"] for i in key_log["items"]], [e4, e2])
        self.assertEqual(self.req("GET", f"/api/v1/print-log/{e1}/thumbnail", api_key=key["key"])[0], 404)
        self.assertEqual(self.req("GET", f"/api/v1/print-log/{e2}/thumbnail", api_key=key["key"])[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/print-log/{e4}/thumbnail", api_key=key["key"])[0], 200)

        # Patch/delete single entry: out-of-scope -> 404, in-scope/NULL -> allowed.
        for hidden in (e2, e3):
            self.assertEqual(self.req("PATCH", f"/api/v1/print-log/{hidden}", token=self.u1_token,
                                      payload={"notes": "nope"})[:2],
                             (404, {"detail": "Print log entry not found"}))
        st, patched, _ = self.req("PATCH", f"/api/v1/print-log/{e1}", token=self.u1_token, payload={"notes": "ok"})
        self.assertEqual((st, patched["notes"]), (200, "ok"))
        st, patched, _ = self.req("PATCH", f"/api/v1/print-log/{e4}", token=self.u1_token, payload={"notes": "ok"})
        self.assertEqual((st, patched["notes"]), (200, "ok"))
        for hidden in (e2, e3):
            self.assertEqual(self.req("DELETE", f"/api/v1/print-log/{hidden}", token=self.u1_token)[:2],
                             (404, {"detail": "Print log entry not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/print-log/{e1}", token=self.u1_token)[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/print-log/{e4}", token=self.u1_token)[0], 200)

        # Clear: only entries on in-scope printers (plus NULL-printer entries) go.
        self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_at) "
                 "VALUES (?, 'Alpha', 'A2', 'completed', CURRENT_TIMESTAMP)", (self.p1,))
        self.sql("INSERT INTO print_log_entries (printer_id, printer_name, print_name, status, created_at) "
                 "VALUES (NULL, 'Gone', 'D2', 'completed', CURRENT_TIMESTAMP)")
        st, cleared, _ = self.req("DELETE", "/api/v1/print-log", token=self.u1_token)
        self.assertEqual((st, cleared), (200, {"deleted": 2}))
        remaining = {int(r[0]) for r in self.sql_rows(
            "SELECT id FROM print_log_entries WHERE status != 'running'")}
        self.assertEqual(remaining, {e2, e3})
        # The open running entry on P1 is never deleted by clear.
        self.assertEqual(self.sql_rows("SELECT COUNT(*) FROM print_log_entries WHERE status = 'running'")[0][0], 1)

    # ---- maintenance -------------------------------------------------------

    def _perform_as_admin(self, item_id: int, notes: str | None = None) -> int:
        payload = {"notes": notes} if notes else {}
        st, body, _ = self.req("POST", f"/api/v1/maintenance/items/{item_id}/perform",
                               token=self.admin_token, payload=payload)
        self.assertEqual(st, 200, body)
        log_id = self.sql_rows("SELECT id FROM maintenance_log_entries ORDER BY id DESC LIMIT 1")[0][0]
        return int(log_id)

    def test_maintenance_scope(self) -> None:
        st, ov1, _ = self.req("GET", f"/api/v1/maintenance/printers/{self.p1}", token=self.admin_token)
        self.assertEqual(st, 200, ov1)
        st, ov2, _ = self.req("GET", f"/api/v1/maintenance/printers/{self.p2}", token=self.admin_token)
        self.assertEqual(st, 200, ov2)
        p1_item = int(ov1["maintenance_items"][0]["id"])
        p2_item = int(ov2["maintenance_items"][0]["id"])
        type_id = int(ov2["maintenance_items"][0]["maintenance_type_id"])
        # Custom type is not auto-assigned, so it can be used for assign tests.
        st, custom_type, _ = self.req("POST", "/api/v1/maintenance/types", token=self.admin_token,
                                      payload={"name": "Scope Custom"})
        self.assertIn(st, (200, 201), custom_type)
        free_type = int(custom_type["id"])

        st, mine, _ = self.req("GET", "/api/v1/maintenance/overview", token=self.u1_token)
        self.assertEqual([o["printer_id"] for o in mine], [self.p1])
        st, admin_ov, _ = self.req("GET", "/api/v1/maintenance/overview", token=self.admin_token)
        self.assertEqual({o["printer_id"] for o in admin_ov}, {self.p1, self.p2, self.p3})
        st, summ, _ = self.req("GET", "/api/v1/maintenance/summary", token=self.u1_token)
        self.assertTrue(all(i["printer_id"] == self.p1 for i in summ["printers_with_issues"]))
        self.assertEqual(summ["total_due"], ov1["due_count"])
        self.assertEqual(summ["total_warning"], ov1["warning_count"])

        self.assertEqual(self.req("GET", f"/api/v1/maintenance/printers/{self.p2}", token=self.u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/maintenance/printers/{self.p2}/log", token=self.u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/maintenance/items/{p2_item}", token=self.u1_token,
                                  payload={"custom_interval_hours": 10})[:2],
                         (404, {"detail": "Maintenance item not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/maintenance/items/{p2_item}/perform", token=self.u1_token,
                                  payload={})[:2],
                         (404, {"detail": "Maintenance item not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/maintenance/items/{p2_item}/history", token=self.u1_token)[:2],
                         (404, {"detail": "Maintenance item not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/maintenance/items/{p2_item}", token=self.u1_token)[:2],
                         (404, {"detail": "Maintenance item not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/maintenance/printers/{self.p2}/assign/{free_type}",
                                  token=self.u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/maintenance/printers/{self.p2}/hours?total_hours=5",
                                  token=self.u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/maintenance/printers/{self.p2}/log?older_than_days=1",
                                  token=self.u1_token)[:2],
                         (404, {"detail": "Printer not found"}))

        # In-scope printer works for the same routes.
        st, body, _ = self.req("PATCH", f"/api/v1/maintenance/items/{p1_item}", token=self.u1_token,
                               payload={"custom_interval_hours": 25})
        self.assertEqual((st, body["custom_interval_hours"]), (200, 25))
        st, body, _ = self.req("POST", f"/api/v1/maintenance/items/{p1_item}/perform", token=self.u1_token,
                               payload={"notes": "u1 reset"})
        self.assertEqual(st, 200, body)
        st, hist, _ = self.req("GET", f"/api/v1/maintenance/items/{p1_item}/history", token=self.u1_token)
        self.assertEqual((st, len(hist)), (200, 1))
        st, body, _ = self.req("POST", f"/api/v1/maintenance/printers/{self.p1}/assign/{free_type}",
                               token=self.u1_token)
        self.assertEqual(st, 200, body)
        new_item = int(body["id"])
        st, body, _ = self.req("PATCH", f"/api/v1/maintenance/printers/{self.p1}/hours?total_hours=12",
                               token=self.u1_token)
        self.assertEqual((st, body["total_hours"]), (200, 12.0))
        st, body, _ = self.req("DELETE", f"/api/v1/maintenance/items/{new_item}", token=self.u1_token)
        self.assertEqual((st, body), (200, {"status": "removed"}))

        # Logs: perform on P2 too, plus a legacy NULL-printer log row.
        p2_log = self._perform_as_admin(p2_item, "p2 reset")
        p1_log = self._perform_as_admin(p1_item, "p1 reset")
        null_log = self.sql(
            "INSERT INTO maintenance_log_entries (printer_id, printer_name, maintenance_type_id, "
            "maintenance_type_name, hours_at_maintenance, performed_by_username, performed_at) "
            "VALUES (NULL, 'Gone', ?, 'Clean Build Plate', 1.0, 'admin', CURRENT_TIMESTAMP)",
            (type_id,))
        st, csv_bytes, rh = self.req("GET", "/api/v1/maintenance/log/export", token=self.u1_token)
        self.assertEqual(st, 200)
        text = csv_bytes.decode("utf-8-sig")
        self.assertIn("p1 reset", text)
        self.assertNotIn("p2 reset", text)
        self.assertEqual(len(text.strip().splitlines()), 3)  # header + u1 reset + p1 reset
        st, all_csv, _ = self.req("GET", "/api/v1/maintenance/log/export", token=self.admin_token)
        self.assertIn("p2 reset", all_csv.decode("utf-8-sig"))
        self.assertEqual(self.req("GET", f"/api/v1/maintenance/printers/{self.p1}/log/export",
                                  token=self.u1_token)[0], 200)
        st, page, _ = self.req("GET", f"/api/v1/maintenance/printers/{self.p1}/log", token=self.u1_token)
        self.assertEqual((st, page["total"]), (200, 2))

        # Single log entry delete: out-of-scope and NULL-printer entries are 404 for restricted.
        self.assertEqual(self.req("DELETE", f"/api/v1/maintenance/log/{p2_log}", token=self.u1_token)[:2],
                         (404, {"detail": "Maintenance log entry not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/maintenance/log/{null_log}", token=self.u1_token)[:2],
                         (404, {"detail": "Maintenance log entry not found"}))
        st, body, _ = self.req("DELETE", f"/api/v1/maintenance/log/{p1_log}", token=self.u1_token)
        self.assertEqual((st, body), (200, {"status": "deleted", "id": p1_log}))
        self.assertEqual(self.req("DELETE", f"/api/v1/maintenance/log/{null_log}", token=self.admin_token)[0], 200)

        # Age-based cleanup: restricted caller only deletes in-scope old entries; NULL/P2 stay.
        old_p1 = self._perform_as_admin(p1_item, "old p1")
        old_p2 = self._perform_as_admin(p2_item, "old p2")
        old_null = self.sql(
            "INSERT INTO maintenance_log_entries (printer_id, printer_name, maintenance_type_id, "
            "maintenance_type_name, hours_at_maintenance, performed_by_username, performed_at) "
            "VALUES (NULL, 'Gone', ?, 'Clean Build Plate', 1.0, 'admin', '2020-01-01 00:00:00')",
            (type_id,))
        for log_id in (old_p1, old_p2):
            self.sql("UPDATE maintenance_log_entries SET performed_at = '2020-01-01 00:00:00' WHERE id = ?",
                     (log_id,))
        st, body, _ = self.req("DELETE", "/api/v1/maintenance/log?older_than_days=1", token=self.u1_token)
        self.assertEqual((st, body), (200, {"deleted": 1}))
        remaining = {int(r[0]) for r in self.sql_rows("SELECT id FROM maintenance_log_entries")}
        self.assertIn(old_p2, remaining)
        self.assertIn(old_null, remaining)
        self.assertNotIn(old_p1, remaining)
        st, body, _ = self.req("DELETE", "/api/v1/maintenance/log?older_than_days=1", token=self.admin_token)
        self.assertEqual((st, body), (200, {"deleted": 2}))  # old p2 + old NULL
        self.assertEqual(self.sql_rows("SELECT COUNT(*) FROM maintenance_log_entries")[0][0], 2)  # recent p2 + u1 reset

    # ---- inventory assignments --------------------------------------------

    def test_inventory_assignments_scope(self) -> None:
        st, s1 = sim.spools_create({"material": "PLA"})
        self.assertEqual(st, 200, s1)
        st, s2 = sim.spools_create({"material": "PETG"})
        self.assertEqual(st, 200, s2)
        for spool, printer, tray in ((s1, self.p1, 0), (s1, self.p2, 0), (s2, self.p1, 1), (s2, self.p2, 2)):
            st, body, _ = self.req("POST", "/api/v1/inventory/assignments", token=self.admin_token,
                                   payload={"spool_id": spool["id"], "printer_id": printer, "ams_id": 0,
                                            "tray_id": tray})
            self.assertEqual(st, 200, body)

        st, mine, _ = self.req("GET", "/api/v1/inventory/assignments", token=self.u1_token)
        self.assertEqual(st, 200, mine)
        self.assertEqual(sorted((a["printer_id"], a["tray_id"]) for a in mine), [(self.p1, 0), (self.p1, 1)])
        st, all_assign, _ = self.req("GET", "/api/v1/inventory/assignments", token=self.admin_token)
        self.assertEqual(len(all_assign), 4)
        st, filtered, _ = self.req("GET", f"/api/v1/inventory/assignments?printer_id={self.p2}",
                                   token=self.u1_token)
        self.assertEqual((st, filtered), (200, []))
        st, filtered, _ = self.req("GET", f"/api/v1/inventory/assignments?printer_id={self.p2}",
                                   token=self.admin_token)
        self.assertEqual(len(filtered), 2)

        # Assign/delete on an out-of-scope printer -> 404 Printer not found.
        self.assertEqual(self.req("POST", "/api/v1/inventory/assignments", token=self.u1_token,
                                  payload={"spool_id": s1["id"], "printer_id": self.p2, "ams_id": 0,
                                           "tray_id": 5})[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/inventory/assignments/{self.p2}/0/0",
                                  token=self.u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/inventory/assignments/{self.p1}/0/9",
                                  token=self.u1_token)[:2],
                         (404, {"detail": "Assignment not found"}))
        st, body, _ = self.req("POST", "/api/v1/inventory/assignments", token=self.u1_token,
                               payload={"spool_id": s1["id"], "printer_id": self.p1, "ams_id": 0, "tray_id": 3})
        self.assertEqual((st, body["tray_id"]), (200, 3))
        st, body, _ = self.req("DELETE", f"/api/v1/inventory/assignments/{self.p1}/0/3", token=self.u1_token)
        self.assertEqual((st, body), (200, {"status": "deleted"}))

        # Move on an in-scope printer only vacates in-scope slots of the spool.
        st, body, _ = self.req("POST", "/api/v1/inventory/assignments", token=self.u1_token,
                               payload={"spool_id": s2["id"], "printer_id": self.p1, "ams_id": 0,
                                        "tray_id": 4, "move": True})
        self.assertEqual(st, 200, body)
        rows = self.sql_rows("SELECT printer_id, ams_id, tray_id FROM spool_assignment WHERE spool_id = ? "
                             "ORDER BY printer_id, tray_id", (s2["id"],))
        self.assertEqual([(int(r[0]), int(r[1]), int(r[2])) for r in rows],
                         [(self.p1, 0, 4), (self.p2, 0, 2)])
        # Unrestricted admin move still vacates every slot of the spool.
        st, body, _ = self.req("POST", "/api/v1/inventory/assignments", token=self.admin_token,
                               payload={"spool_id": s2["id"], "printer_id": self.p3, "ams_id": 0,
                                        "tray_id": 6, "move": True})
        self.assertEqual(st, 200, body)
        rows = self.sql_rows("SELECT printer_id, tray_id FROM spool_assignment WHERE spool_id = ?",
                             (s2["id"],))
        self.assertEqual([(int(r[0]), int(r[1])) for r in rows], [(self.p3, 6)])


if __name__ == "__main__":
    unittest.main()
