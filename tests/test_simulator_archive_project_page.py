"""Tests for archive project-page metadata and embedded project images
(GET/PATCH /api/v1/archives/{id}/project-page,
GET /api/v1/archives/{id}/project-image/{path}), mirroring upstream
ProjectPageParser (mesh skipping, repeated HTML entity decoding, RFC 5987
filenames, ZIP metadata rewrite and media-token gates).
"""
from __future__ import annotations
import io
import json
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_archives import _Http, multipart  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def make_zip(entries: list[tuple[str, bytes]], model: str | None = None) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        if model is not None:
            zf.writestr("3D/3dmodel.model", model.encode("utf-8"))
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": "Page"}))
        for name, data in entries:
            zf.writestr(name, data)
    return buf.getvalue()


MODEL = """<?xml version="1.0" encoding="UTF-8"?>
<model unit="millimeter">
 <metadata name="Title">  Caf&#233; &amp;amp; Bar  </metadata>
 <metadata name="Description">Line1 &lt;b&gt;bold&lt;/b&gt;&nbsp;end</metadata>
 <metadata name="Designer"></metadata>
 <metadata name="DesignerUserId">User &amp; &#x31;23</metadata>
 <metadata name="License">MIT</metadata>
 <metadata name="License"></metadata>
 <metadata name="Copyright" extra="1">Copy &amp; Co</metadata>
 <metadata name="Origin" />
 <metadata foo="1" name="Origin">Wrong attr order</metadata>
 <metadata name="ProfileTitle">Prof &amp;#34;One&amp;#34;</metadata>
 <metadata name="ProfileDescription">Desc &amp;lt;x&amp;gt;</metadata>
 <metadata name="Unknown">Ignore me</metadata>
 <mesh>
   <metadata name="Title">INSIDE MESH WRONG</metadata>
   <vertices><vertex x="1" y="2" z="3" /></vertices>
   <triangles><triangle v1="1" v2="2" v3="3" /></triangles>
 </mesh>
 <metadata name="DesignModelId">M1</metadata>
 <metadata name="DesignProfileId">P1</metadata>
 <metadata name="DesignRegion">DE</metadata>
 <metadata name="ProfileCover">Cover &quot;Q&quot; &#39;S&#39;</metadata>
 <metadata name="ProfileUserId">PU</metadata>
 <metadata name="ProfileUserName">PN</metadata>
 <metadata name="CreationDate">2026-01-01</metadata>
 <metadata name="ModificationDate">2026-01-02</metadata>
</model>
"""

PNG = b"\x89PNG\r\n\x1a\nimage-png"
JPG = b"\xff\xd8\xffimage-jpg"
WEBP = b"RIFFwebp"
GIF = b"GIF89a"
RAW = b"\x00\x01binary"
PICTURES = [
    ("Auxiliaries/Model Pictures/", b""),
    ("Auxiliaries/Model Pictures/hero.png", PNG),
    ("Auxiliaries/Model Pictures/sub dir/\u00e4 1.jpg", JPG),
    ("Auxiliaries/Profile Pictures/p.webp", WEBP),
    ("Auxiliaries/.thumbnails/t.gif", GIF),
    ("Auxiliaries/Model Pictures/raw.bin", RAW),
]

EXPECTED_PAGE = {
    "title": "Caf\u00e9 & Bar",
    "description": "Line1 <b>bold</b> end",
    "designer": None,
    "designer_user_id": "User & 123",
    "license": None,
    "copyright": "Copy & Co",
    "creation_date": "2026-01-01",
    "modification_date": "2026-01-02",
    "origin": None,
    "profile_title": "Prof \"One\"",
    "profile_description": "Desc <x>",
    "profile_cover": "Cover \"Q\" 'S'",
    "profile_user_id": "PU",
    "profile_user_name": "PN",
    "design_model_id": "M1",
    "design_profile_id": "P1",
    "design_region": "DE",
}


class ArchiveProjectPageTestCase(unittest.TestCase):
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
            payload: object = None, raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            headers["Content-Type"] = "application/json"
        if ctype:
            headers["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, body, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def upload(self, content: bytes, filename: str = "page.3mf", token: str | None = None) -> dict:
        body, ctype = multipart(filename, content)
        status, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(status, 200, data)
        return json.loads(data) if isinstance(data, (bytes, bytearray)) else data

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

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

    def test_get_project_page_metadata_and_images(self) -> None:
        a = self.upload(make_zip(PICTURES, MODEL))
        aid = a["id"]
        status, page, _ = self.req("GET", f"/api/v1/archives/{aid}/project-page")
        self.assertEqual(status, 200)
        self.assertEqual({k: page[k] for k in EXPECTED_PAGE}, EXPECTED_PAGE)
        self.assertEqual(set(page), set(EXPECTED_PAGE) | {"model_pictures", "profile_pictures", "thumbnails"})
        # Image lists follow ZIP entry order; directory entries are skipped; URLs quote everything.
        def expected(name: str) -> dict:
            return {"name": name.split("/")[-1], "path": name,
                    "url": f"/api/v1/archives/{aid}/project-image/{quote(name, safe='')}"}
        self.assertEqual(page["model_pictures"], [
            expected("Auxiliaries/Model Pictures/hero.png"),
            expected("Auxiliaries/Model Pictures/sub dir/\u00e4 1.jpg"),
            expected("Auxiliaries/Model Pictures/raw.bin"),
        ])
        self.assertEqual(page["profile_pictures"], [expected("Auxiliaries/Profile Pictures/p.webp")])
        self.assertEqual(page["thumbnails"], [expected("Auxiliaries/.thumbnails/t.gif")])
        self.assertIn("%2F", page["model_pictures"][0]["url"])
        self.assertIn("sub%20dir", page["model_pictures"][1]["url"])
        # Images: exact bytes, content types, cache header.
        for item, data, ctype in ((page["model_pictures"][0], PNG, "image/png"),
                                  (page["model_pictures"][1], JPG, "image/jpeg"),
                                  (page["profile_pictures"][0], WEBP, "image/webp"),
                                  (page["thumbnails"][0], GIF, "image/gif"),
                                  (page["model_pictures"][2], RAW, "application/octet-stream")):
            status, body, rh = self.req("GET", item["url"])
            self.assertEqual((status, body, rh["content-type"], rh["cache-control"]),
                             (200, data, ctype, "max-age=3600"))
        # Raw archive path with literal slashes/encoded space also works.
        status, body, _ = self.req("GET", f"/api/v1/archives/{aid}/project-image/"
                                          "Auxiliaries/Model%20Pictures/hero.png")
        self.assertEqual((status, body), (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-image/nope.png")[:2],
                         (404, {"detail": "Image not found in 3MF file"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-image/")[:2],
                         (404, {"detail": "Image not found in 3MF file"}))
        # Missing archive, malformed id and non-zip payloads.
        self.assertEqual(self.req("GET", "/api/v1/archives/9999/project-page")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/abc/project-page")[:2],
                         (404, {"detail": "Not Found"}))
        empty = self.upload(make_zip([], None))
        status, page, _ = self.req("GET", f"/api/v1/archives/{empty['id']}/project-page")
        self.assertEqual(status, 200)
        self.assertEqual({k: page[k] for k in EXPECTED_PAGE}, {k: None for k in EXPECTED_PAGE})
        self.assertEqual((page["model_pictures"], page["profile_pictures"], page["thumbnails"]), ([], [], []))
        # Corrupt stored bytes: GET still returns the empty shape, image 404, PATCH 500.
        rel = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (aid,))[0]["file_path"]
        stored = sim.SIM_DATA / rel
        original = stored.read_bytes()
        stored.write_bytes(b"not-a-zip")
        status, page, _ = self.req("GET", f"/api/v1/archives/{aid}/project-page")
        self.assertEqual(status, 200)
        self.assertEqual(page["title"], None)
        self.assertEqual(page["model_pictures"], [])
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-image/nope.png")[:2],
                         (404, {"detail": "Image not found in 3MF file"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{aid}/project-page", payload={"title": "X"})[:2],
                         (500, {"detail": "Failed to update project page"}))
        stored.write_bytes(original)
        # Missing stored file -> 404 Archive file not found for page/image/PATCH.
        stored.unlink()
        for method, path, payload in (("GET", f"/api/v1/archives/{aid}/project-page", None),
                                      ("PATCH", f"/api/v1/archives/{aid}/project-page", {"title": "X"}),
                                      ("GET", f"/api/v1/archives/{aid}/project-image/hero.png", None)):
            self.assertEqual(self.req(method, path, payload=payload)[:2],
                             (404, {"detail": "Archive file not found"}), (method, path))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-page")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_patch_project_page_updates_zip(self) -> None:
        a = self.upload(make_zip(PICTURES, MODEL))
        aid = a["id"]
        # Non-object body -> 422; malformed JSON -> 400; non-string non-null value -> 500 and no change.
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{aid}/project-page", payload=[])[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{aid}/project-page", raw=b"",
                                  ctype="application/json")[:2], (400, {"detail": "Invalid request body"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{aid}/project-page", raw=b"{",
                                  ctype="application/json")[:2], (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{aid}/project-page",
                                  payload={"title": 123})[:2],
                         (500, {"detail": "Failed to update project page"}))
        before = self.req("GET", f"/api/v1/archives/{aid}/project-page")[1]
        self.assertEqual(before["title"], EXPECTED_PAGE["title"])
        # Successful patch: escapes &, <, >, " and '; skips null/absent/unknown keys; only replaces existing tags.
        patch = {"title": "New <Title> & \"Q\" 'S'", "description": "Updated",
                 "designer": None, "profile_title": "PT &amp; <b>", "unknown": "ignored"}
        status, page, _ = self.req("PATCH", f"/api/v1/archives/{aid}/project-page", payload=patch)
        self.assertEqual(status, 200, page)
        self.assertEqual(page["title"], "New <Title> & \"Q\" 'S'")
        self.assertEqual(page["description"], "Updated")
        self.assertEqual(page["designer"], None)  # was already null/empty
        self.assertEqual(page["profile_title"], "PT & <b>")  # escaped on write, entities decoded on read
        self.assertEqual(page["license"], None)
        self.assertEqual(page["profile_description"], EXPECTED_PAGE["profile_description"])
        # Rewritten stored 3MF is valid, keeps all entries/images, and stores escaped XML values.
        raw_3mf = self.req("GET", f"/api/v1/archives/{aid}/download")[1]
        with zipfile.ZipFile(io.BytesIO(raw_3mf)) as zf:
            self.assertIsNone(zf.testzip())
            model = zf.read("3D/3dmodel.model").decode("utf-8")
            self.assertIn("<metadata name=\"Title\">New &lt;Title&gt; &amp; &quot;Q&quot; &#x27;S&#x27;</metadata>",
                          model)
            self.assertIn("<metadata name=\"Description\">Updated</metadata>", model)
            self.assertIn("<metadata name=\"ProfileTitle\">PT &amp;amp; &lt;b&gt;</metadata>", model)
            self.assertIn("<metadata name=\"License\">MIT</metadata>", model)
            self.assertIn("<metadata name=\"Designer\"></metadata>", model)
            self.assertIn("<metadata name=\"Origin\" />", model)
            self.assertEqual(zf.read("Auxiliaries/Model Pictures/hero.png"), PNG)
            self.assertEqual(zf.read("Auxiliaries/Model Pictures/sub dir/\u00e4 1.jpg"), JPG)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-image/"
                                           + quote("Auxiliaries/Model Pictures/sub dir/\u00e4 1.jpg", safe=""))[1],
                         JPG)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-page")[1]["title"],
                         "New <Title> & \"Q\" 'S'")
        # Null values leave existing fields untouched; empty string clears; empty body rewrites successfully.
        status, page, _ = self.req("PATCH", f"/api/v1/archives/{aid}/project-page",
                                   payload={"title": None, "description": "", "license": "Apache"})
        self.assertEqual(status, 200)
        self.assertEqual(page["title"], "New <Title> & \"Q\" 'S'")
        self.assertEqual(page["description"], None)
        self.assertEqual(page["license"], "Apache")  # existing duplicate License tags both replaced? last empty was removed
        status, page, _ = self.req("PATCH", f"/api/v1/archives/{aid}/project-page", payload={})
        self.assertEqual((status, page["title"]), (200, "New <Title> & \"Q\" 'S'"))
        # ZIP without 3D/3dmodel.model cannot be patched.
        other = self.upload(make_zip([], None))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{other['id']}/project-page",
                                  payload={"title": "X"})[:2],
                         (500, {"detail": "Failed to update project page"}))
        # Soft-deleted archive -> 404 Archive not found.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-page")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{aid}/project-page", payload={})[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/project-image/hero.png")[:2],
                         (404, {"detail": "Archive not found"}))

    def test_ownership_and_media_tokens(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:update_own",
                                     "archives:delete_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all", "archives:update_all"], "192.168.88.62")
        carol = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload(make_zip(PICTURES, MODEL), "admin.3mf", token=admin)
        b = self.upload(make_zip([("Auxiliaries/Model Pictures/own.png", PNG)], MODEL), "bob.3mf", token=bob)
        # GET project-page: anonymous 401; bob sees only his row; alice sees both; carol 403.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{b['id']}/project-page")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-page", token=bob)[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{b['id']}/project-page", token=bob)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-page", token=alice)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-page", token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        # PATCH project-page: own-only bob cannot patch admin's row (404), can patch own (200); carol 403.
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a['id']}/project-page", token=bob,
                                  payload={"title": "Hack"})[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{b['id']}/project-page", token=bob,
                                  payload={"title": "Bob Title"})[0], 200)
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{b['id']}/project-page", token=carol,
                                  payload={"title": "X"})[:2],
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        # project-image uses the media-token gate (or normal auth headers).
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-image/hero.png")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{b['id']}/project-image/hero.png", token=bob)[:2],
                         (404, {"detail": "Image not found in 3MF file"}))
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{b['id']}/project-image/"
                                           f"Auxiliaries%2FModel%20Pictures%2Fown.png?token={m_bob['token']}")[:2],
                         (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-image/hero.png"
                                           f"?token={m_bob['token']}")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-image/"
                                           f"Auxiliaries%2FModel%20Pictures%2Fhero.png?token={m_alice['token']}")[:2],
                         (200, PNG))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-image/hero.png"
                                           f"?token={m_carol['token']}")[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-image/hero.png?token=bogus")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        # API-key media tokens are rejected (no user principal); API-key JWT headers work for page/image.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "pp", "can_read_status": True,
                                                   "can_manage_archives": True})
        self.assertEqual(status, 201)
        status, km, _ = sim.auth_media_token(None, key["key"])
        self.assertEqual(status, 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-image/hero.png?token={km['token']}")[:2],
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}/project-page", api_key=key["key"])[0], 200)
        self.assertEqual(self.req("POST", "/api/v1/archives/upload", api_key=key["key"])[0] in (400, 422), True)


if __name__ == "__main__":
    unittest.main()
