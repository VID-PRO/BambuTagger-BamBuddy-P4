"""Tests for source-slicer-token, source-dl and upload-source (mirrors
bam_archives source helpers + archives.py routes; docs/ARCHIVES.md)."""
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
        # Fixed timestamp keeps the helper deterministic across a clock tick.
        info = zipfile.ZipInfo("Metadata/project_settings.config", date_time=(2024, 1, 1, 0, 0, 0))
        zf.writestr(info, json.dumps({"title": title}))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamstok") -> tuple[bytes, str]:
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


class ArchiveSourceTokensTestCase(unittest.TestCase):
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

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def upload_archive(self, filename: str, title: str, token: str | None = None) -> int:
        self._seq += 1
        content = zbytes(title)
        body, ctype = multipart(filename, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())["id"]

    def upload_source(self, filename: str, content: bytes | None = None, query: str = "",
                      token: str | None = None, api_key: str | None = None):
        body, ctype = multipart(filename, content if content is not None else zbytes("source"))
        return self.req("POST", f"/api/v1/archives/upload-source{query}", token=token, api_key=api_key,
                        raw=body, ctype=ctype)

    def test_source_download_token_lifecycle(self) -> None:
        aid = self.upload_archive("a.3mf", "Tok")
        svc = self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token")
        self.assertEqual(svc, (404, {"detail": "No source 3MF attached to this archive"}))
        src = zbytes("src")
        body, ctype = multipart("orig.3mf", src)
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/source", raw=body, ctype=ctype)[0], 200)
        status, tok_body = self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token")
        self.assertEqual(status, 200, tok_body)
        token = tok_body["token"]
        self.assertEqual(len(token), 32)
        for name, expected in (("Model", "Model.3mf"), ("Model.3mf", "Model.3mf"), ("a%20b", "a b.3mf")):
            status, headers, raw = self.http.request("GET", f"/api/v1/archives/{aid}/source-dl/{token}/{name}")
            self.assertEqual((status, raw), (200, src), name)
            self.assertEqual(headers.get("content-type"), "application/vnd.ms-package.3dmanufacturing-3dmodel+xml")
            self.assertEqual(headers.get("content-disposition"), f'attachment; filename="{expected}"', name)
            self.assertEqual(headers.get("cache-control"), "no-store")
        # Token errors: wrong token, wrong archive/resource, archive token must not work.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source-dl/bogus/x"), (403, {"detail": "Invalid or expired download token"}))
        other = self.upload_archive("b.3mf", "Other")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{other}/source-dl/{token}/x"),
                         (403, {"detail": "Invalid or expired download token"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/9999/source-dl/{token}/x"),
                         (403, {"detail": "Invalid or expired download token"}))
        status, arc_tok = self.req("POST", f"/api/v1/archives/{aid}/slicer-token")
        self.assertEqual(status, 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source-dl/{arc_tok['token']}/x"),
                         (403, {"detail": "Invalid or expired download token"}))
        # Missing source file on disk: token still mints (path attached), download 404.
        cur = self.sql("SELECT source_3mf_path FROM print_archives WHERE id = ?", (aid,))[0]
        (self.tmp / cur["source_3mf_path"]).unlink()
        status, tok2 = self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token")
        self.assertEqual(status, 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source-dl/{tok2['token']}/x"),
                         (404, {"detail": "Source 3MF file not found on disk"}))
        # Token bound to another archive -> 403; deleted archive with its own valid token -> 404.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{other}/source-dl/{token}/x"),
                         (403, {"detail": "Invalid or expired download token"}))
        body, ctype = multipart("o.3mf", zbytes("o"))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{other}/source", raw=body, ctype=ctype)[0], 200)
        status, otok = self.req("POST", f"/api/v1/archives/{other}/source-slicer-token")
        self.assertEqual(status, 200, otok)
        self.sql("DELETE FROM print_archives WHERE id = ?", (other,))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{other}/source-dl/{otok['token']}/x"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}/source-dl/{tok2['token']}/x")[0], 404)

    def test_upload_source_by_name_matching_and_validation(self) -> None:
        a = self.upload_archive("benchy_file.3mf", "Benchy")
        src = zbytes("Model Source")
        status, body = self.upload_source("Model.3mf")
        self.assertEqual(body, {"status": "uploaded", "archive_id": 0, "archive_name": "", "source_3mf_path": "",
                                "filename": ""}) if False else None
        # Exact print_name "Model" does not exist yet -> 404 with derived name.
        self.assertEqual(self.upload_source("Model.3mf"), (404, {"detail": "No archive found matching 'Model'"}))
        b = self.upload_archive("other.3mf", "Model")
        status, body = self.upload_source("Model_source.3mf", src)
        # _source suffix is stripped -> exact print_name "Model" matches b.
        self.assertEqual((status, body["archive_id"], body["archive_name"], body["filename"],
                          body["source_3mf_path"]), (200, b, "Model", "Model_source.3mf", "archives/source/Model_source.3mf"))
        self.assertEqual(self.http.request("GET", f"/api/v1/archives/{b}/source")[2], src)
        # Explicit print_name with URL-encoded spaces + _source suffix derivation.
        c = self.upload_archive("f.3mf", "Benchy")
        self.sql("UPDATE print_archives SET created_at = '2026-01-02 00:00:00' WHERE id = ?", (c,))
        self.sql("UPDATE print_archives SET created_at = '2026-01-01 00:00:00' WHERE id = ?", (a,))
        status, body = self.upload_source("ignored.3mf", zbytes("New"), "?print_name=Benchy")
        self.assertEqual((status, body["archive_id"], body["archive_name"]), (200, c, "Benchy"))
        self.assertEqual(self.http.request("GET", f"/api/v1/archives/{c}/source")[2], zbytes("New"))
        status, body = self.upload_source("Benchy_source.3mf", zbytes("Suf"))
        self.assertEqual((status, body["archive_id"], body["archive_name"], body["filename"]),
                         (200, c, "Benchy", "Benchy_source.3mf"))
        # Filename prefix fallback.
        p = self.upload_archive("prefix_archive.3mf", "Different")
        status, body = self.upload_source("prefix.3mf")
        self.assertEqual((status, body["archive_id"], body["archive_name"]), (200, p, "Different"))
        # Case-insensitive print_name substring fallback (filename unrelated, no prefix).
        q = self.upload_archive("zzz.3mf", "Cool Model")
        status, body = self.upload_source("cool.3mf")
        self.assertEqual((status, body["archive_id"], body["archive_name"]), (200, q, "Cool Model"))
        # Soft-deleted matching archive is skipped -> substring still finds another? delete q then no match.
        self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (q,))
        self.assertEqual(self.upload_source("cool.3mf"), (404, {"detail": "No archive found matching 'cool'"}))
        # Validation errors.
        self.assertEqual(self.upload_source("bad.stl"), (400, {"detail": "File must be a .3mf file"}))
        self.assertEqual(self.upload_source("bad.3mf", b"nope"), (400, {"detail": sim._LIB_INVALID_ZIP}))
        self.assertEqual(self.req("POST", "/api/v1/archives/upload-source", raw=b"", ctype="multipart/form-data; boundary=x"),
                         (400, {"detail": "Invalid request body"}))

    def test_permissions_and_api_keys(self) -> None:
        admin = self.enable_auth()
        editor = self.make_user("editor", ["archives:create", "archives:read_all", "archives:update_all"], "192.168.88.61")
        clerk = self.make_user("clerk", ["archives:create", "archives:read_own"], "192.168.88.62")
        aid = self.upload_archive("p.3mf", "Perm", token=editor)
        # upload-source requires archives:update_all directly.
        self.assertEqual(self.upload_source("p.3mf"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.upload_source("p.3mf", token=clerk),
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        self.assertEqual(self.upload_source("p.3mf", token=editor)[0], 200)
        # source-slicer-token read gate + ownership visibility.
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token", token=clerk),
                         (404, {"detail": "Archive not found"}))
        status, tok = self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token", token=clerk)
        self.assertEqual(status, 404)
        status, tok = self.req("POST", f"/api/v1/archives/{aid}/source-slicer-token", token=editor)
        self.assertEqual(status, 200, tok)
        # API keys: can_manage_archives maps archives:update_all for upload-source; download token needs no auth.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "src-up", "can_manage_archives": True,
                                                            "can_read_status": True})
        status2, key_no = sim.api_keys_create(admin_caller, {"name": "src-no", "can_manage_archives": False,
                                                             "can_read_status": True})
        self.assertEqual((status, status2), (201, 201))
        self.assertEqual(self.upload_source("p.3mf", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.upload_source("p.3mf", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        self.assertEqual(self.http.request("GET", f"/api/v1/archives/{aid}/source-dl/{tok['token']}/p.3mf")[0], 200)


if __name__ == "__main__":
    unittest.main()
