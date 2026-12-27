"""Tests for library file result photos (POST/GET/DELETE
/api/v1/library/files/{id}/photos*): extension/size validation, stored files
under library/photos/<id>/, photos list in responses, list photo_count,
media-token/ownership gates and delete semantics."""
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
from test_simulator_library import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


class LibraryPhotosTestCase(unittest.TestCase):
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

    def upload_file(self, title: str = "Photo Model", token: str | None = None) -> dict:
        body, ctype = multipart("model.3mf", make_3mf(title))
        st, data, _ = self.req("POST", "/api/v1/library/files", token=token, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

    def upload_photo(self, file_id: int, name: str, content: bytes, token: str | None = None):
        body, ctype = multipart(name, content)
        return self.req("POST", f"/api/v1/library/files/{file_id}/photos", token=token, raw=body, ctype=ctype)[:2]

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, g)
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        self.assertEqual(st, 201, u)
        return self.login(username, USER_PASSWORD, ip)

    def test_photo_lifecycle_validation_and_response_fields(self) -> None:
        lib = self.upload_file()
        fid = lib["id"]
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}")[1]["photos"], [])
        listing = self.req("GET", "/api/v1/library/files")[1]
        self.assertEqual(listing[0]["photo_count"], 0)
        # Validation and error cases.
        self.assertEqual(self.upload_photo(fid, "pic.txt", b"x"),
                         (400, {"detail": "File must be an image (.jpg, .jpeg, .png, .webp)"}))
        self.assertEqual(self.upload_photo(9999, "pic.jpg", b"x"), (404, {"detail": "File not found"}))
        body, ctype = multipart("pic.jpg", b"x")
        self.assertEqual(self.req("POST", f"/api/v1/library/files/{fid}/photos", raw=b"bad", ctype=ctype)[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", f"/api/v1/library/files/{fid}/photos", ctype="multipart/form-data")[:2],
                         (400, {"detail": "Invalid request body"}))
        huge = b"a" * (10 * 1024 * 1024 + 1)
        self.assertEqual(self.upload_photo(fid, "huge.jpg", huge),
                         (413, {"detail": "Photo too large (max 10 MB)"}))
        # Upload first JPG (uppercase extension / path stripped -> lowercase ext).
        st, up1 = self.upload_photo(fid, "C:\\Users\\x\\Result.JPG", b"jpeg-bytes")
        self.assertEqual(st, 200, up1)
        name1 = up1["filename"]
        self.assertRegex(name1, r"^[0-9a-f]{8}\.jpg$")
        self.assertEqual((up1["status"], up1["photos"]), ("uploaded", [name1]))
        path1 = sim.SIM_DATA / "library" / "photos" / str(fid) / name1
        self.assertEqual(path1.read_bytes(), b"jpeg-bytes")
        st, up2 = self.upload_photo(fid, "second.png", b"png-bytes")
        self.assertEqual(st, 200, up2)
        name2 = up2["filename"]
        self.assertRegex(name2, r"^[0-9a-f]{8}\.png$")
        self.assertEqual(up2["photos"], [name1, name2])
        # Responses expose photos and photo_count.
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}")[1]["photos"], [name1, name2])
        self.assertEqual(self.req("GET", "/api/v1/library/files")[1][0]["photo_count"], 2)
        # GET photo serving and errors.
        st, raw, rh = self.req("GET", f"/api/v1/library/files/{fid}/photos/{name1}")
        self.assertEqual((st, raw, rh["content-type"]), (200, b"jpeg-bytes", "image/jpeg"))
        st, raw, rh = self.req("GET", f"/api/v1/library/files/{fid}/photos/{name2}")
        self.assertEqual((st, raw, rh["content-type"], rh["cache-control"]),
                         (200, b"png-bytes", "image/png", "no-cache"))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}/photos/nope.jpg")[:2],
                         (404, {"detail": "Photo not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}/photos/..%2Fsecret")[:2],
                         (404, {"detail": "Photo not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/9999/photos/{name1}")[:2],
                         (404, {"detail": "File not found"}))
        # Delete photo: returned list is [] when empty; disk file removed.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}/photos/nope.jpg")[:2],
                         (404, {"detail": "Photo not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/9999/photos/{name1}")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}/photos/{name1}")[:2],
                         (200, {"status": "deleted", "photos": [name2]}))
        self.assertFalse(path1.exists())
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}")[1]["photos"], [name2])
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}/photos/{name2}")[:2],
                         (200, {"status": "deleted", "photos": []}))
        self.assertFalse((sim.SIM_DATA / "library" / "photos" / str(fid) / name2).exists())
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}")[1]["photos"], [])
        self.assertEqual(self.req("GET", "/api/v1/library/files")[1][0]["photo_count"], 0)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}/photos/{name2}")[:2],
                         (404, {"detail": "Photo not found"}))
        # Soft-deleted file is not photo-addressable.
        st, up3 = self.upload_photo(fid, "again.webp", b"webp-bytes")
        self.assertEqual((st, up3["photos"]), (200, [up3["filename"]]))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{fid}/photos/{up3['filename']}")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{fid}/photos/{up3['filename']}")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.upload_photo(fid, "late.jpg", b"x"), (404, {"detail": "File not found"}))

    def test_photo_permissions_and_media_tokens(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        bob = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own"],
                             "192.168.88.61")
        alice = self.make_user("alice", ["library:read_all", "library:update_all"], "192.168.88.62")
        carol = self.make_user("carol", ["library:read_own"], "192.168.88.63")
        dave = self.make_user("dave", ["printers:read"], "192.168.88.64")
        admin_file = self.upload_file("Admin Model", admin)
        bob_file = self.upload_file("Bob Model", bob)
        afid, bfid = admin_file["id"], bob_file["id"]
        # Upload permission gates and ownership rules.
        self.assertEqual(self.upload_photo(bfid, "a.jpg", b"a"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.upload_photo(afid, "a.jpg", b"a", bob),
                         (403, {"detail": "You can only update your own files"}))
        self.assertEqual(self.upload_photo(bfid, "a.jpg", b"a", carol),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.upload_photo(bfid, "a.jpg", b"a", dave),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        st, up_bob = self.upload_photo(bfid, "bob.jpg", b"bob-photo", bob)
        self.assertEqual(st, 200, up_bob)
        bname = up_bob["filename"]
        st, up_alice = self.upload_photo(bfid, "alice.png", b"alice-photo", alice)
        self.assertEqual(st, 200, up_alice)
        aname = up_alice["filename"]
        st, up_admin = self.upload_photo(afid, "admin.jpg", b"admin-photo", admin)
        self.assertEqual(st, 200, up_admin)
        admname = up_admin["filename"]
        # Read/delete ownership.
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}", token=bob)[:2],
                         (200, b"bob-photo"))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}", token=carol)[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}", token=dave)[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{afid}/photos/{admname}",
                                  token=bob)[:2],
                         (403, {"detail": "You can only update your own files"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{bfid}/photos/{bname}", token=carol)[:2],
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        # Media tokens: read_all/own + active user + library permissions.
        st, tok_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        st2, tok_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        st3, tok_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        st4, tok_dave, _ = sim.auth_media_token(f"Bearer {dave}")
        self.assertEqual((st, st2, st3, st4), (200, 200, 200, 200))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}?token={tok_alice['token']}")[:2],
                         (200, b"bob-photo"))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}?token={tok_bob['token']}")[:2],
                         (200, b"bob-photo"))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}?token={tok_carol['token']}")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}?token={tok_dave['token']}")[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{bname}?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        # Alice (update_all) deletes bob's photo; bob deletes his remaining photo.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{bfid}/photos/{bname}", token=alice)[:2],
                         (200, {"status": "deleted", "photos": [aname]}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{bfid}/photos/{aname}", token=bob)[:2],
                         (200, {"status": "deleted", "photos": []}))
        # SD missing.
        st, _, _ = sim.auth_disable(f"Bearer {admin}")
        self.assertEqual(st, 200)
        st, up_keep = self.upload_photo(bfid, "keep.png", b"keep")
        self.assertEqual(st, 200, up_keep)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.upload_photo(bfid, "x.jpg", b"x"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{bfid}/photos/{up_keep['filename']}")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{bfid}/photos/{up_keep['filename']}")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
