"""Tests for one-tap post-print outcome confirmation links
(GET/POST /api/v1/archives/confirm/{token}/{verdict}; schema v20 archive
confirm columns): prompt page with self-submit gating, verdict recording on
runs and archives, single-use token retention, already-answered page, HTML
escaping, external_url link and storage/permission-independent access."""
from __future__ import annotations
import io
import json
import re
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

ADMIN_PASSWORD = "Admin123!"


def make_3mf(title: str) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/project_settings.config", json.dumps({"title": title}))
    return buf.getvalue()


class ArchiveConfirmTestCase(unittest.TestCase):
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

    def req(self, method: str, path: str, *, token: str | None = None,
            headers: dict[str, str] | None = None, raw: bytes | None = None,
            ctype: str | None = None):
        hdrs = dict(headers or {})
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if ctype:
            hdrs["Content-Type"] = ctype
        status, rh, data = self.http.request(method, path, raw, hdrs)
        return status, data, rh

    def json_req(self, method: str, path: str, *, token: str | None = None):
        status, data, _ = self.req(method, path, token=token)
        return status, json.loads(data.decode())

    def upload(self, title: str, token: str | None = None) -> dict:
        body, ctype = multipart("c.3mf", make_3mf(title))
        st, data, _ = self.req("POST", "/api/v1/archives/upload", token=token, raw=body, ctype=ctype)
        self.assertEqual(st, 200, data)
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

    def run_row(self, run_id: int):
        return self.sql("SELECT * FROM print_log_entries WHERE id = ?", (run_id,))[0]

    def archive_row(self, archive_id: int):
        return self.sql("SELECT * FROM print_archives WHERE id = ?", (archive_id,))[0]

    def test_run_token_prompt_verdict_and_already_answered(self) -> None:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        st, login, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(st, 200, login)
        admin = login["access_token"]
        archive = self.upload('Benchy "Pro" & <x>', token=admin)
        aid = archive["id"]
        rid = self.insert_run(archive_id=aid, status="completed", started_at="2026-01-01 10:00:00",
                              confirm_token="run-token-1", confirm_requested=1, print_name="ignored")
        self.sql("UPDATE print_archives SET confirm_requested = 1 WHERE id = ?", (aid,))
        base = f"/api/v1/archives/confirm/run-token-1"
        # Verdict validation and unknown tokens (unauthenticated).
        self.assertEqual(self.json_req("GET", f"{base}/maybe"),
                         (400, {"detail": "Verdict must be 'good' or 'reject'"}))
        self.assertEqual(self.json_req("POST", f"{base}/MAYBE"),
                         (400, {"detail": "Verdict must be 'good' or 'reject'"}))
        self.assertEqual(self.json_req("GET", "/api/v1/archives/confirm/nope/good"),
                         (404, {"detail": "Confirmation link is invalid or was already used"}))
        self.assertEqual(self.json_req("POST", "/api/v1/archives/confirm/nope/reject"),
                         (404, {"detail": "Confirmation link is invalid or was already used"}))
        # GET renders the prompt page without recording anything.
        st, raw, rh = self.req("GET", f"{base}/good")
        self.assertEqual((st, rh["content-type"], rh["cache-control"]),
                         (200, "text/html; charset=utf-8", "no-store"))
        page = raw.decode()
        self.assertIn("<title>Bambuddy</title>", page)
        self.assertIn("<h2>Confirm this outcome</h2>", page)
        self.assertIn("Benchy &quot;Pro&quot; &amp; &lt;x&gt;", page)
        self.assertIn("Record this print as <strong>Good part</strong>?", page)
        self.assertIn("<form method='post' id='confirm-form'>", page)
        self.assertNotIn(".submit()", page)
        # Self-submit only for human one-tap page loads.
        st, raw, rh = self.req("GET", f"{base}/good?tap=1",
                               headers={"User-Agent": "Mozilla/5.0 (iPhone; CPU iPhone OS 17_0)"})
        tapped = raw.decode()
        self.assertEqual(st, 200)
        self.assertIn("document.getElementById('confirm-form').submit();", tapped)
        self.assertNotIn("nonce", tapped)
        for headers in ({"User-Agent": "TelegramBot (like TwitterBot)"},
                        {"User-Agent": "Slackbot-LinkExpanding 1.0"},
                        {"User-Agent": "Mozilla/5.0", "Purpose": "prefetch"},
                        {"User-Agent": "Mozilla/5.0", "X-Purpose": "preview"},
                        {"User-Agent": "Mozilla/5.0", "X-Moz": "prefetch"},
                        {"User-Agent": "Mozilla/5.0", "Sec-Purpose": "prefetch;prerender"}):
            st, raw, _ = self.req("GET", f"{base}/reject?tap=1", headers=headers)
            self.assertEqual(st, 200)
            self.assertNotIn(".submit()", raw.decode(), headers)
            self.assertIn("Record this print as <strong>Rejected</strong>?", raw.decode())
        self.assertIsNone(self.run_row(rid)["user_verdict"])
        self.assertIsNone(self.run_row(rid)["confirm_token_used_at"])
        self.assertIsNone(self.archive_row(aid)["user_verdict"])
        # POST records the verdict and mirrors it to the archive for the latest run.
        st, raw, rh = self.req("POST", f"{base}/good")
        self.assertEqual((st, rh["content-type"], rh["cache-control"]),
                         (200, "text/html; charset=utf-8", "no-store"))
        done = raw.decode()
        self.assertIn("<h2>Good part</h2>", done)
        self.assertIn("&#10003;", done)
        self.assertIn("Benchy &quot;Pro&quot; &amp; &lt;x&gt;", done)
        self.assertIn("Saved &mdash; you can close this page.", done)
        run = self.run_row(rid)
        archive_row = self.archive_row(aid)
        for row in (run, archive_row):
            self.assertEqual((row["user_verdict"], row["user_verdict_source"]), ("good", "link"))
            self.assertRegex(row["user_verdict_at"], r"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$")
        self.assertEqual(run["confirm_token"], "run-token-1")
        self.assertEqual(run["confirm_token_used_at"], run["user_verdict_at"])
        # Archive response reflects the new columns.
        st, body = self.json_req("GET", f"/api/v1/archives/{aid}", token=admin)
        self.assertEqual(st, 200)
        self.assertEqual((body["user_verdict"], body["user_verdict_source"],
                          body["confirm_requested"]), ("good", "link", True))
        self.assertRegex(body["user_verdict_at"], r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}$")
        # Already-answered page explains what was recorded and links to the archive.
        con = sim.db_connect()
        try:
            sim._set_setting(con, "external_url", "https://bambu.example.com/")
            con.commit()
        finally:
            con.close()
        st, raw, _ = self.req("GET", f"{base}/good")
        self.assertEqual(st, 200)
        already = raw.decode()
        self.assertIn("<h2>Already answered</h2>", already)
        self.assertIn("&#10003;", already)
        self.assertIn("Recorded as <strong>Good part</strong> with a one-tap link on ", already)
        self.assertIn(" UTC.", already)
        self.assertIn("href='https://bambu.example.com/archives?confirm="
                      f"{aid}&amp;run={rid}'", already)
        self.assertIn(">Open this print in Bambuddy</a> to change it.", already)
        # A second POST changes nothing.
        st, raw, _ = self.req("POST", f"{base}/reject")
        self.assertEqual(st, 200)
        self.assertIn("<h2>Already answered</h2>", raw.decode())
        self.assertEqual(self.run_row(rid)["user_verdict"], "good")
        self.assertEqual(self.archive_row(aid)["user_verdict"], "good")
        # Cleared verdict: the spent token reports the clearance (info glyph).
        self.sql("UPDATE print_log_entries SET user_verdict = NULL, user_verdict_source = NULL, "
                 "user_verdict_at = NULL WHERE id = ?", (rid,))
        self.sql("UPDATE print_archives SET user_verdict = NULL, user_verdict_source = NULL, "
                 "user_verdict_at = NULL WHERE id = ?", (aid,))
        st, raw, _ = self.req("GET", f"{base}/good")
        cleared = raw.decode()
        self.assertEqual(st, 200)
        self.assertIn("&#8505;", cleared)
        self.assertIn("This prompt was already answered and the verdict has since been cleared.", cleared)
        st, _, _ = self.req("POST", f"{base}/reject")
        self.assertEqual(st, 200)
        self.assertIsNone(self.run_row(rid)["user_verdict"])
        self.assertIsNone(self.archive_row(aid)["user_verdict"])

    def test_archive_token_latest_run_and_non_latest_scope(self) -> None:
        archive = self.upload("Legacy token")
        aid = archive["id"]
        r1 = self.insert_run(archive_id=aid, status="completed", started_at="2026-01-01 10:00:00")
        r2 = self.insert_run(archive_id=aid, status="completed", started_at="2026-02-01 10:00:00",
                             confirm_token="run-2-token")
        self.sql("UPDATE print_archives SET confirm_token = 'arch-token', confirm_requested = 1 "
                 "WHERE id = ?", (aid,))
        # GET on an archive-level token still prompts (no run in link).
        st, raw, _ = self.req("GET", "/api/v1/archives/confirm/arch-token/reject")
        self.assertEqual(st, 200)
        self.assertIn("Record this print as <strong>Rejected</strong>?", raw.decode())
        st, raw, _ = self.req("POST", "/api/v1/archives/confirm/arch-token/reject")
        self.assertEqual(st, 200)
        self.assertIn("<h2>Rejected</h2>", raw.decode())
        self.assertIn("&#10007;", raw.decode())
        # Archive token answers the latest finished run and mirrors to archive.
        self.assertEqual((self.run_row(r2)["user_verdict"], self.run_row(r2)["user_verdict_source"]),
                         ("reject", "link"))
        # Answering through the archive token settles the latest run, which
        # retires that run's own token as well.
        self.assertIsNotNone(self.run_row(r2)["confirm_token_used_at"])
        self.assertIsNone(self.run_row(r1)["user_verdict"])
        arch = self.archive_row(aid)
        self.assertEqual((arch["user_verdict"], arch["user_verdict_source"]), ("reject", "link"))
        self.assertEqual(arch["confirm_token"], "arch-token")
        self.assertIsNotNone(arch["confirm_token_used_at"])
        # Already answered on the archive-level token has no &run= parameter.
        st, raw, _ = self.req("GET", "/api/v1/archives/confirm/arch-token/good")
        page = raw.decode()
        self.assertEqual(st, 200)
        self.assertIn("Recorded as <strong>Rejected</strong> with a one-tap link on ", page)
        self.assertIn(f"href='http://localhost:5173/archives?confirm={aid}'", page)
        # The latest run's own token now reports the already-answered page too.
        st, raw, _ = self.req("POST", "/api/v1/archives/confirm/run-2-token/good")
        self.assertEqual(st, 200)
        run_page = raw.decode()
        self.assertIn("<h2>Already answered</h2>", run_page)
        self.assertIn("Recorded as <strong>Rejected</strong> with a one-tap link on ", run_page)
        self.assertIn(f"href='http://localhost:5173/archives?confirm={aid}&amp;run={r2}'", run_page)
        self.assertEqual(self.run_row(r2)["user_verdict"], "reject")
        self.assertEqual(self.archive_row(aid)["user_verdict"], "reject")

        # Token of a non-latest run updates only that run, never the archive.
        archive2 = self.upload("Older plate")
        aid2 = archive2["id"]
        old = self.insert_run(archive_id=aid2, status="completed", started_at="2026-01-01 08:00:00",
                              confirm_token="old-token")
        new = self.insert_run(archive_id=aid2, status="completed", started_at="2026-01-05 08:00:00")
        st, raw, _ = self.req("POST", "/api/v1/archives/confirm/old-token/good")
        self.assertEqual(st, 200)
        self.assertIn("<h2>Good part</h2>", raw.decode())
        old_row = self.run_row(old)
        self.assertEqual((old_row["user_verdict"], old_row["user_verdict_source"]), ("good", "link"))
        self.assertIsNotNone(old_row["confirm_token_used_at"])
        self.assertIsNone(self.run_row(new)["user_verdict"])
        arch2 = self.archive_row(aid2)
        self.assertIsNone(arch2["user_verdict"])
        self.assertIsNone(arch2["user_verdict_source"])
        self.assertIsNone(arch2["user_verdict_at"])
        # Already-answered page for the older run shows source phrase, date and run link.
        self.sql("UPDATE print_log_entries SET user_verdict_source = 'plate_clear', "
                 "user_verdict_at = '2026-01-02 03:04:05' WHERE id = ?", (old,))
        st, raw, _ = self.req("GET", "/api/v1/archives/confirm/old-token/good")
        page = raw.decode()
        self.assertEqual(st, 200)
        self.assertIn("Recorded as <strong>Good part</strong> automatically when the print plate "
                      "was cleared on 2026-01-02 03:04 UTC.", page)
        self.assertIn(f"href='http://localhost:5173/archives?confirm={aid2}&amp;run={old}'", page)

        # Token on a run without an archive is invalid.
        con = sim.db_connect()
        try:
            con.execute("INSERT INTO print_log_entries (archive_id, status, confirm_token) "
                        "VALUES (NULL, 'completed', 'orphan-token')")
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.json_req("GET", "/api/v1/archives/confirm/orphan-token/good"),
                         (404, {"detail": "Confirmation link is invalid or was already used"}))
        # Running runs are invisible to token resolution and latest-run lookup.
        archive3 = self.upload("Running only")
        aid3 = archive3["id"]
        running = self.insert_run(archive_id=aid3, status="running", started_at="2026-03-01 10:00:00",
                                  confirm_token="running-token")
        self.sql("UPDATE print_archives SET confirm_token = 'arch3' WHERE id = ?", (aid3,))
        self.assertEqual(self.json_req("GET", "/api/v1/archives/confirm/running-token/good"),
                         (404, {"detail": "Confirmation link is invalid or was already used"}))
        st, raw, _ = self.req("POST", "/api/v1/archives/confirm/arch3/good")
        self.assertEqual(st, 200)
        self.assertIn("<h2>Good part</h2>", raw.decode())
        self.assertIsNone(self.run_row(running)["user_verdict"])
        self.assertEqual(self.archive_row(aid3)["user_verdict"], "good")
        # Storage unavailable answers 503 JSON for both methods.
        sim.STATE["sd_mounted"] = False
        self.assertEqual(self.req("GET", "/api/v1/archives/confirm/old-token/good")[:2],
                         (503, json.dumps({"detail": sim.STORAGE_NOT_READY}).encode() + b"\n"))
        self.assertEqual(self.json_req("POST", "/api/v1/archives/confirm/old-token/good"),
                         (503, {"detail": sim.STORAGE_NOT_READY}))

    def test_archive_token_without_runs(self) -> None:
        archive = self.upload("No runs yet")
        aid = archive["id"]
        self.sql("UPDATE print_archives SET confirm_token = 'solo-token', confirm_requested = 1 "
                 "WHERE id = ?", (aid,))
        st, raw, _ = self.req("GET", "/api/v1/archives/confirm/solo-token/good")
        self.assertEqual(st, 200)
        self.assertIn("<h2>Confirm this outcome</h2>", raw.decode())
        self.assertIsNone(self.archive_row(aid)["user_verdict"])
        st, raw, _ = self.req("POST", "/api/v1/archives/confirm/solo-token/good")
        self.assertEqual(st, 200)
        self.assertIn("<h2>Good part</h2>", raw.decode())
        arch = self.archive_row(aid)
        self.assertEqual((arch["user_verdict"], arch["user_verdict_source"]), ("good", "link"))
        self.assertIsNotNone(arch["user_verdict_at"])
        self.assertIsNotNone(arch["confirm_token_used_at"])
        # Verdict at timestamp renders as UTC minute precision.
        self.sql("UPDATE print_archives SET user_verdict_at = '2026-05-06 07:08:09' WHERE id = ?", (aid,))
        st, raw, _ = self.req("GET", "/api/v1/archives/confirm/solo-token/good")
        page = raw.decode()
        self.assertEqual(st, 200)
        self.assertIn("Recorded as <strong>Good part</strong> with a one-tap link on "
                      "2026-05-06 07:08 UTC.", page)
        self.assertIn(f"href='http://localhost:5173/archives?confirm={aid}'", page)


if __name__ == "__main__":
    unittest.main()
