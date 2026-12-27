"""Tests for GET /api/v1/archives/{id}/capabilities (mirrors
bamthreemf::extract_capabilities + archives.py route; docs/ARCHIVES.md)."""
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


def multipart(filename: str, content: bytes, boundary: str = "----bamcaps") -> tuple[bytes, str]:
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


class ArchiveCapabilitiesTestCase(unittest.TestCase):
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

    def req(self, path: str, *, token: str | None = None, api_key: str | None = None):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        status, rh, raw = self.http.request("GET", path, None, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def upload(self, filename: str, content: bytes, token: str | None = None) -> int:
        self._seq += 1
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())["id"]

    def test_mesh_gcode_slice_colors_build_volume(self) -> None:
        content = zbytes({
            "3D/3dmodel.model": "<model><resources><mesh></mesh></resources></model>",
            "Metadata/plate_1.gcode": "; g",
            "Metadata/project_settings.config": json.dumps({
                "title": "Caps", "printable_area": ["0x0", "350x0", "350x320", "0x320"],
                "printable_height": "300", "filament_colour": ["#111111", "#222222", "#333333", "#444444"]}),
            "Metadata/slice_info.config": (
                "<config><plate>"
                "<filament id=\"1\" color=\"#111111\" used_g=\"2\"/>"
                "<filament id=\"2\" color=\"#222222\" used_g=\"0\"/>"
                "<filament id=\"x\" color=\"#999999\" used_g=\"5\"/>"
                "<filament id=\"1\" color=\"#AAAAAA\" used_g=\"1\"/>"
                "<mixed_filament id=\"4\" color=\"#444444\"/>"
                "<mixed_filament id=\"1\" color=\"#BBBBBB\"/>"
                "</plate></config>"),
        })
        aid = self.upload("caps.3mf", content)
        self.assertEqual(self.req(f"/api/v1/archives/{aid}/capabilities"), (200, {
            "has_model": True, "has_gcode": True, "has_source": False,
            "build_volume": {"x": 350, "y": 320, "z": 300},
            "filament_colors": ["#AAAAAA", "#00AE42", "#00AE42", "#444444"],
        }))
        # No mesh keyword, no gcode, no slice_info -> project colors fallback, default volume.
        plain = zbytes({
            "3D/3dmodel.model": "<model></model>",
            "Metadata/project_settings.config": json.dumps({
                "title": "Plain", "filament_colour": ["#AABBCC", "", 5, "#DDEEFF"]}),
        })
        pid = self.upload("plain.3mf", plain)
        self.assertEqual(self.req(f"/api/v1/archives/{pid}/capabilities"), (200, {
            "has_model": False, "has_gcode": False, "has_source": False,
            "build_volume": {"x": 256, "y": 256, "z": 256},
            "filament_colors": ["#AABBCC", "#DDEEFF"],
        }))
        # Malformed slice_info -> fallback project colors; malformed project -> defaults.
        mal = self.upload("mal.3mf", zbytes({"Metadata/slice_info.config": "<bad",
                                             "Metadata/project_settings.config": json.dumps({"filament_colour": ["#123456"]})}))
        self.assertEqual(self.req(f"/api/v1/archives/{mal}/capabilities")[1]["filament_colors"], ["#123456"])
        badcfg = self.upload("bad.3mf", zbytes({"Metadata/project_settings.config": "{bad"}))
        self.assertEqual(self.req(f"/api/v1/archives/{badcfg}/capabilities"), (200, {
            "has_model": False, "has_gcode": False, "has_source": False,
            "build_volume": {"x": 256, "y": 256, "z": 256}, "filament_colors": [],
        }))

    def test_errors_permissions_and_sd_missing(self) -> None:
        admin = self.enable_auth()
        alice = self.make_user("alice", ["archives:create", "archives:read_all"], "192.168.88.61")
        bob = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        content = zbytes({"Metadata/project_settings.config": json.dumps({"title": "Ref"})})
        bob_arc = self.upload("bob.3mf", content, token=bob)
        alice_arc = self.upload("alice.3mf", content, token=alice)
        # Validation/ownership gates before file read.
        for path, owner_tok in ((f"/api/v1/archives/{bob_arc}/capabilities", bob),
                                (f"/api/v1/archives/{alice_arc}/capabilities", alice)):
            self.assertEqual(self.req(path), (401, {"detail": "Authentication required"}))
            self.assertEqual(self.req(path, token=carol),
                             (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
            self.assertEqual(self.req(path, token=alice)[0], 200)
            self.assertEqual(self.req(path, token=owner_tok)[0], 200)
        self.assertEqual(self.req(f"/api/v1/archives/{alice_arc}/capabilities", token=bob),
                         (404, {"detail": "Archive not found"}))
        # Unknown / malformed id.
        self.assertEqual(self.req("/api/v1/archives/9999/capabilities", token=alice),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("/api/v1/archives/0/capabilities", token=alice), (404, {"detail": "Not Found"}))
        # Missing bytes on disk -> 404 File not found.
        rows = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (alice_arc,))
        (self.tmp / rows[0]["file_path"]).unlink()
        self.assertEqual(self.req(f"/api/v1/archives/{alice_arc}/capabilities", token=alice),
                         (404, {"detail": "File not found"}))
        # Invalid zip on disk -> 400 Invalid 3MF file.
        (self.tmp / rows[0]["file_path"]).write_bytes(b"not a zip")
        self.assertEqual(self.req(f"/api/v1/archives/{alice_arc}/capabilities", token=alice),
                         (400, {"detail": "Invalid 3MF file"}))
        # API keys: read scope maps can_read_status.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "caps-ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        status2, key_no = sim.api_keys_create(admin_caller, {"name": "caps-none", "can_read_status": False,
                                                             "can_manage_archives": True})
        self.assertEqual((status, status2), (201, 201))
        self.assertEqual(self.req(f"/api/v1/archives/{bob_arc}/capabilities", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req(f"/api/v1/archives/{bob_arc}/capabilities", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.req(f"/api/v1/archives/{bob_arc}/capabilities")[0], 200)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req(f"/api/v1/archives/{bob_arc}/capabilities"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
