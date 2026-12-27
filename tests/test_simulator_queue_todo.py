"""Tests for GET /api/v1/queue/todo: grouped pending-job to-do entries
(start_staged, restore_file, plate_changer_empty), printable names, scheduled
filtering, printer/model/location matching and permission-dependent can_start."""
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


class QueueTodoTestCase(unittest.TestCase):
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

    def make_printer(self, name: str, serial: str, model: str, location: str | None,
                     active: int = 1, capacity: int | None = None, remaining: int | None = None) -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial,
                                        "ip_address": "192.168.88.101", "access_code": "12345678",
                                        "model": model})
        self.assertEqual(st, 200, body)
        self.sql("UPDATE printers SET location = ?, is_active = ?, plate_capacity = ?, plates_remaining = ? "
                 "WHERE id = ?", (location, active, capacity, remaining, body["id"]))
        return int(body["id"])

    def upload(self, title: str, token: str | None = None) -> int:
        body, ctype = multipart("t.3mf", make_3mf(title))
        conn = http.client.HTTPConnection("127.0.0.1", self.http.port, timeout=20)
        try:
            headers = {"Content-Type": ctype, "Content-Length": str(len(body))}
            if token:
                headers["Authorization"] = f"Bearer {token}"
            conn.request("POST", "/api/v1/archives/upload", body=body, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            self.assertEqual(resp.status, 200, data)
            return int(json.loads(data.decode())["id"])
        finally:
            conn.close()

    def insert_library(self, filename: str, metadata: dict | None = None, deleted_at: str | None = None) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO library_files (filename, file_path, file_type, file_size, file_metadata, deleted_at) "
                "VALUES (?, ?, '3mf', 0, ?, ?)",
                (filename, f"library/{filename}", json.dumps(metadata) if metadata is not None else None,
                 deleted_at))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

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

    def test_todo_groups_entries_and_filtering(self) -> None:
        p1 = self.make_printer("Printer One", "TS01", "X1C", "Room A")
        p2 = self.make_printer("Printer Two", "TS02", "X1C", "Room B")
        p3 = self.make_printer("Printer Three", "TS03", "P1S", "Room A")
        p4 = self.make_printer("Inactive X1C", "TS04", "X1C", "Room A", active=0)
        p5 = self.make_printer("P5", "TS05", "X1C", "Room A", capacity=4, remaining=None)
        p6 = self.make_printer("P6 Full", "TS06", "P1S", None, capacity=3, remaining=2)
        a_pinned = self.upload("Pinned Job")
        a_past = self.upload("Past Scheduled")
        trash1 = self.insert_library("gone.3mf", {"print_name": "Trashed Model"}, "2026-01-01 00:00:00")
        trash2 = self.insert_library("gone2.3mf", {"print_name": "Trashed Model 2"}, "2026-01-01 00:00:00")
        live1 = self.insert_library("live.3mf", {"print_name": "Library Job"})
        live2 = self.insert_library("plain.3mf", {})
        j1 = self.insert_item(printer_id=p1, archive_id=a_pinned, status="pending", position=1, manual_start=1)
        j2 = self.insert_item(printer_id=p1, archive_id=a_pinned, status="pending", position=2, manual_start=1,
                              scheduled_time="2099-01-01 00:00:00")
        j3 = self.insert_item(printer_id=None, target_model="X1C", target_location="Room A", status="pending",
                              position=3, manual_start=1)
        j4 = self.insert_item(printer_id=None, target_model="P1S", status="pending", position=4, manual_start=0)
        self.insert_item(printer_id=9999, archive_id=a_pinned, status="pending", position=5, manual_start=1)
        j6 = self.insert_item(printer_id=p2, library_file_id=trash1, status="pending", position=6, manual_start=1)
        j7 = self.insert_item(printer_id=None, target_model="X1C", library_file_id=trash2, status="pending",
                              position=7, manual_start=1)
        j8 = self.insert_item(printer_id=p3, library_file_id=live1, status="pending", position=8, manual_start=1)
        j9 = self.insert_item(printer_id=p1, status="pending", position=9, manual_start=1)
        self.insert_item(printer_id=p1, archive_id=a_pinned, status="printing", position=10, manual_start=1)
        self.insert_item(printer_id=p1, archive_id=a_pinned, status="completed", position=11, manual_start=1)
        j12 = self.insert_item(printer_id=p1, archive_id=a_past, status="pending", position=12, manual_start=1,
                               scheduled_time="2020-01-01 00:00:00")
        j13 = self.insert_item(printer_id=p3, library_file_id=live2, status="pending", position=13, manual_start=1)
        st, body = self.req("GET", "/api/v1/queue/todo")
        self.assertEqual(st, 200, body)
        self.assertEqual(body["count"], 6)
        self.assertEqual([g["printer_id"] for g in body["groups"]], [p1, p5, None, p2, p3])
        self.assertEqual([g["printer_name"] for g in body["groups"]],
                         ["Printer One", "P5", "X1C", "Printer Two", "Printer Three"])
        g_p1, g_p5, g_model, g_p2, g_p3 = body["groups"]
        self.assertEqual((g_p1["target_model"], g_p1["printer_model"]), (None, "X1C"))
        self.assertEqual(g_p1["entries"], [{
            "kind": "start_staged",
            "jobs": [
                {"id": j1, "name": "Pinned Job", "can_start": True},
                {"id": j9, "name": f"#{j9}", "can_start": True},
                {"id": j12, "name": "Past Scheduled", "can_start": True},
            ],
            "detail": None, "printers": [], "plate_capacity": None, "filaments": [],
        }])
        self.assertEqual((g_p5["target_model"], g_p5["printer_model"]), (None, "X1C"))
        self.assertEqual(g_p5["entries"][0]["kind"], "plate_changer_empty")
        self.assertEqual(g_p5["entries"][0]["plate_capacity"], 4)
        self.assertEqual(g_p5["entries"][0]["jobs"], [{"id": j3, "name": f"#{j3}", "can_start": False}])
        self.assertEqual(g_p5["entries"][0]["detail"], None)
        self.assertEqual((g_model["target_model"], g_model["printer_model"]), ("X1C", "X1C"))
        self.assertEqual([e["kind"] for e in g_model["entries"]], ["restore_file", "start_staged"])
        self.assertEqual(g_model["entries"][0]["jobs"], [
            {"id": j7, "name": "Trashed Model 2", "can_start": False}])
        self.assertEqual(g_model["entries"][0]["detail"], "gone2.3mf")
        self.assertEqual(g_model["entries"][1]["jobs"], [{"id": j3, "name": f"#{j3}", "can_start": True}])
        self.assertEqual(g_p2["entries"], [{
            "kind": "restore_file", "jobs": [{"id": j6, "name": "Trashed Model", "can_start": False}],
            "detail": "gone.3mf", "printers": [], "plate_capacity": None, "filaments": [],
        }])
        self.assertEqual(g_p3["printer_model"], "P1S")
        self.assertEqual(g_p3["entries"], [{
            "kind": "start_staged",
            "jobs": [
                {"id": j8, "name": "Library Job", "can_start": True},
                {"id": j13, "name": "plain.3mf", "can_start": True},
            ],
            "detail": None, "printers": [], "plate_capacity": None, "filaments": [],
        }])
        # Inactive and non-empty plate changer never appear; removing the empty
        # plate changer removes its entry (model job stays staged).
        self.sql("UPDATE printers SET plates_remaining = 2 WHERE id = ?", (p5,))
        st, body2 = self.req("GET", "/api/v1/queue/todo")
        self.assertEqual(st, 200)
        self.assertEqual(body2["count"], 5)
        self.assertEqual([g["printer_id"] for g in body2["groups"]], [p1, None, p2, p3])
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/queue/todo"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_todo_permissions_and_can_start(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin_jwt = self.login("admin", ADMIN_PASSWORD)
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        admin_id = int(admin_caller["user_id"])
        bob_jwt = self.make_user("bob", ["queue:read_own"], "192.168.88.61")
        alice_jwt = self.make_user("alice", ["queue:read_all"], "192.168.88.62")
        carol_jwt = self.make_user("carol", ["queue:read_own", "queue:update_own", "queue:start_unreviewed"],
                                   "192.168.88.63")
        dave_jwt = self.make_user("dave", ["queue:create"], "192.168.88.64")
        bob_id, alice_id, carol_id = self.user_id("bob"), self.user_id("alice"), self.user_id("carol")
        p1 = self.make_printer("Printer One", "TS11", "X1C", "Room A")
        a1 = self.upload("Auth Job", admin_jwt)
        j_admin = self.insert_item(printer_id=p1, archive_id=a1, status="pending", position=1,
                                   manual_start=1, created_by_id=admin_id)
        j_bob = self.insert_item(printer_id=p1, archive_id=a1, status="pending", position=2,
                                 manual_start=1, created_by_id=bob_id)
        j_alice = self.insert_item(printer_id=p1, archive_id=a1, status="pending", position=3,
                                   manual_start=1, created_by_id=alice_id)
        j_carol = self.insert_item(printer_id=p1, archive_id=a1, status="pending", position=4,
                                   manual_start=1, created_by_id=carol_id)
        j_ownerless = self.insert_item(printer_id=p1, archive_id=a1, status="pending", position=5,
                                       manual_start=1, created_by_id=None)
        self.assertEqual(self.req("GET", "/api/v1/queue/todo"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/queue/todo", token=dave_jwt),
                         (403, {"detail": "Missing permission: queue:read_own or queue:read_all"}))

        def jobs_for(token: str | None = None, api_key: str | None = None):
            st, body = self.req("GET", "/api/v1/queue/todo", token=token, api_key=api_key)
            self.assertEqual(st, 200, body)
            return {j["id"]: j["can_start"] for g in body["groups"] for e in g["entries"] for j in e["jobs"]}

        self.assertEqual(jobs_for(token=bob_jwt), {j_bob: False})
        self.assertEqual(jobs_for(token=carol_jwt), {j_carol: True})
        self.assertEqual(jobs_for(token=alice_jwt), {
            j_admin: False, j_bob: False, j_alice: False, j_carol: False, j_ownerless: False})
        self.assertEqual(jobs_for(token=admin_jwt), {
            j_admin: True, j_bob: True, j_alice: True, j_carol: True, j_ownerless: True})
        st, key_ro = sim.api_keys_create(admin_caller, {"name": "todo-ro", "can_read_status": True,
                                                        "can_queue": False})
        self.assertEqual(st, 201)
        self.assertEqual(jobs_for(api_key=key_ro["key"]), {
            j_admin: False, j_bob: False, j_alice: False, j_carol: False, j_ownerless: False})
        st, key_rw = sim.api_keys_create(admin_caller, {"name": "todo-rw", "can_read_status": True,
                                                        "can_queue": True})
        self.assertEqual(st, 201)
        self.assertEqual(jobs_for(api_key=key_rw["key"]), {
            j_admin: True, j_bob: True, j_alice: True, j_carol: True, j_ownerless: True})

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
