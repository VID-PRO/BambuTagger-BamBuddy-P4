"""Printer-scope enforcement in library (#1727): folder archive links
(archive_id/archive_name hidden or 404 for out-of-scope archives, including
archives visible through a run on an in-scope printer), by-archive facade, and
library add-to-queue printer/model scope checks."""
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
from test_simulator_library_add_to_queue import _Http, make_lib_3mf, multipart as lib_multipart  # noqa: E402
from test_simulator_queue import make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
MODEL_DETAIL = ("A caller limited to certain printers must queue to a specific printer, "
                "not to any printer of a model")


class LibraryScopeTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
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
        self.p1 = self.printer("Alpha", "00LS000001", "X1C")
        self.p2 = self.printer("Bravo", "00LS000002", "X1C")
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        self.admin_id = int(sim.users_list()[1][0]["id"])
        st, group = sim.groups_create({
            "name": "TeamA",
            "permissions": ["library:read_all", "library:update_all", "library:upload",
                            "queue:create", "queue:read_all", "queue:update_all",
                            "archives:read_all", "archives:reprint_all"],
            "restrict_printers": True, "printer_ids": [self.p1],
        })
        self.assertEqual(st, 201, group)
        self.group_id = int(group["id"])
        st, user = sim.users_create({"username": "u1", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [self.group_id]})
        self.assertEqual(st, 201, user)
        self.u1_token = self.login("u1", USER_PASSWORD, "192.168.88.61")
        admin_caller = sim.authorize(f"Bearer {self.admin_token}", None, ())["caller"]
        st, key = sim.api_keys_create(admin_caller, {"name": "p1key", "printer_ids": [self.p1]})
        self.assertEqual(st, 201, key)
        self.key = key["key"]
        # Archives: A1 on Alpha, A2 on Bravo, A_run on Bravo with a run on Alpha.
        self.a1 = self.upload_archive("Alpha Job", "alpha.3mf")
        self.a2 = self.upload_archive("Bravo Job", "bravo.3mf")
        self.a_run = self.upload_archive("Run Job", "run.3mf")
        self.sql("UPDATE print_archives SET printer_id = ? WHERE id = ?", (self.p1, self.a1))
        self.sql("UPDATE print_archives SET printer_id = ? WHERE id = ?", (self.p2, self.a2))
        self.sql("UPDATE print_archives SET printer_id = ? WHERE id = ?", (self.p2, self.a_run))
        self.sql("INSERT INTO print_log_entries (archive_id, printer_id, printer_name, print_name, status, "
                 "created_by_id) VALUES (?, ?, 'Alpha', 'Run Job', 'completed', ?)",
                 (self.a_run, self.p1, self.admin_id))
        # A sliced library file for add-to-queue.
        self.library_file_id = self.upload_library()

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object = None, raw: bytes | None = None,
            token: str | None = None, api_key: str | None = None, ctype: str | None = None):
        hdrs: dict[str, str] = {}
        body = raw
        if payload is not None:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        if ctype:
            hdrs["Content-Type"] = ctype
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode("utf-8")), rh
        return status, data, rh

    def login(self, username: str, password: str, ip: str) -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def printer(self, name: str, serial: str, model: str) -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial, "ip_address": "192.168.88.101",
                                        "access_code": "12345678", "model": model})
        self.assertEqual(st, 200, body)
        return int(body["id"])

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return cur.rowcount
        finally:
            con.close()

    def upload_archive(self, title: str, filename: str) -> int:
        body, ctype = multipart(filename, make_3mf(title, "X1C"))
        st, data, _ = self.req("POST", "/api/v1/archives/upload", raw=body,
                               token=self.admin_token, ctype=ctype)
        self.assertEqual(st, 200, data)
        return int(data["id"])

    def upload_library(self) -> int:
        body, ctype = lib_multipart("job.gcode.3mf", make_lib_3mf([{"index": 1}], model="X1C"))
        st, data, _ = self.req("POST", "/api/v1/library/files", raw=body,
                               token=self.admin_token, ctype=ctype)
        self.assertEqual(st, 200, data)
        return int(data["id"])

    def test_folder_archive_links_and_add_to_queue_scope(self) -> None:
        # Admin links a folder to the out-of-scope archive; the link is hidden from u1.
        st, hidden, _ = self.req("POST", "/api/v1/library/folders", token=self.admin_token,
                                 payload={"name": "HiddenLink", "archive_id": self.a2})
        self.assertEqual(st, 200, hidden)
        self.assertEqual(hidden["archive_id"], self.a2)
        st, got, _ = self.req("GET", f"/api/v1/library/folders/{hidden['id']}", token=self.u1_token)
        self.assertEqual((st, got.get("archive_id"), got.get("archive_name")), (200, None, None))
        st, admin_got, _ = self.req("GET", f"/api/v1/library/folders/{hidden['id']}", token=self.admin_token)
        self.assertEqual((admin_got["archive_id"], admin_got["archive_name"]), (self.a2, "Bravo Job"))
        st, tree, _ = self.req("GET", "/api/v1/library/folders", token=self.u1_token)
        node = next(n for n in tree if n["id"] == hidden["id"])
        self.assertEqual((node["archive_id"], node["archive_name"]), (None, None))

        # Linking an out-of-scope archive is 404; in-scope and run-visible archives work.
        self.assertEqual(self.req("POST", "/api/v1/library/folders", token=self.u1_token,
                                  payload={"name": "Bad", "archive_id": self.a2})[:2],
                         (404, {"detail": "Archive not found"}))
        st, own, _ = self.req("POST", "/api/v1/library/folders", token=self.u1_token,
                              payload={"name": "Own", "archive_id": self.a1})
        self.assertEqual((st, own["archive_id"], own["archive_name"]), (200, self.a1, "Alpha Job"))
        st, run_link, _ = self.req("POST", "/api/v1/library/folders", token=self.u1_token,
                                   payload={"name": "RunLink", "archive_id": self.a_run})
        self.assertEqual((st, run_link["archive_id"]), (200, self.a_run))
        # PUT link update follows the same visibility rules.
        st, upd, _ = self.req("PUT", f"/api/v1/library/folders/{own['id']}", token=self.u1_token,
                              payload={"archive_id": self.a2})
        self.assertEqual((st, upd), (404, {"detail": "Archive not found"}))
        st, upd, _ = self.req("PUT", f"/api/v1/library/folders/{own['id']}", token=self.u1_token,
                              payload={"archive_id": self.a1})
        self.assertEqual((st, upd["archive_id"]), (200, self.a1))

        # by-archive facade is empty for an invisible archive; visible one lists the folder.
        st, hidden_list, _ = self.req("GET", f"/api/v1/library/folders/by-archive/{self.a2}",
                                      token=self.u1_token)
        self.assertEqual((st, hidden_list), (200, []))
        st, visible_list, _ = self.req("GET", f"/api/v1/library/folders/by-archive/{self.a1}",
                                       token=self.u1_token)
        self.assertEqual((st, [f["id"] for f in visible_list]), (200, [own["id"]]))
        st, run_list, _ = self.req("GET", f"/api/v1/library/folders/by-archive/{self.a_run}",
                                   token=self.u1_token)
        self.assertEqual((st, [f["id"] for f in run_list]), (200, [run_link["id"]]))

        # add-to-queue: printer scope + model-target rule for restricted API keys.
        st, added, _ = self.req("POST", "/api/v1/library/files/add-to-queue", token=self.u1_token,
                                payload={"file_ids": [self.library_file_id], "printer_id": self.p1})
        self.assertEqual((st, added.get("added_count", len(added.get("added", [])))), (200, 1), added)
        self.assertEqual(self.req("POST", "/api/v1/library/files/add-to-queue", token=self.u1_token,
                                  payload={"file_ids": [self.library_file_id], "printer_id": self.p2})[:2],
                         (404, {"detail": "Printer not found"}))
        st, model_added, _ = self.req("POST", "/api/v1/library/files/add-to-queue", token=self.u1_token,
                                      payload={"file_ids": [self.library_file_id], "target_model": "X1C"})
        self.assertEqual(st, 200, model_added)
        self.assertEqual(self.req("POST", "/api/v1/library/files/add-to-queue", api_key=self.key,
                                  payload={"file_ids": [self.library_file_id], "printer_id": self.p2})[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", "/api/v1/library/files/add-to-queue", api_key=self.key,
                                  payload={"file_ids": [self.library_file_id]})[:2],
                         (400, {"detail": MODEL_DETAIL}))
        st, key_added, _ = self.req("POST", "/api/v1/library/files/add-to-queue", api_key=self.key,
                                    payload={"file_ids": [self.library_file_id], "printer_id": self.p1})
        self.assertEqual(st, 200, key_added)


if __name__ == "__main__":
    unittest.main()
