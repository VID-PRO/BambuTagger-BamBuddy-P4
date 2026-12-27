"""Tests for Phase-2c G-code extraction + slicer download tokens in the host
simulator: GET /api/v1/archives/{id}/gcode, GET /api/v1/library/files/{id}/gcode,
POST .../slicer-token and GET .../dl/{token}/{filename}. Mirrors
components/bam_threemf.cpp, bam_auth_tokens.cpp and the upstream routes
(see docs/ARCHIVES.md and docs/LIBRARY.md).
"""
from __future__ import annotations

import datetime as _dt
import http.client
import io
import json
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

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
PNG = b"\x89PNG\r\n\x1a\n" + b"\x00\x00\x00\rIHDR" + b"fake-thumbnail-bytes"
_MISSING = object()


def sliced_zip(extra: dict[str, bytes] | None = None, order: list[str] | None = None,
               title: str = "Gcode Job") -> bytes:
    entries: dict[str, bytes] = {
        "Metadata/slice_info.config":
            b"<config><plate><metadata key=\"prediction\" value=\"3600\"/>"
            b"<metadata key=\"weight\" value=\"12.5\"/>"
            b"<filament type=\"PLA\" color=\"#FF0000\" used_g=\"12.5\"/></plate></config>",
        "Metadata/project_settings.config":
            json.dumps({"layer_height": 0.2, "nozzle_diameter": 0.4, "title": title,
                        "printer_model": "X1 Carbon"}).encode("utf-8"),
        "Metadata/plate_1.png": PNG,
    }
    entries.update(extra or {})
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for name in (order or list(entries.keys())):
            zf.writestr(name, entries[name])
        for name, data in entries.items():
            if name not in (order or list(entries.keys())):
                zf.writestr(name, data)
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamtestboundary") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="file"; filename="{filename}"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8")
    body += content + f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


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

    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class GcodeSlicerTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        self._seq = 0

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def enable_auth(self) -> str:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        return self.login("admin", ADMIN_PASSWORD)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip), body["id"]

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
            raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def raw_req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
                raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        return self.http.request(method, path, body, hdrs)

    def upload(self, content: bytes, filename: str | None = None, *, kind: str = "archive",
               token: str | None = None) -> dict:
        self._seq += 1
        name = filename or f"{kind}_{self._seq}.3mf"
        body, ctype = multipart(name, content)
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        path = "/api/v1/archives/upload" if kind == "archive" else "/api/v1/library/files"
        status, _, raw = self.http.request("POST", path, body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def gcode(self, kind: str, fid: int, query: str = "", token: str | None = None):
        base = "/api/v1/archives" if kind == "archive" else "/api/v1/library/files"
        status, hdrs, data = self.raw_req("GET", f"{base}/{fid}/gcode{query}", token=token)
        if "application/json" in hdrs.get("content-type", ""):
            return status, json.loads(data.decode())
        return status, hdrs, data

    def lib_path(self, fid: int) -> str:
        return self.sql("SELECT file_path FROM library_files WHERE id = ?", (fid,))[0]["file_path"]

    def slicer_token(self, kind: str, fid: int, token: str | None = None):
        base = "/api/v1/archives" if kind == "archive" else "/api/v1/library/files"
        return self.req("POST", f"{base}/{fid}/slicer-token", token=token)

    def dl(self, kind: str, fid: int, tok: str, filename: str = "anything.3mf", token: str | None = None):
        from urllib.parse import quote
        base = "/api/v1/archives" if kind == "archive" else "/api/v1/library/files"
        status, hdrs, data = self.raw_req("GET", f"{base}/{fid}/dl/{tok}/{quote(filename, safe='')}", token=token)
        if "application/json" in hdrs.get("content-type", ""):
            return status, json.loads(data.decode())
        return status, hdrs, data

    # -- gcode extraction (auth off) -------------------------------------------

    def test_gcode_extraction_auth_off(self) -> None:
        # Zip order has plate_2 ahead of plate_1 and an unnumbered custom gcode.
        content = sliced_zip({
            "Metadata/plate_2.gcode": b"; PLATE TWO\nG1 X2\n",
            "Metadata/plate_1.gcode": b"; PLATE ONE\nG1 X1\n",
            "custom.gcode": b"; CUSTOM\n",
        }, order=["Metadata/plate_2.gcode", "Metadata/plate_1.gcode", "custom.gcode"])
        arch = self.upload(content, kind="archive")
        lib = self.upload(content, kind="library")
        self.assertEqual(lib["file_type"], "gcode.3mf")

        # Archive route: lowest numbered plate is the default; explicit plate selects.
        status, hdrs, body = self.gcode("archive", arch["id"])
        self.assertEqual((status, body), (200, b"; PLATE ONE\nG1 X1\n"))
        self.assertTrue(hdrs["content-type"].startswith("text/plain"))
        self.assertEqual(self.gcode("archive", arch["id"], "?plate=2")[2], b"; PLATE TWO\nG1 X2\n")
        self.assertEqual(self.gcode("archive", arch["id"], "?plate=1")[2], b"; PLATE ONE\nG1 X1\n")
        self.assertEqual(self.gcode("archive", arch["id"], "?plate=3")[:2],
                         (404, {"detail": "Plate 3 not found in this archive"}))
        for bad in ("abc", "", "1.5", "1x"):
            self.assertEqual(self.gcode("archive", arch["id"], f"?plate={bad}")[:2],
                             (422, {"detail": "Invalid request"}), bad)
        for bad in ("0", "-1", "-99"):
            self.assertEqual(self.gcode("archive", arch["id"], f"?plate={bad}")[:2],
                             (400, {"detail": "Plate index must be >= 1"}), bad)

        # Library route: same selection, lower-case gcode messages.
        status, hdrs, body = self.gcode("library", lib["id"])
        self.assertEqual((status, body), (200, b"; PLATE ONE\nG1 X1\n"))
        self.assertTrue(hdrs["content-type"].startswith("text/plain"))
        self.assertEqual(self.gcode("library", lib["id"], "?plate=2")[2], b"; PLATE TWO\nG1 X2\n")
        self.assertEqual(self.gcode("library", lib["id"], "?plate=9")[:2],
                         (404, {"detail": "Plate 9 not found in this file"}))
        self.assertEqual(self.gcode("library", lib["id"], "?plate=abc")[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.gcode("library", lib["id"], "?plate=0")[:2],
                         (400, {"detail": "Plate index must be >= 1"}))

        # 3MF without any gcode.
        plain = sliced_zip({})
        plain_arch = self.upload(plain, kind="archive")
        plain_lib = self.upload(plain, kind="library")
        self.assertEqual(plain_lib["file_type"], "3mf")
        self.assertEqual(self.gcode("archive", plain_arch["id"])[:2],
                         (404, {"detail": "No G-code found. This file hasn't been sliced yet - G-code is only "
                                          "available after slicing in Bambu Studio."}))
        self.assertEqual(self.gcode("library", plain_lib["id"])[:2],
                         (404, {"detail": "No gcode found in 3MF file"}))

        # Unnumbered Metadata/ gcode: default falls back to the first member,
        # an explicit plate does not match it.
        unnumbered = sliced_zip({"Metadata/nozzle.gcode": b"; NOZZLE\n"})
        ua = self.upload(unnumbered, kind="archive")
        ul = self.upload(unnumbered, kind="library")
        self.assertEqual(self.gcode("archive", ua["id"])[2], b"; NOZZLE\n")
        self.assertEqual(self.gcode("archive", ua["id"], "?plate=1")[:2],
                         (404, {"detail": "Plate 1 not found in this archive"}))
        self.assertEqual(self.gcode("library", ul["id"])[2], b"; NOZZLE\n")
        self.assertEqual(self.gcode("library", ul["id"], "?plate=1")[:2],
                         (404, {"detail": "Plate 1 not found in this file"}))

        # The archive route only considers Metadata/*.gcode; the library route
        # accepts any *.gcode member (and classifies the file as gcode.3mf).
        loose = sliced_zip({"loose.gcode": b"; LOOSE\n"})
        la = self.upload(loose, kind="archive")
        ll = self.upload(loose, kind="library")
        self.assertEqual(ll["file_type"], "gcode.3mf")
        self.assertEqual(self.gcode("archive", la["id"])[:2],
                         (404, {"detail": "No G-code found. This file hasn't been sliced yet - G-code is only "
                                          "available after slicing in Bambu Studio."}))
        self.assertEqual(self.gcode("library", ll["id"])[2], b"; LOOSE\n")

        # Oversize gcode entry (> 16 MiB uncompressed) -> 413 on both routes.
        too_big = sliced_zip({"Metadata/plate_1.gcode": b"\x00" * (16 * 1024 * 1024 + 1)})
        ta = self.upload(too_big, kind="archive")
        tl = self.upload(too_big, kind="library")
        self.assertEqual(self.gcode("archive", ta["id"])[:2], (413, {"detail": "G-code too large"}))
        self.assertEqual(self.gcode("library", tl["id"])[:2], (413, {"detail": "G-code too large"}))

        # Corrupt stored zip -> 400 Invalid 3MF file.
        (self.tmp / arch["file_path"]).write_bytes(b"notzip")
        (self.tmp / self.lib_path(lib["id"])).write_bytes(b"notzip")
        self.assertEqual(self.gcode("archive", arch["id"])[:2], (400, {"detail": "Invalid 3MF file"}))
        self.assertEqual(self.gcode("library", lib["id"])[:2], (400, {"detail": "Invalid 3MF file"}))

        # Missing file on disk and missing ids.
        (self.tmp / plain_arch["file_path"]).unlink()
        (self.tmp / self.lib_path(plain_lib["id"])).unlink()
        self.assertEqual(self.gcode("archive", plain_arch["id"])[:2], (404, {"detail": "File not found"}))
        self.assertEqual(self.gcode("library", plain_lib["id"])[:2],
                         (404, {"detail": "File not found on disk"}))
        self.assertEqual(self.gcode("archive", 9999)[:2], (404, {"detail": "Archive not found"}))
        self.assertEqual(self.gcode("library", 9999)[:2], (404, {"detail": "File not found"}))

    # -- slicer tokens (auth off) ----------------------------------------------

    def test_slicer_tokens_flow_auth_off(self) -> None:
        content = sliced_zip({"Metadata/plate_1.gcode": b"; PLATE ONE\n"})
        arch = self.upload(content, kind="archive", filename="Toy Archive.3mf")
        lib = self.upload(content, kind="library", filename="Toy Lib.3mf")
        arch_bytes = (self.tmp / arch["file_path"]).read_bytes()
        lib_bytes = (self.tmp / self.lib_path(lib["id"])).read_bytes()

        # Archive token: response shape + stored row (5 minute TTL, nonce binding).
        status, body = self.slicer_token("archive", arch["id"])
        self.assertEqual(status, 200, body)
        tok = body["token"]
        self.assertIsInstance(tok, str)
        self.assertGreaterEqual(len(tok), 24)
        row = self.sql("SELECT token_type, username, nonce, expires_at, created_at FROM auth_ephemeral_tokens "
                       "WHERE token = ?", (tok,))[0]
        self.assertEqual((row["token_type"], row["username"], row["nonce"]),
                         ("slicer_download", None, f"archive:{arch['id']}"))
        fmt = "%Y-%m-%d %H:%M:%S"
        self.assertEqual((_dt.datetime.strptime(row["expires_at"], fmt) -
                          _dt.datetime.strptime(row["created_at"], fmt)).total_seconds(), 300.0)

        # Download: reusable within TTL, no auth header needed, original metadata.
        for _ in range(2):
            status, hdrs, data = self.dl("archive", arch["id"], tok, "Toy Archive.3mf")
            self.assertEqual(status, 200)
            self.assertEqual(data, arch_bytes)
            self.assertEqual(hdrs["content-type"], "application/vnd.ms-package.3dmanufacturing-3dmodel+xml")
            self.assertIn('filename="Toy Archive.3mf"', hdrs["content-disposition"])
            self.assertTrue(hdrs["content-disposition"].startswith("attachment"))
        # Resource binding: wrong id, wrong resource type, garbage token.
        self.assertEqual(self.dl("archive", arch["id"] + 100, tok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))
        self.assertEqual(self.dl("library", lib["id"], tok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))
        self.assertEqual(self.dl("archive", arch["id"], "garbage")[:2],
                         (403, {"detail": "Invalid or expired download token"}))
        self.assertEqual(self.dl("archive", 9999, tok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))

        # Library token: bound to library:<id>, serves stored upload bytes.
        status, lbody = self.slicer_token("library", lib["id"])
        self.assertEqual(status, 200, lbody)
        ltok = lbody["token"]
        lrow = self.sql("SELECT token_type, nonce FROM auth_ephemeral_tokens WHERE token = ?", (ltok,))[0]
        self.assertEqual((lrow["token_type"], lrow["nonce"]), ("slicer_download", f"library:{lib['id']}"))
        for _ in range(2):
            status, hdrs, data = self.dl("library", lib["id"], ltok, "Toy Lib.3mf")
            self.assertEqual(status, 200)
            self.assertEqual(data, lib_bytes)
            self.assertEqual(hdrs["content-type"], "application/octet-stream")
            self.assertIn('filename="Toy Lib.3mf"', hdrs["content-disposition"])
        self.assertEqual(self.dl("library", lib["id"] + 100, ltok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))
        self.assertEqual(self.dl("archive", arch["id"], ltok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))

        # Expired tokens are rejected; minting a new one prunes expired rows.
        self.sql("UPDATE auth_ephemeral_tokens SET expires_at = '2000-01-01 00:00:00' WHERE token = ?", (tok,))
        self.assertEqual(self.dl("archive", arch["id"], tok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))
        self.assertEqual(self.sql("SELECT COUNT(*) FROM auth_ephemeral_tokens WHERE token = ?", (tok,))[0][0], 1)
        status, _ = self.slicer_token("library", lib["id"])
        self.assertEqual(status, 200)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM auth_ephemeral_tokens WHERE token = ?", (tok,))[0][0], 0)

        # single_use redemption (used by other resource types) consumes the token.
        st, body = self.slicer_token("library", lib["id"])
        self.assertEqual(st, 200)
        stok = body["token"]
        self.assertTrue(sim.verify_slicer_download_token(stok, "library", lib["id"], single_use=True))
        self.assertFalse(sim.verify_slicer_download_token(stok, "library", lib["id"], single_use=True))
        self.assertEqual(self.dl("library", lib["id"], stok)[:2],
                         (403, {"detail": "Invalid or expired download token"}))

        # Missing disk / missing or trashed rows.
        status, abody = self.slicer_token("archive", arch["id"])
        atok = abody["token"]
        (self.tmp / arch["file_path"]).unlink()
        self.assertEqual(self.dl("archive", arch["id"], atok)[:2], (404, {"detail": "File not found"}))
        status, lbody = self.slicer_token("library", lib["id"])
        ltok2 = lbody["token"]
        (self.tmp / self.lib_path(lib["id"])).unlink()
        self.assertEqual(self.dl("library", lib["id"], ltok2)[:2],
                         (404, {"detail": "File not found on disk"}))
        self.assertEqual(self.slicer_token("archive", 9999), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.slicer_token("library", 9999), (404, {"detail": "File not found"}))
        # Soft-deleting the library file makes a still-valid token answer 404.
        other = self.upload(content, kind="library", filename="Trash Lib.3mf")
        status, tbody = self.slicer_token("library", other["id"])
        self.assertEqual(status, 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{other['id']}")[0], 200)
        self.assertEqual(self.dl("library", other["id"], tbody["token"])[:2],
                         (404, {"detail": "File not found"}))
        # Empty/extra path segments are 404.
        st, _, raw = self.raw_req("GET", f"/api/v1/archives/{arch['id']}/dl/{atok}")
        self.assertEqual((st, json.loads(raw.decode())), (404, {"detail": "Not Found"}))
        st, _, raw = self.raw_req("GET", f"/api/v1/library/files/{lib['id']}/dl/{ltok2}")
        self.assertEqual((st, json.loads(raw.decode())), (404, {"detail": "Not Found"}))

    # -- auth enabled ----------------------------------------------------------

    def test_gcode_and_token_permissions(self) -> None:
        admin = self.enable_auth()
        alice, _ = self.make_user("alice", ["archives:create", "archives:read_all", "archives:update_all",
                                            "library:upload", "library:read_all", "library:update_all"],
                                  ip="192.168.88.61")
        bob, _ = self.make_user("bob", ["archives:create", "archives:read_own", "library:upload",
                                        "library:read_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        content = sliced_zip({"Metadata/plate_1.gcode": b"; PLATE ONE\n"})
        arch_a = self.upload(content, kind="archive", token=alice)
        lib_a = self.upload(content, kind="library", token=alice)
        arch_b = self.upload(content, kind="archive", token=bob)
        lib_b = self.upload(content, kind="library", token=bob)

        # Anonymous: gcode and token minting are 401; downloads are token-only 403.
        for method, path in (("GET", f"/api/v1/archives/{arch_a['id']}/gcode"),
                             ("GET", f"/api/v1/library/files/{lib_a['id']}/gcode"),
                             ("POST", f"/api/v1/archives/{arch_a['id']}/slicer-token"),
                             ("POST", f"/api/v1/library/files/{lib_a['id']}/slicer-token")):
            status, _, raw = self.http.request(method, path)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        status, _, raw = self.http.request("GET", f"/api/v1/archives/{arch_a['id']}/dl/bogus/x.3mf")
        self.assertEqual((status, json.loads(raw.decode())),
                         (403, {"detail": "Invalid or expired download token"}))

        # Carol has no archive/library permissions.
        self.assertEqual(self.gcode("archive", arch_a["id"], token=carol)[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.gcode("library", lib_a["id"], token=carol)[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.slicer_token("archive", arch_a["id"], token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.slicer_token("library", lib_a["id"], token=carol),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))

        # Bob (read_own) reads/mints for own rows only; foreign rows look missing.
        self.assertEqual(self.gcode("archive", arch_b["id"], token=bob)[2], b"; PLATE ONE\n")
        self.assertEqual(self.gcode("library", lib_b["id"], token=bob)[2], b"; PLATE ONE\n")
        self.assertEqual(self.gcode("archive", arch_a["id"], token=bob)[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.gcode("library", lib_a["id"], token=bob)[:2],
                         (404, {"detail": "File not found"}))
        self.assertEqual(self.slicer_token("archive", arch_a["id"], token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.slicer_token("library", lib_a["id"], token=bob),
                         (404, {"detail": "File not found"}))
        status, b_arch_tok = self.slicer_token("archive", arch_b["id"], token=bob)
        self.assertEqual(status, 200)
        status, b_lib_tok = self.slicer_token("library", lib_b["id"], token=bob)
        self.assertEqual(status, 200)
        # The token URL works for anyone (no auth header / foreign auth header).
        status, _, data = self.dl("archive", arch_b["id"], b_arch_tok["token"])
        self.assertEqual(status, 200)
        status, _, data = self.dl("library", lib_b["id"], b_lib_tok["token"], token=carol)
        self.assertEqual(status, 200)

        # Alice (read_all) can read both and mint tokens for Bob's rows too.
        self.assertEqual(self.gcode("archive", arch_b["id"], token=alice)[2], b"; PLATE ONE\n")
        self.assertEqual(self.gcode("library", lib_b["id"], token=alice)[2], b"; PLATE ONE\n")
        self.assertEqual(self.slicer_token("archive", arch_b["id"], token=alice)[0], 200)
        self.assertEqual(self.slicer_token("library", lib_b["id"], token=alice)[0], 200)

        # API keys: archives/library read scopes map can_read_status.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ro = sim.api_keys_create(admin_caller, {
            "name": "gcode-ro", "can_read_status": True, "can_manage_archives": False,
            "can_manage_library": False})
        self.assertEqual(status, 201)
        status, key_none = sim.api_keys_create(admin_caller, {
            "name": "gcode-none", "can_read_status": False, "can_manage_archives": True,
            "can_manage_library": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.gcode("archive", arch_a["id"], token=key_ro["key"])[0], 200)
        self.assertEqual(self.gcode("library", lib_a["id"], token=key_ro["key"])[0], 200)
        self.assertEqual(self.slicer_token("archive", arch_a["id"], token=key_ro["key"])[0], 200)
        self.assertEqual(self.slicer_token("library", lib_a["id"], token=key_ro["key"])[0], 200)
        self.assertEqual(self.gcode("archive", arch_a["id"], token=key_none["key"])[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.gcode("library", lib_a["id"], token=key_none["key"])[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.slicer_token("archive", arch_a["id"], token=key_none["key"])[:2],
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.slicer_token("library", lib_a["id"], token=key_none["key"])[:2],
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))

        # Auth disabled reopens anonymous access (token still required for dl).
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.gcode("archive", arch_a["id"])[0], 200)
        self.assertEqual(self.slicer_token("library", lib_a["id"])[0], 200)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.gcode("archive", 1)[:2], not_ready)
        self.assertEqual(self.gcode("library", 1)[:2], not_ready)
        self.assertEqual(self.slicer_token("archive", 1), not_ready)
        self.assertEqual(self.slicer_token("library", 1), not_ready)


if __name__ == "__main__":
    unittest.main()
