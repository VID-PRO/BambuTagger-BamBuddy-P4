"""Tests for GET /archives/{id}/runs/{run_id}/timelapse and GET /archives/prints
(archive runs calendar over print_log_entries + active visible archives)."""
from __future__ import annotations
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
MP4 = b"\x00\x00\x00\x18ftypmp42run"


class ArchivePrintsRunTimelapseTestCase(unittest.TestCase):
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
        status, rh, data = self.http.request(method, path, None, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def req_json(self, method: str, path: str, **kw):
        status, body, _ = self.req(method, path, **kw)
        return status, body

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("p.3mf", make_3mf(title=title))
        h = {"Content-Type": ctype}
        if token:
            h["Authorization"] = f"Bearer {token}"
        status, _, data = self.http.request("POST", "/api/v1/archives/upload", body, h)
        self.assertEqual(status, 200, data)
        return json.loads(data.decode())

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def insert_run(self, **cols) -> int:
        names = ", ".join(cols)
        marks = ", ".join("?" for _ in cols)
        con = sim.db_connect()
        try:
            cur = con.execute(f"INSERT INTO print_log_entries ({names}) VALUES ({marks})", tuple(cols.values()))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str) -> tuple[str, int]:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"], (sim.authorize(f"Bearer {body['access_token']}", None)["caller"]["user_id"])

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        return self.login(username, USER_PASSWORD, ip)

    def test_run_timelapse_and_archive_prints_calendar(self) -> None:
        st, p1 = sim.printers_create({"name": "P1", "serial_number": "00PR000001", "ip_address": "192.168.88.101",
                                      "access_code": "12345678", "model": "X1 Carbon"})
        st, p2 = sim.printers_create({"name": "P2", "serial_number": "00PR000002", "ip_address": "192.168.88.102",
                                      "access_code": "12345678", "model": "P1S"})
        a = self.upload("Print A")
        b = self.upload("Print B")
        gone = self.upload("Gone")
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{gone['id']}")[0], 200)
        (sim.SIM_DATA / "tl").mkdir(parents=True)
        (sim.SIM_DATA / "tl" / "run1.avi").write_bytes(MP4)
        r1 = self.insert_run(archive_id=a["id"], status="completed", print_name="Run 1", printer_id=p1["id"],
                             started_at="2026-01-02 00:00:00", completed_at="2026-01-02 00:05:00",
                             created_at="2026-01-02 00:06:00", timelapse_path="tl/run1.avi")
        r2 = self.insert_run(archive_id=b["id"], status="failed", print_name="Run 2", printer_id=p2["id"],
                             started_at="2026-01-02 22:00:00", completed_at=None,
                             created_at="2026-01-02 23:59:59")
        r3 = self.insert_run(archive_id=a["id"], status="completed", printer_id=p1["id"],
                             completed_at="2026-01-03 00:00:00", created_at="2026-01-03 00:00:01",
                             timelapse_path="tl/missing.mp4")
        r4 = self.insert_run(archive_id=a["id"], status="running", timelapse_path="tl/run1.avi",
                             created_at="2026-01-02 12:00:00")
        deleted_run = self.insert_run(archive_id=gone["id"], status="completed",
                                      completed_at="2026-01-02 10:00:00", created_at="2026-01-02 10:00:00")
        # Run timelapse: archive print name + stored extension, headers/ETag.
        status, raw, rh = self.req("GET", f"/api/v1/archives/{a['id']}/runs/{r1}/timelapse")
        self.assertEqual((status, raw, rh["content-type"]), (200, MP4, "video/x-msvideo"))
        self.assertEqual(rh["content-disposition"],
                         "attachment; filename=\"Print A.avi\"; filename*=UTF-8''Print%20A.avi")
        self.assertEqual(rh["cache-control"], "no-cache, must-revalidate")
        self.assertRegex(rh["etag"], r'^"\d+"$')
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{b['id']}/runs/{r1}/timelapse"),
                         (404, {"detail": "Run not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{a['id']}/runs/{r4}/timelapse"),
                         (404, {"detail": "Run not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{b['id']}/runs/{r2}/timelapse"),
                         (404, {"detail": "Timelapse not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{a['id']}/runs/{r3}/timelapse"),
                         (404, {"detail": "Timelapse file not found"}))
        self.sql("UPDATE print_log_entries SET timelapse_path = '../escape.mp4' WHERE id = ?", (r3,))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{a['id']}/runs/{r3}/timelapse"),
                         (404, {"detail": "Timelapse file not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{a['id']}/runs/9999/timelapse"),
                         (404, {"detail": "Run not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{gone['id']}/runs/{deleted_run}/timelapse"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req_json("GET", f"/api/v1/archives/{a['id']}/runs/abc/timelapse"),
                         (404, {"detail": "Not Found"}))
        # /archives/prints: visible active archives, ended = COALESCE(completed_at, created_at), UTC day bounds.
        status, body = self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02")
        self.assertEqual(status, 200, body)
        self.assertEqual((body["total"], [i["id"] for i in body["items"]], body["deleted_archive_ids"]),
                         (2, [r1, r2], []))
        self.assertEqual(body["items"][1]["completed_at"], None)
        self.assertEqual(body["items"][1]["created_at"], "2026-01-02T23:59:59")
        self.assertIn("notes", body["items"][0])
        status, body = self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-03")
        self.assertEqual([i["id"] for i in body["items"]], [r1, r2, r3])
        status, body = self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02"
                                                                 f"&printer_id={p2['id']}")
        self.assertEqual([i["id"] for i in body["items"]], [r2])
        status, body = self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02"
                                                                 "&limit=1&offset=1")
        self.assertEqual((body["total"], [i["id"] for i in body["items"]]), (2, [r2]))
        self.assertEqual(self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-01&date_to=2026-01-01")[1]
                         ["items"], [])
        for q, expected in (
            ("", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-01-02", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-01-02&date_to=bad", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-13-01&date_to=2026-01-02", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-01-02&date_to=2026-01-03&limit=0", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-01-02&date_to=2026-01-03&limit=1001", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-01-02&date_to=2026-01-03&offset=-1", (422, {"detail": "Invalid request"})),
            ("?date_from=2026-01-02&date_to=2026-01-03&printer_id=x", (422, {"detail": "Invalid request"})),
        ):
            self.assertEqual(self.req_json("GET", f"/api/v1/archives/prints{q}"), expected, q)
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_auth_visibility_media_tokens_and_api_keys(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin, admin_id = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob, bob_id = self.make_user("bob", ["archives:create", "archives:read_own"], "192.168.88.61")
        alice, _ = self.make_user("alice", ["archives:read_all"], "192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], "192.168.88.63")
        a = self.upload("Admin Archive", token=admin)
        b = self.upload("Bob Archive", token=bob)
        (sim.SIM_DATA / "tl").mkdir(parents=True)
        (sim.SIM_DATA / "tl" / "a.mkv").write_bytes(MP4)
        ra = self.insert_run(archive_id=a["id"], status="completed", completed_at="2026-01-02 10:00:00",
                             created_at="2026-01-02 10:00:00", timelapse_path="tl/a.mkv")
        rb = self.insert_run(archive_id=b["id"], status="completed", completed_at="2026-01-02 11:00:00",
                             created_at="2026-01-02 11:00:00")
        # /archives/prints read ownership + API key.
        self.assertEqual(self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02"),
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02",
                                       token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual([i["id"] for i in self.req_json(
            "GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02", token=bob)[1]["items"]], [rb])
        for token in (admin, alice):
            self.assertEqual([i["id"] for i in self.req_json(
                "GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02", token=token)[1]["items"]],
                [ra, rb])
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key = sim.api_keys_create(caller, {"name": "pr-key", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.req_json("GET", "/api/v1/archives/prints?date_from=2026-01-02&date_to=2026-01-02",
                                       api_key=key["key"])[1]["total"], 2)
        # Run timelapse media token/header gates.
        url = f"/api/v1/archives/{a['id']}/runs/{ra}/timelapse"
        self.assertEqual(self.req_json("GET", url), (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req_json("GET", url, token=bob), (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", url, token=alice)[:2], (200, MP4))
        status, m_alice, _ = sim.auth_media_token(f"Bearer {alice}")
        status, m_bob, _ = sim.auth_media_token(f"Bearer {bob}")
        status, m_carol, _ = sim.auth_media_token(f"Bearer {carol}")
        self.assertEqual(self.req("GET", f"{url}?token={m_alice['token']}")[:2], (200, MP4))
        self.assertEqual(self.req_json("GET", f"{url}?token={m_bob['token']}"),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req_json("GET", f"{url}?token={m_carol['token']}"),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        self.assertEqual(self.req_json("GET", f"{url}?token=bogus"),
                         (401, {"detail": "Valid media token required. Obtain one from POST /api/v1/auth/media-token"}))


if __name__ == "__main__":
    unittest.main()
