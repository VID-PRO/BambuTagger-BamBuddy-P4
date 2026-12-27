"""Tests for archive QR codes (GET /api/v1/archives/{id}/qrcode):
upstream qrcode.QRCode(box_size=10, border=2, ECC M) over the archive
download URL, natural size for default size=200, resized otherwise,
media-token auth, print_name filenames and failure contracts.
"""
from __future__ import annotations
import http.client
import io
import json
import struct
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def make_3mf(title: str | None = "QR Job") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        settings: dict[str, object] = {"layer_height": 0.2}
        if title is not None:
            settings["title"] = title
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamqr") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{filename}\"\r\n"
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8") + content + \
        f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


def png_dim(data: bytes) -> tuple[int, int]:
    assert data[:8] == b"\x89PNG\r\n\x1a\n", data[:8]
    assert data[12:16] == b"IHDR"
    return struct.unpack(">II", data[16:24])


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)

    def raw(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class ArchiveQrCodeTestCase(unittest.TestCase):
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
            payload: object = _MISSING, raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        body = raw
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.raw(method, path, body, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def upload(self, content: bytes, filename: str = "job.3mf", token: str | None = None) -> dict:
        body, ctype = multipart(filename, content)
        status, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return json.loads(data) if isinstance(data, (bytes, bytearray)) else data

    def login(self, username: str, password: str, ip: str) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip)

    def test_default_natural_png_resize_and_filename(self) -> None:
        a = self.upload(make_3mf("QR Job"))
        self.assertEqual(a["print_name"], "QR Job")
        aid = a["id"]
        url = f"http://127.0.0.1:{self.http.port}/api/v1/archives/{aid}/download"
        encoded = sim.qr_encode_modules(url)
        self.assertIsNotNone(encoded)
        _, modules = encoded
        natural = (len(modules) + 2 * 2) * 10
        status, data, headers = self.req("GET", f"/api/v1/archives/{aid}/qrcode")
        self.assertEqual(status, 200)
        self.assertEqual(headers["content-type"], "image/png")
        self.assertEqual(headers["content-disposition"],
                         "inline; filename=\"qr_QR Job.png\"; filename*=UTF-8''qr_QR%20Job.png")
        self.assertEqual(png_dim(data), (natural, natural))
        self.assertEqual(data, sim.qr_png_bytes(modules, box=10, border=2))
        # Non-200 requested sizes are resized to exactly size x size.
        for size in (128, 300):
            status, data, _ = self.req("GET", f"/api/v1/archives/{aid}/qrcode?size={size}")
            self.assertEqual(status, 200)
            self.assertEqual(png_dim(data), (size, size))
            self.assertEqual(data, sim.qr_sized_png(url, 10, 2, size))
        # Matching the natural dimension keeps the natural rendering.
        status, data, _ = self.req("GET", f"/api/v1/archives/{aid}/qrcode?size={natural}")
        self.assertEqual((status, png_dim(data)), (200, (natural, natural)))
        # Query sizes accept Python-int whitespace/plus/minus forms; invalid -> 422, bounds -> 500.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/qrcode?size=+64")[0], 200)
        self.assertEqual(png_dim(self.req("GET", f"/api/v1/archives/{aid}/qrcode?size=64")[1]), (64, 64))
        for bad in ("abc", "1.5", "", "64x"):
            self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/qrcode?size={bad}")[:2],
                             (422, {"detail": "Invalid request"}), bad)
        for bad_size in ("0", "-1", "1025", "999999999999999999999999"):
            self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/qrcode?size={bad_size}")[:2],
                             (500, {"detail": "Failed to generate QR code"}), bad_size)
        # Empty/missing print_name falls back to archive id; unicode uses RFC 5987 filename*.
        con = sim.db_connect()
        try:
            con.execute("UPDATE print_archives SET print_name = NULL WHERE id = ?", (aid,))
            con.commit()
        finally:
            con.close()
        status, _, headers = self.req("GET", f"/api/v1/archives/{aid}/qrcode")
        self.assertEqual(status, 200)
        self.assertEqual(headers["content-disposition"],
                         f"inline; filename=\"qr_{aid}.png\"; filename*=UTF-8''qr_{aid}.png")
        b = self.upload(make_3mf("Caf\u00e9 / \u6a21\u578b"), "unicode.3mf")
        status, _, headers = self.req("GET", f"/api/v1/archives/{b['id']}/qrcode")
        self.assertEqual(status, 200)
        self.assertEqual(headers["content-disposition"],
                         "inline; filename=\"qr_Caf / .png\"; "
                         "filename*=UTF-8''qr_Caf%C3%A9%20/%20%E6%A8%A1%E5%9E%8B.png")
        # Missing, malformed, soft-deleted archives and wrong methods.
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/qrcode")[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/abc/qrcode")[:2], (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/qrcode")[:2],
                         (404, {"detail": "Archive not found"}))
        # Detached host header feeds the encoded URL.
        conn = http.client.HTTPConnection("127.0.0.1", self.http.port, timeout=30)
        try:
            conn.putrequest("GET", f"/api/v1/archives/{b['id']}/qrcode", skip_host=True)
            conn.putheader("Host", "printer.local:8080")
            conn.endheaders()
            resp = conn.getresponse()
            body = resp.read()
            self.assertEqual(resp.status, 200)
        finally:
            conn.close()
        host_url = f"http://printer.local:8080/api/v1/archives/{b['id']}/download"
        _, host_modules = sim.qr_encode_modules(host_url)
        self.assertEqual(body, sim.qr_png_bytes(host_modules, box=10, border=2))

    def test_media_token_and_ownership(self) -> None:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own",
                                     "archives:update_own", "archives:delete_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        # Anonymous / pub consumer: header gate returns 401 like thumbnail.
        a = self.upload(make_3mf("Admin QR"), "admin.3mf", token=admin)
        b = self.upload(make_3mf("Bob QR"), "bob.3mf", token=bob)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode")[:2],
                         (401, {"detail": "Authentication required"}))
        # Header JWTs use the normal ownership gate.
        status, data, headers = self.req("GET", f"/api/v1/archives/{b['id']}/qrcode", token=bob)
        self.assertEqual((status, png_dim(data)[0] > 200, headers["content-type"]),
                         (200, True, "image/png"))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode", token=bob)[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode", token=alice)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode", token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        # Media tokens: bob only sees his own; alice all; carol lacks permissions; bogus/empty 401.
        status, m_admin, _ = sim.auth_media_token(f"Bearer {admin}")
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        for token, expect_id in ((m_admin["token"], a["id"]), (m_bob["token"], b["id"]),
                                 (m_alice["token"], a["id"])):
            status, data, headers = self.req("GET", f"/api/v1/archives/{expect_id}/qrcode?token={token}")
            self.assertEqual((status, headers["content-type"]), (200, "image/png"))
            self.assertEqual(png_dim(data)[0] > 200, True)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode?token={m_bob['token']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode?token=")[0], 401)
        # API-key minted media tokens are rejected (no user principal).
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "qr-key", "can_read_status": True,
                                                   "can_manage_archives": True})
        self.assertEqual(status, 201)
        status, km, _ = sim.auth_media_token(None, key["key"])
        self.assertEqual(status, 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode?token={km['token']}")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        # Soft-deleted archive is hidden even with a read-all media token.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}", token=admin)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/qrcode?token={m_alice['token']}")[:2],
                         (404, {"detail": "Archive not found"}))


if __name__ == "__main__":
    unittest.main()
