"""Tests for archive timelapse video (schema v17: print_archives.timelapse_path):
POST /archives/{id}/timelapse/upload, GET/DELETE /archives/{id}/timelapse,
POST /archives/{id}/media-download-token and single-use GET /media/dl links."""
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
MP4 = b"\x00\x00\x00\x18ftypmp42timelapse"
AVI = b"RIFFAVI timelapse"
MKV = b"\x1a\x45\xdf\xa3matroska"


class ArchiveTimelapseTestCase(unittest.TestCase):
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

    def upload_archive(self, title: str = "TL Print", token: str | None = None) -> dict:
        body, ctype = multipart("tl.3mf", make_3mf(title=title))
        status, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return data if isinstance(data, dict) else json.loads(data.decode())

    def upload_video(self, archive_id: int, filename: str, content: bytes, *, token: str | None = None,
                     api_key: str | None = None, field: str = "file"):
        boundary = "----bamtl"
        body = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{field}\"; filename=\"{filename}\"\r\n"
                "Content-Type: application/octet-stream\r\n\r\n").encode() + content + \
            f"\r\n--{boundary}--\r\n".encode()
        return self.req("POST", f"/api/v1/archives/{archive_id}/timelapse/upload", token=token, api_key=api_key,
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

    def test_upload_get_delete_and_media_download_token(self) -> None:
        a = self.upload_archive()
        aid = a["id"]
        self.assertIsNone(a["timelapse_path"])
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/timelapse")[:2],
                         (404, {"detail": "Timelapse not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/timelapse")[:2],
                         (404, {"detail": "No timelapse attached to this archive"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/media-download-token")[:2],
                         (404, {"detail": "Timelapse not found"}))
        # Upload mp4; archive JSON exposes timelapse_path; GET streams with headers.
        status, body, _ = self.upload_video(aid, "clip.mp4", MP4)
        self.assertEqual((status, body), (200, {"status": "attached", "filename": "clip.mp4"}))
        rel = f"archives/{aid}/timelapse/clip.mp4"
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}")[1]["timelapse_path"], rel)
        self.assertTrue((sim.SIM_DATA / rel).is_file())
        status, raw, rh = self.req("GET", f"/api/v1/archives/{aid}/timelapse")
        self.assertEqual((status, raw, rh["content-type"]), (200, MP4, "video/mp4"))
        self.assertEqual(rh["content-disposition"],
                         "attachment; filename=\"TL Print.mp4\"; filename*=UTF-8''TL%20Print.mp4")
        self.assertEqual(rh["cache-control"], "no-cache, must-revalidate")
        self.assertRegex(rh["etag"], r'^"\d+"$')
        # Re-upload AVI (replaces old file), then MKV; media types/filename extension follow stored path.
        status, body, _ = self.upload_video(aid, "other.avi", AVI)
        self.assertEqual((status, body), (200, {"status": "attached", "filename": "other.avi"}))
        self.assertFalse((sim.SIM_DATA / rel).is_file())
        status, raw, rh = self.req("GET", f"/api/v1/archives/{aid}/timelapse")
        self.assertEqual((status, raw, rh["content-type"]),
                         (200, AVI, "video/x-msvideo"))
        self.assertIn('filename="TL Print.avi"', rh["content-disposition"])
        status, body, _ = self.upload_video(aid, "pathtest/clip2.mkv", MKV)
        self.assertEqual((status, body), (200, {"status": "attached", "filename": "clip2.mkv"}))
        status, raw, rh = self.req("GET", f"/api/v1/archives/{aid}/timelapse")
        self.assertEqual((status, raw, rh["content-type"]), (200, MKV, "video/x-matroska"))
        self.assertIn('filename="TL Print.mkv"', rh["content-disposition"])
        # Media download token: single-use stream + cosmetic filename; errors are plain text download files.
        status, tok, _ = self.req("POST", f"/api/v1/archives/{aid}/media-download-token")
        self.assertEqual(status, 200)
        self.assertEqual((tok["filename"], len(tok["token"]) > 10), ("clip2.mkv", True))
        status, raw, rh = self.req("GET", f"/api/v1/archives/{aid}/media/dl/{tok['token']}/My%20Clip.mkv")
        self.assertEqual((status, raw, rh["content-type"]), (200, MKV, "video/x-matroska"))
        self.assertEqual(rh["content-disposition"],
                         "attachment; filename=\"My Clip.mkv\"; filename*=UTF-8''My%20Clip.mkv")
        status, raw, rh = self.req("GET", f"/api/v1/archives/{aid}/media/dl/{tok['token']}/again.mkv")
        self.assertEqual((status, raw), (403, b"This download link has already been used or has expired.\n"))
        self.assertEqual(rh["content-disposition"],
                         "attachment; filename=\"download-failed.txt\"; "
                         "filename*=UTF-8''download-failed.txt")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/media/dl/bogus/x.mkv")[:2],
                         (403, b"This download link has already been used or has expired.\n"))
        # Token bound to archive; wrong archive (and missing tokens) reject.
        status, tok2, _ = self.req("POST", f"/api/v1/archives/{aid}/media-download-token")
        self.assertEqual(self.req("GET", f"/api/v1/archives/9999/media/dl/{tok2['token']}/x.mkv")[:2],
                         (403, b"This download link has already been used or has expired.\n"))
        # Token created while present, file removed before download -> no longer on disk error.
        status, tok3, _ = self.req("POST", f"/api/v1/archives/{aid}/media-download-token")
        stored = sim.SIM_DATA / self.req("GET", f"/api/v1/archives/{aid}")[1]["timelapse_path"]
        stored.unlink()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/media/dl/{tok3['token']}/x.mkv")[:2],
                         (404, b"The attached timelapse is no longer on disk.\n"))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/timelapse")[:2],
                         (404, {"detail": "Timelapse file not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/media-download-token")[:2],
                         (404, {"detail": "Timelapse file not found"}))
        # Delete clears DB/JSON and tolerates missing file; second delete 404; token for no timelapse 404 plain text.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/timelapse")[:2],
                         (200, {"status": "deleted"}))
        self.assertIsNone(self.req("GET", f"/api/v1/archives/{aid}")[1]["timelapse_path"])
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}/timelapse")[:2],
                         (404, {"detail": "No timelapse attached to this archive"}))
        status, tok4, _ = self.req("POST", f"/api/v1/archives/{aid}/media-download-token")
        self.assertEqual(status, 404)
        # Upload validation.
        for name in ("clip.mov", "CLIP.MP4", "noext"):
            self.assertEqual(self.upload_video(aid, name, MP4)[:2],
                             (400, {"detail": "File must be a video file (.mp4, .avi, .mkv)"}), name)
        self.assertEqual(self.upload_video(aid, "clip.mp4", MP4, field="other")[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/timelapse/upload", raw=b"",
                                  ctype="multipart/form-data; boundary=x")[:2],
                         (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.upload_video(9999, "clip.mp4", MP4)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}")[0], 200)
        self.assertEqual(self.upload_video(aid, "clip.mp4", MP4)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/timelapse")[:2],
                         (404, {"detail": "Archive not found"}))
        # Soft-deleted archive with token: persistence still holds row? Token endpoint rejects deletion.
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/media-download-token")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_ownership_media_tokens_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:delete_own"],
                             "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload_archive("Admin TL", token=admin)
        # Upload requires direct archives:update_all (no ownership fallback).
        self.assertEqual(self.upload_video(a["id"], "x.mp4", MP4)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.upload_video(a["id"], "x.mp4", MP4, token=carol)[:2],
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        self.assertEqual(self.upload_video(a["id"], "x.mp4", MP4, token=bob)[:2],
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        status, body, _ = self.upload_video(a["id"], "x.mp4", MP4, token=admin)
        self.assertEqual((status, body["filename"]), (200, "x.mp4"))
        # Media-token GET timelapse + header JWTs.
        url = f"/api/v1/archives/{a['id']}/timelapse"
        self.assertEqual(self.req("GET", url)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", url, token=admin)[0], 200)
        self.assertEqual(self.req("GET", url, token=alice)[0], 200)
        self.assertEqual(self.req("GET", url, token=bob)[:2], (404, {"detail": "Archive not found"}))
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(self.req("GET", f"{url}?token={m_alice['token']}")[:2], (200, MP4))
        self.assertEqual(self.req("GET", f"{url}?token={m_bob['token']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"{url}?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"{url}?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        # Media download token creation: read ownership gate; carol 403; bob admin archive 404; alice 200.
        token_url = f"/api/v1/archives/{a['id']}/media-download-token"
        self.assertEqual(self.req("POST", token_url)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", token_url, token=bob)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", token_url, token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        status, token_body, _ = self.req("POST", token_url, token=alice)
        self.assertEqual(status, 200)
        self.assertEqual(token_body["filename"], "x.mp4")
        # DELETE timelapse: delete ownership gate; carol 403; bob 404; admin 200.
        self.assertEqual(self.req("DELETE", url, token=bob)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", url, token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:delete_own or archives:delete_all"}))
        self.assertEqual(self.req("DELETE", url, token=admin)[:2], (200, {"status": "deleted"}))
        # API-key upload mapping: archives:update_all -> can_manage_archives.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_no = sim.api_keys_create(caller, {"name": "tl-no", "can_manage_archives": False,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.upload_video(a["id"], "x.mp4", MP4, api_key=key_no["key"])[:2],
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        status, key_ok = sim.api_keys_create(caller, {"name": "tl-ok", "can_manage_archives": True})
        self.assertEqual(status, 201)
        status, body, _ = self.upload_video(a["id"], "x.mp4", MP4, api_key=key_ok["key"])
        self.assertEqual((status, body), (200, {"status": "attached", "filename": "x.mp4"}))
        # API-key media tokens are rejected for timelapse streaming (no user principal).
        status, key_ro = sim.api_keys_create(caller, {"name": "tl-ro", "can_read_status": True})
        self.assertEqual(status, 201)
        status, km, _ = sim.auth_media_token(None, key_ro["key"])
        self.assertEqual(status, 200)
        self.assertEqual(self.req("GET", f"{url}?token={km['token']}")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))


if __name__ == "__main__":
    unittest.main()
