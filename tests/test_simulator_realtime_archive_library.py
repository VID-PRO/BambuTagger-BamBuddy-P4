"""Tests for archive/library realtime domain events on /api/v1/ws
(archive_created, archive_updated, library_files_changed; docs/REALTIME.md)."""
from __future__ import annotations
import http.client, io, json, sys, tempfile, threading, time, unittest, zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_websocket import WSClient  # noqa: E402

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
_MISSING = object()


def make_3mf(title: str = "WS Job") -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamwsev") -> tuple[bytes, str]:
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
    def raw(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse(); data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class RealtimeArchiveLibraryEventsTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(); self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA; sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(), ip="192.168.88.220")
        sim.init_db(); sim._load_or_create_jwt_secret(); self.http = _Http(); self._seq = 0; self.ws: list[WSClient] = []
    def tearDown(self) -> None:
        for ws in self.ws: ws.close()
        self.http.close(); sim.STATE.clear(); sim.SIM_DATA = self._orig_data; self._tmp.cleanup()

    def connect(self, path: str = "/api/v1/ws") -> WSClient:
        ws = WSClient(self.http.port, path); self.ws.append(ws); self.assertEqual(ws.status, 101); return ws

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body); return body["access_token"]

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
            raw: bytes | None = None, ctype: str | None = None):
        hdrs: dict[str, str] = {}
        if token: hdrs["Authorization"] = f"Bearer {token}"
        body = raw
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8"); hdrs["Content-Type"] = "application/json"
        if ctype: hdrs["Content-Type"] = ctype
        status, rh, data = self.http.raw(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode())
        return status, data

    def upload_archive(self, filename: str = "a.3mf", printer_id: int | None = None) -> dict:
        self._seq += 1
        body, ctype = multipart(filename, make_3mf(f"A{self._seq}"))
        q = f"?printer_id={printer_id}" if printer_id else ""
        status, _, raw = self.http.raw("POST", f"/api/v1/archives/upload{q}", body, {"Content-Type": ctype})
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())

    def upload_lib(self, filename: str = "l.3mf") -> dict:
        self._seq += 1
        body, ctype = multipart(filename, make_3mf(f"L{self._seq}"))
        status, _, raw = self.http.raw("POST", "/api/v1/library/files", body, {"Content-Type": ctype})
        self.assertEqual(status, 200, raw); return json.loads(raw.decode())

    def test_archive_events(self) -> None:
        st, p = sim.printers_create({"name": "P1", "serial_number": "00WS000001", "ip_address": "192.168.88.101",
                                     "access_code": "12345678", "model": "X1 Carbon"})
        self.assertEqual(st, 200, p)
        ws = self.connect()
        # Upload with printer_id / without -> archive_created.
        a = self.upload_archive("p.3mf", p["id"])
        self.assertEqual(ws.recv_json(), {"type": "archive_created", "data": {"printer_id": p["id"]}})
        b = self.upload_archive("q.3mf")
        self.assertEqual(ws.recv_json(), {"type": "archive_created", "data": {"printer_id": None}})
        # PATCH / favorite / source / f3d / upload-source / DELETE -> archive_updated.
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a['id']}", payload={"print_name": "Ren"})[0], 200)
        self.assertEqual(ws.recv_json(), {"type": "archive_updated", "printer_id": p["id"],
                                          "data": {"printer_id": p["id"]}})
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a['id']}/favorite")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "archive_updated")
        body, ctype = multipart("src.3mf", make_3mf("src"))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a['id']}/source", raw=body, ctype=ctype)[0], 200)
        self.assertEqual(ws.recv_json(), {"type": "archive_updated", "printer_id": p["id"],
                                          "data": {"printer_id": p["id"]}})
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}/source")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "archive_updated")
        body, ctype = multipart("d.f3d", b"design")
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a['id']}/f3d", raw=body, ctype=ctype)[0], 200)
        self.assertEqual(ws.recv_json()["type"], "archive_updated")
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}/f3d")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "archive_updated")
        # upload-source matches p.3mf archive by filename prefix and announces it.
        body, ctype = multipart("p_.3mf", make_3mf("p_"))
        self.assertEqual(self.req("POST", "/api/v1/archives/upload-source", raw=body, ctype=ctype)[0], 200)
        self.assertEqual(ws.recv_json()["type"], "archive_updated")
        # Delete archive announces archive_updated with its printer.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}")[0], 200)
        self.assertEqual(ws.recv_json(), {"type": "archive_updated", "printer_id": p["id"],
                                          "data": {"printer_id": p["id"]}})
        # Delete archive without printer -> null printer_id.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}")[0], 200)
        self.assertEqual(ws.recv_json(), {"type": "archive_updated", "printer_id": None,
                                          "data": {"printer_id": None}})

    def test_library_events_and_auth_token(self) -> None:
        ws = self.connect()
        lib = self.upload_lib()
        self.assertEqual(ws.recv_json(), {"type": "library_files_changed", "data": {}})
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{lib['id']}", payload={"notes": "n"})[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        status, folder = self.req("POST", "/api/v1/library/folders", payload={"name": "F"})
        self.assertEqual(status, 200); self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{lib['id']}", payload={"folder_id": folder["id"]})[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{lib['id']}")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{lib['id']}/restore")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{lib['id']}")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{lib['id']}")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{folder['id']}")[0], 200)
        self.assertEqual(ws.recv_json()["type"], "library_files_changed")
        # GETs and settings PUTs stay silent.
        self.assertEqual(self.req("GET", "/api/v1/library/files")[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/library/stats")[0], 200)
        self.assertEqual(self.req("PUT", "/api/v1/library/trash/settings",
                                  payload={"retention_days": 30})[0], 200)
        ws.send_json({"type": "ping"})
        self.assertEqual(ws.recv_json(), {"type": "pong"})
        # Auth enabled: JWT ws token connects and receives events.
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        admin = self.login()
        tok = sim.auth_ws_token(f"Bearer {admin}")[1]
        aws = self.connect(f"/api/v1/ws?token={tok['token']}")
        status, _ = self.req("POST", "/api/v1/library/folders", token=admin, payload={"name": "AuthF"})
        self.assertEqual(status, 200)
        self.assertEqual(aws.recv_json()["type"], "library_files_changed")


if __name__ == "__main__":
    unittest.main()
