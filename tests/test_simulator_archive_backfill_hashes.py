"""Tests for POST /api/v1/archives/backfill-hashes (computes SHA-256 for rows
with NULL content_hash, reports missing files per id, requires archives:update_all)."""
from __future__ import annotations
import hashlib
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


class ArchiveBackfillHashesTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        status, _, data = self.http.request(method, path, None, headers)
        return (status, json.loads(data.decode("utf-8"))) if data[:1] in (b"{", b"[") else (status, data)

    def upload(self, title: str, filename: str) -> dict:
        body, ctype = multipart(filename, make_3mf(title=title))
        status, _, data = self.http.request("POST", "/api/v1/archives/upload", body,
                                            {"Content-Type": ctype})
        self.assertEqual(status, 200, data)
        return json.loads(data.decode("utf-8"))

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

    def test_backfill_computes_hashes_and_reports_errors(self) -> None:
        a = self.upload("A", "a.3mf")
        b = self.upload("B", "b.3mf")
        c = self.upload("C", "c.3mf")
        d = self.upload("D", "d.3mf")
        e = self.upload("E", "e.3mf")
        # Replace stored bytes of A so its hash differs from upload time; clear hashes.
        rel_a = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (a["id"],))[0]["file_path"]
        rel_b = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (b["id"],))[0]["file_path"]
        rel_d = self.sql("SELECT file_path FROM print_archives WHERE id = ?", (d["id"],))[0]["file_path"]
        (sim.SIM_DATA / rel_a).write_bytes(b"abc")
        (sim.SIM_DATA / rel_b).unlink()
        (sim.SIM_DATA / rel_d).unlink()
        self.sql("UPDATE print_archives SET content_hash = NULL")
        # C and E keep real hashes assigned by upload; restore them; D is soft-deleted with NULL hash.
        self.sql("UPDATE print_archives SET content_hash = 'keep-me' WHERE id = ?", (c["id"],))
        self.sql("UPDATE print_archives SET content_hash = 'keep-e' WHERE id = ?", (e["id"],))
        self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (d["id"],))
        self.sql("UPDATE print_archives SET file_path = '' WHERE id = ?", (e["id"],))
        self.sql("UPDATE print_archives SET content_hash = NULL WHERE id = ?", (e["id"],))
        # A success, B missing file, D soft-deleted missing file, E empty file_path -> errors; C untouched.
        status, body = self.req("POST", "/api/v1/archives/backfill-hashes")
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"updated": 1, "errors": [
            {"id": b["id"], "error": "File not found"},
            {"id": d["id"], "error": "File not found"},
            {"id": e["id"], "error": "File not found"},
        ]})
        self.assertEqual(self.sql("SELECT content_hash FROM print_archives WHERE id = ?", (a["id"],))[0][0],
                         hashlib.sha256(b"abc").hexdigest())
        self.assertEqual(self.sql("SELECT content_hash FROM print_archives WHERE id = ?", (c["id"],))[0][0],
                         "keep-me")
        # Idempotent: A/C no longer selected; missing/null rows error again.
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes"),
                         (200, {"updated": 0, "errors": [
                             {"id": b["id"], "error": "File not found"},
                             {"id": d["id"], "error": "File not found"},
                             {"id": e["id"], "error": "File not found"},
                         ]}))
        # Soft-deleted row whose file still exists is hashable too (visibility is not filtered).
        rel_d_path = sim.SIM_DATA / rel_d
        rel_d_path.write_bytes(b"restored")
        status, body = self.req("POST", "/api/v1/archives/backfill-hashes")
        self.assertEqual(body["updated"], 1)
        self.assertEqual(self.sql("SELECT content_hash FROM print_archives WHERE id = ?", (d["id"],))[0][0],
                         hashlib.sha256(b"restored").hexdigest())
        # Empty string content_hash is not NULL and stays untouched.
        self.sql("UPDATE print_archives SET content_hash = '' WHERE id = ?", (b["id"],))
        status, body = self.req("POST", "/api/v1/archives/backfill-hashes")
        self.assertEqual(body, {"updated": 0, "errors": [{"id": e["id"], "error": "File not found"}]})
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_permission_gates(self) -> None:
        a = self.upload("A", "a.3mf")
        self.sql("UPDATE print_archives SET content_hash = NULL WHERE id = ?", (a["id"],))
        self.assertEqual(self.req("GET", "/api/v1/archives/backfill-hashes")[:2], (404, {"detail": "Not Found"}))
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        st, group = sim.groups_create({"name": "ro", "permissions": ["archives:read_all"]})
        st, user = sim.users_create({"username": "bob", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        bob = self.login("bob", USER_PASSWORD, "192.168.88.61")
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes", token=bob),
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_no = sim.api_keys_create(caller, {"name": "bh-no", "can_manage_archives": False,
                                                      "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        status, key_ok = sim.api_keys_create(caller, {"name": "bh-ok", "can_manage_archives": True})
        self.assertEqual(status, 201)
        status, body = self.req("POST", "/api/v1/archives/backfill-hashes", api_key=key_ok["key"])
        self.assertEqual(status, 200)
        self.assertEqual(body, {"updated": 1, "errors": []})
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes", token=bob)[0], 403)
        self.assertEqual(self.req("POST", "/api/v1/archives/backfill-hashes", token=admin),
                         (200, {"updated": 0, "errors": []}))


if __name__ == "__main__":
    unittest.main()
