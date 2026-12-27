"""Tests for GET /api/v1/archives/{id}/plate-preview (slicer plate image
heuristic, invalid/missing files, media-token and ownership gates)."""
from __future__ import annotations
import io
import json
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_archives import _Http, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def make_zip(extra: list[tuple[str, bytes]], slice_xml: str | None = None) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": "Plate Preview"}))
        if slice_xml is not None:
            zf.writestr("Metadata/slice_info.config", slice_xml)
        for name, data in extra:
            zf.writestr(name, data)
    return buf.getvalue()


class PlatePreviewTestCase(unittest.TestCase):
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
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def upload(self, content: bytes) -> dict:
        body, ctype = multipart("pp.3mf", content)
        st, data, _ = self.req("POST", "/api/v1/archives/upload", raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str) -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> str:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        return self.login(username, USER_PASSWORD, ip)

    def test_plate_preview_selection_fallbacks_and_errors(self) -> None:
        p1, p2, p3, th = b"plate-1", b"plate-2", b"plate-03", b"thumbnail"
        cases = [
            ([("Metadata/plate_1.png", p1), ("Metadata/plate_2.png", p2), ("Metadata/thumbnail.png", th)],
             '<config><plate><metadata key="index" value="2"/></plate></config>', p2),
            ([("Metadata/plate_1.png", p1), ("Metadata/plate_2.png", p2)],
             "<config><plate><broken", p1),
            ([("Metadata/plate_1.png", p1), ("Metadata/plate_2.png", p2)],
             '<config><plate><metadata key="index" value="abc"/></plate></config>', p1),
            ([("Metadata/plate_03_small.png", b"small"), ("Metadata/plate_03.png", p3)], None, p3),
            ([("Metadata/thumbnail.png", th)],
             '<config><plate><metadata key="index" value="4"/></plate></config>', th),
        ]
        for extra, slice_xml, expected in cases:
            a = self.upload(make_zip(extra, slice_xml))
            st, raw, rh = self.req("GET", f"/api/v1/archives/{a['id']}/plate-preview")
            self.assertEqual((st, raw, rh["content-type"]), (200, expected, "image/png"))
        empty = self.upload(make_zip([("Metadata/plate_1_small.png", b"small")]))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{empty['id']}/plate-preview")[:2],
                         (404, {"detail": "No plate preview found in 3MF file"}))
        # Invalid archive ZIP on disk -> 400; missing file -> 404 File not found.
        broken = self.upload(make_zip([("Metadata/plate_1.png", p1)]))
        rel = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (broken["id"],))[0]["file_path"]
        (sim.SIM_DATA / rel).write_bytes(b"not a zip")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{broken['id']}/plate-preview")[:2],
                         (400, {"detail": "Invalid 3MF file"}))
        (sim.SIM_DATA / rel).unlink()
        self.assertEqual(self.req("GET", f"/api/v1/archives/{broken['id']}/plate-preview")[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/plate-preview")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/abc/plate-preview")[:2],
                         (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{broken['id']}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{broken['id']}/plate-preview")[:2],
                         (404, {"detail": "Archive not found"}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", f"/api/v1/archives/{empty['id']}/plate-preview")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_media_token_and_ownership(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        body, ctype = multipart("a.3mf", make_zip([("Metadata/plate_1.png", b"img")]))
        st, data, _ = self.req("POST", "/api/v1/archives/upload", token=admin, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        aid = data["id"]
        url = f"/api/v1/archives/{aid}/plate-preview"
        self.assertEqual(self.req("GET", url)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", url, token=bob)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", url, token=alice)[:2], (200, b"img"))
        st, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        st, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        st, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(self.req("GET", f"{url}?token={m_alice['token']}")[:2], (200, b"img"))
        self.assertEqual(self.req("GET", f"{url}?token={m_bob['token']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"{url}?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"{url}?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))


if __name__ == "__main__":
    unittest.main()
