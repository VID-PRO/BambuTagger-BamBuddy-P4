"""Tests for queue history endpoints (GET /api/v1/queue/history,
POST /api/v1/queue/history/clear): history statuses, printer/location/label
filters, name/printer/date sorting with reverse and paging, locations list,
ownership gates and filtered clearing."""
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


class QueueHistoryTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, None, headers)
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

    def make_printer(self, name: str, serial: str, model: str, location: str) -> int:
        status, body = sim.printers_create({"name": name, "serial_number": serial,
                                            "ip_address": "192.168.88.101", "access_code": "12345678",
                                            "model": model})
        self.assertEqual(status, 200, body)
        self.sql("UPDATE printers SET location = ? WHERE id = ?", (location, body["id"]))
        return int(body["id"])

    def upload(self, title: str) -> int:
        body, ctype = multipart("h.3mf", make_3mf(title))
        conn = http.client.HTTPConnection("127.0.0.1", self.http.port, timeout=20)
        try:
            conn.request("POST", "/api/v1/archives/upload", body=body,
                         headers={"Content-Type": ctype, "Content-Length": str(len(body))})
            resp = conn.getresponse()
            data = resp.read()
            self.assertEqual(resp.status, 200, data)
            return int(json.loads(data.decode())["id"])
        finally:
            conn.close()

    def insert_item(self, **cols) -> int:
        names = ", ".join(cols)
        marks = ", ".join("?" for _ in cols)
        con = sim.db_connect()
        try:
            cur = con.execute(f"INSERT INTO print_queue ({names}) VALUES ({marks})", tuple(cols.values()))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def item_ids(self, status: int, body: object) -> list[int]:
        self.assertEqual(status, 200, body)
        return [int(i["id"]) for i in body["items"]]

    def seed_history(self) -> dict:
        p1 = self.make_printer("Printer B", "HSER01", "X1C", "Room A")
        p2 = self.make_printer("Printer A", "HSER02", "P1S", "Room B")
        a_zeta = self.upload("Zeta")
        a_alpha = self.upload("alpha")
        a_beta = self.upload("beta")
        self.sql("UPDATE print_archives SET deleted_at = '2026-01-01 00:00:00' WHERE id = ?", (a_beta,))
        r1 = self.insert_item(printer_id=p1, archive_id=a_zeta, status="completed", position=1,
                              label="Order-100", completed_at="2026-01-01 10:00:00",
                              created_at="2026-01-01 09:00:00")
        r2 = self.insert_item(printer_id=p2, archive_id=a_alpha, status="failed", position=2,
                              target_location="Shelf 7", label="order-200",
                              completed_at="2026-01-03 10:00:00", created_at="2026-01-03 09:00:00")
        r3 = self.insert_item(printer_id=None, archive_id=None, status="skipped", position=3,
                              target_location="Room A", label=None,
                              completed_at=None, created_at="2026-01-02 10:00:00")
        r4 = self.insert_item(printer_id=p1, archive_id=a_beta, status="cancelled", position=4,
                              target_location="", label="special%label_1",
                              completed_at="2026-01-04 10:00:00", created_at="2026-01-04 09:00:00")
        r5 = self.insert_item(printer_id=p1, archive_id=a_zeta, status="pending", position=5,
                              target_location="Room A", label="pending-label",
                              completed_at=None, created_at="2026-01-05 10:00:00")
        r6 = self.insert_item(printer_id=p2, archive_id=a_alpha, status="printing", position=6,
                              target_location="Room B", label="printing-label",
                              completed_at=None, created_at="2026-01-05 11:00:00")
        r7 = self.insert_item(printer_id=p2, archive_id=a_alpha, status="cancelled", position=7,
                              target_location=None, label="Other",
                              completed_at="2026-01-03 10:00:00", created_at="2026-01-03 08:00:00")
        return {"p1": p1, "p2": p2, "r1": r1, "r2": r2, "r3": r3, "r4": r4, "r5": r5, "r6": r6, "r7": r7,
                "a_zeta": a_zeta, "a_alpha": a_alpha, "a_beta": a_beta}

    def test_history_sort_filter_page_and_clear(self) -> None:
        ids = self.seed_history()
        status, body = self.req("GET", "/api/v1/queue/history")
        self.assertEqual((status, body["total"], body["locations"]), (200, 5, ["Room A", "Shelf 7"]))
        self.assertEqual([i["id"] for i in body["items"]],
                         [ids["r4"], ids["r7"], ids["r2"], ids["r3"], ids["r1"]])
        by_id = {int(i["id"]): i for i in body["items"]}
        self.assertEqual((by_id[ids["r1"]]["archive_name"], by_id[ids["r1"]]["status"],
                          by_id[ids["r1"]]["batch_id"]), ("Zeta", "completed", None))
        self.assertEqual((by_id[ids["r4"]]["archive_deleted"], by_id[ids["r4"]]["archive_name"]),
                         (True, None))
        self.assertEqual((by_id[ids["r3"]]["printer_id"], by_id[ids["r3"]]["archive_id"]), (None, None))
        # Sorting modes with and without reverse.
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?sort_by=date&reverse=true")),
                         [ids["r1"], ids["r3"], ids["r2"], ids["r7"], ids["r4"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?sort_by=name")),
                         [ids["r4"], ids["r3"], ids["r7"], ids["r2"], ids["r1"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?sort_by=name&reverse=true")),
                         [ids["r1"], ids["r2"], ids["r7"], ids["r3"], ids["r4"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?sort_by=printer")),
                         [ids["r3"], ids["r7"], ids["r2"], ids["r4"], ids["r1"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?sort_by=printer&reverse=1")),
                         [ids["r1"], ids["r4"], ids["r2"], ids["r7"], ids["r3"]])
        # Filters.
        st, body = self.req("GET", f"/api/v1/queue/history?printer_id={ids['p1']}")
        self.assertEqual((st, body["total"], [i["id"] for i in body["items"]]),
                         (200, 2, [ids["r4"], ids["r1"]]))
        self.assertEqual(body["locations"], ["Room A", "Shelf 7"])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?printer_id=-1")), [ids["r3"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?status=failed")), [ids["r2"]])
        st, body = self.req("GET", "/api/v1/queue/history?status=bogus")
        self.assertEqual((st, body["total"], body["items"], body["locations"]),
                         (200, 0, [], ["Room A", "Shelf 7"]))
        self.assertEqual(len(self.req("GET", "/api/v1/queue/history?status=")[1]["items"]), 5)
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?location=Room%20A")),
                         [ids["r4"], ids["r3"], ids["r1"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?location=Room%20B")),
                         [ids["r7"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?label=ORDER")),
                         [ids["r2"], ids["r1"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?label=special%25")),
                         [ids["r4"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?label=_")), [ids["r4"]])
        self.assertEqual(self.item_ids(*self.req("GET", "/api/v1/queue/history?label=%20%20ORDER%20%20")),
                         [ids["r2"], ids["r1"]])
        self.assertEqual(len(self.req("GET", "/api/v1/queue/history?label=%20%20%20")[1]["items"]), 5)
        self.assertEqual(self.item_ids(*self.req(
            "GET", f"/api/v1/queue/history?status=cancelled&printer_id={ids['p2']}&label=other")),
            [ids["r7"]])
        # Paging.
        st, body = self.req("GET", "/api/v1/queue/history?limit=2&offset=1")
        self.assertEqual((st, body["total"], [i["id"] for i in body["items"]]),
                         (200, 5, [ids["r7"], ids["r2"]]))
        st, body = self.req("GET", "/api/v1/queue/history?limit=2&offset=10")
        self.assertEqual((st, body["total"], body["items"]), (200, 5, []))
        self.assertEqual(self.req("GET", "/api/v1/queue/history?limit=1000000")[0], 200)
        # Query validation.
        for query in ("limit=0", "limit=1000001", "limit=x", "offset=-1", "sort_by=foo", "reverse=maybe",
                      "printer_id=abc"):
            self.assertEqual(self.req("GET", f"/api/v1/queue/history?{query}"),
                             (422, {"detail": "Invalid request"}), query)
        # Filtered clear and effect on queue rows/locations.
        self.assertEqual(self.req("POST", f"/api/v1/queue/history/clear?status=failed&printer_id={ids['p2']}"),
                         (200, {"cleared": 1, "kept": 0}))
        st, body = self.req("GET", "/api/v1/queue/history")
        self.assertEqual((st, body["total"], body["locations"]), (200, 4, ["Room A"]))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear?location=Room%20A&status=skipped"),
                         (200, {"cleared": 1, "kept": 0}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear?label=special%25"),
                         (200, {"cleared": 1, "kept": 0}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear?status=bogus"),
                         (200, {"cleared": 0, "kept": 0}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear?printer_id=abc"),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear"),
                         (200, {"cleared": 2, "kept": 0}))
        st, body = self.req("GET", "/api/v1/queue/history")
        self.assertEqual((st, body["total"], body["items"], body["locations"]), (200, 0, [], []))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear"),
                         (200, {"cleared": 0, "kept": 0}))
        remaining = [int(r["id"]) for r in self.sql("SELECT id FROM print_queue ORDER BY id")]
        self.assertEqual(remaining, [ids["r5"], ids["r6"]])
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/queue/history"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_history_permissions_and_ownership(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin_jwt = self.login("admin", ADMIN_PASSWORD)
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        admin_id = int(admin_caller["user_id"])
        bob_jwt = self.make_user("bob", ["queue:read_own", "queue:delete_own"], "192.168.88.61")
        alice_jwt = self.make_user("alice", ["queue:read_all", "queue:delete_all"], "192.168.88.62")
        dave_jwt = self.make_user("dave", ["queue:create"], "192.168.88.63")
        erin_jwt = self.make_user("erin", ["queue:read_own"], "192.168.88.64")
        frank_jwt = self.make_user("frank", ["queue:delete_own"], "192.168.88.65")
        bob_id = self.user_id("bob")
        erin_id = self.user_id("erin")
        p1 = self.make_printer("Admin Printer", "HSER11", "X1C", "AdminLoc")
        p2 = self.make_printer("Bob Printer", "HSER12", "P1S", "BobLoc")
        admin_row = self.insert_item(printer_id=p1, status="completed", target_location="AdminLoc",
                                     created_by_id=admin_id, created_at="2026-01-01 10:00:00")
        bob_row = self.insert_item(printer_id=p2, status="failed", target_location="BobLoc",
                                   created_by_id=bob_id, created_at="2026-01-02 10:00:00")
        self.sql("INSERT INTO print_queue (printer_id, status, created_by_id) VALUES (NULL, 'completed', ?)",
                 (erin_id,))
        for method, path in (("GET", "/api/v1/queue/history"), ("POST", "/api/v1/queue/history/clear")):
            self.assertEqual(self.req(method, path), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/queue/history", token=dave_jwt),
                         (403, {"detail": "Missing permission: queue:read_own or queue:read_all"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear", token=dave_jwt),
                         (403, {"detail": "Missing permission: queue:delete_own or queue:delete_all"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear", token=frank_jwt),
                         (403, {"detail": "Missing permission: queue:read_own or queue:read_all"}))
        st, body = self.req("GET", "/api/v1/queue/history", token=erin_jwt)
        self.assertEqual((st, body["total"], [i["created_by_id"] for i in body["items"]],
                          body["locations"]), (200, 1, [erin_id], []))
        st, body = self.req("GET", "/api/v1/queue/history", token=admin_jwt)
        self.assertEqual((st, body["total"], body["locations"]), (200, 3, ["AdminLoc", "BobLoc"]))
        st, body = self.req("GET", "/api/v1/queue/history", token=bob_jwt)
        self.assertEqual((st, [i["id"] for i in body["items"]], body["total"], body["locations"]),
                         (200, [bob_row], 1, ["BobLoc"]))
        st, body = self.req("POST", f"/api/v1/queue/history/clear?printer_id={p1}", token=bob_jwt)
        self.assertEqual((st, body), (200, {"cleared": 0, "kept": 0}))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear", token=bob_jwt),
                         (200, {"cleared": 1, "kept": 0}))
        self.assertIsNotNone(self.sql("SELECT 1 FROM print_queue WHERE id = ?", (admin_row,)))
        st, body = self.req("GET", "/api/v1/queue/history", token=alice_jwt)
        self.assertEqual((st, body["total"]), (200, 2))
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear", token=alice_jwt),
                         (200, {"cleared": 2, "kept": 0}))
        self.assertEqual(self.sql("SELECT COUNT(*) AS c FROM print_queue")[0]["c"], 0)
        # API keys: queue:read maps can_read_status; queue:delete maps can_queue.
        st, key_ro = sim.api_keys_create(admin_caller, {"name": "hist-ro", "can_read_status": True,
                                                        "can_queue": False})
        self.assertEqual(st, 201)
        self.insert_item(printer_id=p1, status="completed", created_by_id=admin_id)
        self.assertEqual(self.req("GET", "/api/v1/queue/history", api_key=key_ro["key"])[1]["total"], 1)
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear", api_key=key_ro["key"]),
                         (403, {"detail": "Missing permission: queue:delete_own or queue:delete_all"}))
        st, key_rw = sim.api_keys_create(admin_caller, {"name": "hist-rw", "can_read_status": True,
                                                        "can_queue": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", "/api/v1/queue/history/clear", api_key=key_rw["key"]),
                         (200, {"cleared": 1, "kept": 0}))
        # Re-enable anonymous access once auth is disabled.
        st, _, _ = sim.auth_disable(f"Bearer {admin_jwt}")
        self.assertEqual(st, 200)
        self.assertEqual(self.req("GET", "/api/v1/queue/history")[1]["total"], 0)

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
