"""Tests for GET /api/v1/archives/{id}/duplicates and /similar in the simulator
(mirrors bam_archives_duplicates_json / bam_archives_similar_json; docs/ARCHIVES.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def multipart(filename: str, content: bytes, boundary: str = "----bamsimdup") -> tuple[bytes, str]:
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


class ArchiveSimilarDuplicatesTestCase(unittest.TestCase):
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

    def upload(self, filename: str, title: str, token: str | None = None) -> int:
        self._seq += 1
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
        body, ctype = multipart(filename, buf.getvalue())
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body, hdrs)
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())["id"]

    def set_meta(self, aid: int, name: str | None, h: str | None, filament: str | None, created: str,
                 *, deleted: bool = False, owner: int | None = None, status: str = "completed") -> None:
        self.sql("UPDATE print_archives SET print_name = ?, content_hash = ?, filament_type = ?, created_at = ?, "
                 "deleted_at = CASE WHEN ? THEN CURRENT_TIMESTAMP ELSE NULL END, created_by_id = ?, status = ? "
                 "WHERE id = ?", (name, h, filament, created, 1 if deleted else 0, owner, status, aid))

    def test_duplicates_and_similar_ranking(self) -> None:
        a = self.upload("a.3mf", "Ref"); b = self.upload("b.3mf", "B"); c = self.upload("c.3mf", "C")
        d = self.upload("d.3mf", "D"); e = self.upload("e.3mf", "E"); f = self.upload("f.3mf", "F")
        g = self.upload("g.3mf", "G")
        self.set_meta(a, "Benchy", "HASH1", "PLA", "2026-01-01 10:00:00")
        self.set_meta(b, "Benchy Copy", "HASH1", "PETG", "2026-01-02 10:00:00", status="failed")
        self.set_meta(c, "Benchy", "HASH2", "ABS", "2026-01-03 10:00:00")
        self.set_meta(d, "Other", "HASH1", "PLA", "2026-01-04 10:00:00")
        self.set_meta(e, "Third", "HASH3", "PLA", "2026-01-05 10:00:00")
        self.set_meta(f, "benchy", "HASH2", "PLA", "2026-01-06 10:00:00")
        self.set_meta(g, "Benchy", "HASH1", "PLA", "2026-01-07 10:00:00", deleted=True)
        status, body = self.req(f"/api/v1/archives/{a}/duplicates")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["count"], 2)
        self.assertEqual(body["duplicates"], [
            {"id": d, "print_name": "Other", "created_at": "2026-01-04T10:00:00", "match_type": "exact"},
            {"id": b, "print_name": "Benchy Copy", "created_at": "2026-01-02T10:00:00", "match_type": "exact"},
        ])
        # Similar: name (100) > hash (95) > filament (50); soft-deleted excluded;
        # case-insensitive LIKE+hash similar group after exact hash; limit slices.
        status, body = self.req(f"/api/v1/archives/{a}/similar")
        self.assertEqual(status, 200, body)
        self.assertEqual([(s["archive"]["id"], s["match_score"], s["match_reason"]) for s in body], [
            (c, 100, "Same print name"), (d, 95, "Same file content"), (b, 95, "Same file content"),
            (f, 50, "Same filament type (PLA)"), (e, 50, "Same filament type (PLA)"),
        ])
        self.assertEqual(body[0]["archive"], {"id": c, "print_name": "Benchy", "status": "completed",
                                              "created_at": "2026-01-03T10:00:00"})
        self.assertEqual(body[1]["archive"], {"id": d, "print_name": "Other", "status": "completed",
                                              "created_at": "2026-01-04T10:00:00"})
        self.assertEqual(self.req(f"/api/v1/archives/{a}/similar?limit=2")[1], body[:2])
        self.assertEqual(self.req(f"/api/v1/archives/{a}/similar?limit=0"), (200, []))
        self.assertEqual(self.req(f"/api/v1/archives/{a}/similar?limit=-1")[1], body[:-1])
        self.assertEqual(self.req(f"/api/v1/archives/{a}/similar?limit=abc"), (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req(f"/api/v1/archives/{a}/similar?limit=1.5"), (422, {"detail": "Invalid request"}))
        # Hash-only duplicates (no name/hash on reference) -> empty.
        ref = self.upload("ref.3mf", "Blank")
        self.set_meta(ref, None, None, None, "2026-01-01 00:00:00")
        self.assertEqual(self.req(f"/api/v1/archives/{ref}/duplicates"), (200, {"duplicates": [], "count": 0}))
        self.assertEqual(self.req(f"/api/v1/archives/{ref}/similar"), (200, []))
        # Duplicates with same name but different hash included as "similar" when reference has hash.
        h = self.upload("h.3mf", "H")
        self.set_meta(h, "benchy", "HASH1", "PLA", "2026-01-08 10:00:00")  # exact hash + LIKE name -> exact only
        i = self.upload("i.3mf", "I")
        self.set_meta(i, "Benchy", "HASH9", "PLA", "2026-01-09 10:00:00")
        # A now has another exact (h), and name+hash similar would need hash match; i hash differs.
        body = self.req(f"/api/v1/archives/{a}/duplicates")[1]
        self.assertEqual([dd["id"] for dd in body["duplicates"]], [h, d, b])
        self.assertTrue(all(dd["match_type"] == "exact" for dd in body["duplicates"]))

    def test_errors_visibility_scopes_and_api_keys(self) -> None:
        a = self.upload("a.3mf", "Ref")
        admin_item = self.upload("b.3mf", "Benchy")
        self.set_meta(a, "Benchy", "HASH1", "PLA", "2026-01-01 10:00:00")
        self.set_meta(admin_item, "Benchy", "HASH1", "PLA", "2026-01-02 10:00:00")
        self.assertEqual(self.req("/api/v1/archives/9999/duplicates"), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("/api/v1/archives/9999/similar"), (404, {"detail": "Archive not found"}))
        self.sql("UPDATE print_archives SET deleted_at = CURRENT_TIMESTAMP WHERE id = ?", (a,))
        self.assertEqual(self.req(f"/api/v1/archives/{a}/similar"), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req(f"/api/v1/archives/{a}/duplicates"), (404, {"detail": "Archive not found"}))
        admin = self.enable_auth()
        alice, alice_id = self.make_user("alice", ["archives:create", "archives:read_all"], "192.168.88.61")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.63")
        ref = self.upload("ref.3mf", "Ref2", token=bob)
        other = self.upload("o.3mf", "Other", token=alice)
        self.set_meta(ref, "Model", "H1", "PLA", "2026-02-01 10:00:00", owner=bob_id)
        self.set_meta(other, "Model", "H1", "PLA", "2026-02-02 10:00:00", owner=alice_id)
        mine = self.upload("m.3mf", "Mine", token=bob)
        self.set_meta(mine, "Model", "H1", "PLA", "2026-02-03 10:00:00", owner=bob_id)
        dave, _ = self.make_user("dave", ["archives:read_own"], "192.168.88.63")
        for path in (f"/api/v1/archives/{ref}/duplicates", f"/api/v1/archives/{ref}/similar"):
            self.assertEqual(self.req(path), (401, {"detail": "Authentication required"}), path)
            self.assertEqual(self.req(path, token=carol),
                             (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}), path)
            # Own-only caller who does not own the reference archive gets 404.
            self.assertEqual(self.req(path, token=dave), (404, {"detail": "Archive not found"}), path)
            # Own-only visibility filter: Bob sees only his own duplicate (mine), not Alice's.
            status, body = self.req(path, token=bob)
            self.assertEqual(status, 200, path)
            ids = [x["id"] for x in body["duplicates"]] if "duplicates" in body else [x["archive"]["id"] for x in body]
            self.assertEqual(ids, [mine], path)
            # Alice (read_all) sees both duplicates.
            status, body = self.req(path, token=alice)
            ids = [x["id"] for x in body["duplicates"]] if "duplicates" in body else [x["archive"]["id"] for x in body]
            expected_all = [mine, other] + ([admin_item] if path.endswith("/similar") else [])
            self.assertEqual(sorted(ids), sorted(expected_all), path)
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "arc-ro", "can_read_status": True,
                                                            "can_manage_archives": False})
        status2, key_no = sim.api_keys_create(admin_caller, {"name": "arc-none", "can_read_status": False,
                                                             "can_manage_archives": True})
        self.assertEqual((status, status2), (201, 201))
        self.assertEqual(self.req(f"/api/v1/archives/{ref}/similar", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req(f"/api/v1/archives/{ref}/similar", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(len(self.req(f"/api/v1/archives/{ref}/duplicates")[1]["duplicates"]), 2)


if __name__ == "__main__":
    unittest.main()
