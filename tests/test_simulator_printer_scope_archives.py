"""Printer-scope enforcement in archives (#1727): visibility by printer or
print-log run, scoped archive views, media hiding, whole-archive mutations,
lists/stats/prints/export/merge/backfill/recalc and upload scope."""
from __future__ import annotations

import csv
import hashlib
import io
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
from test_simulator_archive_upload_bulk import multipart_parts  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
WHOLE_DETAIL = ("This archive was also printed on printers outside your access, so only someone "
                "who can see all of them can change or remove it")


class ArchiveScopeTestCase(unittest.TestCase):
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
        self.p1 = self.printer("Alpha", "00AS000001")
        self.p2 = self.printer("Bravo", "00AS000002")
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        self.admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        st, group = sim.groups_create({
            "name": "TeamP1",
            "permissions": ["archives:read_all", "archives:create", "archives:update_all",
                            "archives:delete_all", "stats:read"],
            "restrict_printers": True, "printer_ids": [self.p1],
        })
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": "u1", "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        self.u1_id = int(user["id"])
        self.u1_token = self.login("u1", USER_PASSWORD, "192.168.88.61")
        admin_caller = sim.authorize(f"Bearer {self.admin_token}", None)["caller"]
        st, key = sim.api_keys_create(admin_caller, {
            "name": "arch-p1", "printer_ids": [self.p1],
            "can_read_status": True, "can_manage_archives": True,
        })
        self.assertEqual(st, 201, key)
        self.key = key["key"]

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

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
            return status, json.loads(data.decode("utf-8"))
        return status, data

    def login(self, username: str, password: str, ip: str) -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def printer(self, name: str, serial: str) -> int:
        st, body = sim.printers_create({"name": name, "serial_number": serial,
                                        "ip_address": "192.168.88.101", "access_code": "12345678",
                                        "model": "X1C"})
        self.assertEqual(st, 200, body)
        return int(body["id"])

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def scalar(self, sql: str, params: tuple = ()):
        con = sim.db_connect()
        try:
            row = con.execute(sql, params).fetchone()
            return None if row is None else row[0]
        finally:
            con.close()

    def write_file(self, rel: str, data: bytes) -> None:
        path = self.tmp / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def write_photo(self, archive_id: int, name: str, data: bytes) -> None:
        self.write_file(f"archives/{archive_id}/photos/{name}", data)

    def add_archive(self, name: str, *, printer_id: int | None, created_by: int | None = None,
                    created_at: str = "2026-01-01 10:00:00", status: str = "completed",
                    file_path: str | None = None, content_hash: str | None = None,
                    photos: str | None = None, timelapse_path: str | None = None,
                    tags: str | None = None, grams: float | None = None,
                    filament_type: str | None = None, extra_data: str | None = None,
                    completed_at: str | None = None, project_id: int | None = None) -> int:
        return self.sql(
            "INSERT INTO print_archives (project_id, printer_id, filename, file_path, print_name, "
            "quantity, status, created_by_id, created_at, completed_at, content_hash, photos, "
            "timelapse_path, tags, filament_used_grams, filament_type, extra_data) "
            "VALUES (?, ?, ?, ?, ?, 1, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (project_id, printer_id, f"{name}.3mf", file_path or f"archives/{name}.3mf", name,
             status, created_by if created_by is not None else self.admin_id, created_at,
             completed_at, content_hash, photos, timelapse_path, tags, grams, filament_type,
             extra_data))

    def add_run(self, archive_id: int, *, printer_id: int | None, name: str | None = None,
                status: str = "completed", started_at: str | None = None,
                completed_at: str | None = None, duration: int | None = None,
                grams: float | None = None, energy_kwh: float | None = None,
                wear_cost: float | None = None, photos: str | None = None,
                timelapse_path: str | None = None, created_at: str | None = None,
                verdict: str | None = None) -> int:
        created = created_at or completed_at or started_at or "2026-01-01 00:00:00"
        return self.sql(
            "INSERT INTO print_log_entries (archive_id, print_name, printer_id, status, started_at, "
            "completed_at, duration_seconds, filament_used_grams, energy_kwh, wear_cost, photos, "
            "timelapse_path, user_verdict, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (archive_id, name, printer_id, status, started_at, completed_at, duration, grams,
             energy_kwh, wear_cost, photos, timelapse_path, verdict, created))

    # -- tests -----------------------------------------------------------------

    def test_archive_lists_and_scoped_views(self) -> None:
        a_p1 = self.add_archive("P1Only", printer_id=self.p1, created_at="2026-01-01 10:00:00",
                                photos='["p1.jpg"]', tags="one,shared")
        a_p2 = self.add_archive("P2Only", printer_id=self.p2, created_at="2026-01-02 10:00:00",
                                tags="two,shared")
        a_run = self.add_archive("RunArchive", printer_id=self.p2, created_at="2026-01-03 10:00:00",
                                 photos='["finish_out.jpg","finish_in.jpg"]',
                                 timelapse_path="outside.mp4", tags="three")
        a_null = self.add_archive("NoPrinter", printer_id=None, created_at="2026-01-04 10:00:00",
                                  tags="four")
        r_in = self.add_run(a_run, printer_id=self.p1, name="InScopeRun",
                            started_at="2026-01-05 10:00:00", completed_at="2026-01-05 11:00:00",
                            duration=3600, energy_kwh=1.25, wear_cost=0.5,
                            photos='["finish_in.jpg"]')
        self.add_run(a_run, printer_id=self.p2, name="OutScopeRun",
                     started_at="2026-01-10 10:00:00", completed_at="2026-01-10 12:00:00",
                     duration=7200, energy_kwh=9.9, wear_cost=7.5,
                     photos='["finish_out.jpg"]', timelapse_path="outside.mp4")
        self.add_run(a_p1, printer_id=self.p1, name="P1Run", started_at="2026-01-04 10:00:00",
                     completed_at="2026-01-04 11:00:00")
        self.add_run(a_p2, printer_id=self.p2, name="P2Run", started_at="2026-01-06 10:00:00",
                     completed_at="2026-01-06 11:00:00")

        auth = {"Authorization": f"Bearer {self.u1_token}"}
        key = {"X-API-Key": self.key}
        admin = {"Authorization": f"Bearer {self.admin_token}"}

        # List: by-runs visibility and scoped view.
        st, rows = self.req("GET", "/api/v1/archives", token=self.u1_token)
        self.assertEqual(st, 200)
        self.assertEqual([r["id"] for r in rows], [a_null, a_run, a_p1])
        scoped = next(r for r in rows if r["id"] == a_run)
        self.assertEqual((scoped["printer_id"], scoped["run_id"]), (self.p1, r_in))
        self.assertEqual((scoped["status"], scoped["started_at"], scoped["completed_at"]),
                         ("completed", "2026-01-05T10:00:00", "2026-01-05T11:00:00"))
        self.assertEqual((scoped["energy_kwh"], scoped["wear_cost"]), (1.25, 0.5))
        self.assertIsNone(scoped["actual_time_seconds"])
        self.assertEqual(scoped["photos"], ["finish_in.jpg"])
        self.assertIsNone(scoped["timelapse_path"])
        st, key_rows = self.req("GET", "/api/v1/archives", api_key=self.key)
        self.assertEqual([r["id"] for r in key_rows], [a_null, a_run, a_p1])
        self.assertEqual(next(r for r in key_rows if r["id"] == a_run)["run_id"], r_in)
        st, admin_rows = self.req("GET", "/api/v1/archives", token=self.admin_token)
        self.assertEqual([r["id"] for r in admin_rows], [a_null, a_run, a_p2, a_p1])
        raw = next(r for r in admin_rows if r["id"] == a_run)
        self.assertEqual((raw["printer_id"], raw["run_id"]), (self.p2, None))
        self.assertEqual((raw["energy_kwh"], raw["wear_cost"], raw["timelapse_path"]),
                         (None, None, "outside.mp4"))
        self.assertEqual(raw["photos"], ["finish_out.jpg", "finish_in.jpg"])
        # Printer filter: out-of-scope p2 archive is hidden, run-visible archive stays.
        st, p2_scoped = self.req("GET", f"/api/v1/archives?printer_id={self.p2}",
                                 token=self.u1_token)
        self.assertEqual([r["id"] for r in p2_scoped], [a_run])
        self.assertEqual(p2_scoped[0]["printer_id"], self.p1)
        st, p2_admin = self.req("GET", f"/api/v1/archives?printer_id={self.p2}",
                                token=self.admin_token)
        self.assertEqual([r["id"] for r in p2_admin], [a_run, a_p2])

        # Detail, alias and out-of-scope 404s.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_p2}", token=self.u1_token),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_p2}", api_key=self.key),
                         (404, {"detail": "Archive not found"}))
        st, got = self.req("GET", f"/api/v1/archives/{a_run}", token=self.u1_token)
        self.assertEqual((st, got["printer_id"], got["run_id"], got["energy_kwh"]),
                         (200, self.p1, r_in, 1.25))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_null}", token=self.u1_token)[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_p2}", token=self.admin_token)[0], 200)

        # last-per-printer scope.
        st, cards = self.req("GET", "/api/v1/archives/last-per-printer", token=self.u1_token)
        self.assertEqual([(c["printer_id"], c["id"]) for c in cards], [(self.p1, a_p1)])
        st, key_cards = self.req("GET", "/api/v1/archives/last-per-printer", api_key=self.key)
        self.assertEqual([(c["printer_id"], c["id"]) for c in key_cards], [(self.p1, a_p1)])
        st, admin_cards = self.req("GET", "/api/v1/archives/last-per-printer", token=self.admin_token)
        self.assertEqual([c["printer_id"] for c in admin_cards], [self.p1, self.p2])

        # Search by-runs visibility and out-of-scope printer filter.
        st, found = self.req("GET", "/api/v1/archives/search?q=RunArchive", token=self.u1_token)
        self.assertEqual([r["id"] for r in found], [a_run])
        self.assertEqual(found[0]["run_id"], r_in)
        self.assertEqual(self.req("GET", "/api/v1/archives/search?q=P2Only", token=self.u1_token),
                         (200, []))
        st, admin_found = self.req("GET", "/api/v1/archives/search?q=P2Only", token=self.admin_token)
        self.assertEqual([r["id"] for r in admin_found], [a_p2])
        self.assertEqual(self.req("GET", f"/api/v1/archives/search?q=P2Only&printer_id={self.p2}",
                                  token=self.u1_token), (200, []))
        self.assertEqual(self.req("GET", f"/api/v1/archives/search?q=PRun&printer_id={self.p2}",
                                  token=self.u1_token), (200, []))

        # Compare: archive printer scope (not run-visible), NULL printer allowed.
        self.assertEqual(self.req(
            "GET", f"/api/v1/archives/compare?archive_ids={a_p1},{a_run}", token=self.u1_token),
            (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req(
            "GET", f"/api/v1/archives/compare?archive_ids={a_p1},{a_run}",
            token=self.admin_token)[0], 200)
        self.assertEqual(self.req(
            "GET", f"/api/v1/archives/compare?archive_ids={a_p1},{a_null}",
            token=self.u1_token)[0], 200)

        # Export: only visible archives.
        st, csv_body = self.req("GET", "/api/v1/archives/export?fields=id,print_name",
                                token=self.u1_token)
        self.assertEqual(st, 200)
        export_rows = list(csv.reader(io.StringIO(csv_body.decode("utf-8"))))
        self.assertEqual([r[1] for r in export_rows[1:]], ["NoPrinter", "RunArchive", "P1Only"])
        st, admin_csv = self.req("GET", "/api/v1/archives/export?fields=id,print_name",
                                 token=self.admin_token)
        self.assertEqual([r[1] for r in list(csv.reader(io.StringIO(admin_csv.decode("utf-8"))))[1:]],
                         ["NoPrinter", "RunArchive", "P2Only", "P1Only"])

        # Tags: list by-runs scope, rename/delete only touch visible archives.
        st, tags = self.req("GET", "/api/v1/archives/tags", token=self.u1_token)
        self.assertEqual(tags, [{"name": "four", "count": 1}, {"name": "one", "count": 1},
                                {"name": "shared", "count": 1}, {"name": "three", "count": 1}])
        st, admin_tags = self.req("GET", "/api/v1/archives/tags", token=self.admin_token)
        self.assertEqual(admin_tags[0], {"name": "shared", "count": 2})
        st, renamed = self.req("PUT", "/api/v1/archives/tags/one",
                               payload={"new_name": "uno"}, token=self.u1_token)
        self.assertEqual((st, renamed), (200, {"affected": 1}))
        self.assertEqual(self.scalar("SELECT tags FROM print_archives WHERE id = ?", (a_p1,)),
                         "uno, shared")
        st, deleted = self.req("DELETE", "/api/v1/archives/tags/shared", token=self.u1_token)
        self.assertEqual((st, deleted), (200, {"affected": 1}))
        self.assertEqual(self.scalar("SELECT tags FROM print_archives WHERE id = ?", (a_p1,)), "uno")
        self.assertEqual(self.scalar("SELECT tags FROM print_archives WHERE id = ?", (a_p2,)),
                         "two,shared")

        # No-3MF warning scope (by-runs visibility).
        self.sql("UPDATE print_archives SET extra_data = ?, created_at = datetime('now') WHERE id = ?",
                 (json.dumps({"no_3mf_available": True, "no_3mf_reason": "ftps_cooloff"}), a_p1))
        self.sql("UPDATE print_archives SET extra_data = ?, created_at = datetime('now') WHERE id = ?",
                 (json.dumps({"no_3mf_available": True, "no_3mf_reason": "internal_storage"}), a_p2))
        self.assertEqual(self.req("GET", "/api/v1/archives/no-3mf-warning", token=self.u1_token),
                         (200, {"has_fallback": True, "reason": "ftps_cooloff"}))
        self.assertEqual(self.req("GET", "/api/v1/archives/no-3mf-warning", token=self.admin_token),
                         (200, {"has_fallback": True, "reason": "ftps_cooloff"}))
        self.sql("UPDATE print_archives SET extra_data = NULL WHERE id = ?", (a_p1,))
        self.assertEqual(self.req("GET", "/api/v1/archives/no-3mf-warning", token=self.u1_token),
                         (200, {"has_fallback": False, "reason": None}))
        self.assertEqual(self.req("GET", "/api/v1/archives/no-3mf-warning", token=self.admin_token),
                         (200, {"has_fallback": True, "reason": "internal_storage"}))

    def test_archive_stats_merge_recalc_backfill_scope(self) -> None:
        a_p1 = self.add_archive(
            "BaseP1", printer_id=self.p1, content_hash=None, file_path="archives/bf_p1.3mf",
            grams=100.0, filament_type="PLA")
        a_p2 = self.add_archive(
            "BaseP2", printer_id=self.p2, content_hash=None, file_path="archives/bf_p2.3mf",
            grams=100.0, filament_type="PLA")
        a_null = self.add_archive("NullHash", printer_id=None, content_hash="null_hash",
                                  grams=100.0, filament_type="PLA")
        self.write_file("archives/bf_p1.3mf", b"p1-data")
        self.write_file("archives/bf_p2.3mf", b"p2-data")

        # Merge groups: whole-archive scope.
        m1a = self.add_archive("M1A", printer_id=self.p1, content_hash="h_p1")
        m1b = self.add_archive("M1B", printer_id=self.p1, content_hash="h_p1")
        m2a = self.add_archive("M2A", printer_id=self.p2, content_hash="h_p2")
        m2b = self.add_archive("M2B", printer_id=self.p2, content_hash="h_p2")
        mxa = self.add_archive("MXA", printer_id=self.p1, content_hash="h_mixed")
        self.add_archive("MXB", printer_id=self.p2, content_hash="h_mixed")
        st, count = self.req("GET", "/api/v1/archives/merge-count", token=self.u1_token)
        self.assertEqual((st, count), (200, {"groups": 1}))
        st, key_count = self.req("GET", "/api/v1/archives/merge-count", api_key=self.key)
        self.assertEqual(key_count, {"groups": 1})
        st, admin_count = self.req("GET", "/api/v1/archives/merge-count", token=self.admin_token)
        self.assertEqual(admin_count, {"groups": 3})
        st, preview = self.req("GET", "/api/v1/archives/merge-preview", token=self.u1_token)
        self.assertEqual(st, 200)
        self.assertEqual(len(preview["groups"]), 1)
        self.assertEqual((preview["groups"][0]["survivor"]["id"],
                          [m["id"] for m in preview["groups"][0]["merged"]]), (m1a, [m1b]))
        st, admin_preview = self.req("GET", "/api/v1/archives/merge-preview",
                                     token=self.admin_token)
        self.assertEqual([g["survivor"]["id"] for g in admin_preview["groups"]],
                         sorted([m1a, m2a, mxa]))
        st, merged = self.req("POST", "/api/v1/archives/merge",
                              payload={"survivor_ids": [mxa, m1a]}, token=self.u1_token)
        self.assertEqual(st, 200)
        self.assertEqual(merged["merged"], [{"survivor_id": m1a, "merged_ids": [m1b]}])
        self.assertEqual(merged["skipped"], [{"survivor_id": mxa, "reason": "not_a_group"}])
        self.assertIsNotNone(self.scalar("SELECT deleted_at FROM print_archives WHERE id = ?", (m1b,)))
        self.assertIsNone(self.scalar("SELECT deleted_at FROM print_archives WHERE id = ?", (m2a,)))

        # Recalculate costs: whole-archive scope only.
        st, recalc = self.req("POST", "/api/v1/archives/recalculate-costs", token=self.u1_token)
        self.assertEqual((st, recalc["updated"]), (200, 2), recalc)
        self.assertEqual(self.scalar("SELECT cost FROM print_archives WHERE id = ?", (a_p1,)), 2.5)
        self.assertEqual(self.scalar("SELECT cost FROM print_archives WHERE id = ?", (a_null,)), 2.5)
        self.assertIsNone(self.scalar("SELECT cost FROM print_archives WHERE id = ?", (a_p2,)))
        st, admin_recalc = self.req("POST", "/api/v1/archives/recalculate-costs",
                                    token=self.admin_token)
        self.assertEqual((st, admin_recalc["updated"]), (200, 1), admin_recalc)
        self.assertEqual(self.scalar("SELECT cost FROM print_archives WHERE id = ?", (a_p2,)), 2.5)
        self.assertEqual(self.scalar("SELECT cost FROM print_archives WHERE id = ?", (m2a,)), None)

        # Backfill hashes: by-runs visibility (p2 archive hidden without a p1 run).
        st, backfill = self.req("POST", "/api/v1/archives/backfill-hashes", token=self.u1_token)
        self.assertEqual((st, backfill["updated"]), (200, 1), backfill)
        h_p1 = hashlib.sha256(b"p1-data").hexdigest()
        self.assertEqual(self.scalar("SELECT content_hash FROM print_archives WHERE id = ?", (a_p1,)),
                         h_p1)
        self.assertIsNone(self.scalar("SELECT content_hash FROM print_archives WHERE id = ?", (a_p2,)))
        st, admin_backfill = self.req("POST", "/api/v1/archives/backfill-hashes",
                                      token=self.admin_token)
        self.assertEqual((st, admin_backfill["updated"]), (200, 1), admin_backfill)
        self.assertEqual(self.scalar("SELECT content_hash FROM print_archives WHERE id = ?", (a_p2,)),
                         hashlib.sha256(b"p2-data").hexdigest())

        # Duplicates/similar: strict archive printer scope for candidates.
        self.sql("UPDATE print_archives SET content_hash = 'dup_hash', filament_type = 'PVA' "
                 "WHERE id = ?", (a_p1,))
        dup_p1 = self.add_archive("BaseP1", printer_id=self.p1, content_hash="dup_hash",
                                  filament_type="PETG", created_at="2026-02-01 10:00:00")
        dup_p2 = self.add_archive("BaseP1", printer_id=self.p2, content_hash="dup_hash",
                                  filament_type="PETG", created_at="2026-02-02 10:00:00")
        st, dups = self.req("GET", f"/api/v1/archives/{a_p1}/duplicates", token=self.u1_token)
        self.assertEqual((st, [d["id"] for d in dups["duplicates"]]), (200, [dup_p1]))
        st, admin_dups = self.req("GET", f"/api/v1/archives/{a_p1}/duplicates",
                                  token=self.admin_token)
        self.assertEqual(sorted(d["id"] for d in admin_dups["duplicates"]), sorted([dup_p1, dup_p2]))
        st, similar = self.req("GET", f"/api/v1/archives/{a_p1}/similar", token=self.u1_token)
        self.assertEqual([s["archive"]["id"] for s in similar], [dup_p1])
        st, admin_similar = self.req("GET", f"/api/v1/archives/{a_p1}/similar",
                                     token=self.admin_token)
        self.assertEqual(sorted(s["archive"]["id"] for s in admin_similar), sorted([dup_p1, dup_p2]))

        # Stats, prints, slim, failure analysis: run printer scope.
        st1 = self.add_archive("Stats1", printer_id=self.p1, content_hash="st1_hash")
        st2 = self.add_archive("Stats2", printer_id=self.p2, content_hash="st2_hash")
        self.add_run(st1, printer_id=self.p1, status="completed", duration=3600, grams=10,
                     started_at="2026-06-01 10:00:00", completed_at="2026-06-01 11:00:00")
        self.add_run(st2, printer_id=self.p2, status="failed", duration=60, grams=20,
                     started_at="2026-06-02 10:00:00", completed_at="2026-06-02 10:01:00")
        self.add_run(st2, printer_id=self.p1, status="failed", duration=120, grams=2,
                     started_at="2026-06-03 10:00:00", completed_at="2026-06-03 10:02:00")
        self.add_run(st1, printer_id=None, status="completed", duration=30, grams=1,
                     started_at="2026-06-04 10:00:00", completed_at="2026-06-04 10:00:30")
        self.add_run(a_p2, printer_id=self.p2, status="failed", duration=90, grams=5,
                     started_at="2026-06-05 10:00:00", completed_at="2026-06-05 10:01:30")
        st, stats = self.req("GET", "/api/v1/archives/stats?date_from=2026-01-01&date_to=2026-12-31",
                             token=self.u1_token)
        self.assertEqual((st, stats["total_prints"], stats["failed_prints"]), (200, 3, 1))
        self.assertNotIn("2", stats["prints_by_printer"])
        self.assertEqual(sum(stats["prints_by_printer"].values()), 3)
        st, key_stats = self.req("GET", "/api/v1/archives/stats?date_from=2026-01-01&date_to=2026-12-31",
                                 api_key=self.key)
        self.assertEqual((key_stats["total_prints"], key_stats["failed_prints"]), (3, 1))
        st, admin_stats = self.req("GET", "/api/v1/archives/stats?date_from=2026-01-01&date_to=2026-12-31",
                                   token=self.admin_token)
        self.assertEqual((admin_stats["total_prints"], admin_stats["failed_prints"]), (5, 3))

        st, failures = self.req(
            "GET", "/api/v1/archives/analysis/failures?date_from=2026-01-01&date_to=2026-12-31",
            token=self.u1_token)
        self.assertEqual((st, failures["total_prints"], failures["failed_prints"]), (200, 3, 1))
        self.assertEqual(failures["failures_by_printer"], {"Alpha": 1})
        st, admin_failures = self.req(
            "GET", "/api/v1/archives/analysis/failures?date_from=2026-01-01&date_to=2026-12-31",
            token=self.admin_token)
        self.assertEqual((admin_failures["total_prints"], admin_failures["failed_prints"]), (5, 3))
        self.assertEqual(admin_failures["failures_by_printer"], {"Alpha": 1, "Bravo": 2})

        st, slim = self.req(
            "GET", "/api/v1/archives/slim?date_from=2020-01-01&date_to=2030-01-01&limit=100",
            token=self.u1_token)
        self.assertEqual((st, len(slim)), (200, 3))
        self.assertNotIn(self.p2, [r["printer_id"] for r in slim])
        st, admin_slim = self.req(
            "GET", "/api/v1/archives/slim?date_from=2020-01-01&date_to=2030-01-01&limit=100",
            token=self.admin_token)
        self.assertEqual(len(admin_slim), 5)

        st, prints = self.req(
            "GET", "/api/v1/archives/prints?date_from=2020-01-01&date_to=2030-01-01&limit=100",
            token=self.u1_token)
        self.assertEqual((st, prints["total"], len(prints["items"])), (200, 3, 3))
        self.assertNotIn(self.p2, [r["printer_id"] for r in prints["items"]])
        st, key_prints = self.req(
            "GET", "/api/v1/archives/prints?date_from=2020-01-01&date_to=2030-01-01&limit=100",
            api_key=self.key)
        self.assertEqual((key_prints["total"], len(key_prints["items"])), (3, 3))
        st, admin_prints = self.req(
            "GET", "/api/v1/archives/prints?date_from=2020-01-01&date_to=2030-01-01&limit=100",
            token=self.admin_token)
        self.assertEqual((admin_prints["total"], len(admin_prints["items"])), (5, 5))
        st, p2_prints = self.req(
            "GET", f"/api/v1/archives/prints?date_from=2020-01-01&date_to=2030-01-01&limit=100"
                   f"&printer_id={self.p2}", token=self.u1_token)
        self.assertEqual((st, p2_prints["total"], p2_prints["items"]), (200, 0, []))

        # Stats export carries the same run scope.
        st, export_u1 = self.req("GET", "/api/v1/archives/stats/export?days=3650&format=csv",
                                 token=self.u1_token)
        self.assertEqual(st, 200)
        rows_u1 = list(csv.reader(io.StringIO(export_u1.decode("utf-8"))))
        metrics_u1 = {r[0]: r[1] for r in rows_u1 if len(r) >= 2}
        self.assertEqual((metrics_u1["Total Prints"], metrics_u1["Failed Prints"]), ("3", "1"))
        st, export_admin = self.req("GET", "/api/v1/archives/stats/export?days=3650&format=csv",
                                    token=self.admin_token)
        metrics_admin = {r[0]: r[1] for r in list(csv.reader(io.StringIO(export_admin.decode("utf-8"))))
                         if len(r) >= 2}
        self.assertEqual((metrics_admin["Total Prints"], metrics_admin["Failed Prints"]), ("5", "3"))

    def test_archive_mutations_media_and_upload_scope(self) -> None:
        tl_rel = "archives/tl/outside.mp4"
        self.write_file(tl_rel, b"video")
        a_p1 = self.add_archive("WholeP1", printer_id=self.p1, file_path="archives/whole_p1.3mf")
        a_p2 = self.add_archive("OnlyP2", printer_id=self.p2, file_path="archives/only_p2.3mf",
                                photos='["p2.jpg"]', timelapse_path="archives/tl/p2.mp4")
        a_mixed = self.add_archive(
            "Mixed", printer_id=self.p2, file_path="archives/mixed.3mf",
            photos='["out.jpg","in.jpg"]', timelapse_path=tl_rel)
        r_in = self.add_run(a_mixed, printer_id=self.p1, name="InRun",
                            started_at="2026-01-05 10:00:00", completed_at="2026-01-05 11:00:00",
                            photos='["in.jpg"]')
        r_out = self.add_run(a_mixed, printer_id=self.p2, name="OutRun",
                             started_at="2026-01-10 10:00:00", completed_at="2026-01-10 12:00:00",
                             photos='["out.jpg"]', timelapse_path=tl_rel)
        self.write_photo(a_mixed, "out.jpg", b"out")
        self.write_photo(a_mixed, "in.jpg", b"in")

        # Runs and per-run timelapse are run-printer scoped.
        st, runs = self.req("GET", f"/api/v1/archives/{a_mixed}/runs", token=self.u1_token)
        self.assertEqual((st, [r["id"] for r in runs["items"]]), (200, [r_in]))
        st, admin_runs = self.req("GET", f"/api/v1/archives/{a_mixed}/runs", token=self.admin_token)
        self.assertEqual([r["id"] for r in admin_runs["items"]], [r_out, r_in])
        self.assertEqual(self.req(
            "GET", f"/api/v1/archives/{a_mixed}/runs/{r_out}/timelapse", token=self.u1_token),
            (404, {"detail": "Run not found"}))
        st, run_video = self.req(
            "GET", f"/api/v1/archives/{a_mixed}/runs/{r_out}/timelapse", token=self.admin_token)
        self.assertEqual((st, run_video), (200, b"video"))

        # Hidden timelapse/photos.
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_mixed}/timelapse",
                                  token=self.u1_token),
                         (404, {"detail": "Timelapse not found"}))
        st, video = self.req("GET", f"/api/v1/archives/{a_mixed}/timelapse",
                             token=self.admin_token)
        self.assertEqual((st, video), (200, b"video"))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a_mixed}/media-download-token",
                                  token=self.u1_token),
                         (404, {"detail": "Timelapse not found"}))
        st, token_resp = self.req("POST", f"/api/v1/archives/{a_mixed}/media-download-token",
                                  token=self.admin_token)
        self.assertEqual((st, isinstance(token_resp.get("token"), str)), (200, True))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_mixed}/photos/out.jpg",
                                  token=self.u1_token),
                         (404, {"detail": "Photo not found"}))
        st, photo_in = self.req("GET", f"/api/v1/archives/{a_mixed}/photos/in.jpg",
                                token=self.u1_token)
        self.assertEqual((st, photo_in), (200, b"in"))
        st, photo_out = self.req("GET", f"/api/v1/archives/{a_mixed}/photos/out.jpg",
                                 token=self.admin_token)
        self.assertEqual((st, photo_out), (200, b"out"))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a_mixed}/photos/out.jpg",
                                  token=self.u1_token),
                         (404, {"detail": "Photo not found"}))
        # Upload returns visible photos only.
        body, ctype = multipart("new.png", b"\x89PNG\r\n\x1a\nnew")
        st, uploaded = self.req("POST", f"/api/v1/archives/{a_mixed}/photos", raw=body,
                                token=self.u1_token, ctype=ctype)
        self.assertEqual(st, 200, uploaded)
        new_photo = uploaded["filename"]
        self.assertRegex(new_photo, r"^[0-9a-f]{8}\.png$")
        self.assertEqual(uploaded["photos"], ["in.jpg", new_photo])
        # Delete visible photo returns remaining visible photos only.
        st, deleted_photo = self.req("DELETE", f"/api/v1/archives/{a_mixed}/photos/in.jpg",
                                     token=self.u1_token)
        self.assertEqual((st, deleted_photo["photos"]), (200, [new_photo]))
        self.assertIn("out.jpg", json.loads(
            self.scalar("SELECT photos FROM print_archives WHERE id = ?", (a_mixed,))))
        # Admin still sees hidden out.jpg alongside the new upload.
        st, deleted_out = self.req("DELETE", f"/api/v1/archives/{a_mixed}/photos/out.jpg",
                                   token=self.admin_token)
        self.assertEqual((st, deleted_out["photos"]), (200, [new_photo]))

        # Whole-archive mutations are forbidden for the mixed archive.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a_mixed}/timelapse",
                                  token=self.u1_token), (403, {"detail": WHOLE_DETAIL}))
        body, ctype = multipart("new.mp4", b"newvideo")
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a_mixed}/timelapse/upload",
                                  raw=body, token=self.u1_token, ctype=ctype),
                         (403, {"detail": WHOLE_DETAIL}))
        for path, method in ((f"/api/v1/archives/{a_mixed}/f3d", "POST"),
                             (f"/api/v1/archives/{a_mixed}/source", "POST"),
                             (f"/api/v1/archives/{a_mixed}/print-file", "POST"),
                             (f"/api/v1/archives/{a_mixed}/f3d", "DELETE"),
                             (f"/api/v1/archives/{a_mixed}/source", "DELETE"),
                             (f"/api/v1/archives/{a_mixed}/project-page", "PATCH")):
            self.assertEqual(self.req(method, path, token=self.u1_token),
                             (403, {"detail": WHOLE_DETAIL}), (method, path))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a_mixed}",
                                  token=self.u1_token), (403, {"detail": WHOLE_DETAIL}))

        # File fields stay editable on the mixed archive; whole fields do not.
        st, patched = self.req("PATCH", f"/api/v1/archives/{a_mixed}",
                               payload={"notes": "ok", "tags": "t1"}, token=self.u1_token)
        self.assertEqual(st, 200, patched)
        self.assertEqual((patched["notes"], patched["tags"], patched["printer_id"],
                          patched["run_id"]), ("ok", "t1", self.p1, r_in))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a_mixed}",
                                  payload={"print_name": "Nope"}, token=self.u1_token),
                         (403, {"detail": WHOLE_DETAIL}))
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a_mixed}",
                                  payload={"printer_id": self.p2}, token=self.u1_token),
                         (403, {"detail": WHOLE_DETAIL}))
        self.assertEqual(self.scalar("SELECT print_name FROM print_archives WHERE id = ?",
                                     (a_mixed,)), "Mixed")
        st, fav = self.req("POST", f"/api/v1/archives/{a_mixed}/favorite", token=self.u1_token)
        self.assertEqual((st, fav["is_favorite"], fav["printer_id"]), (200, True, self.p1))

        # Whole archive printer update must target an in-scope printer.
        self.assertEqual(self.req("PATCH", f"/api/v1/archives/{a_p1}",
                                  payload={"printer_id": self.p2}, token=self.u1_token),
                         (404, {"detail": "Printer not found"}))
        self.assertIsNone(self.scalar("SELECT deleted_at FROM print_archives WHERE id = ?", (a_p1,)))
        st, moved = self.req("PATCH", f"/api/v1/archives/{a_p1}",
                             payload={"printer_id": None}, token=self.u1_token)
        self.assertEqual((st, moved["printer_id"]), (200, None))
        st, notes = self.req("PATCH", f"/api/v1/archives/{a_p1}",
                             payload={"notes": "whole ok"}, token=self.u1_token)
        self.assertEqual((st, notes["notes"]), (200, "whole ok"))

        # Out-of-scope archive mutations/404s and admin delete.
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a_p2}", token=self.u1_token),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("GET", f"/api/v1/archives/{a_p2}/thumbnail",
                                  token=self.u1_token),
                         (404, {"detail": "Archive not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/archives/{a_p1}", token=self.u1_token)[0], 200)
        st, deleted = self.req("DELETE", f"/api/v1/archives/{a_mixed}", token=self.admin_token)
        self.assertEqual(st, 200, deleted)

        # Single/bulk upload printer scope.
        body, ctype = multipart("up.3mf", make_3mf(title="UploadScoped"))
        self.assertEqual(self.req("POST", f"/api/v1/archives/upload?printer_id={self.p2}",
                                  raw=body, token=self.u1_token, ctype=ctype),
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/archives/upload?printer_id={self.p2}",
                                  raw=body, api_key=self.key, ctype=ctype),
                         (404, {"detail": "Printer not found"}))
        st, created = self.req("POST", f"/api/v1/archives/upload?printer_id={self.p1}",
                               raw=body, token=self.u1_token, ctype=ctype)
        self.assertEqual((st, created["printer_id"]), (200, self.p1))
        st, key_created = self.req("POST", f"/api/v1/archives/upload?printer_id={self.p1}",
                                   raw=body, api_key=self.key, ctype=ctype)
        self.assertEqual((st, key_created["printer_id"]), (200, self.p1))
        bulk_body, bulk_ctype = multipart_parts([("bulk.3mf", "files", make_3mf(title="BulkScoped"))])
        self.assertEqual(self.req("POST", f"/api/v1/archives/upload-bulk?printer_id={self.p2}",
                                  raw=bulk_body, token=self.u1_token, ctype=bulk_ctype),
                         (404, {"detail": "Printer not found"}))
        st, bulk = self.req("POST", f"/api/v1/archives/upload-bulk?printer_id={self.p1}",
                            raw=bulk_body, token=self.u1_token, ctype=bulk_ctype)
        self.assertEqual((st, bulk["uploaded"], bulk["failed"]), (200, 1, 0), bulk)

        # Upload-source matches whole-scope archives only.
        src_p1 = self.add_archive("SourceP1", printer_id=self.p1,
                                  file_path="archives/src_p1.3mf")
        src_p2 = self.add_archive("SourceP2", printer_id=self.p2,
                                  file_path="archives/src_p2.3mf")
        src_body, src_ctype = multipart("source.3mf", make_3mf(title="SourceUpload"))
        self.assertEqual(self.req("POST", "/api/v1/archives/upload-source?print_name=SourceP2",
                                  raw=src_body, token=self.u1_token, ctype=src_ctype),
                         (404, {"detail": "No archive found matching 'SourceP2'"}))
        st, src_up = self.req("POST", "/api/v1/archives/upload-source?print_name=SourceP1",
                              raw=src_body, token=self.u1_token, ctype=src_ctype)
        self.assertEqual((st, src_up["archive_id"]), (200, src_p1))
        self.assertIsNotNone(self.scalar("SELECT source_3mf_path FROM print_archives WHERE id = ?",
                                         (src_p1,)))
        st, src_admin = self.req("POST", "/api/v1/archives/upload-source?print_name=SourceP2",
                                 raw=src_body, token=self.admin_token, ctype=src_ctype)
        self.assertEqual((st, src_admin["archive_id"]), (200, src_p2))
        # Whole archive source/f3d uploads succeed; print-file answers 409 after whole check.
        st, source_ok = self.req("POST", f"/api/v1/archives/{src_p1}/source",
                                 raw=src_body, token=self.u1_token, ctype=src_ctype)
        self.assertEqual((st, source_ok["status"]), (200, "uploaded"))
        f3d_body, f3d_ctype = multipart("part.f3d", b"f3d-bytes")
        st, f3d_ok = self.req("POST", f"/api/v1/archives/{src_p1}/f3d",
                              raw=f3d_body, token=self.u1_token, ctype=f3d_ctype)
        self.assertEqual((st, f3d_ok["status"], f3d_ok["filename"]), (200, "uploaded", "part.f3d"))
        self.assertEqual(self.req("POST", f"/api/v1/archives/{src_p1}/print-file",
                                  token=self.u1_token),
                         (409, {"detail": "This archive already has its print file"}))
        # Out-of-scope archive fails whole/media routes with 404 before anything else.
        self.assertEqual(self.req("POST", f"/api/v1/archives/{a_p2}/print-file",
                                  token=self.u1_token),
                         (404, {"detail": "Archive not found"}))


if __name__ == "__main__":
    unittest.main()
