"""Background sweeper contract (auth pruning, trash retention, auto purges)."""
from __future__ import annotations

import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402


class SweepersTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=None)
        sim.init_db()
        (self.tmp / "library").mkdir(exist_ok=True)
        (self.tmp / "archives").mkdir(exist_ok=True)
        self.con = sim.db_connect()
        self.now = sim._now()

    def tearDown(self) -> None:
        self.con.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def add_library_file(self, filename: str, *, created_at: str, deleted_at: str | None = None,
                         last_printed_at: str | None = None, print_count: int = 0,
                         is_external: int = 0) -> tuple[int, Path]:
        rel = f"library/{filename}"
        path = self.tmp / rel
        path.write_bytes(b"demo")
        cur = self.con.execute(
            "INSERT INTO library_files (filename, file_path, file_type, file_size, print_count, "
            "last_printed_at, is_external, deleted_at, created_at, updated_at) "
            "VALUES (?, ?, '3mf', 4, ?, ?, ?, ?, ?, ?)",
            (filename, rel, print_count, last_printed_at, is_external, deleted_at, created_at, created_at))
        self.con.commit()
        return int(cur.lastrowid), path

    def add_archive(self, filename: str, *, created_at: str, is_favorite: int = 0,
                    deleted_at: str | None = None) -> tuple[int, Path]:
        rel = f"archives/{filename}"
        path = self.tmp / rel
        path.write_bytes(b"demo")
        cur = self.con.execute(
            "INSERT INTO print_archives (filename, file_path, file_size, created_at, is_favorite, deleted_at) "
            "VALUES (?, ?, 4, ?, ?, ?)",
            (filename, rel, created_at, is_favorite, deleted_at))
        self.con.commit()
        return int(cur.lastrowid), path

    def utc(self, epoch: int) -> str:
        return sim._utc_from_epoch(epoch)

    def test_prunes_expired_auth_rows_only(self) -> None:
        old = self.utc(self.now - 3 * 86400)
        self.con.execute(
            "INSERT INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
            "VALUES ('old', 'websocket', 'admin', ?, ?)", (self.utc(self.now - 3600), old))
        self.con.execute(
            "INSERT INTO auth_ephemeral_tokens (token, token_type, username, expires_at, created_at) "
            "VALUES ('new', 'websocket', 'admin', ?, ?)", (self.utc(self.now + 3600), self.utc(self.now)))
        self.con.execute(
            "INSERT INTO auth_rate_limit_events (username, event_type, occurred_at) VALUES ('a', 'x', ?)", (old,))
        self.con.execute(
            "INSERT INTO user_otp_codes (user_id, code_hash, attempts, used, expires_at, created_at) "
            "VALUES (1, 'h', 0, 0, ?, ?);", (old, old))
        self.con.execute(
            "INSERT INTO user_otp_codes (user_id, code_hash, attempts, used, expires_at, created_at) "
            "VALUES (1, 'h2', 0, 0, ?, ?);", (self.utc(self.now + 3600), self.utc(self.now)))
        self.con.commit()
        result = sim.run_sweepers(self.now)
        self.assertTrue(result["ok"])
        self.assertEqual(result["tokens_pruned"], 1)
        self.assertEqual(result["rate_events_pruned"], 1)
        self.assertEqual(result["otp_codes_pruned"], 1)
        self.assertIsNotNone(self.con.execute(
            "SELECT 1 FROM auth_ephemeral_tokens WHERE token = 'new'").fetchone())
        self.assertIsNotNone(self.con.execute(
            "SELECT 1 FROM user_otp_codes WHERE code_hash = 'h2'").fetchone())

    def test_library_trash_retention_hard_deletes(self) -> None:
        sim._set_setting(self.con, "library_trash_retention_days", "7")
        old_id, old_path = self.add_library_file(
            "old.3mf", created_at=self.utc(self.now - 40 * 86400),
            deleted_at=self.utc(self.now - 10 * 86400))
        recent_id, recent_path = self.add_library_file(
            "recent.3mf", created_at=self.utc(self.now - 10 * 86400),
            deleted_at=self.utc(self.now - 86400))
        active_id, active_path = self.add_library_file(
            "active.3mf", created_at=self.utc(self.now - 400 * 86400))
        self.con.commit()
        result = sim.run_sweepers(self.now)
        self.assertEqual(result["trash_purged"], 1)
        self.assertIsNone(self.con.execute("SELECT 1 FROM library_files WHERE id = ?", (old_id,)).fetchone())
        self.assertFalse(old_path.exists())
        self.assertIsNotNone(self.con.execute("SELECT 1 FROM library_files WHERE id = ?", (recent_id,)).fetchone())
        self.assertTrue(recent_path.exists())
        self.assertIsNotNone(self.con.execute("SELECT 1 FROM library_files WHERE id = ?", (active_id,)).fetchone())
        self.assertTrue(active_path.exists())

    def test_library_and_archive_auto_purge_with_24h_throttle(self) -> None:
        sim._set_setting(self.con, "library_auto_purge_enabled", "true")
        sim._set_setting(self.con, "library_auto_purge_days", "90")
        sim._set_setting(self.con, "library_auto_purge_include_never_printed", "true")
        sim._set_setting(self.con, "archive_auto_purge_enabled", "true")
        sim._set_setting(self.con, "archive_auto_purge_days", "30")
        sim._set_setting(self.con, "archive_auto_purge_stats", "false")
        old = self.utc(self.now - 200 * 86400)
        printed_id, _ = self.add_library_file("printed.3mf", created_at=old, last_printed_at=old, print_count=1)
        never_id, _ = self.add_library_file("never.3mf", created_at=old)
        recent_id, _ = self.add_library_file("recent.3mf", created_at=self.utc(self.now - 86400))
        external_id, _ = self.add_library_file("external.3mf", created_at=old, is_external=1)
        archive_old = self.utc(self.now - 100 * 86400)
        old_archive, old_archive_path = self.add_archive("old.3mf", created_at=archive_old)
        fav_archive, _ = self.add_archive("fav.3mf", created_at=archive_old, is_favorite=1)
        recent_archive, _ = self.add_archive("recent.3mf", created_at=self.utc(self.now - 86400))
        self.con.commit()

        result = sim.run_sweepers(self.now)
        self.assertEqual(result["library_auto_purged"], 2)
        self.assertEqual(result["archive_auto_purged"], 1)
        deleted = [r[0] for r in self.con.execute(
            "SELECT id FROM library_files WHERE deleted_at IS NOT NULL").fetchall()]
        self.assertEqual(sorted(deleted), sorted([printed_id, never_id]))
        self.assertIsNone(self.con.execute("SELECT 1 FROM library_files WHERE id = ?", (recent_id,)).fetchone() and None)
        active = {r[0] for r in self.con.execute("SELECT id FROM library_files WHERE deleted_at IS NULL").fetchall()}
        self.assertIn(recent_id, active)
        self.assertIn(external_id, active)
        row = self.con.execute("SELECT deleted_at FROM print_archives WHERE id = ?", (old_archive,)).fetchone()
        self.assertIsNotNone(row["deleted_at"])
        self.assertFalse(old_archive_path.exists())
        self.assertIsNone(self.con.execute("SELECT deleted_at FROM print_archives WHERE id = ?",
                                           (fav_archive,)).fetchone()["deleted_at"])
        self.assertIsNone(self.con.execute("SELECT deleted_at FROM print_archives WHERE id = ?",
                                           (recent_archive,)).fetchone()["deleted_at"])
        self.assertIsNotNone(sim._setting_get(self.con, "library_auto_purge_last_run"))
        self.assertIsNotNone(sim._setting_get(self.con, "archive_auto_purge_last_run"))

        # Inside 24h: new eligible rows are left alone.
        new_lib, _ = self.add_library_file("later.3mf", created_at=old, last_printed_at=old, print_count=1)
        new_arc, _ = self.add_archive("later.3mf", created_at=archive_old)
        self.con.commit()
        again = sim.run_sweepers(self.now + 3600)
        self.assertEqual((again["library_auto_purged"], again["archive_auto_purged"]), (0, 0))
        self.assertIsNone(self.con.execute("SELECT deleted_at FROM library_files WHERE id = ?",
                                           (new_lib,)).fetchone()["deleted_at"])
        self.assertIsNone(self.con.execute("SELECT deleted_at FROM print_archives WHERE id = ?",
                                           (new_arc,)).fetchone()["deleted_at"])

        # After 24h the new rows are processed; include_never_printed=false skips never-printed files.
        sim._set_setting(self.con, "library_auto_purge_include_never_printed", "false")
        self.con.commit()
        never2, _ = self.add_library_file("never2.3mf", created_at=old)
        printed2, _ = self.add_library_file("printed2.3mf", created_at=old, last_printed_at=old, print_count=1)
        self.con.commit()
        later = sim.run_sweepers(self.now + 25 * 3600)
        self.assertEqual(later["library_auto_purged"], 2)  # later.3mf + printed2.3mf
        self.assertEqual(later["archive_auto_purged"], 1)
        self.assertIsNotNone(self.con.execute("SELECT deleted_at FROM library_files WHERE id = ?",
                                              (new_lib,)).fetchone()["deleted_at"])
        self.assertIsNone(self.con.execute("SELECT deleted_at FROM library_files WHERE id = ?",
                                           (never2,)).fetchone()["deleted_at"])
        self.assertIsNotNone(self.con.execute("SELECT deleted_at FROM library_files WHERE id = ?",
                                              (printed2,)).fetchone()["deleted_at"])

    def test_archive_auto_purge_stats_mode_hard_deletes(self) -> None:
        sim._set_setting(self.con, "archive_auto_purge_enabled", "true")
        sim._set_setting(self.con, "archive_auto_purge_days", "7")
        sim._set_setting(self.con, "archive_auto_purge_stats", "true")
        self.con.commit()
        aid, path = self.add_archive("stats.3mf", created_at=self.utc(self.now - 30 * 86400))
        self.con.commit()
        result = sim.run_sweepers(self.now)
        self.assertEqual(result["archive_auto_purged"], 1)
        self.assertIsNone(self.con.execute("SELECT 1 FROM print_archives WHERE id = ?", (aid,)).fetchone())
        self.assertFalse(path.exists())

    def test_sweeper_no_sd_is_safe(self) -> None:
        sim.STATE["sd_mounted"] = False
        result = sim.run_sweepers(self.now)
        self.assertFalse(result["ok"])


if __name__ == "__main__":
    unittest.main()
