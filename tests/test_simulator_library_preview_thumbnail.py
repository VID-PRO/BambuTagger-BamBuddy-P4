"""Tests for POST /api/v1/library/files/{id}/preview-thumbnail (client-rendered
PNG previews for non-3MF file types, one-time storage, validation)."""
from __future__ import annotations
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
from test_simulator_library import _Http, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def make_png(width: int, height: int, body: bytes = b"") -> bytes:
    return (b"\x89PNG\r\n\x1a\n" + (13).to_bytes(4, "big") + b"IHDR" +
            width.to_bytes(4, "big") + height.to_bytes(4, "big") +
            b"\x08\x06\x00\x00\x00" + b"\x00\x00\x00\x00" + body)


class LibraryPreviewThumbnailTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None, raw: bytes | None = None,
            ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, raw, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def insert_file(self, filename: str, file_type: str, created_by: int | None = None) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO library_files (filename, file_path, file_type, file_size, created_by_id) "
                "VALUES (?, ?, ?, 0, ?)", (filename, f"library/{filename}", file_type, created_by))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def upload_thumb(self, file_id: int, content: bytes, token: str | None = None,
                     field: str = "thumbnail", filename: str = "preview.png"):
        body, ctype = multipart(filename, content)
        if field != "file":
            body = body.replace(b'name="file"', f'name="{field}"'.encode(), 1)
        return self.req("POST", f"/api/v1/library/files/{file_id}/preview-thumbnail",
                        token=token, raw=body, ctype=ctype)[:2]

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip), int(u["id"])

    def test_preview_thumbnail_lifecycle_and_validation(self) -> None:
        step = self.insert_file("model.step", "step")
        pdf = self.insert_file("doc.pdf", "pdf")
        three = self.insert_file("plain.3mf", "3mf")
        url = f"/api/v1/library/files/{step}/preview-thumbnail"
        png16 = make_png(16, 16, b"valid-ish")
        self.assertEqual(self.upload_thumb(9999, png16), (404, {"detail": "File not found"}))
        self.assertEqual(self.upload_thumb(three, png16),
                         (400, {"detail": "File type does not accept client-rendered thumbnails"}))
        self.assertEqual(self.upload_thumb(step, b"not-an-image"),
                         (400, {"detail": "Invalid thumbnail image"}))
        self.assertEqual(self.upload_thumb(step, b"\xff\xd8\xff\xe0jpegdata"),
                         (400, {"detail": "Thumbnail must be a PNG image"}))
        self.assertEqual(self.upload_thumb(step, b"GIF89a"),
                         (400, {"detail": "Thumbnail must be a PNG image"}))
        self.assertEqual(self.upload_thumb(step, b"\x89PNG\r\n\x1a\nshort"),
                         (400, {"detail": "Invalid thumbnail image"}))
        self.assertEqual(self.upload_thumb(step, make_png(2049, 10)),
                         (400, {"detail": "Thumbnail image dimensions too large"}))
        self.assertEqual(self.upload_thumb(step, make_png(0, 10)),
                         (400, {"detail": "Invalid thumbnail image"}))
        self.assertEqual(self.upload_thumb(step, make_png(10, 10) + b"x" * (2 * 1024 * 1024 + 1)),
                         (413, {"detail": "Thumbnail too large"}))
        # Wrong multipart field name / missing field.
        self.assertEqual(self.upload_thumb(step, png16, field="other"),
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", url, ctype="multipart/form-data")[:2],
                         (400, {"detail": "Invalid request body"}))
        # First valid render is stored; subsequent uploads never replace it.
        st, body = self.upload_thumb(step, png16)
        self.assertEqual((st, body), (200, {"updated": True}))
        info = self.req("GET", f"/api/v1/library/files/{step}")[1]
        rel = info["thumbnail_path"]
        self.assertRegex(rel, r"^library/thumbnails/[0-9a-f]{32}\.png$")
        stored = sim.SIM_DATA / rel
        self.assertEqual(stored.read_bytes(), png16)
        st, raw, rh = self.req("GET", f"/api/v1/library/files/{step}/thumbnail")
        self.assertEqual((st, raw, rh["content-type"]), (200, png16, "image/png"))
        self.assertEqual(self.upload_thumb(step, b"invalid"),
                         (200, {"updated": False}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{step}")[1]["thumbnail_path"], rel)
        self.assertEqual(stored.read_bytes(), png16)
        # Larger (but <= 2048 edge) PNG accepted and stored; PDF type allowed too.
        big_png = make_png(1024, 600, b"big")
        st, body = self.upload_thumb(pdf, big_png)
        self.assertEqual((st, body), (200, {"updated": True}))
        pdf_rel = self.req("GET", f"/api/v1/library/files/{pdf}")[1]["thumbnail_path"]
        self.assertEqual((sim.SIM_DATA / pdf_rel).read_bytes(), big_png)
        # SD missing.
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", url)[:2], (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_preview_thumbnail_permissions(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        bob, bob_id = self.make_user("bob", ["library:update_own"], "192.168.88.61")
        carol, _ = self.make_user("carol", ["library:read_own"], "192.168.88.62")
        alice, _ = self.make_user("alice", ["library:update_all"], "192.168.88.63")
        admin_file = self.insert_file("admin.step", "step", None)
        bob_file = self.insert_file("bob.pdf", "pdf", bob_id)
        png = make_png(8, 8)
        self.assertEqual(self.upload_thumb(admin_file, png),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.upload_thumb(admin_file, png, bob),
                         (403, {"detail": "You can only update your own files"}))
        self.assertEqual(self.upload_thumb(bob_file, png, carol),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.upload_thumb(bob_file, png, bob), (200, {"updated": True}))
        self.assertEqual(self.upload_thumb(admin_file, png, alice), (200, {"updated": True}))
        self.assertIsNotNone(self.req("GET", f"/api/v1/library/files/{admin_file}", token=admin)[1]["thumbnail_path"])


if __name__ == "__main__":
    unittest.main()
