"""Tests for archive source 3MF upload/download/delete + capabilities source
merge (mirrors bam_archives *_source_json + archives.py routes; docs/ARCHIVES.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def zbytes(entries: dict[str, bytes | str]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for k, v in entries.items():
            zf.writestr(k, v)
    return buf.getvalue()


def multipart(filename: str, content: bytes, field: str = "file", boundary: str = "----bamsrc") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{field}\"; filename=\"{filename}\"\r\n"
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


class ArchiveSourceTestCase(unittest.TestCase):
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
            payload: object = None, raw: bytes | None = None, ctype: str | None = None):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode("utf-8"); hdrs["Content-Type"] = "application/json"
        if ctype: hdrs["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode())
        return status, data

    def upload_archive(self, token: str | None = None) -> int:
        self._seq += 1
        content = zbytes({"Metadata/project_settings.config": json.dumps({
            "title": f"Arc{self._seq}", "printable_area": ["0x0", "350x0", "350x320", "0x320"],
            "printable_height": "300"})})
        body, ctype = multipart(f"a{self._seq}.3mf", content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())["id"]

    def post_source(self, aid: int, filename: str, content: bytes, token: str | None = None):
        body, ctype = multipart(filename, content)
        return self.req("POST", f"/api/v1/archives/{aid}/source", token=token, raw=body, ctype=ctype)

    def test_upload_download_capabilities_delete_lifecycle(self) -> None:
        aid = self.upload_archive()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source"),
                         (404, {"detail": "No source 3MF attached to this archive"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source/x.3mf"),
                         (404, {"detail": "No source 3MF attached to this archive"}))
        # Validation: extension, non-ZIP header, missing multipart.
        src = zbytes({
            "3D/3dmodel.model": "<model><mesh></mesh></model>",
            "Metadata/project_settings.config": json.dumps({
                "printable_area": ["0x0", "200x0", "200x200", "0x200"], "printable_height": "150",
                "filament_colour": ["#AAAAAA", "#BBBBBB"]}),
        })
        self.assertEqual(self.post_source(aid, "model.stl", src), (400, {"detail": "File must be a .3mf file"}))
        self.assertEqual(self.post_source(aid, "model.3mf", b"not a zip"), (400, {"detail": sim._LIB_INVALID_ZIP}))
        self.assertEqual(self.post_source(aid, "model.3mf", b"PK\x03\x04garbage"), (200, {
            "status": "uploaded", "source_3mf_path": "archives/source/model.3mf", "filename": "model.3mf"}))
        self.assertEqual(self.post_source(aid, "x.3mf", b"PK\x03\x04bad"), (200, {
            "status": "uploaded", "source_3mf_path": "archives/source/x.3mf", "filename": "x.3mf"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/source", token=None, raw=b"",
                                  ctype="multipart/form-data; boundary=zzz"),
                         (400, {"detail": "Invalid request body"}))
        # Valid upload replaces the old source file and serves the original filename.
        status, body = self.post_source(aid, "../dir/Original Project.3mf", src)
        self.assertEqual((status, body), (200, {"status": "uploaded",
                                                 "source_3mf_path": "archives/source/Original Project.3mf",
                                                 "filename": "Original Project.3mf"}))
        self.assertFalse((self.tmp / "archives/source/x.3mf").exists())
        status, headers, data = self.http.request("GET", f"/api/v1/archives/{aid}/source")
        self.assertEqual((status, data), (200, src))
        self.assertEqual(headers.get("content-type"), "application/vnd.ms-package.3dmanufacturing-3dmodel+xml")
        self.assertEqual(headers.get("content-disposition"), 'attachment; filename="Original Project.3mf"')
        self.assertEqual(headers.get("cache-control"), "no-store")
        status, headers, data = self.http.request("GET", f"/api/v1/archives/{aid}/source/whatever")
        self.assertEqual((status, data[:4]), (200, b"PK\x03\x04"))
        self.assertEqual(headers.get("content-disposition"), 'attachment; filename="whatever.3mf"')
        status, headers, _ = self.http.request("GET", f"/api/v1/archives/{aid}/source/named.3mf")
        self.assertEqual(headers.get("content-disposition"), 'attachment; filename="named.3mf"')
        # Invalid re-upload leaves the previous source attached.
        self.assertEqual(self.post_source(aid, "bad.3mf", b"nope"), (400, {"detail": sim._LIB_INVALID_ZIP}))
        self.assertEqual(self.http.request("GET", f"/api/v1/archives/{aid}/source")[2], src)
        # Capabilities: source mesh/colors/volume override archive values; archive keeps gcode.
        arc_content = zbytes({"Metadata/plate_1.gcode": b"; g",
                              "Metadata/project_settings.config": json.dumps({
                                  "printable_area": ["0x0", "350x0", "350x320", "0x320"],
                                  "printable_height": "300", "filament_colour": ["#111111"]})})
        arc2_body, arc2_ctype = multipart("g.3mf", arc_content)
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", arc2_body,
                                           {"Content-Type": arc2_ctype, "Content-Length": str(len(arc2_body))})
        self.assertEqual(status, 200, raw); aid2 = json.loads(raw.decode())["id"]
        self.assertEqual(self.post_source(aid2, "src.3mf", src)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid2}/capabilities"), (200, {
            "has_model": True, "has_gcode": True, "has_source": True,
            "build_volume": {"x": 200, "y": 200, "z": 150},
            "filament_colors": ["#AAAAAA", "#BBBBBB"],
        }))
        # Source without colors/volume falls back to archive values.
        plain_src = zbytes({"3D/3dmodel.model": "<mesh/>"})
        aid3 = self.upload_archive()
        self.assertEqual(self.post_source(aid3, "plain.3mf", plain_src)[0], 200)
        caps = self.req("GET", f"/api/v1/archives/{aid3}/capabilities")[1]
        self.assertEqual((caps["has_source"], caps["has_model"], caps["build_volume"]),
                         (True, True, {"x": 350, "y": 320, "z": 300}))
        # Missing source file on disk -> GET 404, DELETE still clears the DB and returns deleted.
        (self.tmp / "archives/source/plain.3mf").unlink()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid3}/source"),
                         (404, {"detail": "Source 3MF file not found on disk"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid3}/source"), (200, {"status": "deleted"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid3}/source"),
                         (404, {"detail": "No source 3MF attached to this archive"}))
        # Normal delete removes the stored source file.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/source"), (200, {"status": "deleted"}))
        self.assertFalse((self.tmp / "archives/source/Original Project.3mf").exists())
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source"),
                         (404, {"detail": "No source 3MF attached to this archive"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/source"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", "/api/v1/archives/9999/source"),
                         (404, {"detail": "Archive not found"}))

    def test_auth_permissions_and_sd_missing(self) -> None:
        admin = self.enable_auth()
        alice = self.make_user("alice", ["archives:create", "archives:read_all", "archives:update_all",
                                         "archives:delete_all"], "192.168.88.61")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:update_own",
                                     "archives:delete_own"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        bob_arc = self.upload_archive(token=bob)
        alice_arc = self.upload_archive(token=alice)
        src = zbytes({"3D/3dmodel.model": "<mesh/>"})
        for aid, owner, sname in ((bob_arc, bob, "bob.3mf"), (alice_arc, alice, "alice.3mf")):
            self.assertEqual(self.post_source(aid, "s.3mf", src), (401, {"detail": "Authentication required"}))
            self.assertEqual(self.post_source(aid, "s.3mf", src, token=carol),
                             (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
            self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source"),
                             (401, {"detail": "Authentication required"}))
            self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source", token=carol),
                             (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
            self.assertEqual(self.post_source(aid, sname, src, token=alice)[0], 200)
            self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source", token=owner)[0], 200)
            self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source", token=alice)[0], 200)
        # Bob cannot see or modify Alice's archive.
        self.assertEqual(self.post_source(alice_arc, "s.3mf", src, token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{alice_arc}/source", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{bob_arc}/source", token=bob),
                         (200, {"status": "deleted"}))
        # API keys: read scope for GET, no update/delete scope fails.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "src-ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/source", api_key=key_ro["key"])[0], 200)
        self.assertEqual(self.post_source(alice_arc, "s.3mf", src),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/source")[0], 200)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", f"/api/v1/archives/{alice_arc}/source"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
