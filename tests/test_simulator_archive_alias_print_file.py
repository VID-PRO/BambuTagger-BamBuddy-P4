"""Tests for merged-archive alias resolution on GET /api/v1/archives/{id}
and the POST /api/v1/archives/{id}/print-file conflict guard."""
from __future__ import annotations
import hashlib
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


def make_3mf(title: str) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
    return buf.getvalue()


class ArchiveAliasPrintFileTestCase(unittest.TestCase):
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
            return status, json.loads(data.decode())
        return status, data

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("a.3mf", make_3mf(title))
        st, data = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

    def merge(self, survivor_id: int, token: str | None = None) -> None:
        st, body = self.req("POST", "/api/v1/archives/merge", token=token,
                            raw=json.dumps({"survivor_ids": [survivor_id]}).encode(),
                            ctype="application/json")
        self.assertEqual(st, 200, body)

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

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

    def test_alias_resolution_on_get_only(self) -> None:
        first = self.upload("Same Job")
        second = self.upload("Same Job")
        self.assertNotEqual(first["id"], second["id"])
        self.merge(first["id"])
        st, body = self.req("GET", f"/api/v1/archives/{second['id']}")
        self.assertEqual((st, body["id"], body["print_name"]), (200, first["id"], "Same Job"))
        st, body = self.req("GET", f"/api/v1/archives/{first['id']}")
        self.assertEqual((st, body["id"]), (200, first["id"]))
        # Other endpoints keep direct-id semantics (merged id soft-deleted -> 404).
        self.assertEqual(self.req("GET", f"/api/v1/archives/{second['id']}/download")[:2],
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/9999"), (404, {"detail": "Archive not found"}))
        # Once the survivor is deleted too the alias resolves to nothing.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{first['id']}")[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{second['id']}"),
                         (404, {"detail": "Archive not found"}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", f"/api/v1/archives/{second['id']}"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        sim.STATE["sd_mounted"] = True
        # Ownership is checked against the resolved survivor.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        bob = self.make_user("bob", ["archives:read_own"], "192.168.88.61")
        alice = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        a1 = self.upload("Auth Alias", admin)
        a2 = self.upload("Auth Alias", admin)
        self.merge(a1["id"], admin)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}", token=bob),
                         (404, {"detail": "Archive not found"}))
        st, body = self.req("GET", f"/api/v1/archives/{a2['id']}", token=alice)
        self.assertEqual((st, body["id"]), (200, a1["id"]))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}", token=admin)[1]["id"], a1["id"])

    def test_print_file_guard_and_permissions(self) -> None:
        archive = self.upload("Attach Job")
        aid = archive["id"]
        path = f"/api/v1/archives/{aid}/print-file"
        before = self.sql("SELECT file_path, content_hash FROM print_archives WHERE id = ?", (aid,))[0]
        raw = self.tmp / before["file_path"]
        digest = hashlib.sha256(raw.read_bytes()).hexdigest()
        self.assertEqual(self.req("POST", path), (409, {"detail": "This archive already has its print file"}))
        body, ctype = multipart("sliced.3mf", make_3mf("ignored"))
        self.assertEqual(self.req("POST", path, raw=body, ctype=ctype),
                         (409, {"detail": "This archive already has its print file"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/9999/print-file"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(hashlib.sha256(raw.read_bytes()).hexdigest(), digest)
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{aid}")[0], 200)
        self.assertEqual(self.req("POST", path), (404, {"detail": "Archive not found"}))
        # Permissions and ownership.
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin = self.login("admin", ADMIN_PASSWORD)
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        bob = self.make_user("bob", ["archives:create", "archives:read_own", "archives:update_own"],
                             "192.168.88.61")
        carol = self.make_user("carol", ["archives:update_own"], "192.168.88.62")
        alice = self.make_user("alice", ["archives:update_all", "archives:read_all"], "192.168.88.63")
        admin_archive = self.upload("Admin Attach", admin)
        bob_archive = self.upload("Bob Attach", bob)
        self.assertEqual(self.req("POST", f"/api/v1/archives/{admin_archive['id']}/print-file"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{admin_archive['id']}/print-file", token=bob),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{admin_archive['id']}/print-file", token=carol),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{bob_archive['id']}/print-file", token=bob),
                         (409, {"detail": "This archive already has its print file"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{bob_archive['id']}/print-file", token=alice),
                         (409, {"detail": "This archive already has its print file"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{bob_archive['id']}/print-file",
                                  token=self.make_user("dave", ["archives:read_all"], "192.168.88.64")),
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        st, key_ro = sim.api_keys_create(admin_caller, {"name": "pf-ro", "can_read_status": True,
                                                        "can_manage_archives": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", f"/api/v1/archives/{bob_archive['id']}/print-file", api_key=key_ro["key"]),
                         (403, {"detail": "Missing permission: archives:update_own or archives:update_all"}))
        st, key_rw = sim.api_keys_create(admin_caller, {"name": "pf-rw", "can_read_status": True,
                                                        "can_manage_archives": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", f"/api/v1/archives/{bob_archive['id']}/print-file", api_key=key_rw["key"]),
                         (409, {"detail": "This archive already has its print file"}))
        st, _, _ = sim.auth_disable(f"Bearer {admin}")
        self.assertEqual(st, 200)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", f"/api/v1/archives/{bob_archive['id']}/print-file"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
