"""Tests for POST /api/v1/archives/upload-bulk (multiple `files` multipart
parts): per-file .3mf suffix/ZIP validation, success/error index reporting,
prefer_filename_for_name, printer_id handling, archive_created events and
archives:create ownership/API-key gates."""
from __future__ import annotations
import json
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_archives import _Http, make_3mf, multipart  # noqa: E402
from test_simulator_websocket import WSClient  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
INVALID_ZIP = sim._LIB_INVALID_ZIP


def multipart_parts(parts: list[tuple[str, str | None, bytes]], boundary: str = "----bambulk") -> tuple[bytes, str]:
    body = b""
    for filename, field, content in parts:
        disp = f'Content-Disposition: form-data; name="{field}"'
        if filename is not None:
            disp += f'; filename="{filename}"'
        body += (f"--{boundary}\r\n{disp}\r\nContent-Type: application/octet-stream\r\n\r\n").encode("utf-8")
        body += content + b"\r\n"
    body += f"--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


class ArchiveUploadBulkTestCase(unittest.TestCase):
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
        self.ws: list[WSClient] = []

    def tearDown(self) -> None:
        for ws in self.ws:
            ws.close()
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
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def upload_bulk(self, parts: list[tuple[str, bytes]], query: str = "", field: str = "files", **kw):
        body, ctype = multipart_parts([(name, field, content) for name, content in parts])
        return self.req("POST", f"/api/v1/archives/upload-bulk{query}", raw=body, ctype=ctype, **kw)

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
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

    def test_bulk_validation_mixed_results_and_events(self) -> None:
        st, p = sim.printers_create({"name": "P1", "serial_number": "00BU000001", "ip_address": "192.168.88.101",
                                     "access_code": "12345678", "model": "X1 Carbon"})
        self.assertEqual(st, 200, p)
        ws = WSClient(self.http.port, "/api/v1/ws")
        self.ws.append(ws)
        self.assertEqual(ws.status, 101)
        good1 = make_3mf(title="Good One")
        good2 = make_3mf(title="Embedded Name")
        parts = [
            ("Good One.3mf", good1),
            ("bad.txt", b"hello"),
            ("fake.3mf", b"not a zip"),
            ("", b"whatever"),
            ("Upper.3MF", make_3mf(title="Upper")),
            ("Second.3mf", good2),
        ]
        body, ctype = multipart_parts([(name, "files", content) for name, content in parts])
        status, body = self.req("POST", f"/api/v1/archives/upload-bulk?printer_id={p['id']}&prefer_filename_for_name=true",
                                raw=body, ctype=ctype)
        self.assertEqual(status, 200, body)
        self.assertEqual((body["uploaded"], body["failed"]), (2, 4))
        self.assertEqual(body["results"], [
            {"index": 0, "filename": "Good One.3mf", "id": body["results"][0]["id"], "status": "success"},
            {"index": 5, "filename": "Second.3mf", "id": body["results"][1]["id"], "status": "success"},
        ])
        self.assertEqual(body["errors"], [
            {"index": 1, "filename": "bad.txt", "error": "Not a .3mf file"},
            {"index": 2, "filename": "fake.3mf", "error": INVALID_ZIP},
            {"index": 3, "filename": "unknown", "error": "Not a .3mf file"},
            {"index": 4, "filename": "Upper.3MF", "error": "Not a .3mf file"},
        ])
        # Both successful uploads use the filename stem (prefer_filename_for_name) and printer.
        ids = [r["id"] for r in body["results"]]
        self.assertEqual([self.req("GET", f"/api/v1/archives/{i}")[1]["print_name"] for i in ids],
                         ["Good One", "Second"])
        self.assertEqual([self.req("GET", f"/api/v1/archives/{i}")[1]["printer_id"] for i in ids],
                         [p["id"], p["id"]])
        # One archive_created event per successful upload, in order.
        self.assertEqual(ws.recv_json(), {"type": "archive_created", "data": {"printer_id": p["id"]}})
        self.assertEqual(ws.recv_json(), {"type": "archive_created", "data": {"printer_id": p["id"]}})
        # Embedded title is kept without prefer_filename_for_name; no printer -> null printer_id.
        status, body = self.upload_bulk([("Renamed.3mf", make_3mf(title="Embedded Title")), ("x.3mf", make_3mf(title="X"))])
        self.assertEqual((status, body["uploaded"], body["failed"]), (200, 2, 0))
        created = self.req("GET", f"/api/v1/archives/{body['results'][0]['id']}")[1]
        self.assertEqual((created["print_name"], created["printer_id"]), ("Embedded Title", None))
        self.assertEqual([ws.recv_json()["data"] for _ in range(2)],
                         [{"printer_id": None}, {"printer_id": None}])
        ws.send_json({"type": "ping"})
        self.assertEqual(ws.recv_json(), {"type": "pong"})
        # Unknown printer fails each valid file with the generic per-file error; invalid files keep their errors.
        status, body = self.upload_bulk([("A.3mf", good1), ("bad.txt", b"x")], query="?printer_id=9999")
        self.assertEqual((status, body["uploaded"], body["failed"]), (200, 0, 2))
        self.assertEqual(body["errors"], [
            {"index": 0, "filename": "A.3mf", "error": "Failed to process file"},
            {"index": 1, "filename": "bad.txt", "error": "Not a .3mf file"},
        ])
        # _LIB_INVALID_ZIP may be a bytes/str constant; normal response already JSON serialized.
        # Query validation and multipart shape.
        for q in ("printer_id=abc", "printer_id=0", "printer_id=-1", "prefer_filename_for_name=maybe"):
            self.assertEqual(self.upload_bulk([("A.3mf", good1)], query=f"?{q}")[:2],
                             (422, {"detail": "Invalid request"}), q)
        body, ctype = multipart_parts([("A.3mf", "file", good1)])
        self.assertEqual(self.req("POST", "/api/v1/archives/upload-bulk", raw=body, ctype=ctype),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/upload-bulk", raw=b"",
                                  ctype="multipart/form-data; boundary=x"),
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/upload-bulk", raw=b"not-multipart",
                                  ctype="application/json"),
                         (400, {"detail": "Invalid request body"}))
        # Storage unavailable: the simulator's global storage gate answers 503.
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.upload_bulk([("A.3mf", good1), ("fake.3mf", b"nope")]),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_ownership_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        good = make_3mf(title="Owned")
        self.assertEqual(self.upload_bulk([("a.3mf", good)]),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.upload_bulk([("a.3mf", good)], token=carol),
                         (403, {"detail": "Missing required permissions: archives:create"}))
        status, body = self.upload_bulk([("bob.3mf", good)], token=bob)
        self.assertEqual((status, body["uploaded"], body["failed"]), (200, 1, 0))
        bob_id = sim.authorize(f"Bearer {bob}", None)["caller"]["user_id"]
        self.assertEqual(self.sql("SELECT created_by_id FROM print_archives WHERE id = ?",
                                  (body["results"][0]["id"],))[0][0], bob_id)
        # Bob sees only his own archive; admin sees it too; API-key uploads are ownerless.
        self.assertEqual(self.req("GET", "/api/v1/archives", token=bob)[1][0]["id"], body["results"][0]["id"])
        status, body = self.upload_bulk([("admin.3mf", good)], token=admin)
        self.assertEqual((status, body["uploaded"]), (200, 1))
        admin_id = sim.authorize(f"Bearer {admin}", None)["caller"]["user_id"]
        self.assertEqual(self.sql("SELECT created_by_id FROM print_archives WHERE id = ?",
                                  (body["results"][0]["id"],))[0][0], admin_id)
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_no = sim.api_keys_create(caller, {"name": "ub-no", "can_manage_archives": False,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.upload_bulk([("k.3mf", good)], api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        status, key_ok = sim.api_keys_create(caller, {"name": "ub-ok", "can_manage_archives": True})
        self.assertEqual(status, 201)
        status, body = self.upload_bulk([("k.3mf", good)], api_key=key_ok["key"])
        self.assertEqual((status, body["uploaded"], body["failed"]), (200, 1, 0))
        self.assertIsNone(self.sql("SELECT created_by_id FROM print_archives WHERE id = ?",
                                   (body["results"][0]["id"],))[0][0])


if __name__ == "__main__":
    unittest.main()
