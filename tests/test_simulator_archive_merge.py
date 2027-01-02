"""Tests for archive merge endpoints (/archives/merge-count, /merge-preview,
POST /merge; schema v19 archive_aliases): grouping by hash/owner/project, busy and
conflicting-file skips, run/queue/photo moves, aliases, permissions and events."""
from __future__ import annotations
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


def zbytes(title: str) -> bytes:
    buf = io.BytesIO()
    info = zipfile.ZipInfo("Metadata/project_settings.config", date_time=(2024, 1, 1, 0, 0, 0))
    info.compress_type = zipfile.ZIP_DEFLATED
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr(info, json.dumps({"title": title}))
    return buf.getvalue()


class ArchiveMergeTestCase(unittest.TestCase):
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
            payload: object = None, raw: bytes | None = None, ctype: str | None = None):
        headers: dict[str, str] = {}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if api_key:
            headers["X-API-Key"] = api_key
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode()
            headers["Content-Type"] = "application/json"
        if ctype:
            headers["Content-Type"] = ctype
        status, _, data = self.http.request(method, path, body, headers)
        return (status, json.loads(data.decode())) if data and data[:1] in (b"{", b"[") else (status, data)

    def upload(self, content: bytes, token: str | None = None) -> dict:
        body, ctype = multipart("m.3mf", content)
        st, data = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
        return data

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
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"], sim.authorize(f"Bearer {body['access_token']}", None)["caller"]["user_id"]

    def make_user(self, username: str, permissions: list[str], ip: str) -> tuple[str, int]:
        st, g = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        st, u = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                  "group_ids": [g["id"]]})
        return self.login(username, USER_PASSWORD, ip)

    def test_merge_count_preview_and_merge(self) -> None:
        c_a, c_b, c_c, c_d, c_e, c_f = (zbytes(f"C{i}") for i in range(6))
        a1, a2 = self.upload(c_a), self.upload(c_a)
        b1, b2 = self.upload(c_b), self.upload(c_b)
        c1, c2 = self.upload(c_c), self.upload(c_c)
        d1, d2 = self.upload(c_d), self.upload(c_d)
        e1, e2 = self.upload(c_e), self.upload(c_e)
        f1, f2 = self.upload(c_f), self.upload(c_f)
        # b: conflicting source files.
        (sim.SIM_DATA / "src").mkdir()
        (sim.SIM_DATA / "src" / "one.3mf").write_bytes(b"one")
        (sim.SIM_DATA / "src" / "two.3mf").write_bytes(b"two")
        self.sql("UPDATE print_archives SET source_3mf_path = 'src/one.3mf' WHERE id = ?", (b1["id"],))
        self.sql("UPDATE print_archives SET source_3mf_path = 'src/two.3mf' WHERE id = ?", (b2["id"],))
        # c: pending queue item -> busy.
        self.sql("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'pending', 1)", (c1["id"],))
        # d: run completed just now -> busy; e: running run -> busy; f: old completed run -> mergeable.
        self.insert_run(archive_id=d2["id"], status="completed", completed_at="CURRENT_TIMESTAMP")
        self.sql("UPDATE print_log_entries SET completed_at = CURRENT_TIMESTAMP WHERE archive_id = ?", (d2["id"],))
        self.insert_run(archive_id=e1["id"], status="running")
        rf = self.insert_run(archive_id=f1["id"], status="completed", completed_at="2020-01-01 00:00:00")
        # Photos/runs/queue on a2 to move.
        self.sql("UPDATE print_archives SET photos = '[\"s.png\"]' WHERE id = ?", (a1["id"],))
        self.sql("UPDATE print_archives SET photos = '[\"p.png\"]' WHERE id = ?", (a2["id"],))
        (sim.SIM_DATA / "archives" / str(a1["id"]) / "photos").mkdir(parents=True)
        (sim.SIM_DATA / "archives" / str(a2["id"]) / "photos").mkdir(parents=True)
        (sim.SIM_DATA / "archives" / str(a1["id"]) / "photos" / "s.png").write_bytes(b"s")
        (sim.SIM_DATA / "archives" / str(a2["id"]) / "photos" / "p.png").write_bytes(b"p")
        ra = self.insert_run(archive_id=a2["id"], status="completed", completed_at="2020-01-01 00:00:00")
        self.sql("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'cancelled', 2)", (a2["id"],))
        st, count = self.req("GET", "/api/v1/archives/merge-count")
        self.assertEqual((st, count), (200, {"groups": 6}))
        st, preview = self.req("GET", "/api/v1/archives/merge-preview")
        self.assertEqual(st, 200, preview)
        self.assertEqual([g["survivor"]["id"] for g in preview["groups"]],
                         [a1["id"], b1["id"], c1["id"], d1["id"], e1["id"], f1["id"]])
        by_id = {g["survivor"]["id"]: g for g in preview["groups"]}
        self.assertEqual((by_id[a1["id"]]["skipped"], [m["id"] for m in by_id[a1["id"]]["merged"]]),
                         (None, [a2["id"]]))
        self.assertEqual(set(by_id[a1["id"]]["survivor"]),
                         {"id", "print_name", "filename", "created_at", "run_count"})
        self.assertEqual(by_id[b1["id"]]["skipped"], "conflicting_files")
        self.assertEqual(by_id[c1["id"]]["skipped"], "busy")
        self.assertEqual(by_id[d1["id"]]["skipped"], "busy")
        self.assertEqual(by_id[e1["id"]]["skipped"], "busy")
        self.assertEqual((by_id[f1["id"]]["skipped"], by_id[f1["id"]]["survivor"]["run_count"],
                          by_id[f1["id"]]["merged"][0]["run_count"]), (None, 1, 0))
        # Merge a (dedup with unknown/busy/conflict entries).
        st, body = self.req("POST", "/api/v1/archives/merge", payload={
            "survivor_ids": [a1["id"], b1["id"], c1["id"], 9999, a1["id"]]})
        self.assertEqual((st, body), (200, {
            "merged": [{"survivor_id": a1["id"], "merged_ids": [a2["id"]]}],
            "skipped": [
                {"survivor_id": b1["id"], "reason": "conflicting_files"},
                {"survivor_id": c1["id"], "reason": "busy"},
                {"survivor_id": 9999, "reason": "not_a_group"},
            ]}))
        active_ids = [int(r["id"]) for r in self.sql(
            "SELECT id FROM print_archives WHERE deleted_at IS NULL ORDER BY id")]
        self.assertNotIn(a2["id"], active_ids)
        self.assertIn(a1["id"], active_ids)
        self.assertEqual(self.sql("SELECT archive_id FROM print_log_entries WHERE id = ?", (ra,))[0][0], a1["id"])
        self.assertEqual(self.sql("SELECT archive_id FROM print_queue WHERE archive_id = ?", (a1["id"],))[0][0],
                         a1["id"])
        self.assertEqual(self.sql("SELECT archive_id FROM print_queue WHERE status = 'cancelled' "
                                  "AND position = 2")[0][0], a1["id"])
        self.assertEqual(self.sql("SELECT archive_id FROM archive_aliases WHERE merged_archive_id = ?",
                                  (a2["id"],))[0][0], a1["id"])
        photos = sim._archive_photos_list(self.sql(
            "SELECT photos FROM print_archives WHERE id = ?", (a1["id"],))[0][0])
        self.assertEqual(photos, ["s.png", "p.png"])
        self.assertTrue((sim.SIM_DATA / "archives" / str(a1["id"]) / "photos" / "p.png").is_file())
        st, after = self.req("GET", "/api/v1/archives/merge-count")
        self.assertEqual((st, after), (200, {"groups": 5}))
        st, again = self.req("POST", "/api/v1/archives/merge", payload={"survivor_ids": [a1["id"]]})
        self.assertEqual((st, again), (200, {"merged": [], "skipped": [
            {"survivor_id": a1["id"], "reason": "not_a_group"}]}))
        # Request validation.
        for bad in ({}, {"survivor_ids": []}, {"survivor_ids": "x"}, {"survivor_ids": [1, True]},
                    {"survivor_ids": [1.5]}, {"survivor_ids": list(range(1, 502))}):
            self.assertEqual(self.req("POST", "/api/v1/archives/merge", payload=bad),
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/archives/merge", raw=b"{", ctype="application/json"),
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("POST", "/api/v1/archives/merge", raw=b"[]", ctype="application/json"),
                         (422, {"detail": "Invalid request"}))
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives/merge-count")[:2],
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_permissions_and_api_keys(self) -> None:
        a1, a2 = self.upload(zbytes("Same")), self.upload(zbytes("Same"))
        self.assertEqual(self.req("GET", "/api/v1/archives/merge-count")[0], 200)
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        admin, _ = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        bob, _ = self.make_user("bob", ["archives:read_all"], "192.168.88.61")
        for method, path, payload in (("GET", "/api/v1/archives/merge-count", None),
                                      ("GET", "/api/v1/archives/merge-preview", None),
                                      ("POST", "/api/v1/archives/merge", {"survivor_ids": [a1["id"]]})):
            self.assertEqual(self.req(method, path, payload=payload),
                             (401, {"detail": "Authentication required"}))
            self.assertEqual(self.req(method, path, token=bob, payload=payload),
                             (403, {"detail": "Missing required permissions: archives:update_all, archives:delete_all"}))
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key_no = sim.api_keys_create(caller, {"name": "mg-no", "can_manage_archives": False,
                                                  "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/merge-count", api_key=key_no["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        st, key_ok = sim.api_keys_create(caller, {"name": "mg-ok", "can_manage_archives": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/archives/merge-count", api_key=key_ok["key"])[0], 200)
        st, body = self.req("POST", "/api/v1/archives/merge", token=admin,
                            payload={"survivor_ids": [a1["id"]]})
        self.assertEqual((st, body["merged"][0]["merged_ids"]), (200, [a2["id"]]))


if __name__ == "__main__":
    unittest.main()
