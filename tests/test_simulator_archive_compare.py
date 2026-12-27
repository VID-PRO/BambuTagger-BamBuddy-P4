"""Tests for GET /api/v1/archives/compare?archive_ids=... (2-5 archives):
field comparison formatting/differences, success/failure correlation insights,
ownership/API-key gates and validation messages."""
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
from test_simulator_archives import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class ArchiveCompareTestCase(unittest.TestCase):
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
        return self.http.request(method, path, None, headers)

    def get_json(self, path: str, **kw):
        status, _, data = self.req("GET", path, **kw)
        return status, json.loads(data.decode("utf-8"))

    def upload(self, title: str, printer_id: int | None = None, token: str | None = None) -> dict:
        body, ctype = multipart("compare.3mf", make_3mf(title=title))
        q = f"?printer_id={printer_id}" if printer_id else ""
        headers = {"Content-Type": ctype}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        status, _, data = self.http.request("POST", f"/api/v1/archives/upload{q}", body, headers)
        self.assertEqual(status, 200, data)
        return json.loads(data.decode("utf-8"))

    def sql(self, statement: str, params: tuple = ()) -> None:
        con = sim.db_connect()
        try:
            con.execute(statement, params)
            con.commit()
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        status, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        return self.login(username, USER_PASSWORD, ip)

    def printer(self, n: int) -> dict:
        st, p = sim.printers_create({"name": f"P{n}", "serial_number": f"00CM00000{n}",
                                     "ip_address": f"192.168.88.30{n}", "access_code": "12345678",
                                     "model": "X1 Carbon"})
        self.assertEqual(st, 200, p)
        return p

    def test_compare_fields_differences_and_correlation(self) -> None:
        p1, p2 = self.printer(1), self.printer(2)
        a = self.upload("A Done", p1["id"])
        b = self.upload("B Fail", p2["id"])
        c = self.upload("C Done", p1["id"])
        d = self.upload("D Cancel", p2["id"])
        self.sql("UPDATE print_archives SET status='completed', layer_height=0.2, nozzle_diameter=0.4, "
                 "bed_temperature=60, nozzle_temperature=210, filament_type='PLA', filament_used_grams=12.346, "
                 "print_time_seconds=3661, total_layers=100, created_at='2026-01-01 10:00:00' WHERE id=?", (a["id"],))
        self.sql("UPDATE print_archives SET status='failed', layer_height=0.4, nozzle_diameter=0.6, "
                 "bed_temperature=60, nozzle_temperature=250, filament_type='PETG', filament_used_grams=20.0, "
                 "print_time_seconds=59, total_layers=200, created_at='2026-01-02 10:00:00', print_name=NULL "
                 "WHERE id=?", (b["id"],))
        self.sql("UPDATE print_archives SET status='completed', layer_height=0.2, nozzle_diameter=0.4, "
                 "bed_temperature=60, nozzle_temperature=210, filament_type='PLA', filament_used_grams=12.346, "
                 "print_time_seconds=3600, total_layers=100, created_at='2026-01-03 10:00:00' WHERE id=?", (c["id"],))
        self.sql("UPDATE print_archives SET status='cancelled', layer_height=0.3, total_layers=5 WHERE id=?",
                 (d["id"],))
        status, body = self.get_json(f"/api/v1/archives/compare?archive_ids={a['id']},{b['id']},{c['id']}")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["archives"], [
            {"id": a["id"], "print_name": "A Done", "status": "completed",
             "created_at": "2026-01-01T10:00:00", "printer_id": p1["id"], "project_name": None},
            {"id": b["id"], "print_name": "compare.3mf", "status": "failed",
             "created_at": "2026-01-02T10:00:00", "printer_id": p2["id"], "project_name": None},
            {"id": c["id"], "print_name": "C Done", "status": "completed",
             "created_at": "2026-01-03T10:00:00", "printer_id": p1["id"], "project_name": None},
        ])
        comp = {item["field"]: item for item in body["comparison"]}
        self.assertEqual([i["field"] for i in body["comparison"]],
                         ["layer_height", "nozzle_diameter", "bed_temperature", "nozzle_temperature",
                          "filament_type", "filament_used_grams", "print_time_seconds", "total_layers", "status"])
        self.assertEqual(comp["layer_height"], {
            "field": "layer_height", "label": "Layer Height", "unit": "mm",
            "values": [0.2, 0.4, 0.2], "raw_values": [0.2, 0.4, 0.2], "has_difference": True})
        self.assertEqual((comp["bed_temperature"]["values"], comp["bed_temperature"]["has_difference"]),
                         ([60, 60, 60], False))
        self.assertEqual(comp["filament_type"]["unit"], None)
        self.assertEqual((comp["filament_type"]["values"], comp["filament_type"]["has_difference"]),
                         (["PLA", "PETG", "PLA"], True))
        self.assertEqual(comp["filament_used_grams"]["values"], [12.35, 20.0, 12.35])
        self.assertEqual((comp["print_time_seconds"]["values"], comp["print_time_seconds"]["raw_values"]),
                         (["1h 1m", "0m", "1h 0m"], [3661, 59, 3600]))
        self.assertEqual(body["differences"], [comp[f] for f in (
            "layer_height", "nozzle_diameter", "nozzle_temperature", "filament_type",
            "filament_used_grams", "print_time_seconds", "total_layers", "status")])
        corr = body["success_correlation"]
        self.assertEqual((corr["has_both_outcomes"], corr["successful_count"], corr["failed_count"]),
                         (True, 2, 1))
        insights = {i["field"]: i for i in corr["insights"]}
        self.assertEqual(list(insights), ["layer_height", "nozzle_diameter", "nozzle_temperature",
                                          "filament_type", "filament_used_grams", "print_time_seconds",
                                          "total_layers"])
        self.assertEqual(insights["layer_height"], {
            "field": "layer_height", "label": "Layer Height", "success_avg": 0.2, "failed_avg": 0.4,
            "insight": "Successful prints had lower Layer Height"})
        self.assertEqual(insights["nozzle_temperature"]["insight"],
                         "Successful prints had lower Nozzle Temperature")
        self.assertEqual((insights["filament_type"]["success_values"], insights["filament_type"]["failed_values"],
                          insights["filament_type"]["insight"]),
                         (["PLA"], ["PETG"], "Different Filament Type used in successful vs failed prints"))
        self.assertEqual(insights["filament_used_grams"]["success_avg"], 12.35)
        self.assertEqual(insights["print_time_seconds"]["success_avg"], 3630.5)
        self.assertEqual(insights["print_time_seconds"]["failed_avg"], 59)
        # No differences / one outcome only.
        status, body = self.get_json(f"/api/v1/archives/compare?archive_ids={a['id']},{a['id']}")
        self.assertEqual(status, 400)
        self.assertEqual(body, {"detail": "Archives not found: set()"})
        self.sql("UPDATE print_archives SET print_time_seconds=3600 WHERE id=?", (a["id"],))
        status, body = self.get_json(f"/api/v1/archives/compare?archive_ids={a['id']},{c['id']}")
        self.assertEqual(status, 200)
        self.assertEqual((body["differences"], body["success_correlation"]), ([], {
            "has_both_outcomes": False,
            "message": "Need both successful and failed prints to analyze correlation"}))
        # Whitespace around ids is accepted.
        status, body = self.get_json(f"/api/v1/archives/compare?archive_ids={a['id']}%2C%20{c['id']}%20")
        self.assertEqual(status, 200)
        # Validation errors and missing/duplicate ids.
        for q, expected in (
            ("", (422, {"detail": "Invalid request"})),
            ("?archive_ids=", (400, {"detail": "Invalid archive IDs format"})),
            ("?archive_ids=1", (400, {"detail": "At least 2 archives required for comparison"})),
            ("?archive_ids=1,2,3,4,5,6", (400, {"detail": "Maximum 5 archives can be compared at once"})),
            ("?archive_ids=1,x", (400, {"detail": "Invalid archive IDs format"})),
            ("?archive_ids=1,", (400, {"detail": "Invalid archive IDs format"})),
            (f"?archive_ids={a['id']},999", (400, {"detail": "Archives not found: {999}"})),
            (f"?archive_ids={a['id']},999,1000", (400, {"detail": "Archives not found: {999, 1000}"})),
        ):
            self.assertEqual(self.get_json(f"/api/v1/archives/compare{q}"), expected, q)
        # Soft-deleted archives are still fetched for read-all callers (upstream service has no filter).
        self.sql("UPDATE print_archives SET deleted_at=CURRENT_TIMESTAMP WHERE id=?", (d["id"],))
        status, body = self.get_json(f"/api/v1/archives/compare?archive_ids={a['id']},{d['id']}")
        self.assertEqual((status, body["archives"][1]["id"]), (200, d["id"]))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.get_json(f"/api/v1/archives/compare?archive_ids={a['id']},{c['id']}"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_ownership_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:delete_own"],
                             "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload("Admin A", token=admin)
        b = self.upload("Admin B", token=admin)
        c = self.upload("Bob C", token=bob)
        d = self.upload("Bob D", token=bob)
        e = self.upload("Admin E", token=admin)
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{e['id']}", token=admin)[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{d['id']}", token=bob)[0], 200)
        path = "/api/v1/archives/compare?archive_ids="
        self.assertEqual(self.get_json(f"{path}{a['id']},{b['id']}"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.get_json(f"{path}{a['id']},{b['id']}", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        # Bob read-own cannot compare admin archives (404), can compare his own, but not deleted ones.
        self.assertEqual(self.get_json(f"{path}{a['id']},{c['id']}", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.get_json(f"{path}{c['id']},999", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.get_json(f"{path}{c['id']},{d['id']}", token=bob),
                         (404, {"detail": "Archive not found"}))
        # Alice/admin read-all compare any existing rows, including soft-deleted ones.
        for token in (alice, admin):
            status, body = self.get_json(f"{path}{a['id']},{b['id']}", token=token)
            self.assertEqual((status, [x["id"] for x in body["archives"]]), (200, [a["id"], b["id"]]))
        status, body = self.get_json(f"{path}{a['id']},{e['id']}", token=admin)
        self.assertEqual((status, body["archives"][1]["id"]), (200, e["id"]))
        # API keys: can_read_status maps archives:read_all; without it 403.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "cmp-key", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.get_json(f"{path}{a['id']},{b['id']}", api_key=key["key"])[0], 200)
        status, key_no = sim.api_keys_create(caller, {"name": "cmp-no", "can_read_status": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.get_json(f"{path}{a['id']},{b['id']}", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))


if __name__ == "__main__":
    unittest.main()
