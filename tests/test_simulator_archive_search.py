"""Tests for archive full-text search fallback (GET /api/v1/archives/search) and
index rebuild (POST /api/v1/archives/search/rebuild-index). No FTS5 table exists
on the P4, so search uses the documented LIKE fallback across print_name,
filename, tags, notes, designer and filament_type.
"""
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


class ArchiveSearchTestCase(unittest.TestCase):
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
        status, rh, data = self.http.request(method, path, body, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def upload(self, title: str, filename: str, printer_id: int | None = None, token: str | None = None) -> dict:
        self.seq += 1
        body, ctype = multipart(filename, make_3mf(title=title))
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

    def test_like_fields_filters_order_and_paging(self) -> None:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00SR000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        self.assertEqual(st, 200, p1)
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00SR000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        self.assertEqual(st, 200, p2)
        a = self.upload("Voron Trident", "voron.3mf", p1["id"])
        b = self.upload("Benchy Boat", "bench.3mf", p2["id"])
        c = self.upload("Calibration Cube", "cube.3mf", p1["id"])
        d = self.upload("Voron Switchwire", "switch.3mf")
        e = self.upload("Deleted Voron", "gone.3mf", p1["id"])
        self.sql("UPDATE print_archives SET tags = 'favorite, benchy', notes = 'Fast Printer Notes', "
                 "designer = 'Alice', filament_type = 'ASA', project_id = 7, status = 'failed', "
                 "created_at = '2026-01-05 10:00:00' WHERE id = ?", (a["id"],))
        self.sql("UPDATE print_archives SET notes = 'slow', designer = 'Bob', filament_type = 'PLA', "
                 "project_id = 8, status = 'completed', created_at = '2026-01-06 10:00:00' WHERE id = ?",
                 (b["id"],))
        self.sql("UPDATE print_archives SET filament_type = 'PETG', project_id = 7, created_at = '2026-01-04 10:00:00' "
                 "WHERE id = ?", (c["id"],))
        self.sql("UPDATE print_archives SET notes = 'voron notes', designer = 'Carol', filament_type = 'ABS', "
                 "status = 'completed', created_at = '2026-01-07 10:00:00' WHERE id = ?", (d["id"],))
        self.sql("UPDATE print_archives SET created_at = '2026-02-01 10:00:00' WHERE id = ?", (e["id"],))
        # Soft-deleted archive is ignored.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{e['id']}")[0], 200)

        def ids(path: str) -> tuple[int, list[int]]:
            status, body = self.req("GET", path)
            return (status, [x["id"] for x in body]) if status == 200 else (status, body)

        # Full archive response shape; LIKE is case-insensitive across all six fields.
        status, body = self.req("GET", "/api/v1/archives/search?q=voron")
        self.assertEqual(status, 200)
        self.assertEqual([x["id"] for x in body], [d["id"], a["id"]])
        self.assertIn("extra_data", body[0])
        self.assertEqual(self.req("GET", "/api/v1/archives/search?q=VORON")[1][0]["id"], d["id"])
        self.assertEqual(ids("/api/v1/archives/search?q=oron")[1], [d["id"], a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=benchy")[1], [b["id"], a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=printer%20notes")[1], [a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=alice")[1], [a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=petg")[1], [c["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&printer_id=0")[1], [])
        self.assertEqual(ids(f"/api/v1/archives/search?q=voron&printer_id={p1['id']}")[1], [a["id"]])
        self.assertEqual(ids(f"/api/v1/archives/search?q=voron&printer_id={p2['id']}")[1], [])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&project_id=7")[1], [a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&project_id=99")[1], [])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&status=completed")[1], [d["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&status=failed")[1], [a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&status=")[1], [])
        # Paging follows created_at DESC, id DESC; limit <= 0 / negative offset follow SQLite semantics.
        self.assertEqual(ids("/api/v1/archives/search?q=voron&limit=1")[1], [d["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&limit=1&offset=1")[1], [a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&limit=0")[1], [])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&limit=-1")[1], [d["id"], a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&offset=-5")[1], [d["id"], a["id"]])
        # Prefix search string with trailing star is just a LIKE character here (matches nothing).
        self.assertEqual(ids("/api/v1/archives/search?q=voron*")[1], [])
        # Validation: q required, >= 2 decoded characters; numeric query params are ints.
        for bad in ("/api/v1/archives/search", "/api/v1/archives/search?q=",
                    "/api/v1/archives/search?q=a", "/api/v1/archives/search?q=%C3%A9",
                    "/api/v1/archives/search?q=voron&printer_id=x",
                    "/api/v1/archives/search?q=voron&printer_id=",
                    "/api/v1/archives/search?q=voron&project_id=x",
                    "/api/v1/archives/search?q=voron&limit=x",
                    "/api/v1/archives/search?q=voron&offset=x"):
            status, body = self.req("GET", bad)
            self.assertEqual((status, body), (422, {"detail": "Invalid request"}), bad)
        # Signed/whitespace integer forms accepted; unknown subpaths 404.
        self.assertEqual(ids(f"/api/v1/archives/search?q=voron&printer_id=%2B{p1['id']}")[1], [a["id"]])
        self.assertEqual(ids("/api/v1/archives/search?q=voron&limit=%2B1")[1], [d["id"]])
        self.assertEqual(self.req("GET", "/api/v1/archives/search/extra?q=voron")[0], 404)
        # Storage not ready -> 503 before search.
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives/search?q=voron"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_search_auth_ownership_and_rebuild_index(self) -> None:
        a = self.upload("Shared Voron", "shared.3mf")
        b = self.upload("Second Voron", "second.3mf")
        # Auth off: rebuild-index requires archives:update_all, which needs auth setup.
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                       "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.61")
        bob = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        self.sql("UPDATE print_archives SET created_by_id = NULL WHERE id = ?", (a["id"],))
        own = self.upload("Bob Own Voron", "bob.3mf", token=bob)
        self.assertEqual(own["created_by_id"], sim.authorize(f"Bearer {bob}", None)["caller"]["user_id"])
        # Admin read-all sees all matching rows (ownerless + bob), alice read-all too.
        self.assertEqual([x["id"] for x in self.req("GET", "/api/v1/archives/search?q=voron", token=admin)[1]],
                         [own["id"], b["id"], a["id"]])
        self.assertEqual([x["id"] for x in self.req("GET", "/api/v1/archives/search?q=voron", token=alice)[1]],
                         [own["id"], b["id"], a["id"]])
        # Bob read-own sees only his row; ownerless rows need read-all.
        self.assertEqual([x["id"] for x in self.req("GET", "/api/v1/archives/search?q=voron", token=bob)[1]],
                         [own["id"]])
        self.assertEqual(self.req("GET", "/api/v1/archives/search?q=voron", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/search?q=voron"),
                         (401, {"detail": "Authentication required"}))
        # API key mapping: can_read_status -> archives:read_all.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "sr-key", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual([x["id"] for x in self.req("GET", "/api/v1/archives/search?q=voron",
                                                    api_key=key["key"])[1]],
                         [own["id"], b["id"], a["id"]])
        status, key_no = sim.api_keys_create(caller, {"name": "sr-no", "can_read_status": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/search?q=voron", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))

        # Rebuild index: direct archives:update_all gate; message counts every print_archives row.
        self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index"),
                         (401, {"detail": "Authentication required"}))
        for token in (bob, carol):
            self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index", token=token),
                             (403, {"detail": "Missing required permissions: archives:update_all"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index", token=admin),
                         (200, {"message": "Search index rebuilt with 3 entries"}))
        # API key permission mapping: archives:update_all -> can_manage_archives.
        status, key_no = sim.api_keys_create(caller, {"name": "idx-no", "can_manage_archives": False,
                                                      "can_read_status": True})
        self.assertEqual(status, 201, key_no)
        self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        status, key_ok = sim.api_keys_create(caller, {"name": "idx-ok", "can_manage_archives": True})
        self.assertEqual(status, 201, key_ok)
        self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index", api_key=key_ok["key"]),
                         (200, {"message": "Search index rebuilt with 3 entries"}))
        # Soft-deleted rows still counted (upstream rebuilds from all print_archives rows).
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}", token=admin)[0], 200)
        self.assertEqual(self.req("POST", "/api/v1/archives/search/rebuild-index", token=admin),
                         (200, {"message": "Search index rebuilt with 3 entries"}))
        self.assertEqual([x["id"] for x in self.req("GET", "/api/v1/archives/search?q=voron", token=admin)[1]],
                         [own["id"], a["id"]])


if __name__ == "__main__":
    unittest.main()
