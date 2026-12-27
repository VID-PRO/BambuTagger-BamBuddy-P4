"""Tests for GET /api/v1/archives/stats/export (CSV summary built from the
failure analysis; stats:read + stats:filter_by_user gates; xlsx stub error)."""
from __future__ import annotations
import csv
import datetime
import io
import json
import re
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


class StatsExportTestCase(unittest.TestCase):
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
            raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, raw, headers)
        if data and data[:1] in (b"{", b"["):
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("st.3mf", make_3mf(title=title))
        st, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def insert_run(self, **cols) -> int:
        names = ", ".join(cols)
        marks = ", ".join("?" for _ in cols)
        con = sim.db_connect()
        try:
            cur = con.execute(f"INSERT INTO print_log_entries ({names}) VALUES ({marks})", tuple(cols.values()))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str) -> tuple[str, int]:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"], sim.authorize(f"Bearer {body['access_token']}", None)["caller"]["user_id"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip)

    def seed_rows(self, token: str | None = None) -> dict:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00SE000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00SE000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        a = self.upload("Stats", token=token)
        self.sql("UPDATE print_archives SET project_id = 7 WHERE id = ?", (a["id"],))
        now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
        recent = (now - datetime.timedelta(hours=2)).strftime("%Y-%m-%d %H:%M:%S")
        self.insert_run(archive_id=a["id"], status="completed", printer_id=p1["id"], printer_name="P1",
                        filament_type="PLA", created_by_id=5, created_at=recent)
        self.insert_run(archive_id=a["id"], status="failed", failure_reason="layerShift", printer_id=p1["id"],
                        printer_name="P1", filament_type="PLA", created_by_id=6, created_at=recent)
        self.insert_run(archive_id=a["id"], status="aborted", failure_reason=None, printer_id=p2["id"],
                        printer_name="P2", filament_type="PETG", created_by_id=None, created_at=recent)
        self.insert_run(archive_id=a["id"], status="failed", failure_reason="layerShift", printer_id=p2["id"],
                        printer_name="P2", filament_type="PETG", created_by_id=6, created_at=recent)
        return a

    def test_csv_content_filters_and_validation(self) -> None:
        self.seed_rows()
        st, raw, rh = self.req("GET", "/api/v1/archives/stats/export?days=7")
        self.assertEqual(st, 200, raw)
        self.assertEqual(rh["content-type"], "text/csv")
        self.assertRegex(rh["content-disposition"],
                         r'^attachment; filename="stats_export_\d{8}_\d{6}\.csv"; '
                         r"filename\*=UTF-8''stats_export_\d{8}_\d{6}\.csv$")
        rows = list(csv.reader(io.StringIO(raw.decode("utf-8"), newline="")))
        expected_head = [
            ["Metric", "Value"], ["Period (days)", "7"], ["Total Prints", "4"], ["Failed Prints", "3"],
            ["Failure Rate (%)", "75.0"], [""], ["Failures by Reason", ""], ["layerShift", "2"],
            ["Unknown", "1"], [""], ["Failures by Filament", ""], ["PETG", "2"], ["PLA", "1"], [""],
            ["Failures by Printer", ""], ["P2", "2"], ["P1", "1"], [""], ["Weekly Trend", ""],
            ["Week", "Total", "Failed", "Rate (%)"],
        ]
        self.assertEqual(rows[:len(expected_head)], expected_head)
        self.assertEqual(len(rows), len(expected_head) + 1)
        self.assertRegex(rows[-1][0], r"^\d{4}-\d{2}-\d{2}$")
        self.assertEqual(rows[-1][1:], ["4", "3", "75.0"])
        # Seconds/created_by filter: created_by=6 rows = 2 failed -> 100.0% failure rate, 0.0% yield.
        st, raw, _ = self.req("GET", "/api/v1/archives/stats/export?days=7&created_by_id=6&format=csv")
        self.assertEqual(st, 200)
        rows = list(csv.reader(io.StringIO(raw.decode("utf-8"), newline="")))
        self.assertIn(["Total Prints", "2"], rows)
        self.assertIn(["Failed Prints", "2"], rows)
        self.assertIn(["Failure Rate (%)", "100.0"], rows)
        rows = list(csv.reader(io.StringIO(self.req(
            "GET", "/api/v1/archives/stats/export?days=7&printer_id=1&project_id=7")[1].decode("utf-8"),
            newline="")))
        self.assertIn(["Total Prints", "2"], rows)
        self.assertIn(["Failed Prints", "1"], rows)
        self.assertIn(["Failure Rate (%)", "50.0"], rows)
        # Validation and format errors.
        for q, expected in (
            ("?format=json", (400, {"detail": "Format must be 'csv' or 'xlsx'"})),
            ("?format=xlsx", (500, {"detail": "openpyxl is required for Excel export. Install with: pip install openpyxl"})),
            ("?days=x", (422, {"detail": "Invalid request"})),
            ("?printer_id=x", (422, {"detail": "Invalid request"})),
            ("?project_id=x", (422, {"detail": "Invalid request"})),
            ("?created_by_id=x", (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req("GET", f"/api/v1/archives/stats/export{q}")[:2], expected, q)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_permission_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin, _ = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        statty, statty_id = self.make_user("statty", ["stats:read"], "192.168.88.61")
        filteruser, _ = self.make_user("filteruser", ["stats:read", "stats:filter_by_user"], "192.168.88.62")
        bob, _ = self.make_user("bob", ["printers:read"], "192.168.88.63")
        self.seed_rows(token=admin)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export", token=bob)[:2],
                         (403, {"detail": "Missing required permissions: stats:read"}))
        for token in (admin, statty):
            self.assertEqual(self.req("GET", "/api/v1/archives/stats/export", token=token)[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export?created_by_id=5", token=statty)[:2],
                         (403, {"detail": "Permission stats:filter_by_user required"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export?created_by_id=5", token=filteruser)[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export?created_by_id=5", token=admin)[0], 200)
        # API keys: can_read_status maps stats:read and stats:filter_by_user.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_ok = sim.api_keys_create(caller, {"name": "se-ok", "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export?created_by_id=5", api_key=key_ok["key"])[0], 200)
        st, key_no = sim.api_keys_create(caller, {"name": "se-no", "can_read_status": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/stats/export", api_key=key_no["key"])[0], 403)


if __name__ == "__main__":
    unittest.main()
