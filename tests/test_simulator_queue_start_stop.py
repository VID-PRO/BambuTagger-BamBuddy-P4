from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools")); sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_websocket import WSClient  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def zbytes(title: str = "T") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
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
            return r.status, {k.lower(): v for k, v in r.getheaders()}, d
        finally:
            conn.close()


class QueueStartNowStopTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(); self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA; sim.SIM_DATA = self.tmp
        sim.STATE.clear(); sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db",
                                            started=time.time(), ip="192.168.88.220")
        sim.init_db(); sim._load_or_create_jwt_secret(); self.http = _Http(); self._seq = 0; self.ws = []
    def tearDown(self) -> None:
        for w in self.ws: w.close()
        self.http.close(); sim.STATE.clear(); sim.SIM_DATA = self._orig; self._tmp.cleanup()

    def req(self, method: str, path: str, *, token=None, api_key=None, payload=_MISSING):
        h = {}
        if token: h["Authorization"] = f"Bearer {token}"
        if api_key: h["X-API-Key"] = api_key
        body = None
        if payload is not _MISSING:
            body = json.dumps(payload).encode(); h["Content-Type"] = "application/json"
        st, _, d = self.http.raw(method, path, body, h)
        return (st, json.loads(d.decode())) if d and d[:1] in (b"{", b"[") else (st, d)

    def upload_archive(self, token=None) -> int:
        self._seq += 1
        b = ("----qstop\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.3mf\"\r\n"
             "Content-Type: application/octet-stream\r\n\r\n").encode() + zbytes(f"A{self._seq}") + b"\r\n----qstop--\r\n"
        h = {"Content-Type": "multipart/form-data; boundary=--qstop"}
        if token: h["Authorization"] = f"Bearer {token}"
        st, _, raw = self.http.raw("POST", "/api/v1/archives/upload", b, h)
        self.assertEqual(st, 200, raw); return json.loads(raw.decode())["id"]

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def item(self, archive_id: int, token=None, **extra) -> dict:
        st, body = self.req("POST", "/api/v1/queue", token=token, payload={"archive_id": archive_id, **extra})
        self.assertEqual(st, 200, body); return body

    def test_start_now_and_stop_reconcile_and_event(self) -> None:
        st, p = sim.printers_create({"name": "P1", "serial_number": "00ST000001", "ip_address": "192.168.88.101",
                                     "access_code": "12345678", "model": "X1 Carbon"})
        self.assertEqual(st, 200, p)
        aid = self.upload_archive()
        ws = WSClient(self.http.port, "/api/v1/ws"); self.ws.append(ws); self.assertEqual(ws.status, 101)
        it = self.item(aid, printer_id=p["id"])
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start-now"), (409, {"detail": "This job is not preheating"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/9999/start-now"), (404, {"detail": "Queue item not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/stop"),
                         (400, {"detail": "Can only stop items that are printing, current status: 'pending'"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/9999/stop"), (404, {"detail": "Queue item not found"}))
        # Printing queue item + printing linked archive -> stop cancels both, offline error, archive_updated.
        self.sql("UPDATE print_queue SET status = 'printing', started_at = CURRENT_TIMESTAMP WHERE id = ?", (it["id"],))
        self.sql("UPDATE print_archives SET status = 'printing', started_at = CURRENT_TIMESTAMP WHERE id = ?", (aid,))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start-now"),
                         (409, {"detail": "This job is not preheating"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/stop"),
                         (200, {"message": "Queue item cancelled (printer was offline)"}))
        self.assertEqual(ws.recv_json(), {"type": "archive_updated", "printer_id": None,
                                          "data": {"printer_id": None}})
        row = self.req("GET", f"/api/v1/queue/{it['id']}")[1]
        self.assertEqual((row["status"], row["error_message"]),
                         ("cancelled", "Stopped by user (printer was offline)"))
        self.assertIsNotNone(row["completed_at"])
        arc = self.req("GET", f"/api/v1/archives/{aid}")[1]
        self.assertEqual((arc["status"], arc["failure_reason"]), ("cancelled", "userCancelled"))
        self.assertIsNotNone(self.sql("SELECT completed_at FROM print_archives WHERE id = ?", (aid,))[0]["completed_at"])
        # Stopping non-printing again is 400 with new status.
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/stop"),
                         (400, {"detail": "Can only stop items that are printing, current status: 'cancelled'"}))
        # Archive not in printing status stays untouched, no ws event.
        it2 = self.item(aid, printer_id=p["id"])
        self.sql("UPDATE print_queue SET status = 'printing' WHERE id = ?", (it2["id"],))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it2['id']}/stop"),
                         (200, {"message": "Queue item cancelled (printer was offline)"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{aid}")[1]["status"], "cancelled")
        ws.send_json({"type": "ping"}); self.assertEqual(ws.recv_json(), {"type": "pong"})
        # Cancelled/aborted/failed/unknown statuses.
        for stname in ("cancelled", "completed", "failed", "aborted"):
            self.sql("UPDATE print_queue SET status = ? WHERE id = ?", (stname, it2["id"]))
            self.assertEqual(self.req("POST", f"/api/v1/queue/{it2['id']}/stop"),
                             (400, {"detail": f"Can only stop items that are printing, current status: '{stname}'"}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/start-now"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{it['id']}/stop"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_permissions_ownership_and_api_keys(self) -> None:
        aid = self.upload_archive()
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        admin = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")[1]["access_token"]
        st, group = sim.groups_create({"name": "q-ed", "permissions": [
            "queue:create", "queue:read_own", "queue:update_own", "archives:read_all", "archives:reprint_all"]})
        st, user = sim.users_create({"username": "bob", "password": USER_PASSWORD, "role": "user", "group_ids": [group["id"]]})
        st, login, _ = sim.auth_login({"username": "bob", "password": USER_PASSWORD}, "192.168.88.60")
        bob = login["access_token"]
        st, group2 = sim.groups_create({"name": "q-ro", "permissions": ["printers:read"]})
        st, user2 = sim.users_create({"username": "carol", "password": USER_PASSWORD, "role": "user", "group_ids": [group2["id"]]})
        st, l2, _ = sim.auth_login({"username": "carol", "password": USER_PASSWORD}, "192.168.88.61")
        carol = l2["access_token"]
        bob_item = self.item(aid, token=bob)
        admin_item = self.item(aid, token=admin)
        self.sql("UPDATE print_queue SET status = 'printing' WHERE id = ?", (bob_item["id"],))
        # Anonymous -> 401; carol lacks queue update -> 403.
        for path in (f"/api/v1/queue/{bob_item['id']}/start-now", f"/api/v1/queue/{bob_item['id']}/stop"):
            self.assertEqual(self.req("POST", path), (401, {"detail": "Authentication required"}))
            self.assertEqual(self.req("POST", path, token=carol),
                             (403, {"detail": "Missing permission: queue:update_own or queue:update_all"}))
        # Own-only bob cannot touch admin's item (403 ownership messages, before status check).
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start-now", token=bob),
                         (403, {"detail": "You can only start your own queue items"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/stop", token=bob),
                         (403, {"detail": "You can only stop your own queue items"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start-now", token=admin),
                         (409, {"detail": "This job is not preheating"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{bob_item['id']}/stop", token=bob),
                         (200, {"message": "Queue item cancelled (printer was offline)"}))
        # API keys: can_queue maps queue:update; missing can_queue fails.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_ok = sim.api_keys_create(caller, {"name": "qstop-ok", "can_queue": True, "can_read_status": True})
        self.assertEqual(st, 201)
        st, key_no = sim.api_keys_create(caller, {"name": "qstop-no", "can_queue": False, "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/start-now", api_key=key_ok["key"]),
                         (409, {"detail": "This job is not preheating"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/stop", api_key=key_ok["key"]),
                         (400, {"detail": "Can only stop items that are printing, current status: 'pending'"}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/{admin_item['id']}/stop", api_key=key_no["key"]),
                         (403, {"detail": "Missing permission: queue:update_own or queue:update_all"}))
        # Unknown methods / malformed path remain 404.
        self.assertEqual(self.req("POST", "/api/v1/queue/1/startx"), (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/abc/start"), (404, {"detail": "Not Found"}))


if __name__ == "__main__":
    unittest.main()
