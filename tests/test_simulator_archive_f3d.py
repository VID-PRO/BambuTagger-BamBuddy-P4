"""Tests for archive F3D attachment upload/download/delete (mirrors
bam_archives *_f3d_json + archives.py routes; docs/ARCHIVES.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def zbytes(title: str = "T") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamf3d") -> tuple[bytes, str]:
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


class ArchiveF3dTestCase(unittest.TestCase):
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
            raw: bytes | None = None, ctype: str | None = None):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        if ctype: hdrs["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode())
        return status, data

    def upload_archive(self, token: str | None = None) -> int:
        self._seq += 1
        body, ctype = multipart(f"a{self._seq}.3mf", zbytes(f"F{self._seq}"))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())["id"]

    def post_f3d(self, aid: int, filename: str, content: bytes, token: str | None = None):
        body, ctype = multipart(filename, content)
        return self.req("POST", f"/api/v1/archives/{aid}/f3d", token=token, raw=body, ctype=ctype)

    def test_lifecycle_errors_and_capabilities_unaffected(self) -> None:
        aid = self.upload_archive()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/f3d"),
                         (404, {"detail": "No F3D file attached to this archive"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/f3d"),
                         (404, {"detail": "No F3D file attached to this archive"}))
        self.assertEqual(self.post_f3d(aid, "design.stl", b"x"), (400, {"detail": "File must be a .f3d file"}))
        self.assertEqual(self.post_f3d(aid, "design.F3D", b"x"), (400, {"detail": "File must be a .f3d file"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/f3d", raw=b"", ctype="multipart/form-data; boundary=x"),
                         (400, {"detail": "Invalid request body"}))
        data = b"AC1032-fake-fusion-design-bytes"
        status, body = self.post_f3d(aid, "../dir/Design.f3d", data)
        self.assertEqual((status, body), (200, {"status": "uploaded", "f3d_path": "archives/f3d/Design.f3d",
                                                 "filename": "Design.f3d"}))
        status, headers, raw = self.http.request("GET", f"/api/v1/archives/{aid}/f3d")
        self.assertEqual((status, raw), (200, data))
        self.assertEqual(headers.get("content-type"), "application/octet-stream")
        self.assertEqual(headers.get("content-disposition"), 'attachment; filename="Design.f3d"')
        self.assertEqual(headers.get("cache-control"), "no-store")
        # Re-upload replaces old file/path.
        data2 = b"AC1032-second"
        status, body = self.post_f3d(aid, "New.f3d", data2)
        self.assertEqual((status, body["f3d_path"]), (200, "archives/f3d/New.f3d"))
        self.assertFalse((self.tmp / "archives/f3d/Design.f3d").exists())
        self.assertEqual(self.http.request("GET", f"/api/v1/archives/{aid}/f3d")[2], data2)
        # Missing bytes on disk: GET 404, DELETE clears DB and succeeds.
        (self.tmp / "archives/f3d/New.f3d").unlink()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/f3d"),
                         (404, {"detail": "F3D file not found on disk"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/f3d"), (200, {"status": "deleted"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/f3d"),
                         (404, {"detail": "No F3D file attached to this archive"}))
        # Normal delete unlinks the stored file.
        self.assertEqual(self.post_f3d(aid, "Del.f3d", b"z")[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/f3d"), (200, {"status": "deleted"}))
        self.assertFalse((self.tmp / "archives/f3d/Del.f3d").exists())
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/f3d"), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", "/api/v1/archives/9999/f3d"), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.post_f3d(9999, "a.f3d", b"z"), (404, {"detail": "Archive not found"}))

    def test_auth_permissions_and_sd_missing(self) -> None:
        admin = self.enable_auth()
        alice = self.make_user("alice", ["archives:create", "archives:read_all", "archives:update_all",
                                         "archives:delete_all"], "192.168.88.61")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:update_own",
                                     "archives:delete_own"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        alice_arc = self.upload_archive(token=alice)
        self.assertEqual(self.post_f3d(alice_arc, "a.f3d", b"x"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.post_f3d(alice_arc, "a.f3d", b"x", token=carol),
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/f3d", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{alice_arc}/f3d", token=carol),
                         (403, {"detail": "Missing permission: archives:delete_own or archives:delete_all"}))
        self.assertEqual(self.post_f3d(alice_arc, "a.f3d", b"x", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.post_f3d(alice_arc, "a.f3d", b"x", token=alice)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/f3d", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/f3d", token=alice)[1], b"x")
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{alice_arc}/f3d", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{alice_arc}/f3d", token=alice),
                         (200, {"status": "deleted"}))
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "f3d-ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.post_f3d(alice_arc, "a.f3d", b"k", token=alice)[0], 200)
        status, _, raw = self.http.request("GET", f"/api/v1/archives/{alice_arc}/f3d",
                                           headers={"X-API-Key": key_ro["key"]})
        self.assertEqual((status, raw), (200, b"k"))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/f3d"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
