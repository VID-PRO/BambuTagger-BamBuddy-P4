"""Tests for GET /api/v1/archives/no-3mf-warning (mirrors
bam_archives_no_3mf_warning_json + archives.py route; docs/ARCHIVES.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"


def multipart(filename: str, content: bytes, boundary: str = "----bamwarn") -> tuple[bytes, str]:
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


class ArchiveNo3mfWarningTestCase(unittest.TestCase):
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

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body); return self.login(username, USER_PASSWORD, ip), body["id"]

    def req(self, path: str, *, token: str | None = None, api_key: str | None = None):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        status, rh, raw = self.http.request("GET", path, None, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def upload(self, filename: str = "a.3mf", token: str | None = None, title: str = "Job") -> int:
        self._seq += 1
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("Metadata/project_settings.config", json.dumps({"title": title + str(self._seq)}))
        body, ctype = multipart(filename, buf.getvalue())
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())["id"]

    def set_extra(self, aid: int, extra: str | None, *, age_days: int = 0, deleted: bool = False) -> None:
        self.sql("UPDATE print_archives SET extra_data = ?, created_at = datetime('now', ?), "
                 "deleted_at = CASE WHEN ? THEN CURRENT_TIMESTAMP ELSE NULL END WHERE id = ?",
                 (extra, f"-{age_days} days", 1 if deleted else 0, aid))

    def test_priority_window_and_truthiness(self) -> None:
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning"), (200, {"has_fallback": False, "reason": None}))
        a = self.upload()
        self.set_extra(a, json.dumps({"no_3mf_available": True}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning"), (200, {"has_fallback": True, "reason": None}))
        # Unknown reason -> has_fallback true, reason null.
        b = self.upload()
        self.set_extra(b, json.dumps({"no_3mf_available": "yes", "no_3mf_reason": "weird_slug"}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning"), (200, {"has_fallback": True, "reason": None}))
        # Priority order: no_external_storage < internal_storage < ftp_transfer_failed < ftps_cooloff.
        for slug, expected in (("internal_history", "internal_history"), ("no_external_storage", "no_external_storage"),
                               ("internal_storage", "internal_storage"), ("ftp_transfer_failed", "ftp_transfer_failed"),
                               ("ftps_cooloff", "ftps_cooloff")):
            self.set_extra(b, json.dumps({"no_3mf_available": True, "no_3mf_reason": slug}))
            self.assertEqual(self.req("/api/v1/archives/no-3mf-warning"),
                             (200, {"has_fallback": True, "reason": expected}), slug)
        # Add internal_history while b remains ftps_cooloff: cooloff wins.
        c = self.upload()
        self.set_extra(c, json.dumps({"no_3mf_available": 1, "no_3mf_reason": "internal_history"}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning")[1]["reason"], "ftps_cooloff")
        # Ignored rows: unavailable false/falsy JSON, invalid JSON, old >30 days, soft-deleted.
        ignored_ids: list[int] = []
        for idx, (extra, age, deleted) in enumerate([
            ("null", 0, False), ("{bad", 0, False), (json.dumps({"no_3mf_available": False}), 0, False),
            (json.dumps({"no_3mf_available": 0}), 0, False), (json.dumps({"no_3mf_available": ""}), 0, False),
            (json.dumps({"no_3mf_available": []}), 0, False), (json.dumps({"no_3mf_available": {}}), 0, False),
            (json.dumps({"no_3mf_available": True, "no_3mf_reason": "ftps_cooloff"}), 40, False),
            (json.dumps({"no_3mf_available": True, "no_3mf_reason": "ftps_cooloff"}), 0, True),
        ]):
            x = self.upload(title=f"X{idx}")
            self.set_extra(x, extra, age_days=age, deleted=deleted)
            ignored_ids.append(x)
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning")[1]["reason"], "ftps_cooloff")
        for x in ignored_ids:
            self.sql("DELETE FROM print_archives WHERE id = ?", (x,))
        self.set_extra(b, json.dumps({"no_3mf_available": True, "no_3mf_reason": "no_external_storage"}))
        self.set_extra(c, json.dumps({"no_3mf_available": True}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning")[1], {"has_fallback": True, "reason": "no_external_storage"})
        self.sql("DELETE FROM print_archives WHERE id IN (?, ?)", (b, c))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning")[1], {"has_fallback": True, "reason": None})
        self.set_extra(a, None)
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning")[1], {"has_fallback": False, "reason": None})

    def test_auth_ownership_api_keys_and_sd_missing(self) -> None:
        admin = self.enable_auth()
        alice, alice_id = self.make_user("alice", ["archives:create", "archives:read_all"], "192.168.88.61")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.63")
        bob_arc = self.upload(token=bob, title="Bob")
        alice_arc = self.upload(token=alice, title="Alice")
        self.set_extra(bob_arc, json.dumps({"no_3mf_available": True, "no_3mf_reason": "internal_history"}))
        self.set_extra(alice_arc, json.dumps({"no_3mf_available": True, "no_3mf_reason": "ftps_cooloff"}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning"), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning", token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        # Own-only sees Bob's internal_history; read_all sees both (ftps_cooloff wins).
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning", token=bob),
                         (200, {"has_fallback": True, "reason": "internal_history"}))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning", token=alice),
                         (200, {"has_fallback": True, "reason": "ftps_cooloff"}))
        # Rows older than 30 days / soft-deleted / created by ownerless do not leak into own-only.
        self.sql("UPDATE print_archives SET created_by_id = NULL WHERE id = ?", (bob_arc,))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning", token=bob),
                         (200, {"has_fallback": False, "reason": None}))
        # API keys: read scope maps can_read_status; no scope fails gate.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "warn-ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        status2, key_no = sim.api_keys_create(admin_caller, {"name": "warn-none", "can_read_status": False,
                                                             "can_manage_archives": True})
        self.assertEqual((status, status2), (201, 201))
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning", api_key=key_ok["key"])[1]["reason"], "ftps_cooloff")
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning")[1]["reason"], "ftps_cooloff")
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("/api/v1/archives/no-3mf-warning"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.archive_no_3mf_warning(0), (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
