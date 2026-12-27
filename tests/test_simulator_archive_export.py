"""Tests for GET /api/v1/archives/export (CSV export of active archives):
field whitelist/labels, default columns, formula-safe cells, filters
(printer/project/status/date/search), ownership and API-key gates; XLSX
reports the upstream missing-openpyxl error without print-log runs."""
from __future__ import annotations
import csv
import io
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
DEFAULT_HEADERS = [
    "ID", "Print ID", "Print Name", "Filename", "Status", "Items Printed", "Printer ID", "Printer",
    "Plate", "Project", "Filament Type", "Filament Colour", "Filament (g)", "Print Time (s)",
    "Layer Height (mm)", "Nozzle (mm)", "Bed Temp (\u00b0C)", "Nozzle Temp (\u00b0C)", "Total Layers",
    "Cost", "Designer", "Tags", "Notes", "Failure Reason", "Outcome", "Duration (s)", "Started At",
    "Completed At", "Created At", "Started By", "Queue Item ID",
]


class ArchiveExportTestCase(unittest.TestCase):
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
        self.seq = 0

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            raw: bytes | None = None, ctype: str | None = None, payload: object = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if ctype:
            headers["Content-Type"] = ctype
        return self.http.request(method, path, body, headers)

    def req_json(self, method: str, path: str, **kw):
        status, rh, data = self.req(method, path, **kw)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def upload(self, title: str, filename: str, printer_id: int | None = None, token: str | None = None) -> dict:
        body, ctype = multipart(filename, make_3mf(title=title))
        q = f"?printer_id={printer_id}" if printer_id else ""
        status, rh, data = self.req("POST", f"/api/v1/archives/upload{q}", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return json.loads(data.decode("utf-8"))

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def export_csv(self, query: str | None = None, **kw):
        path = "/api/v1/archives/export" + (f"?{query}" if query else "")
        status, rh, data = self.req("GET", path, **kw)
        if status == 200:
            self.assertEqual(rh["content-type"], "text/csv")
            rows = list(csv.reader(io.StringIO(data.decode("utf-8"), newline="")))
            return status, rows, rh
        return status, json.loads(data.decode("utf-8")), rh

    def printer(self, n: int) -> dict:
        st, p = sim.printers_create({"name": f"P{n}", "serial_number": f"00EX00000{n}",
                                     "ip_address": f"192.168.88.20{n}", "access_code": "12345678",
                                     "model": "X1 Carbon"})
        self.assertEqual(st, 200, p)
        return p

    def login(self, username: str, password: str, ip: str) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def test_default_csv_fields_formulas_quotes_and_order(self) -> None:
        p1, p2 = self.printer(1), self.printer(2)
        st, user = sim.users_create({"username": "bob", "password": USER_PASSWORD, "role": "user"})
        self.assertEqual(st, 201, user)
        a = self.upload("Formula Print", "a.3mf", p1["id"])
        b = self.upload("=PLUS", "-cmd.3mf", p2["id"])
        c = self.upload("No Printer", "c.3mf")
        gone = self.upload("Deleted", "gone.3mf")
        self.sql("UPDATE print_archives SET created_at = '2026-02-01 10:00:00', started_at = '2026-02-01 10:00:00', "
                 "completed_at = '2026-02-01 10:05:30', status = 'completed', quantity = 2, "
                 "filament_type = 'SpecialPLA', filament_color = '#FF0000', filament_used_grams = 12.345, "
                 "print_time_seconds = 330, layer_height = 0.2, nozzle_diameter = 0.4, bed_temperature = 60, "
                 "nozzle_temperature = 210, total_layers = 100, cost = 1.5, designer = 'safe', "
                 "tags = '-,tag', notes = ?, failure_reason = NULL, user_verdict = 'success', "
                 "project_id = 7, created_by_id = ? WHERE id = ?",
                 ('Line1\nLine2, "quoted"', user["id"], a["id"]))
        self.sql("UPDATE print_archives SET created_at = '2026-01-15 09:00:00', started_at = NULL, "
                 "completed_at = NULL, status = 'failed', quantity = 1, filament_type = 'PETG', "
                 "filament_color = NULL, filament_used_grams = NULL, print_time_seconds = NULL, "
                 "layer_height = 0.25, nozzle_diameter = NULL, bed_temperature = NULL, nozzle_temperature = NULL, "
                 "total_layers = NULL, cost = NULL, designer = '+Bob', tags = ' tag, spaced ', notes = ' n', "
                 "failure_reason = 'Spaghetti', user_verdict = 'failed', project_id = 8 WHERE id = ?", (b["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-10 08:00:00', status = 'cancelled', "
                 "notes = '\tlead', tags = '\uff1dfw', project_id = 7 WHERE id = ?", (c["id"],))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{gone['id']}")[0], 200)
        status, rows, rh = self.export_csv()
        self.assertEqual(status, 200)
        self.assertEqual(rows[0], DEFAULT_HEADERS)
        self.assertEqual(len(rows), 4)  # header + 3 active archives, created_at DESC
        self.assertRegex(rh["content-disposition"],
                         r'^attachment; filename="archives_export_\d{8}_\d{6}\.csv"; '
                         r"filename\*=UTF-8''archives_export_\d{8}_\d{6}\.csv$")
        self.assertEqual([r[0] for r in rows[1:]], [str(a["id"]), str(b["id"]), str(c["id"])])
        row_a = dict(zip(DEFAULT_HEADERS, rows[1]))
        self.assertEqual(row_a, {
            "ID": str(a["id"]), "Print ID": "", "Print Name": "Formula Print", "Filename": "a.3mf",
            "Status": "completed", "Items Printed": "2", "Printer ID": str(p1["id"]), "Printer": "P1",
            "Plate": "", "Project": "", "Filament Type": "SpecialPLA", "Filament Colour": "#FF0000",
            "Filament (g)": "12.345", "Print Time (s)": "330", "Layer Height (mm)": "0.2",
            "Nozzle (mm)": "0.4", "Bed Temp (\u00b0C)": "60", "Nozzle Temp (\u00b0C)": "210",
            "Total Layers": "100", "Cost": "1.5", "Designer": "safe", "Tags": "'-,tag",
            "Notes": 'Line1\nLine2, "quoted"', "Failure Reason": "", "Outcome": "success",
            "Duration (s)": "330", "Started At": "2026-02-01T10:00:00",
            "Completed At": "2026-02-01T10:05:30", "Created At": "2026-02-01T10:00:00",
            "Started By": "bob", "Queue Item ID": "",
        })
        row_b = dict(zip(DEFAULT_HEADERS, rows[2]))
        self.assertEqual((row_b["Print Name"], row_b["Filename"], row_b["Designer"], row_b["Status"]),
                         ("'=PLUS", "'-cmd.3mf", "'+Bob", "failed"))
        self.assertEqual((row_b["Tags"], row_b["Notes"], row_b["Duration (s)"], row_b["Filament Colour"]),
                         (" tag, spaced ", " n", "", ""))
        row_c = dict(zip(DEFAULT_HEADERS, rows[3]))
        self.assertEqual((row_c["Notes"], row_c["Tags"], row_c["Printer ID"], row_c["Printer"]),
                         ("'\tlead", "'\uff1dfw", "", ""))
        # Custom fields: trimmed names, duplicates kept, commas/newlines quoted properly.
        status, rows, _ = self.export_csv("fields=" + sim.quote("notes, print_name ,tags,id,id"))
        self.assertEqual(status, 200)
        self.assertEqual(rows[0], ["Notes", "Print Name", "Tags", "ID", "ID"])
        self.assertEqual(rows[1][1:], ["Formula Print", "'-,tag", str(a["id"]), str(a["id"])])
        self.assertEqual(rows[2][0], " n")
        # Empty field list falls back to defaults.
        for q in ("fields=", "fields=%2C%2C"):
            status, rows, _ = self.export_csv(q)
            self.assertEqual((status, rows[0]), (200, DEFAULT_HEADERS), q)
        # Filters: printer_id=0/project_id=0 are falsy (no filter); search skips filament_type.
        def ids(query: str) -> list[str]:
            st, rws, _ = self.export_csv(query)
            self.assertEqual(st, 200, rws)
            idx = rws[0].index("ID")
            return [r[idx] for r in rws[1:]]
        self.assertEqual(ids(f"printer_id={p1['id']}"), [str(a["id"])])
        self.assertEqual(ids("printer_id=0"), [str(a["id"]), str(b["id"]), str(c["id"])])
        self.assertEqual(ids("project_id=7"), [str(a["id"]), str(c["id"])])
        self.assertEqual(ids("project_id=0"), [str(a["id"]), str(b["id"]), str(c["id"])])
        self.assertEqual(ids("status=completed,failed"), [str(a["id"]), str(b["id"])])
        self.assertEqual(ids("status=%20completed%20,%20failed%20"), [str(a["id"]), str(b["id"])])
        self.assertEqual(ids("status=%20,%20"), [str(a["id"]), str(b["id"]), str(c["id"])])
        self.assertEqual(ids("search=formula"), [str(a["id"])])
        self.assertEqual(ids("search=-cmd"), [str(b["id"])])
        self.assertEqual(ids("search=%2BBob"), [str(b["id"])])
        self.assertEqual(ids("search=SpecialPLA"), [])
        self.assertEqual(ids("search=%20n"), [str(b["id"])])
        # Date filters (UTC; date-only covers the whole UTC day), inclusive bounds.
        self.assertEqual(ids("date_from=2026-01-15T00:00:00Z"), [str(a["id"]), str(b["id"])])
        self.assertEqual(ids("date_to=2026-01-15T09:00:00Z"), [str(b["id"]), str(c["id"])])
        self.assertEqual(ids("date_from=2026-01-15"), [str(a["id"]), str(b["id"])])
        self.assertEqual(ids("date_to=2026-01-15"), [str(b["id"]), str(c["id"])])
        self.assertEqual(ids("date_from=2026-01-15T10:00:00%2B01:00"), [str(a["id"]), str(b["id"])])
        self.assertEqual(ids("date_from=2026-01-15&date_to=2026-01-15"), [str(b["id"])])
        # Validation errors.
        for q, expected in (
            ("format=json", (400, {"detail": "Format must be 'csv' or 'xlsx'"})),
            ("format=", (400, {"detail": "Format must be 'csv' or 'xlsx'"})),
            ("format=csv&fields=id,bogus,secret", (400, {"detail": "Unknown export fields: bogus, secret"})),
            ("format=xlsx&fields=id,bogus", (400, {"detail": "Unknown export fields: bogus"})),
            ("date_from=2026-13-01", (400, {"detail": "Invalid date_from format"})),
            ("date_to=nope", (400, {"detail": "Invalid date_to format"})),
            ("format=xlsx&date_to=nope", (400, {"detail": "Invalid date_to format"})),
            ("format=xlsx", (500, {"detail": "openpyxl is required for Excel export. Install with: pip install openpyxl"})),
            ("printer_id=x", (422, {"detail": "Invalid request"})),
            ("printer_id=", (422, {"detail": "Invalid request"})),
            ("project_id=x", (422, {"detail": "Invalid request"})),
            ("tz=" + "a" * 65, (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req_json("GET", f"/api/v1/archives/export?{q}"), expected, q)
        self.assertEqual(self.req_json("GET", "/api/v1/archives/export?tz=UTC&fields=id")[0], 200)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req_json("GET", "/api/v1/archives/export"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_ownership_and_api_keys(self) -> None:
        p1 = self.printer(1)
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice, _ = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload("Admin Print", "admin.3mf", p1["id"], token=admin)
        b = self.upload("Bob Print", "bob.3mf", p1["id"], token=bob)
        self.sql("UPDATE print_archives SET created_at = '2026-01-01 00:00:00' WHERE id = ?", (a["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-02-01 00:00:00' WHERE id = ?", (b["id"],))
        # Anonymous 401; carol lacks archives read; bob read-own gets only his row; alice/admin all.
        self.assertEqual(self.req_json("GET", "/api/v1/archives/export"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("GET", "/api/v1/archives/export", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        for token, expected_ids in ((bob, [str(b["id"])]), (alice, [str(b["id"]), str(a["id"])]),
                                    (admin, [str(b["id"]), str(a["id"])])):
            status, rh, data = self.req("GET", "/api/v1/archives/export?fields=id,print_name", token=token)
            self.assertEqual(status, 200)
            rows = list(csv.reader(io.StringIO(data.decode("utf-8"), newline="")))
            self.assertEqual([r[0] for r in rows[1:]], expected_ids)
        # API key mapping: can_read_status -> archives:read_all; without it 403.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "ex-key", "can_read_status": True})
        self.assertEqual(status, 201)
        status, _, data = self.req("GET", "/api/v1/archives/export?fields=id", api_key=key["key"])
        self.assertEqual(status, 200)
        self.assertEqual([r[0] for r in list(csv.reader(io.StringIO(data.decode(), newline="")))[1:]],
                         [str(b["id"]), str(a["id"])])
        status, key_no = sim.api_keys_create(caller, {"name": "ex-no", "can_read_status": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.req_json("GET", "/api/v1/archives/export", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))


if __name__ == "__main__":
    unittest.main()
