"""Tests for archive result photos (schema v16: print_archives.photos):
POST /archives/{id}/photos, GET/DELETE /archives/{id}/photos/{filename},
`.jpg/.jpeg/.png/.webp` validation, media-token serving and ownership gates."""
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
from test_simulator_archives import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
PNG = b"\x89PNG\r\n\x1a\nphoto-png"
JPG = b"\xff\xd8\xffphoto-jpg"
WEBP = b"RIFFphoto-webp"


class ArchivePhotosTestCase(unittest.TestCase):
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
            raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, raw, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def upload_archive(self, title: str = "Photo Archive", token: str | None = None) -> dict:
        body, ctype = multipart("photo.3mf", make_3mf(title=title))
        status, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return data if isinstance(data, dict) else json.loads(data.decode())

    def upload_photo(self, archive_id: int, filename: str, content: bytes, *, token: str | None = None,
                     field: str = "file", api_key: str | None = None):
        boundary = "----bamphoto"
        body = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{field}\"; filename=\"{filename}\"\r\n"
                "Content-Type: application/octet-stream\r\n\r\n").encode() + content + \
            f"\r\n--{boundary}--\r\n".encode()
        return self.req("POST", f"/api/v1/archives/{archive_id}/photos", token=token, api_key=api_key,
                        raw=body, ctype=f"multipart/form-data; boundary={boundary}")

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

    def test_upload_get_delete_lifecycle(self) -> None:
        a = self.upload_archive()
        aid = a["id"]
        self.assertIsNone(a["photos"])
        status, body, _ = self.upload_photo(aid, "Result.PNG", PNG)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["status"], "uploaded")
        name1 = body["filename"]
        self.assertRegex(name1, r"^[0-9a-f]{8}\.png$")
        self.assertEqual(body["photos"], [name1])
        status, body, _ = self.upload_photo(aid, "top.JPG", JPG)
        self.assertEqual(status, 200)
        name2 = body["filename"]
        self.assertRegex(name2, r"^[0-9a-f]{8}\.jpg$")
        status, body, _ = self.upload_photo(aid, "side.webp", WEBP)
        self.assertEqual(status, 200)
        name3 = body["filename"]
        self.assertEqual(body["photos"], [name1, name2, name3])
        # Archive JSON reflects the photos list; extra_data stays null.
        status, archive, _ = self.req("GET", f"/api/v1/archives/{aid}")
        self.assertEqual((status, archive["photos"], archive["extra_data"]), (200, [name1, name2, name3], None))
        # GET serves bytes with extension content type and Cache-Control.
        for name, data, ctype in ((name1, PNG, "image/png"), (name2, JPG, "image/jpeg"), (name3, WEBP, "image/webp")):
            status, raw, rh = self.req("GET", f"/api/v1/archives/{aid}/photos/{name}")
            self.assertEqual((status, raw, rh["content-type"], rh["cache-control"]),
                             (200, data, ctype, "no-cache"))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/photos/nope.png")[:2],
                         (404, {"detail": "Photo not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/photos/..%2Fsecret.png")[:2],
                         (404, {"detail": "Photo not found"}))
        # Stored on disk under archives/<id>/photos.
        self.assertTrue((sim.SIM_DATA / "archives" / str(aid) / "photos" / name1).is_file())
        # Delete middle; remaining list returned; file removed.
        status, body, _ = self.req("DELETE", f"/api/v1/archives/{aid}/photos/{name2}")
        self.assertEqual((status, body), (200, {"status": "deleted", "photos": [name1, name3]}))
        self.assertFalse((sim.SIM_DATA / "archives" / str(aid) / "photos" / name2).is_file())
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/photos/{name2}")[:2],
                         (404, {"detail": "Photo not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/photos/{name2}")[:2],
                         (404, {"detail": "Photo not found"}))
        # Deleting the last photos sets DB/JSON photos to null.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/photos/{name1}")[:2],
                         (200, {"status": "deleted", "photos": [name3]}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/photos/{name3}")[:2],
                         (200, {"status": "deleted", "photos": None}))
        self.assertIsNone(self.req("GET", f"/api/v1/archives/{aid}")[1]["photos"])
        # Validation: extension allowlist (case-insensitive), missing/bad multipart, unknown field.
        for filename in ("anim.gif", "doc.txt", "noext", ""):
            self.assertEqual(self.upload_photo(aid, filename, b"data")[:2],
                             (400, {"detail": "File must be an image (.jpg, .jpeg, .png, .webp)"}), filename)
        self.assertEqual(self.upload_photo(aid, "x.png", b"data", field="other")[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/photos", raw=b"",
                                  ctype="multipart/form-data; boundary=x")[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}")[1]["photos"], None)
        # Missing/malformed/soft-deleted archive.
        self.assertEqual(self.upload_photo(9999, "a.png", PNG)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/photos/a.png")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", "/api/v1/archives/9999/photos/a.png")[:2],
                         (404, {"detail": "Archive not found"}))
        status, body, _ = self.upload_photo(aid, "keep.jpeg", JPG)
        name4 = body["filename"]
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}")[0], 200)
        for method, path in (("GET", f"/api/v1/archives/{aid}/photos/{name4}"),
                             ("DELETE", f"/api/v1/archives/{aid}/photos/{name4}")):
            self.assertEqual(self.req(method, path)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.upload_photo(aid, "x.png", PNG)[:2], (404, {"detail": "Archive not found"}))

    def test_ownership_media_token_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:update_own",
                                     "archives:delete_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload_archive("Admin Photo", token=admin)
        b = self.upload_archive("Bob Photo", token=bob)
        # Upload gates: anonymous 401; carol 403; bob cannot upload to admin archive (404).
        self.assertEqual(self.upload_photo(a["id"], "a.png", PNG)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.upload_photo(a["id"], "a.png", PNG, token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        self.assertEqual(self.upload_photo(a["id"], "a.png", PNG, token=bob)[:2],
                         (404, {"detail": "Archive not found"}))
        status, body, _ = self.upload_photo(a["id"], "a.png", PNG, token=admin)
        self.assertEqual(status, 200)
        aname = body["filename"]
        status, body, _ = self.upload_photo(b["id"], "b.png", PNG, token=bob)
        self.assertEqual(status, 200)
        bname = body["filename"]
        # Media-token GET gate (or JWT header via normal ownership gate).
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/photos/{aname}")[:2],
                         (401, {"detail": "Authentication required"}))
        status, data, _ = self.req("GET", f"/api/v1/archives/{a['id']}/photos/{aname}", token=alice)
        self.assertEqual((status, data), (200, PNG))
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{b['id']}/photos/{bname}?token={m_bob['token']}")[:2],
                         (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/photos/{aname}?token={m_bob['token']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/photos/{aname}?token={m_alice['token']}")[:2],
                         (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/photos/{aname}?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/photos/{aname}?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        # Delete gates: bob cannot delete admin photo (404); carol lacks permission (403); own allowed.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}/photos/{aname}", token=bob)[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}/photos/{bname}", token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:delete_own or archives:delete_all"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}/photos/{bname}", token=bob)[:2],
                         (200, {"status": "deleted", "photos": None}))
        # API-key upload mapping: can_manage_archives required; token-ownerless photo still readable by admin.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_no = sim.api_keys_create(caller, {"name": "ph-no", "can_manage_archives": False,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.upload_photo(a["id"], "a.png", PNG, api_key=key_no["key"])[:2],
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        status, key_ok = sim.api_keys_create(caller, {"name": "ph-ok", "can_manage_archives": True,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        status, body, _ = self.upload_photo(a["id"], "api.png", PNG, api_key=key_ok["key"])
        self.assertEqual(status, 200, body)
        self.assertEqual(body["photos"][-1], body["filename"])


if __name__ == "__main__":
    unittest.main()
