from __future__ import annotations
import http.client, json, sys, tempfile, threading, time, unittest
from http.server import ThreadingHTTPServer
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True); self.thread.start()
    def close(self) -> None:
        self.server.shutdown(); self.server.server_close(); self.thread.join(timeout=5)


class ArchiveReprintGoneTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(); self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA; sim.SIM_DATA = self.tmp
        sim.STATE.clear(); sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db",
                                            started=time.time(), ip="192.168.88.220")
        sim.init_db(); sim._load_or_create_jwt_secret(); self.http = _Http()
    def tearDown(self) -> None:
        self.http.close(); sim.STATE.clear(); sim.SIM_DATA = self._orig; self._tmp.cleanup()

    def post(self, path: str, token: str | None = None, api_key: str | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.http.port, timeout=20)
        hdrs = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        if api_key: hdrs["X-API-Key"] = api_key
        try:
            conn.request("POST", path, body=b"", headers=hdrs)
            resp = conn.getresponse(); raw = resp.read()
            return resp.status, json.loads(raw.decode())
        finally:
            conn.close()

    def test_reprint_stub_validation_permissions(self) -> None:
        self.assertEqual(self.post("/api/v1/archives/1/reprint"),
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.post("/api/v1/archives/1/reprint?printer_id=abc"),
                         (422, {"detail": "Invalid request"}))
        msg = {"detail": "Direct archive reprint has been removed. Create a print queue item with POST /queue/."}
        for pid in ("1", "0", "-2", "9999"):
            self.assertEqual(self.post(f"/api/v1/archives/123/reprint?printer_id={pid}"), (410, msg))
        self.assertEqual(self.post("/api/v1/archives/0/reprint?printer_id=1"), (404, {"detail": "Not Found"}))
        self.assertEqual(self.post("/api/v1/archives/abc/reprint?printer_id=1"), (404, {"detail": "Not Found"}))
        # Auth enabled: queue:create required (admin passes, read-only user 403).
        status, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": "Admin123!"})
        self.assertEqual(status, 200)
        status, login, _ = sim.auth_login({"username": "admin", "password": "Admin123!"}, "192.168.88.50")
        self.assertEqual(status, 200); admin = login["access_token"]
        self.assertEqual(self.post("/api/v1/archives/1/reprint?printer_id=1"),
                         (401, {"detail": "Authentication required"}))
        status, group = sim.groups_create({"name": "g-ro", "permissions": ["printers:read"]})
        status, user = sim.users_create({"username": "ro", "password": "Userpass1!", "role": "user",
                                         "group_ids": [group["id"]]})
        status, l2, _ = sim.auth_login({"username": "ro", "password": "Userpass1!"}, "192.168.88.60")
        ro = l2["access_token"]
        self.assertEqual(self.post("/api/v1/archives/1/reprint?printer_id=1", token=ro),
                         (403, {"detail": "Missing required permissions: queue:create"}))
        self.assertEqual(self.post("/api/v1/archives/1/reprint?printer_id=1", token=admin), (410, msg))
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_no = sim.api_keys_create(caller, {"name": "rp-no", "can_queue": False, "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.post("/api/v1/archives/1/reprint?printer_id=1", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_queue' permission"}))


if __name__ == "__main__":
    unittest.main()
