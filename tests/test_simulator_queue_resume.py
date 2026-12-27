"""Tests for POST /api/v1/queue/printer/{id}/resume and /model/{model}/resume
(mirrors bam_queue_resume_printer_json/resume_model_json; docs/QUEUE.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def multipart(filename: str, content: bytes, boundary: str = "----bamqresume") -> tuple[bytes, str]:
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


class QueueResumeTestCase(unittest.TestCase):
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
        self.assertEqual(status, 200, body)
        return self.login("admin", ADMIN_PASSWORD)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body); return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> str:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip)

    def req(self, method: str, path: str, *, token: str | None = None, api_key: str | None = None,
            payload: object = _MISSING):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        body = None
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8"); hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall(); con.commit(); return rows
        finally:
            con.close()

    def printer(self, model: str, name: str | None = None) -> dict:
        self._seq += 1
        status, body = sim.printers_create({"name": name or f"P{self._seq}", "serial_number": f"00R{self._seq:09d}",
                                            "ip_address": "192.168.88.101", "access_code": "12345678", "model": model})
        self.assertEqual(status, 200, body); return body

    def setup_jobs(self):
        p1 = self.printer("X1 Carbon", "P1"); p2 = self.printer("X1 Carbon", "P2")
        p3 = self.printer("X1 Carbon", "P3 inactive"); p4 = self.printer("X1C", "P4 X1C")
        self.sql("UPDATE printers SET is_active = 0 WHERE id = ?", (p3["id"],))
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("Metadata/project_settings.config", json.dumps({"title": "Resume"}))
        body, ctype = multipart("r.3mf", buf.getvalue())
        status, _, raw = self.http.request("POST", "/api/v1/archives/upload", body,
                                           {"Content-Type": ctype, "Content-Length": str(len(body))})
        self.assertEqual(status, 200, raw); arc = json.loads(raw.decode())
        def add(printer_id: int) -> int:
            status, row = self.req("POST", "/api/v1/queue", payload={"archive_id": arc["id"], "printer_id": printer_id})
            self.assertEqual(status, 200, row); return row["id"]
        return p1, p2, p3, p4, add

    def test_printer_and_model_resume(self) -> None:
        p1, p2, p3, p4, add = self.setup_jobs()
        a, b, c, d, e, f = (add(p1["id"]) for _ in range(6))
        self.sql("UPDATE print_queue SET status = 'failed', completed_at = CURRENT_TIMESTAMP WHERE id = ?", (a,))
        self.sql("UPDATE print_queue SET status = 'aborted', gate_acknowledged = 0 WHERE id = ?", (b,))
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 1 WHERE id = ?", (c,))
        self.sql("UPDATE print_queue SET status = 'skipped', error_message = 'Previous print failed or was aborted', "
                 "completed_at = CURRENT_TIMESTAMP WHERE id = ?", (d,))
        self.sql("UPDATE print_queue SET status = 'skipped', error_message = 'other reason' WHERE id = ?", (e,))
        g = add(p2["id"]); h = add(p3["id"])
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 0 WHERE id IN (?, ?)", (g, h))
        # Unknown/malformed printer paths.
        self.assertEqual(self.req("POST", "/api/v1/queue/printer/9999/resume"), (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/printer/0/resume"), (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/printer/-2/resume"), (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/printer/abc/resume"), (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/printer/1/resume/extra"), (404, {"detail": "Not Found"}))
        status, body = self.req("POST", f"/api/v1/queue/printer/{p1['id']}/resume")
        self.assertEqual((status, body), (200, {"acknowledged": 2, "restored": 1}))
        self.assertEqual(self.req("POST", f"/api/v1/queue/printer/{p1['id']}/resume"),
                         (200, {"acknowledged": 0, "restored": 0}))
        rows = {r["id"]: dict(r) for r in self.sql("SELECT id, status, gate_acknowledged, error_message, completed_at "
                                                   "FROM print_queue")}
        self.assertEqual((rows[a]["status"], rows[a]["gate_acknowledged"]), ("failed", 1))
        self.assertEqual((rows[b]["status"], rows[b]["gate_acknowledged"]), ("aborted", 1))
        self.assertEqual((rows[d]["status"], rows[d]["error_message"], rows[d]["completed_at"]), ("pending", None, None))
        self.assertEqual((rows[e]["status"], rows[e]["error_message"]), ("skipped", "other reason"))
        self.assertEqual((rows[f]["status"], rows[f]["gate_acknowledged"]), ("pending", 0))
        self.assertEqual((rows[g]["gate_acknowledged"], rows[h]["gate_acknowledged"]), (0, 0))

        # Model resume: active printers of the model only; URL-encoded model;
        # skipped items are not restored by the model endpoint.
        i, j, k = add(p1["id"]), add(p2["id"]), add(p3["id"])
        l = add(p2["id"])
        x = add(p4["id"])
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 0 WHERE id = ?", (i,))
        self.sql("UPDATE print_queue SET status = 'aborted', gate_acknowledged = 0 WHERE id = ?", (j,))
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 0 WHERE id = ?", (k,))
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 0 WHERE id = ?", (x,))
        self.sql("UPDATE print_queue SET status = 'skipped', error_message = 'Previous print failed or was aborted' "
                 "WHERE id = ?", (l,))
        # Gains acknowledged only for matching model; existing failed a too!
        status, body = self.req("POST", "/api/v1/queue/model/X1%20Carbon/resume")
        # matching active printers p1,p2; failed/aborted with gate_ack=0: a (failed), i, j -> 3.
        self.assertEqual((status, body), (200, {"acknowledged": 3, "printers": 2}))
        self.assertEqual(self.req("POST", "/api/v1/queue/model/X1%20Carbon/resume"),
                         (200, {"acknowledged": 0, "printers": 2}))
        rows = {r["id"]: dict(r) for r in self.sql("SELECT id, status, gate_acknowledged, error_message FROM print_queue")}
        self.assertEqual((rows[a]["gate_acknowledged"], rows[i]["gate_acknowledged"], rows[j]["gate_acknowledged"]),
                         (1, 1, 1))
        self.assertEqual((rows[k]["gate_acknowledged"], rows[x]["gate_acknowledged"]), (0, 0))
        self.assertEqual((rows[l]["status"], rows[l]["error_message"]),
                         ("skipped", "Previous print failed or was aborted"))
        # Normalization: X1C matches p4 only (active model exactly X1C).
        self.assertEqual(self.req("POST", "/api/v1/queue/model/X1C/resume"),
                         (200, {"acknowledged": 1, "printers": 1}))
        self.assertEqual(self.req("POST", "/api/v1/queue/model/NoSuch/resume"),
                         (200, {"acknowledged": 0, "printers": 0}))

    def test_permissions_api_keys_and_sd_missing(self) -> None:
        p1, p2, p3, p4, add = self.setup_jobs()
        x = add(p1["id"])
        self.sql("UPDATE print_queue SET status = 'failed', gate_acknowledged = 0 WHERE id = ?", (x,))
        admin = self.enable_auth()
        clerk = self.make_user("clerk", ["printers:read"], "192.168.88.61")
        editor = self.make_user("editor", ["queue:update_all", "printers:clear_plate"], "192.168.88.62")
        for path in (f"/api/v1/queue/printer/{p1['id']}/resume", "/api/v1/queue/model/X1%20Carbon/resume"):
            self.assertEqual(self.req("POST", path), (401, {"detail": "Authentication required"}), path)
            self.assertEqual(self.req("POST", path, token=clerk),
                             (403, {"detail": "Missing required permissions: queue:update_all"}), path)
        status, body = self.req("POST", f"/api/v1/queue/printer/{p1['id']}/resume", token=editor)
        self.assertEqual((status, body), (200, {"acknowledged": 1, "restored": 0}))
        self.assertEqual(self.req("POST", "/api/v1/queue/printer/9999/resume", token=editor),
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/queue/model/X1%20Carbon/resume", token=editor),
                         (200, {"acknowledged": 0, "printers": 2}))
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_ok = sim.api_keys_create(admin_caller, {"name": "resume-ok", "can_queue": True,
                                                            "can_read_status": True})
        self.assertEqual(status, 201)
        status, key_no = sim.api_keys_create(admin_caller, {"name": "resume-no", "can_queue": False,
                                                            "can_read_status": True})
        self.assertEqual(status, 201)
        for path in (f"/api/v1/queue/printer/{p1['id']}/resume", "/api/v1/queue/model/X1%20Carbon/resume"):
            self.assertEqual(self.req("POST", path, api_key=key_ok["key"])[0], 200, path)
            self.assertEqual(self.req("POST", path, api_key=key_no["key"]),
                             (403, {"detail": "API key does not have 'can_queue' permission"}), path)
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.req("POST", f"/api/v1/queue/printer/{p1['id']}/resume"),
                         (200, {"acknowledged": 0, "restored": 0}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("POST", f"/api/v1/queue/printer/{p1['id']}/resume"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.queue_resume_printer(1), (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.queue_resume_model("X1 Carbon"), (503, {"detail": sim.STORAGE_NOT_READY}))


if __name__ == "__main__":
    unittest.main()
