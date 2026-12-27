from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()
AWAIT_DETAIL = "This job waits for review: someone who can manage all queue jobs has to start it"


def zbytes() -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": "Start"}))
    return buf.getvalue()


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler); self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True); self.thread.start()
    def close(self) -> None:
        self.server.shutdown(); self.server.server_close(); self.thread.join(timeout=5)
    def raw(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            r = conn.getresponse(); d = r.read()
            return r.status, d
        finally:
            conn.close()


class QueueStartTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(); self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA; sim.SIM_DATA = self.tmp
        sim.STATE.clear(); sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db",
                                            started=time.time(), ip="192.168.88.220")
        sim.init_db(); sim._load_or_create_jwt_secret(); self.http = _Http()
    def tearDown(self) -> None:
        self.http.close(); sim.STATE.clear(); sim.SIM_DATA = self._orig; self._tmp.cleanup()

    def req(self, method: str, path: str, *, token=None, api_key=None, payload=_MISSING):
        h = {}
        if token: h["Authorization"] = f"Bearer {token}"
        if api_key: h["X-API-Key"] = api_key
        body = None
        if payload is not _MISSING:
            body = json.dumps(payload).encode(); h["Content-Type"] = "application/json"
        st, d = self.http.raw(method, path, body, h)
        return (st, json.loads(d.decode())) if d and d[:1] in (b"{", b"[") else (st, d)

    def upload_archive(self, token=None) -> int:
        b = (b"----qstart\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.3mf\"\r\n"
             b"Content-Type: application/octet-stream\r\n\r\n" + zbytes() + b"\r\n----qstart--\r\n")
        h = {"Content-Type": "multipart/form-data; boundary=--qstart"}
        if token: h["Authorization"] = f"Bearer {token}"
        st, raw = self.http.raw("POST", "/api/v1/archives/upload", b, h)
        self.assertEqual(st, 200, raw); return json.loads(raw.decode())["id"]

    def item(self, aid: int, token=None, **extra) -> dict:
        st, body = self.req("POST", "/api/v1/queue", token=token, payload={"archive_id": aid, **extra})
        self.assertEqual(st, 200, body); return body

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def test_start_core_flags_query_and_status_errors(self) -> None:
        aid = self.upload_archive()
        it = self.item(aid, skip_filament_check=False)
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start?skip_filament_check=maybe"),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/9999/start"), (404, {"detail": "Queue item not found"}))
        status, row = self.req("POST", f"/api/v1/queue/{it['id']}/start?skip_filament_check=true")
        self.assertEqual(status, 200, row)
        self.assertEqual((row["id"], row["status"], row["manual_start"], row["filament_short"],
                          row["skip_filament_check"], row["created_by_id"]),
                         (it["id"], "pending", False, False, True, None))
        # Missing query keeps existing skip flag; filament_short clears; re-start allowed while pending.
        self.sql("UPDATE print_queue SET manual_start = 1, filament_short = 1 WHERE id = ?", (it["id"],))
        status, row = self.req("POST", f"/api/v1/queue/{it['id']}/start?skip_filament_check=0")
        self.assertEqual((status, row["manual_start"], row["filament_short"], row["skip_filament_check"]),
                         (200, False, False, True))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start?skip_filament_check=on")[1]["skip_filament_check"], True)
        for stname in ("printing", "completed", "failed", "cancelled", "aborted"):
            self.sql("UPDATE print_queue SET status = ? WHERE id = ?", (stname, it["id"]))
            self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start"),
                             (400, {"detail": f"Can only start pending items, current status: '{stname}'"}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_start_review_ownership_claim_and_api_keys(self) -> None:
        aid = self.upload_archive()
        unowned = self.item(aid)  # created before auth -> created_by_id null, manual_start false
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        admin = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")[1]["access_token"]

        def mk(name: str, perms: list[str], ip: str):
            st, g = sim.groups_create({"name": f"g-{name}", "permissions": perms})
            st, u = sim.users_create({"username": name, "password": USER_PASSWORD, "role": "user", "group_ids": [g["id"]]})
            return sim.auth_login({"username": name, "password": USER_PASSWORD}, ip)[1]["access_token"], u["id"]

        bob, bob_id = mk("bob", ["queue:create", "queue:read_own", "queue:update_own", "archives:read_all",
                                 "archives:reprint_all"], "192.168.88.61")
        starter, starter_id = mk("starter", ["queue:create", "queue:read_own", "queue:update_own",
                                             "queue:start_unreviewed", "archives:read_all", "archives:reprint_all"],
                                 "192.168.88.62")
        carol, _ = mk("carol", ["printers:read"], "192.168.88.63")
        # Bob's created item needs review; bob cannot start it, admin (update_all) can.
        bob_item = self.item(aid, token=bob)
        self.assertTrue(bob_item["manual_start"])
        self.assertEqual(self.req("POST", f"/api/v1/queue/{bob_item['id']}/start", token=bob),
                         (403, {"detail": AWAIT_DETAIL}))
        status, started = self.req("POST", f"/api/v1/queue/{bob_item['id']}/start?skip_filament_check=true", token=admin)
        self.assertEqual((status, started["manual_start"], started["skip_filament_check"], started["created_by_id"]),
                         (200, False, True, bob_id))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{bob_item['id']}/start", token=carol),
                         (403, {"detail": "Missing permission: queue:update_own or queue:update_all"}))
        # Starter (start_unreviewed + update_own) starts own reviewed item and claims the ownerless one.
        st_item = self.item(aid, token=starter)
        self.sql("UPDATE print_queue SET manual_start = 1 WHERE id = ?", (st_item["id"],))
        status, row = self.req("POST", f"/api/v1/queue/{st_item['id']}/start", token=starter)
        self.assertEqual((status, row["manual_start"], row["created_by_id"]), (200, False, starter_id))
        # Starter's own item is done; another admin item still pending with review.
        admin_item = self.item(aid, token=admin)
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start", token=starter),
                         (403, {"detail": "You can only start your own queue items"}))
        # Claim unowned item (skip flags; manual_start might be false).
        self.sql("UPDATE print_queue SET manual_start = 1 WHERE id = ?", (unowned["id"],))
        status, row = self.req("POST", f"/api/v1/queue/{unowned['id']}/start", token=starter)
        self.assertEqual((status, row["manual_start"], row["created_by_id"]), (200, False, starter_id))
        # Anonymous 401.
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start"),
                         (401, {"detail": "Authentication required"}))
        # API keys: can_queue maps queue:update; key without it fails gate.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_ok = sim.api_keys_create(caller, {"name": "qs-ok", "can_queue": True, "can_read_status": True})
        st, key_no = sim.api_keys_create(caller, {"name": "qs-no", "can_queue": False, "can_read_status": True})
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start", api_key=key_ok["key"])[0], 200)
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: queue:update_own or queue:update_all"}))


if __name__ == "__main__":
    unittest.main()
