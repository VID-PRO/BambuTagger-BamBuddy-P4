"""Tests for Phase-2c archive tags, admin purge (preview/execute/settings) and
the archive-delete queue guard/cascade in the host simulator. Mirrors
components/bam_archives + api/routes/archives.py + archive_purge.py
(see docs/ARCHIVES.md).
"""
from __future__ import annotations

import http.client
import io
import json
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
PNG = b"\x89PNG\r\n\x1a\n" + b"\x00\x00\x00\rIHDR" + b"fake-thumbnail-bytes"
_MISSING = object()


def make_3mf(title: str = "Tagged Archive", pad: int = 0) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config",
                    "<config><plate><metadata key=\"prediction\" value=\"3600\"/>"
                    "<metadata key=\"weight\" value=\"12.5\"/>"
                    "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"12.5\"/></plate></config>")
        zf.writestr("Metadata/project_settings.config",
                    json.dumps({"layer_height": 0.2, "nozzle_diameter": 0.4, "title": title,
                                "printer_model": "X1 Carbon"}))
        zf.writestr("Metadata/plate_1.png", PNG)
        if pad:
            zf.writestr("3D/3dmodel.model", "x" * pad)
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamtestboundary") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="file"; filename="{filename}"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8")
    body += content + f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)

    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class ArchiveTagsPurgeTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        self._seq = 0

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def enable_auth(self) -> str:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        return self.login("admin", ADMIN_PASSWORD)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip), body["id"]

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
            raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def raw_req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
                raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        return self.http.request(method, path, body, hdrs)

    def upload(self, filename: str | None = None, *, pad: int = 0, token: str | None = None,
               query: str = "") -> dict:
        self._seq += 1
        name = filename or f"arch_{self._seq}.3mf"
        body, ctype = multipart(name, make_3mf(title=name, pad=pad))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", f"/api/v1/archives/upload{query}", body, hdrs)
        self.assertEqual(status, 200, raw)
        return json.loads(raw.decode())

    def tag_archive(self, aid: int, tags: object, token: str | None = None) -> dict:
        status, body = self.req("PATCH", f"/api/v1/archives/{aid}", payload={"tags": tags}, token=token)
        self.assertEqual(status, 200, body)
        return body

    def sql(self, statement: str, params: tuple = ()) -> list:
        con = sim.db_connect()
        try:
            rows = con.execute(statement, params).fetchall()
            con.commit()
            return rows
        finally:
            con.close()

    def tags(self, token: str | None = None):
        return self.req("GET", "/api/v1/archives/tags", token=token)

    def rename(self, old: str, payload: object, token: str | None = None):
        from urllib.parse import quote
        return self.req("PUT", f"/api/v1/archives/tags/{quote(old, safe='')}", payload=payload, token=token)

    def delete_tag(self, tag: str, token: str | None = None):
        from urllib.parse import quote
        return self.req("DELETE", f"/api/v1/archives/tags/{quote(tag, safe='')}", token=token)

    def preview(self, query: str = "", token: str | None = None):
        return self.req("GET", f"/api/v1/archives/purge/preview{query}", token=token)

    def purge(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/archives/purge", payload=payload, token=token)

    def settings_get(self, token: str | None = None):
        return self.req("GET", "/api/v1/archives/purge/settings", token=token)

    def settings_put(self, payload: object, token: str | None = None):
        return self.req("PUT", "/api/v1/archives/purge/settings", payload=payload, token=token)

    # -- tags ------------------------------------------------------------------

    def test_tags_lifecycle_auth_off(self) -> None:
        self.assertEqual(self.tags(), (200, []))
        a1 = self.upload("a1.3mf")
        a2 = self.upload("a2.3mf")
        a3 = self.upload("a3.3mf")
        a4 = self.upload("a4.3mf")
        a5 = self.upload("a5.3mf")
        self.tag_archive(a1["id"], "PLA, Batch")
        self.tag_archive(a2["id"], "pla,batch, PLA")  # mixed separators/case kept as tokens
        self.tag_archive(a3["id"], "PLA,  ")
        self.tag_archive(a4["id"], "")
        self.tag_archive(a5["id"], "PLA, Ghost")
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a5['id']}")[0], 200)
        # Deleted archives and empty tags are not listed (count desc, then lower(name)).
        self.assertEqual(self.tags(), (200, [
            {"name": "PLA", "count": 3},
            {"name": "Batch", "count": 1},
            {"name": "batch", "count": 1},
            {"name": "pla", "count": 1},
        ]))

        # Rename validation.
        for bad in (_MISSING, {}, {"new_name": ""}, {"new_name": "   "}, {"new_name": 5},
                    {"new_name": None}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.rename("PLA", payload), (400, {"detail": "new_name is required"}), bad)
        self.assertEqual(self.req("PUT", "/api/v1/archives/tags/PLA", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("PUT", "/api/v1/archives/tags/PLA", raw_body=b"[]")[:2],
                         (422, {"detail": "Invalid request"}))
        # Unknown tag paths: bodyless so the early 404 cannot race the local
        # HTTP client on Windows.
        self.assertEqual(self.req("PUT", "/api/v1/archives/tags/")[:2],
                         (404, {"detail": "Not Found"}))
        self.assertEqual(self.req("PUT", "/api/v1/archives/tags/PLA/extra")[:2],
                         (404, {"detail": "Not Found"}))

        # Rename trims the new name; same name and unknown tags are no-ops.
        self.assertEqual(self.rename("PLA", {"new_name": "  Matched  "}), (200, {"affected": 3}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a1['id']}")[1]["tags"], "Matched, Batch")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}")[1]["tags"], "pla, batch, Matched")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a3['id']}")[1]["tags"], "Matched")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a4['id']}")[1]["tags"], "")
        self.assertEqual(self.rename("Matched", {"new_name": "Matched"}), (200, {"affected": 0}))
        self.assertEqual(self.rename("Ghost", {"new_name": "Spook"}), (200, {"affected": 0}))
        self.assertEqual(self.rename("Missing", {"new_name": "x"}), (200, {"affected": 0}))
        self.assertEqual(self.tags()[1][0], {"name": "Matched", "count": 3})
        # The soft-deleted archive kept its own tags untouched.
        self.assertEqual(self.sql("SELECT tags FROM print_archives WHERE id = ?", (a5["id"],))[0]["tags"],
                         "PLA, Ghost")

        # Rename to a tag already present on the same archive dedupes.
        a6 = self.upload("a6.3mf")
        self.tag_archive(a6["id"], "X, Y")
        self.assertEqual(self.rename("X", {"new_name": "Y"}), (200, {"affected": 1}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a6['id']}")[1]["tags"], "Y")
        # Replace token "batch" with "Batch" then collapse the two spellings.
        self.assertEqual(self.rename("batch", {"new_name": "Batch"}), (200, {"affected": 1}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}")[1]["tags"], "pla, Batch, Matched")
        self.assertEqual(self.rename("Batch", {"new_name": "batch"}), (200, {"affected": 2}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a1['id']}")[1]["tags"], "Matched, batch")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}")[1]["tags"], "pla, batch, Matched")
        # Replacing with a tag the archive already has dedupes (Batch: a1 batch, a6 Y).
        a7 = self.upload("a7.3mf")
        self.tag_archive(a7["id"], "batch, Matched")
        self.assertEqual(self.rename("Matched", {"new_name": "batch"}), (200, {"affected": 4}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a1['id']}")[1]["tags"], "batch")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}")[1]["tags"], "pla, batch")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a3['id']}")[1]["tags"], "batch")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a7['id']}")[1]["tags"], "batch")

        # URL-encoded tag names (spaces) work for rename and delete.
        self.assertEqual(self.rename("batch", {"new_name": "3D Print"}), (200, {"affected": 4}))
        self.assertIn({"name": "3D Print", "count": 4}, self.tags()[1])
        self.assertEqual(self.delete_tag("3D Print"), (200, {"affected": 4}))
        names = {t["name"] for t in self.tags()[1]}
        self.assertNotIn("3D Print", names)
        # Archives whose only tag was removed store NULL tags.
        self.assertIsNone(self.req("GET", f"/api/v1/archives/{a1['id']}")[1]["tags"])

        # Delete one tag; cleanup only removes the matching token.
        self.tag_archive(a1["id"], "Keep, Drop")
        self.tag_archive(a2["id"], "Drop, Other")
        self.assertEqual(self.delete_tag("Drop"), (200, {"affected": 2}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a1['id']}")[1]["tags"], "Keep")
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a2['id']}")[1]["tags"], "Other")
        self.assertEqual(self.delete_tag("Drop"), (200, {"affected": 0}))
        self.assertEqual(self.delete_tag("Keep"), (200, {"affected": 1}))
        self.assertIsNone(self.req("GET", f"/api/v1/archives/{a1['id']}")[1]["tags"])

    # -- archive delete queue guard + cascade ----------------------------------

    def test_archive_delete_queue_guard_and_cascade(self) -> None:
        a = self.upload("qa.3mf")
        b = self.upload("qb.3mf")
        c = self.upload("qc.3mf")
        other = self.upload("qo.3mf")
        con = sim.db_connect()
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'pending', 1)", (a["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'printing', 2)", (a["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'completed', 3)", (a["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'printing', 4)", (b["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'pending', 5)", (b["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'pending', 6)", (c["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'printing', 7)", (other["id"],))
        con.commit()
        con.close()
        path_a, thumb_a = a["file_path"], a["thumbnail_path"]
        self.assertTrue((self.tmp / path_a).exists())

        # In-flight print on a: 409, nothing changed (soft and hard both blocked).
        msg = ("Cannot delete archive - 1 related queue item(s) are currently printing. "
               "Stop the print first, then retry.")
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}"), (409, {"detail": msg}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}?purge_stats=true"), (409, {"detail": msg}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a['id']}")[0], 200)
        self.assertTrue((self.tmp / path_a).exists())
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?", (a["id"],))[0][0], 3)

        # Two printing items are counted in the message.
        self.sql("UPDATE print_queue SET status = 'printing' WHERE archive_id = ? AND position IN (1, 2)", (a["id"],))
        msg2 = ("Cannot delete archive - 2 related queue item(s) are currently printing. "
                "Stop the print first, then retry.")
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}"), (409, {"detail": msg2}))
        # Soft delete then works once nothing is printing; all related queue rows
        # (pending/printing/completed) are removed.
        self.sql("UPDATE print_queue SET status = 'pending' WHERE archive_id = ?", (a["id"],))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a['id']}"),
                         (200, {"status": "deleted", "purged_from_stats": False}))
        self.assertFalse((self.tmp / path_a).exists())
        self.assertFalse((self.tmp / thumb_a).exists())
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?", (a["id"],))[0][0], 0)
        self.assertIsNotNone(self.sql("SELECT deleted_at FROM print_archives WHERE id = ?", (a["id"],))[0][0])
        # Hard delete of an archive (no printing) removes its queue rows + files.
        self.sql("UPDATE print_queue SET status = 'pending' WHERE archive_id = ?", (b["id"],))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{b['id']}?purge_stats=true"),
                         (200, {"status": "deleted", "purged_from_stats": True}))
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_archives WHERE id = ?", (b["id"],))[0][0], 0)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?", (b["id"],))[0][0], 0)
        # Unrelated archive's rows stay; pending-only soft delete cascades too.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{c['id']}")[0], 200)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?", (c["id"],))[0][0], 0)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?", (other["id"],))[0][0], 1)

    # -- purge -----------------------------------------------------------------

    def _seed_purge_archives(self) -> dict:
        """Archives with controlled timestamps (UTC strings like CURRENT_TIMESTAMP)."""
        arch = {}
        for key, filename, pad in (("old_a", "old_a.3mf", 100), ("old_b", "old_b.3mf", 220),
                                   ("old_late", "old_late.3mf", 330), ("recent", "recent.3mf", 10),
                                   ("fav_old", "fav_old.3mf", 40), ("fav_soft", "fav_soft.3mf", 50),
                                   ("soft_old", "soft_old.3mf", 60), ("started_new", "started_new.3mf", 70),
                                   ("printing_old", "printing_old.3mf", 80)):
            arch[key] = self.upload(filename, pad=pad)
        self.sql("UPDATE print_archives SET created_at = '2019-01-01 00:00:00' WHERE id = ?",
                 (arch["old_a"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2020-06-01 00:00:00' WHERE id = ?",
                 (arch["old_b"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2021-01-01 00:00:00' WHERE id = ?",
                 (arch["old_late"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2019-01-01 00:00:00', "
                 "completed_at = '2099-01-01 00:00:00' WHERE id = ?", (arch["recent"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2018-01-01 00:00:00', is_favorite = 1 WHERE id = ?",
                 (arch["fav_old"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2018-02-01 00:00:00', is_favorite = 1, "
                 "deleted_at = '2026-01-01 00:00:00' WHERE id = ?", (arch["fav_soft"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2017-01-01 00:00:00', "
                 "deleted_at = '2026-01-01 00:00:00' WHERE id = ?", (arch["soft_old"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2017-02-01 00:00:00', "
                 "started_at = '2099-01-01 00:00:00' WHERE id = ?", (arch["started_new"]["id"],))
        self.sql("UPDATE print_archives SET created_at = '2016-01-01 00:00:00' WHERE id = ?",
                 (arch["printing_old"]["id"],))
        # soft_old files were unlinked by its earlier soft delete; it is row-only.
        con = sim.db_connect()
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'pending', 1)",
                    (arch["old_b"]["id"],))
        con.execute("INSERT INTO print_queue (archive_id, status, position) VALUES (?, 'printing', 2)",
                    (arch["printing_old"]["id"],))
        con.commit()
        con.close()
        return arch

    def test_purge_preview_execute_and_settings(self) -> None:
        arch = self._seed_purge_archives()
        # Settings defaults, persistence and validation.
        self.assertEqual(self.settings_get(), (200, {"enabled": False, "days": 365, "purge_stats": False}))
        self.assertEqual(self.req("GET", "/api/v1/archives/purge/settings/"),
                         (200, {"enabled": False, "days": 365, "purge_stats": False}))
        for bad in (_MISSING, [], {"enabled": "yes"}, {"enabled": None}, {"days": 6}, {"days": 3651},
                    {"days": "30"}, {"days": True}, {"days": None}, {"purge_stats": 1},
                    {"purge_stats": None}):
            payload = {} if bad is _MISSING else bad
            if payload == {}:
                continue  # {} resets to defaults and is valid
            self.assertEqual(self.settings_put(payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("PUT", "/api/v1/archives/purge/settings", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))
        self.assertEqual(self.req("PUT", "/api/v1/archives/purge/settings/", payload={"enabled": True, "days": 7,
                                                                                     "purge_stats": True}),
                         (200, {"enabled": True, "days": 7, "purge_stats": True}))
        self.assertEqual(self.settings_get()[1], {"enabled": True, "days": 7, "purge_stats": True})
        self.assertEqual(self.settings_put({"days": 3650})[1],
                         {"enabled": False, "days": 3650, "purge_stats": False})
        self.assertEqual(self.settings_put({}), (200, {"enabled": False, "days": 365, "purge_stats": False}))
        self.sql("UPDATE settings SET value = 'abc' WHERE key = 'archive_auto_purge_days'")
        self.assertEqual(self.settings_get()[1]["days"], 365)
        self.sql("UPDATE settings SET value = '3' WHERE key = 'archive_auto_purge_days'")
        self.assertEqual(self.settings_get()[1]["days"], 7)
        self.sql("UPDATE settings SET value = '99999' WHERE key = 'archive_auto_purge_days'")
        self.assertEqual(self.settings_get()[1]["days"], 3650)
        self.sql("UPDATE settings SET value = 'TRUE' WHERE key = 'archive_auto_purge_enabled'")
        self.assertEqual(self.settings_get()[1]["enabled"], True)
        self.sql("UPDATE settings SET value = '1' WHERE key = 'archive_auto_purge_stats'")
        self.assertEqual(self.settings_get()[1]["purge_stats"], False)

        # Preview query validation.
        for query in ("", "?older_than_days=0", "?older_than_days=3651", "?older_than_days=abc",
                      "?older_than_days=-1", "?older_than_days=30&purge_stats=maybe"):
            self.assertEqual(self.preview(query), (422, {"detail": "Invalid request"}), query)
        self.assertEqual(self.preview("?older_than_days=3650")[0], 200)

        # Soft-delete preview: only active, non-favourite rows last active before cutoff.
        # Eligible: old_a (2019, 100), old_b (2020, 220), old_late (2021, 330), printing_old (2016, 80).
        # soft_old is excluded (already soft-deleted); fav_* are not eligible.
        status, body = self.preview("?older_than_days=30")
        self.assertEqual(status, 200, body)
        self.assertEqual(body["count"], 4)
        self.assertEqual(body["total_bytes"], sum(
            int(arch[k]["file_size"]) for k in ("old_a", "old_b", "old_late", "printing_old")))
        self.assertEqual(body["sample_filenames"], ["printing_old.3mf", "old_a.3mf", "old_b.3mf", "old_late.3mf"])
        self.assertEqual((body["older_than_days"], body["favorites_kept"]), (30, 1))

        # purge_stats=true includes already-soft-deleted rows in count/sample/kept.
        status, body_stats = self.preview("?older_than_days=30&purge_stats=true")
        self.assertEqual(status, 200, body_stats)
        self.assertEqual(body_stats["count"], 5)
        self.assertEqual(body_stats["favorites_kept"], 2)
        self.assertEqual(body_stats["sample_filenames"],
                         ["printing_old.3mf", "soft_old.3mf", "old_a.3mf", "old_b.3mf", "old_late.3mf"])
        self.assertEqual(body_stats["total_bytes"], sum(
            int(arch[k]["file_size"]) for k in ("old_a", "old_b", "old_late", "printing_old", "soft_old")))

        # Execute validation.
        for bad in (_MISSING, [], {}, {"older_than_days": 0}, {"older_than_days": 3651},
                    {"older_than_days": "30"}, {"older_than_days": 30, "purge_stats": "yes"},
                    {"older_than_days": 30, "purge_stats": None}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.purge(payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/archives/purge", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        # Soft purge: deletes old_a/old_b/old_late (not favorite, soft-deleted or printing).
        status, res = self.purge({"older_than_days": 30})
        self.assertEqual((status, res), (200, {"deleted": 3, "purge_stats": False}))
        for key in ("old_a", "old_b", "old_late"):
            self.assertFalse((self.tmp / arch[key]["file_path"]).exists(), key)
            self.assertFalse((self.tmp / arch[key]["thumbnail_path"]).exists(), key)
            row = self.sql("SELECT deleted_at FROM print_archives WHERE id = ?", (arch[key]["id"],))[0]
            self.assertIsNotNone(row["deleted_at"], key)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?", (arch["old_b"]["id"],))[0][0], 0)
        # printing_old skipped completely (files, row active, queue row stays).
        self.assertTrue((self.tmp / arch["printing_old"]["file_path"]).exists())
        self.assertIsNone(self.sql("SELECT deleted_at FROM print_archives WHERE id = ?",
                                   (arch["printing_old"]["id"],))[0]["deleted_at"])
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_queue WHERE archive_id = ?",
                                  (arch["printing_old"]["id"],))[0][0], 1)
        # Favourites, recent and started_new untouched; soft_old still soft-deleted.
        self.assertIsNone(self.sql("SELECT deleted_at FROM print_archives WHERE id = ?",
                                   (arch["fav_old"]["id"],))[0]["deleted_at"])
        self.assertIsNone(self.sql("SELECT deleted_at FROM print_archives WHERE id = ?",
                                   (arch["recent"]["id"],))[0]["deleted_at"])
        self.assertIsNone(self.sql("SELECT deleted_at FROM print_archives WHERE id = ?",
                                   (arch["started_new"]["id"],))[0]["deleted_at"])
        self.assertTrue((self.tmp / arch["fav_old"]["file_path"]).exists())
        # Idempotent: already soft-deleted rows are skipped in soft mode.
        self.assertEqual(self.purge({"older_than_days": 30}), (200, {"deleted": 0, "purge_stats": False}))

        # Hard purge: includes previously soft-deleted rows; printing_old still skipped.
        status, preview_all = self.preview("?older_than_days=30&purge_stats=true")
        self.assertEqual(preview_all["count"], 5)  # old_a/b/late + soft_old + printing_old
        status, res = self.purge({"older_than_days": 30, "purge_stats": True})
        self.assertEqual(res["purge_stats"], True)
        expected_deleted = preview_all["count"] - 1  # printing_old stays
        self.assertEqual(res["deleted"], expected_deleted)
        for key in ("old_a", "old_b", "old_late", "soft_old"):
            self.assertEqual(self.sql("SELECT COUNT(*) FROM print_archives WHERE id = ?", (arch[key]["id"],))[0][0],
                             0, key)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_archives WHERE id = ?",
                                  (arch["printing_old"]["id"],))[0][0], 1)
        self.assertEqual(self.sql("SELECT COUNT(*) FROM print_archives WHERE id = ?",
                                  (arch["fav_old"]["id"],))[0][0], 1)
        self.assertEqual(self.purge({"older_than_days": 30, "purge_stats": True}),
                         (200, {"deleted": 0, "purge_stats": True}))

    # -- auth enabled ----------------------------------------------------------

    def test_tags_permissions(self) -> None:
        admin = self.enable_auth()
        alice, _ = self.make_user("alice", ["archives:create", "archives:read_all", "archives:update_all"],
                                  ip="192.168.88.61")
        bob, _ = self.make_user("bob", ["archives:create", "archives:read_own", "archives:update_own"],
                                ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        b1 = self.upload("b1.3mf", token=bob)
        a1 = self.upload("a1.3mf", token=alice)
        ad1 = self.upload("ad1.3mf", token=admin)
        self.tag_archive(b1["id"], "Shared, BobOnly", token=bob)
        self.tag_archive(a1["id"], "Shared, AliceOnly", token=alice)
        self.tag_archive(ad1["id"], "Shared, AdminTag", token=admin)

        for method, path, body in (("GET", "/api/v1/archives/tags", None),
                                   ("PUT", "/api/v1/archives/tags/Shared", b'{"new_name":"x"}'),
                                   ("DELETE", "/api/v1/archives/tags/Shared", None)):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        self.assertEqual(self.tags(token=carol),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))
        for result in (self.rename("Shared", {"new_name": "x"}, token=carol),
                       self.delete_tag("Shared", token=carol)):
            self.assertEqual(result, (403, {"detail": "Missing required permissions: archives:update_all"}))

        # read_own sees own archives only; read_all/admin see everything.
        self.assertEqual(self.tags(token=bob), (200, [{"name": "BobOnly", "count": 1},
                                                      {"name": "Shared", "count": 1}]))
        self.assertEqual(self.tags(token=alice), (200, [{"name": "Shared", "count": 3},
                                                        {"name": "AdminTag", "count": 1},
                                                        {"name": "AliceOnly", "count": 1},
                                                        {"name": "BobOnly", "count": 1}]))
        self.assertEqual(self.tags(token=admin), self.tags(token=alice))
        # Tag mutations require archives:update_all (no ownership fallback):
        # bob's update_own is not enough, even for his own tag.
        self.assertEqual(self.rename("BobOnly", {"new_name": "x"}, token=bob),
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        self.assertEqual(self.delete_tag("BobOnly", token=bob),
                         (403, {"detail": "Missing required permissions: archives:update_all"}))
        # Alice (update_all) renames/deletes across all owners.
        self.assertEqual(self.rename("Shared", {"new_name": "Common"}, token=alice),
                         (200, {"affected": 3}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{b1['id']}", token=bob)[1]["tags"], "Common, BobOnly")
        self.assertEqual(self.delete_tag("Common", token=alice), (200, {"affected": 3}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a1['id']}", token=alice)[1]["tags"], "AliceOnly")

        # API keys: can_read_status for GET, can_manage_archives for mutations.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_rw = sim.api_keys_create(admin_caller, {
            "name": "atags-rw", "can_read_status": True, "can_manage_archives": True})
        self.assertEqual(status, 201)
        status, key_ro = sim.api_keys_create(admin_caller, {
            "name": "atags-ro", "can_read_status": True, "can_manage_archives": False})
        self.assertEqual(status, 201)
        status, key_u = sim.api_keys_create(admin_caller, {
            "name": "atags-up", "can_read_status": False, "can_manage_archives": True})
        self.assertEqual(status, 201)
        self.assertEqual(self.tags(token=key_rw["key"])[0], 200)
        self.assertEqual(self.rename("BobOnly", {"new_name": "ByKey"}, token=key_rw["key"]),
                         (200, {"affected": 1}))
        self.assertEqual(self.delete_tag("AliceOnly", token=key_rw["key"]), (200, {"affected": 1}))
        self.assertEqual(self.rename("ByKey", {"new_name": "x"}, token=key_ro["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        self.assertEqual(self.delete_tag("ByKey", token=key_ro["key"]),
                         (403, {"detail": "API key does not have 'can_manage_archives' permission"}))
        self.assertEqual(self.tags(token=key_u["key"]),
                         (403, {"detail": "Missing permission: archives:read_own or archives:read_all"}))

        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.rename("ByKey", {"new_name": "Anon"})[1]["affected"], 1)
        self.assertEqual(self.delete_tag("Anon")[1]["affected"], 1)

    def test_purge_permissions(self) -> None:
        admin = self.enable_auth()
        alice, _ = self.make_user("alice", ["archives:create", "archives:read_all", "archives:update_all"],
                                  ip="192.168.88.61")
        bob, _ = self.make_user("bob", ["archives:create", "archives:read_own"], ip="192.168.88.62")
        dave, _ = self.make_user("dave", ["archives:purge"], ip="192.168.88.63")
        old = self.upload("old.3mf", token=alice)
        self.sql("UPDATE print_archives SET created_at = '2010-01-01 00:00:00' WHERE id = ?", (old["id"],))

        for method, path, body in (("GET", "/api/v1/archives/purge/preview?older_than_days=30", None),
                                   ("GET", "/api/v1/archives/purge/settings", None),
                                   ("PUT", "/api/v1/archives/purge/settings", b"{}"),
                                   ("POST", "/api/v1/archives/purge", b'{"older_than_days":30}')):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})
        for tok in (bob, alice):
            self.assertEqual(self.preview("?older_than_days=30", token=tok),
                             (403, {"detail": "Missing required permissions: archives:purge"}))
            self.assertEqual(self.settings_get(token=tok),
                             (403, {"detail": "Missing required permissions: archives:purge"}))
            self.assertEqual(self.settings_put({}, token=tok),
                             (403, {"detail": "Missing required permissions: archives:purge"}))
            self.assertEqual(self.purge({"older_than_days": 30}, token=tok),
                             (403, {"detail": "Missing required permissions: archives:purge"}))

        # API keys cannot use archives:purge (unmapped admin/own permission).
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_m = sim.api_keys_create(admin_caller, {
            "name": "purge-key", "can_read_status": True, "can_manage_archives": True})
        self.assertEqual(status, 201)
        for result in (self.preview("?older_than_days=30", token=key_m["key"]),
                       self.settings_get(token=key_m["key"]),
                       self.purge({"older_than_days": 30}, token=key_m["key"]),
                       self.settings_put({}, token=key_m["key"])):
            self.assertEqual(result, (403, {"detail": "API keys cannot be used for administrative operations"}))

        # A user holding archives:purge can preview, configure and execute.
        self.assertEqual(self.preview("?older_than_days=30", token=dave)[1]["count"], 1)
        self.assertEqual(self.settings_get(token=dave),
                         (200, {"enabled": False, "days": 365, "purge_stats": False}))
        self.assertEqual(self.settings_put({"enabled": True, "days": 30, "purge_stats": False}, token=dave),
                         (200, {"enabled": True, "days": 30, "purge_stats": False}))
        self.assertEqual(self.settings_get(token=dave)[1]["enabled"], True)
        self.assertEqual(self.purge({"older_than_days": 30}, token=dave),
                         (200, {"deleted": 1, "purge_stats": False}))
        self.assertEqual(self.purge({"older_than_days": 30}, token=dave),
                         (200, {"deleted": 0, "purge_stats": False}))
        # Admin also passes (permission grant).
        self.assertEqual(self.preview("?older_than_days=30", token=admin)[0], 200)
        self.assertEqual(self.settings_put({"enabled": False}, token=admin)[0], 200)

        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.settings_get()[0], 200)
        self.assertEqual(self.preview("?older_than_days=30")[0], 200)
        self.assertEqual(self.purge({"older_than_days": 30})[0], 200)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.tags(), not_ready)
        self.assertEqual(self.rename("x", {"new_name": "y"}), not_ready)
        self.assertEqual(self.delete_tag("x"), not_ready)
        self.assertEqual(self.preview("?older_than_days=30"), not_ready)
        self.assertEqual(self.purge({"older_than_days": 30}), not_ready)
        self.assertEqual(self.settings_get(), not_ready)
        self.assertEqual(self.settings_put({}), not_ready)


if __name__ == "__main__":
    unittest.main()
