"""Tests for GET /api/v1/archives/{id}/delete-impact and /file/{filename}
(mirrors bam_archives_delete_impact_json + archives.py routes; docs/ARCHIVES.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def make_3mf(title: str = "Impact Job") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamimpact") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{filename}\"\r\n"
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8") + content + \
        f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
    def close(self) -> None:
        self.server.shutdown(); self.server.server_close(); self.thread.join(timeout=5)
    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body, headers or {})
            resp = conn.getresponse(); data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class ArchiveImpactFileTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory(); self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA; sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(), ip="192.168.88.220")
        sim.init_db(); sim._load_or_create_jwt_secret(); self.http = _Http(); self._seq = 0
    def tearDown(self) -> None:
        self.http.close(); sim.STATE.clear(); sim.SIM_DATA = self._orig_data; self._tmp.cleanup()

    def enable_auth(self) -> str:
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body); return self.login("admin", ADMIN_PASSWORD)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body); return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> str:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body); return self.login(username, USER_PASSWORD, ip)

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            payload: object = _MISSING):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        body = None
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8"); hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def upload(self, filename: str = "job.3mf", token: str | None = None) -> tuple[dict, bytes]:
        self._seq += 1
        content = make_3mf(); body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode()), content

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def item(self, archive_id: int, token: str | None = None) -> dict:
        status, body = self.req("POST", "/api/v1/queue", token=token, payload={"archive_id": archive_id})
        self.assertEqual(status, 200, body); return body

    def test_delete_impact_counts_and_errors(self) -> None:
        arc, _ = self.upload(); other, _ = self.upload("other.3mf")
        aid = arc["id"]
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/delete-impact"),
                         (200, {"related_queue_items": 0, "currently_printing": 0}))
        a, b, c, d = (self.item(aid) for _ in range(4))
        self.item(other["id"])
        self.sql("UPDATE print_queue SET status = 'completed' WHERE id = ?", (a["id"],))
        self.sql("UPDATE print_queue SET status = 'pending' WHERE id = ?", (b["id"],))
        self.sql("UPDATE print_queue SET status = 'printing' WHERE id = ?", (c["id"],))
        self.sql("UPDATE print_queue SET status = 'printing' WHERE id = ?", (d["id"],))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/delete-impact"),
                         (200, {"related_queue_items": 4, "currently_printing": 2}))
        # Soft-deleted / unknown / malformed archive ids.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{other['id']}/delete-impact"),
                         (200, {"related_queue_items": 1, "currently_printing": 0}))
        self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (other["id"],))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{other['id']}/delete-impact"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/delete-impact"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/0/delete-impact"), (404, {"detail": "Not Found"}))

    def test_named_file_download(self) -> None:
        arc, content = self.upload("My Print.3mf")
        aid = arc["id"]
        for name in ("My%20Print.3mf", "anything.bin", "..%2Fevil"):
            status, headers, raw = self.http.request("GET", f"/api/v1/archives/{aid}/file/{name}")
            self.assertEqual(status, 200, (name, raw))
            self.assertEqual(raw, content)
            self.assertEqual(headers.get("content-type"), "application/vnd.ms-package.3dmanufacturing-3dmodel+xml")
            self.assertEqual(headers.get("content-disposition"), 'attachment; filename="My Print.3mf"')
            self.assertEqual(headers.get("cache-control"), "no-store")
        # Missing/trailing filename, unknown archive.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/file"), (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/file/x.3mf"), (404, {"detail": "Archive not found"}))
        rows = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (aid,))
        (self.tmp / rows[0]["file_path"]).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/file/x.3mf"), (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/delete-impact")[0], 200)

    def test_auth_scopes_and_sd_missing(self) -> None:
        admin = self.enable_auth()
        alice = self.make_user("alice", ["archives:create", "archives:read_all"], "192.168.88.61")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:reprint_own",
                                     "queue:create"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        bob_arc, _ = self.upload("bob.3mf", token=bob)
        alice_arc, alice_bytes = self.upload("alice.3mf", token=alice)
        for path in (f"/api/v1/archives/{alice_arc['id']}/delete-impact",
                     f"/api/v1/archives/{alice_arc['id']}/file/x.3mf"):
            self.assertEqual(self.req("GET", path), (401, {"detail": "Authentication required"}), path)
            self.assertEqual(self.req("GET", path, token=carol),
                             (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}), path)
            self.assertEqual(self.req("GET", path, token=bob),
                             (404, {"detail": "Archive not found"}), path)
            status, raw = self.req("GET", path, token=alice)
            self.assertEqual(status, 200, path)
            if path.endswith(".3mf"):
                self.assertEqual(raw, alice_bytes)
        # Bob can read his own archive; Alice (read_all) sees Bob's non-empty impact.
        self.item(bob_arc["id"], token=bob)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact", token=bob),
                         (200, {"related_queue_items": 1, "currently_printing": 0}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact", token=alice),
                         (200, {"related_queue_items": 1, "currently_printing": 0}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        status, raw = self.req("GET", f"/api/v1/archives/{bob_arc['id']}/file/x.3mf", token=bob)
        self.assertEqual((status, raw[:4]), (200, b"PK\x03\x04"))
        # API keys: read scope maps can_read_status; key without it fails the gate.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "arc-ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        self.assertEqual(status, 201)
        status, key_no = sim.api_keys_create(admin_caller, {"name": "arc-none", "can_read_status": False,
                                                            "can_manage_archives": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact", api_key=key_ok["key"]),
                         (200, {"related_queue_items": 1, "currently_printing": 0}))
        status, _, raw = self.http.request("GET", f"/api/v1/archives/{bob_arc['id']}/file/a.3mf",
                                           headers={"X-API-Key": key_ok["key"]})
        self.assertEqual((status, raw[:4]), (200, b"PK\x03\x04"))
        for path in (f"/api/v1/archives/{bob_arc['id']}/delete-impact",
                     f"/api/v1/archives/{bob_arc['id']}/file/a.3mf"):
            self.assertEqual(self.req("GET", path, api_key=key_no["key"]),
                             (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact")[0], 200)
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/delete-impact"), not_ready)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{bob_arc['id']}/file/a.3mf"), not_ready)


if __name__ == "__main__":
    unittest.main()
