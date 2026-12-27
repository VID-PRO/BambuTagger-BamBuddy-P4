"""Tests for GET /api/v1/archives/last-per-printer (latest active archive per
printer; no print-log runs exist on the P4, so ordering follows
COALESCE(started_at, created_at) DESC, id DESC within the caller's scope)."""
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


class ArchiveLastPerPrinterTestCase(unittest.TestCase):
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
            payload: object = None, raw: bytes | None = None, ctype: str | None = None):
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
        status, _, data = self.http.request(method, path, body, headers)
        return (status, json.loads(data.decode("utf-8"))) if data and data[:1] in (b"{", b"[") else (status, data)

    def upload(self, title: str, printer_id: int | None = None, token: str | None = None) -> dict:
        self.seq += 1
        body, ctype = multipart(f"f{self.seq}.3mf", make_3mf(title=title))
        q = f"?printer_id={printer_id}" if printer_id else ""
        status, data = self.req("POST", f"/api/v1/archives/upload{q}", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return data if isinstance(data, dict) else json.loads(data.decode())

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
        st, p = sim.printers_create({"name": f"P{n}", "serial_number": f"00LP00000{n}",
                                     "ip_address": f"192.168.88.10{n}", "access_code": "12345678",
                                     "model": "X1 Carbon"})
        self.assertEqual(st, 200, p)
        return p

    def test_latest_archive_per_printer_ordering_and_soft_delete(self) -> None:
        p1, p2, p3 = self.printer(1), self.printer(2), self.printer(3)
        a1 = self.upload("P1 Old", p1["id"])
        a2 = self.upload("P1 New", p1["id"])
        b1 = self.upload("P2 Only", p2["id"])
        c1 = self.upload("P3 Gone", p3["id"])
        self.upload("No Printer", None)
        self.sql("UPDATE print_archives SET created_at = '2026-01-01 00:00:00' WHERE id = ?", (a1["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-02 00:00:00' WHERE id = ?", (a2["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-01 00:00:00' WHERE id = ?", (b1["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-09 00:00:00' WHERE id = ?", (c1["id"],))
        # Soft-deleted archive on p3 removes the printer card entirely.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{c1['id']}")[0], 200)
        status, cards = self.req("GET", "/api/v1/archives/last-per-printer")
        self.assertEqual(status, 200)
        self.assertEqual([(c["printer_id"], c["id"]) for c in cards],
                         [(p1["id"], a2["id"]), (p2["id"], b1["id"])])
        self.assertEqual({k: cards[0][k] for k in ("print_name", "run_count", "run_id", "duplicate_count")},
                         {"print_name": "P1 New", "run_count": 0, "run_id": None, "duplicate_count": 0})
        self.assertIn("extra_data", cards[0])
        # started_at takes precedence over created_at via COALESCE.
        self.sql("UPDATE print_archives SET started_at = '2026-01-03 00:00:00' WHERE id = ?", (a1["id"],))
        status, cards = self.req("GET", "/api/v1/archives/last-per-printer")
        self.assertEqual([(c["printer_id"], c["id"]) for c in cards],
                         [(p1["id"], a1["id"]), (p2["id"], b1["id"])])
        # Soft-deleting the newest p1 row falls back to the previous active one.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a1['id']}")[0], 200)
        self.assertEqual([(c["printer_id"], c["id"]) for c in self.req(
            "GET", "/api/v1/archives/last-per-printer")[1]],
            [(p1["id"], a2["id"]), (p2["id"], b1["id"])])
        # Equal timestamps break ties by higher id; another p2 archive supersedes b1.
        self.sql("UPDATE print_archives SET started_at = '2026-01-02 00:00:00' WHERE id = ?", (a1["id"],))
        self.sql("UPDATE print_archives SET deleted_at = NULL WHERE id = ?", (a1["id"],))  # reactivate for tie test
        a3 = self.upload("P1 Tie", p1["id"])
        self.sql("UPDATE print_archives SET created_at = '2026-01-02 00:00:00' WHERE id = ?", (a3["id"],))
        status, cards = self.req("GET", "/api/v1/archives/last-per-printer")
        self.assertEqual([(c["printer_id"], c["id"]) for c in cards],
                         [(p1["id"], a3["id"]), (p2["id"], b1["id"])])
        b2 = self.upload("P2 Newer", p2["id"])
        self.assertEqual([(c["printer_id"], c["id"]) for c in self.req(
            "GET", "/api/v1/archives/last-per-printer")[1]],
            [(p1["id"], a3["id"]), (p2["id"], b2["id"])])
        # Storage missing -> 503; malformed subpath remains 404.
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives/last-per-printer"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        sim.STATE["sd_mounted"] = True
        self.assertEqual(self.req("GET", "/api/v1/archives/last-per-printer/x")[:2],
                         (404, {"detail": "Not Found"}))

    def test_auth_ownership_and_api_keys(self) -> None:
        p1, p2 = self.printer(1), self.printer(2)
        # Archive uploaded before auth is ownerless; another owned by admin, then bob's newer own row.
        unowned = self.upload("P2 Unowned", p2["id"])
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a_old = self.upload("P1 Admin Old", p1["id"], token=admin)
        a_new = self.upload("P1 Admin New", p1["id"], token=admin)
        b_new = self.upload("P1 Bob Newest", p1["id"], token=bob)
        self.sql("UPDATE print_archives SET created_at = '2026-01-01 00:00:00' WHERE id = ?", (a_old["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-02 00:00:00' WHERE id = ?", (a_new["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-03 00:00:00' WHERE id = ?", (b_new["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-01-01 00:00:00' WHERE id = ?", (unowned["id"],))
        # Anonymous 401; carol lacks read permission.
        self.assertEqual(self.req("GET", "/api/v1/archives/last-per-printer"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/last-per-printer", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        # Bob read-own sees only his row on p1 (not p2 ownerless/admin rows).
        self.assertEqual([(c["printer_id"], c["id"]) for c in self.req(
            "GET", "/api/v1/archives/last-per-printer", token=bob)[1]], [(p1["id"], b_new["id"])])
        # Alice read-all sees newest per printer incl. p2 ownerless for admin; admin is_admin/read_all.
        self.assertEqual([(c["printer_id"], c["id"]) for c in self.req(
            "GET", "/api/v1/archives/last-per-printer", token=alice)[1]],
            [(p1["id"], b_new["id"]), (p2["id"], unowned["id"])])
        self.assertEqual([(c["printer_id"], c["id"]) for c in self.req(
            "GET", "/api/v1/archives/last-per-printer", token=admin)[1]],
            [(p1["id"], b_new["id"]), (p2["id"], unowned["id"])])
        # API key mapping: can_read_status -> archives:read_all; without it 403.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "lp-key", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual([(c["printer_id"], c["id"]) for c in self.req(
            "GET", "/api/v1/archives/last-per-printer", api_key=key["key"])[1]],
            [(p1["id"], b_new["id"]), (p2["id"], unowned["id"])])
        status, key_no = sim.api_keys_create(caller, {"name": "lp-no", "can_read_status": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/last-per-printer", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))


if __name__ == "__main__":
    unittest.main()
