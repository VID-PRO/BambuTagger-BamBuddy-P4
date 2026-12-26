"""Tests for Phase-2c maintenance tracking in the host simulator.

Mirrors components/bam_maintenance/bam_maintenance.cpp and upstream
models/maintenance.py + api/routes/maintenance.py (subset; see docs/MAINTENANCE.md).
"""
from __future__ import annotations

import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


class MaintenanceTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        self._orig_now = sim._now
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self._outbox: list[dict] = []
        # Capture realtime broadcasts (the maintenance slice does not emit its own events).
        self._orig_broadcast = sim.ws_broadcast
        sim.ws_broadcast = lambda message: self._outbox.append(message)

    def tearDown(self) -> None:
        sim.ws_broadcast = self._orig_broadcast
        sim._now = self._orig_now
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def setup_auth(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_printer(self, name: str = "X1C", serial: str = "SER0001", **extra) -> dict:
        payload = {"name": name, "serial_number": serial, "ip_address": "192.168.88.101", "access_code": "12345678",
                   "model": "X1 Carbon"}
        payload.update(extra)
        status, body = sim.printers_create(payload)
        self.assertEqual(status, 200, body)
        return body

    def types(self) -> list[dict]:
        status, body = sim.maintenance_types_list()
        self.assertEqual(status, 200, body)
        return body

    def overview(self, printer_id: int) -> dict:
        status, body = sim.maintenance_printer_overview(printer_id)
        self.assertEqual(status, 200, body)
        return body

    def item(self, overview: dict, name: str) -> dict:
        return next(i for i in overview["maintenance_items"] if i["maintenance_type_name"] == name)

    def edit_type_default(self, type_id: int, hours: float, interval_type: str) -> None:
        status, body = sim.maintenance_types_update(type_id, {"default_interval_hours": hours,
                                                              "interval_type": interval_type})
        self.assertEqual(status, 200, body)

    # -- tests -----------------------------------------------------------------

    def test_defaults_create_patch_delete_restore(self) -> None:
        types = self.types()
        self.assertEqual(len(types), 9)
        names = [t["name"] for t in types]
        # system types sort before custom, then by name.
        self.assertEqual(names, sorted(names))
        self.assertTrue(all(t["is_system"] for t in types))
        self.assertEqual([t["interval_type"] for t in types], ["hours"] * 9)
        clean = next(t for t in types if t["name"] == "Clean Build Plate")
        self.assertEqual((clean["default_interval_hours"], clean["icon"]), (25.0, "Square"))
        self.assertIsNone(clean["description"] if False else clean["wiki_url"])
        self.assertIn("T", clean["created_at"])
        type_id = clean["id"]

        # Custom type creation with defaults and validation.
        status, custom = sim.maintenance_types_create({"name": "Grease Z Screws"})
        self.assertEqual(status, 200, custom)
        self.assertEqual((custom["description"], custom["default_interval_hours"], custom["interval_type"],
                          custom["icon"], custom["wiki_url"], custom["is_system"]),
                         (None, 100.0, "hours", None, None, False))
        for bad in (None, {}, {"name": ""}, {"name": "x" * 101}, {"name": "A", "default_interval_hours": 0.5},
                    {"name": "A", "interval_type": "weeks"}, {"name": "A", "description": 5},
                    {"name": "A", "icon": 5}, {"name": "A", "wiki_url": 5}, {"name": "A", "default_interval_hours": "3"}):
            self.assertEqual(sim.maintenance_types_create(bad)[0], 422, bad)

        # System types: name/description are protected; interval/icon/wiki editable.
        res = sim.maintenance_types_update(type_id, {"name": "Renamed"})
        self.assertEqual(res, (400, {"detail": "The name and description of a default maintenance type can't be changed"}))
        res = sim.maintenance_types_update(type_id, {"description": "Other"})
        self.assertEqual(res[0], 400)
        status, updated = sim.maintenance_types_update(type_id, {
            "default_interval_hours": 40.0, "interval_type": "days", "icon": None, "wiki_url": "https://example.test"})
        self.assertEqual(status, 200, updated)
        self.assertEqual((updated["name"], updated["default_interval_hours"], updated["interval_type"],
                          updated["icon"], updated["wiki_url"]), ("Clean Build Plate", 40.0, "days", None,
                                                                   "https://example.test"))
        # Custom type patch: nullable fields clear, defaults unchanged when absent.
        status, updated = sim.maintenance_types_update(custom["id"], {
            "name": "Grease Z", "description": "Lead screws", "icon": "Droplet", "default_interval_hours": 30.0,
            "interval_type": "prints"})
        self.assertEqual(status, 200, updated)
        self.assertEqual((updated["name"], updated["description"], updated["icon"], updated["default_interval_hours"],
                          updated["interval_type"]), ("Grease Z", "Lead screws", "Droplet", 30.0, "prints"))
        status, cleared = sim.maintenance_types_update(custom["id"], {"description": None, "icon": None,
                                                                      "wiki_url": None})
        self.assertEqual((status, cleared["description"], cleared["icon"], cleared["wiki_url"]), (200, None, None, None))
        self.assertEqual(sim.maintenance_types_update(999, {"name": "x"}), (404, {"detail": "Maintenance type not found"}))
        self.assertEqual(sim.maintenance_types_update(custom["id"], {"name": None})[1]["name"], "Grease Z")
        self.assertEqual(sim.maintenance_types_update(custom["id"], {"default_interval_hours": None})[0], 200)
        self.assertEqual(sim.maintenance_types_update(custom["id"], {"default_interval_hours": 0.2})[0], 422)

        self.assertEqual(sim.maintenance_types_delete(custom["id"]), (200, {"status": "deleted"}))
        self.assertEqual([t["id"] for t in self.types() if t["id"] == custom["id"]], [])
        self.assertEqual(sim.maintenance_types_delete(999), (404, {"detail": "Maintenance type not found"}))
        # Deleting a system type soft-deletes (is_deleted=1), restore brings it back.
        self.assertEqual(sim.maintenance_types_delete(type_id), (200, {"status": "deleted"}))
        self.assertNotIn(type_id, [t["id"] for t in self.types()])
        self.assertEqual(sim.maintenance_restore_defaults(), (200, {"restored": 1}))
        restored = next(t for t in self.types() if t["id"] == type_id)
        self.assertEqual((restored["name"], restored["default_interval_hours"], restored["interval_type"]),
                         ("Clean Build Plate", 40.0, "days"))
        self.assertEqual(sim.maintenance_restore_defaults(), (200, {"restored": 0}))

    def test_overview_status_hours_and_custom_interval(self) -> None:
        self.setup_auth()
        printer = self.make_printer("X1C")
        con = sim.db_connect()
        con.execute("UPDATE printers SET print_count = 10, filament_grams_total = 250.0 WHERE id = ?",
                    (printer["id"],))
        con.commit()
        con.close()
        self.assertEqual(sim.maintenance_printer_overview(999)[0], 404)
        ov = self.overview(printer["id"])
        self.assertEqual((ov["printer_id"], ov["printer_name"], ov["printer_model"], ov["total_print_hours"]),
                         (printer["id"], "X1C", "X1 Carbon", 0.0))
        self.assertEqual(len(ov["maintenance_items"]), 9)
        # At 0 print hours nothing is due yet (interval minus 0 hours used).
        self.assertEqual((ov["due_count"], ov["warning_count"]), (0, 0))
        plate = self.item(ov, "Clean Build Plate")
        # Custom type is not auto-created; system types create rows on first read.
        self.assertEqual((plate["interval_hours"], plate["interval_type"], plate["is_due"], plate["is_warning"],
                          plate["hours_since_maintenance"], plate["hours_until_due"]),
                         (25.0, "hours", False, False, 0.0, 25.0))
        self.assertIsNone(plate["days_since_maintenance"])
        self.assertIsNone(plate["count_since_maintenance"])
        self.assertIsNone(plate["last_performed_at"])
        # Rows were persisted: a second read returns the same item ids.
        self.assertEqual([i["id"] for i in self.overview(printer["id"])["maintenance_items"]],
                         [i["id"] for i in ov["maintenance_items"]])

        # total hours = runtime_seconds/3600 + print_hours_offset.
        self.assertEqual(sim.printers_update(printer["id"], {"print_hours_offset": 20.0})[0], 200)
        sim.db_connect().close()
        con = sim.db_connect()
        con.execute("UPDATE printers SET runtime_seconds = 36000 WHERE id = ?", (printer["id"],))
        con.commit()
        con.close()
        self.assertEqual(self.overview(printer["id"])["total_print_hours"], 30.0)
        st_at_30 = self.item(self.overview(printer["id"]), "Clean Build Plate")
        self.assertEqual((st_at_30["hours_since_maintenance"], st_at_30["hours_until_due"], st_at_30["is_due"]),
                         (30.0, -5.0, True))
        self.assertEqual(self.overview(printer["id"])["due_count"], 1)

        # Interval tuning: custom interval + warning/due thresholds (10 % window).
        # Set custom interval 100 h -> hours_until=70, not warning/due.
        status, item = sim.maintenance_item_update(plate["id"], {"custom_interval_hours": 100.0})
        self.assertEqual(status, 200, item)
        self.assertEqual(item["custom_interval_hours"], 100.0)
        self.assertEqual(item["maintenance_type"]["name"], "Clean Build Plate")
        st = self.item(self.overview(printer["id"]), "Clean Build Plate")
        self.assertEqual((st["interval_hours"], st["hours_until_due"], st["is_due"], st["is_warning"]),
                         (100.0, 70.0, False, False))
        # 90 h since last -> 10 h left => warning (<= 10 % of 100); 95 h => due.
        con = sim.db_connect()
        con.execute("UPDATE printer_maintenance SET last_performed_hours = 0.0 WHERE id = ?", (plate["id"],))
        con.commit()
        con.close()
        self.assertEqual(sim.maintenance_item_update(plate["id"], {"custom_interval_hours": 30.0})[0], 200)
        # 30 h interval at 30 h since -> due (0 left). 40 h interval -> 10 left => warning.
        st = self.item(self.overview(printer["id"]), "Clean Build Plate")
        self.assertTrue(st["is_due"])
        self.assertEqual(sim.maintenance_item_update(plate["id"], {"custom_interval_hours": 32.0})[0], 200)
        st = self.item(self.overview(printer["id"]), "Clean Build Plate")
        self.assertEqual((st["hours_until_due"], st["is_due"], st["is_warning"]), (2.0, False, True))
        # Disabled items are not counted.
        ov = self.overview(printer["id"])
        self.assertGreaterEqual(ov["warning_count"], 1)
        before = ov["warning_count"]
        self.assertEqual(sim.maintenance_item_update(plate["id"], {"enabled": False})[1]["enabled"], False)
        self.assertEqual(self.overview(printer["id"])["warning_count"], before - 1)

        # Print-count and grams intervals.
        belt = self.item(self.overview(printer["id"]), "Check Belt Tension")
        self.assertEqual(sim.maintenance_item_update(belt["id"], {"custom_interval_hours": 5.0,
                                                                 "custom_interval_type": "prints"})[0], 200)
        st = self.item(self.overview(printer["id"]), "Check Belt Tension")
        # Counter baseline was 10 prints at task creation -> 0 since; 5 until.
        self.assertEqual((st["interval_type"], st["count_since_maintenance"], st["count_until_due"], st["is_due"]),
                         ("prints", 0.0, 5.0, False))
        con = sim.db_connect()
        con.execute("UPDATE printers SET print_count = 15 WHERE id = ?", (printer["id"],))
        con.commit()
        con.close()
        st = self.item(self.overview(printer["id"]), "Check Belt Tension")
        self.assertEqual((st["count_since_maintenance"], st["count_until_due"], st["is_due"], st["is_warning"]),
                         (5.0, 0.0, True, False))
        carbon = self.item(self.overview(printer["id"]), "Clean Carbon Rods")
        self.assertEqual(sim.maintenance_item_update(carbon["id"], {"custom_interval_hours": 100.0,
                                                                     "custom_interval_type": "grams"})[0], 200)
        st = self.item(self.overview(printer["id"]), "Clean Carbon Rods")
        self.assertEqual((st["count_since_maintenance"], st["count_until_due"], st["is_due"]),
                         (0.0, 100.0, False))
        # Days interval: clear the custom interval, switch the type to 10 days.
        # Never performed -> due; a recent last_performed_at flips to not due.
        self.assertEqual(sim.maintenance_item_update(plate["id"], {"custom_interval_hours": None})[0], 200)
        self.edit_type_default(clean_plate_id(ov), 10.0, "days")
        st = self.item(self.overview(printer["id"]), "Clean Build Plate")
        self.assertEqual((st["interval_type"], st["days_since_maintenance"], st["days_until_due"], st["is_due"]),
                         ("days", 11.0, -1.0, True))
        con = sim.db_connect()
        con.execute("UPDATE printer_maintenance SET last_performed_at = datetime('now', '-2 days') WHERE id = ?",
                    (plate["id"],))
        con.commit()
        con.close()
        st = self.item(self.overview(printer["id"]), "Clean Build Plate")
        self.assertEqual(st["interval_type"], "days")
        self.assertEqual((st["is_due"], st["is_warning"], st["hours_until_due"]), (False, False, 0.0))
        self.assertAlmostEqual(st["days_until_due"], 8.0, places=3)
        self.assertIsNone(st["count_until_due"])

        # Validation / 404s.
        self.assertEqual(sim.maintenance_item_update(999, {"enabled": False}),
                         (404, {"detail": "Maintenance item not found"}))
        for bad in (None, {"custom_interval_type": "weeks"}, {"custom_interval_hours": "5"},
                    {"custom_interval_type": 5}, {"enabled": "no"}):
            self.assertEqual(sim.maintenance_item_update(plate["id"], bad)[0], 422, bad)
        # Null clears custom values; null enabled is ignored.
        status, cleared = sim.maintenance_item_update(plate["id"], {"custom_interval_hours": None,
                                                                    "custom_interval_type": None, "enabled": None})
        self.assertEqual(status, 200, cleared)
        self.assertEqual((cleared["custom_interval_hours"], cleared["enabled"]), (None, False))

    def test_assign_remove_perform_history_and_log(self) -> None:
        self.setup_auth()
        admin_jwt = self.login()
        printer = self.make_printer(print_count=4, filament_grams_total=50.0)
        ov = self.overview(printer["id"])
        system_item = self.item(ov, "Clean Build Plate")
        status, custom = sim.maintenance_types_create({"name": "Custom Task", "default_interval_hours": 5.0,
                                                       "interval_type": "prints"})
        self.assertEqual(status, 200, custom)
        # System types cannot be removed; custom types are assigned per printer.
        self.assertEqual(sim.maintenance_item_remove(system_item["id"]),
                         (400, {"detail": "Cannot remove system maintenance types"}))
        self.assertEqual(sim.maintenance_assign(999, custom["id"]), (404, {"detail": "Printer not found"}))
        self.assertEqual(sim.maintenance_assign(printer["id"], 999), (404, {"detail": "Maintenance type not found"}))
        status, assigned = sim.maintenance_assign(printer["id"], custom["id"])
        self.assertEqual(status, 200, assigned)
        self.assertEqual((assigned["enabled"], assigned["custom_interval_hours"], assigned["last_performed_hours"]),
                         (True, None, 0.0))
        self.assertEqual(assigned["maintenance_type"]["name"], "Custom Task")
        self.assertEqual(sim.maintenance_assign(printer["id"], custom["id"]),
                         (400, {"detail": "Maintenance type already assigned to this printer"}))
        ov = self.overview(printer["id"])
        self.assertEqual(len(ov["maintenance_items"]), 10)
        item = next(i for i in ov["maintenance_items"] if i["id"] == assigned["id"])
        # Counted baseline taken at assignment: 4 prints -> 0 since, 5 until.
        self.assertEqual((item["count_since_maintenance"], item["count_until_due"], item["is_due"]), (0.0, 5.0, False))
        # Overdue print count => due.
        con = sim.db_connect()
        con.execute("UPDATE printers SET print_count = 9 WHERE id = ?", (printer["id"],))
        con.commit()
        con.close()
        self.assertTrue(next(i for i in self.overview(printer["id"])["maintenance_items"]
                             if i["id"] == assigned["id"])["is_due"])

        # Perform: resets the task, writes history + audit log, returns a reset MaintenanceStatus.
        sim._now = lambda: 1_800_000_000
        status, done = sim.maintenance_item_perform(assigned["id"], {"notes": "  Cleaned and greased  "},
                                                    {"auth_enabled": True, "via_jwt": True, "has_user": True,
                                                     "user_id": 1, "username": "admin", "via_api_key": False})
        self.assertEqual(status, 200, done)
        self.assertEqual((done["maintenance_type_name"], done["count_since_maintenance"], done["count_until_due"],
                          done["is_due"], done["is_warning"], done["last_performed_at"]),
                         ("Custom Task", 0.0, 5.0, False, False, sim._iso(sim._utc_from_epoch(1_800_000_000))))
        # After reset: baseline = current printer counters (print_count=9).
        item = next(i for i in self.overview(printer["id"])["maintenance_items"] if i["id"] == assigned["id"])
        self.assertEqual((item["count_since_maintenance"], item["count_until_due"], item["is_due"]), (0.0, 5.0, False))

        status, history = sim.maintenance_item_history(assigned["id"])
        self.assertEqual(status, 200)
        self.assertEqual(len(history), 1)
        self.assertEqual((history[0]["printer_maintenance_id"], history[0]["hours_at_maintenance"], history[0]["notes"],
                          history[0]["performed_at"]), (assigned["id"], 0.0, "Cleaned and greased",
                                                         sim._iso(sim._utc_from_epoch(1_800_000_000))))
        self.assertEqual(sim.maintenance_item_history(999), (200, []))

        # Log page for the printer (newest first) and actor identity.
        status, page = sim.maintenance_printer_log(printer["id"])
        self.assertEqual((status, page["total"], len(page["items"])), (200, 1, 1))
        entry = page["items"][0]
        self.assertEqual((entry["printer_id"], entry["printer_name"], entry["maintenance_type_id"],
                          entry["maintenance_type_name"], entry["performed_by_id"], entry["performed_by_username"],
                          entry["notes"]), (printer["id"], "X1C", custom["id"], "Custom Task", 1, "admin",
                                            "Cleaned and greased"))
        self.assertEqual(sim.maintenance_printer_log(printer["id"], 1, 1)[1]["items"], [])
        self.assertEqual(sim.maintenance_printer_log(printer["id"], 0)[0], 422)
        self.assertEqual(sim.maintenance_printer_log(999)[0], 404)

        # Perform without body / blank notes; API-key actor identity variations.
        status, done2 = sim.maintenance_item_perform(system_item["id"], None, {
            "auth_enabled": True, "via_jwt": False, "has_user": False, "via_api_key": True,
            "user_id": 0, "username": "api-key:bb_abcdef..."})
        self.assertEqual(status, 200, done2)
        entry = sim.maintenance_printer_log(printer["id"])[1]["items"][0]
        self.assertEqual((entry["notes"], entry["performed_by_id"], entry["performed_by_username"]),
                         (None, None, "API key: bb_abcdef..."))
        status, _ = sim.maintenance_item_perform(system_item["id"], {}, {"auth_enabled": False})
        self.assertEqual(status, 200)
        entry = sim.maintenance_printer_log(printer["id"])[1]["items"][0]
        self.assertEqual((entry["performed_by_id"], entry["performed_by_username"]), (None, None))
        self.assertEqual(sim.maintenance_printer_log(printer["id"])[1]["total"], 3)
        self.assertEqual(sim.maintenance_item_perform(999, {}, None), (404, {"detail": "Maintenance item not found"}))
        for bad in ({"notes": 5}, {"notes": "x" * 10001}, "nope"):
            self.assertEqual(sim.maintenance_item_perform(assigned["id"], bad, None)[0], 422, bad)

        # History for other items stays separate; removing the custom item cascades its history.
        self.assertEqual(len(sim.maintenance_item_history(system_item["id"])[1]), 2)
        self.assertEqual(sim.maintenance_item_remove(assigned["id"]), (200, {"status": "removed"}))
        self.assertEqual(sim.maintenance_item_remove(assigned["id"]), (404, {"detail": "Maintenance item not found"}))
        self.assertEqual(sim.maintenance_item_history(assigned["id"]), (200, []))
        # Audit log outlives the task.
        self.assertEqual(sim.maintenance_printer_log(printer["id"])[1]["total"], 3)

        # Log entry deletion also removes its history row; cleanup by age removes older entries.
        entry_id = sim.maintenance_printer_log(printer["id"])[1]["items"][0]["id"]
        self.assertEqual(sim.maintenance_log_delete_entry(entry_id), (200, {"status": "deleted", "id": entry_id}))
        self.assertEqual(sim.maintenance_log_delete_entry(entry_id)[0], 404)
        self.assertEqual(sim.maintenance_printer_log(printer["id"])[1]["total"], 2)
        self.assertEqual(sim.maintenance_printer_log(printer["id"], 50, 0)[1]["items"][0]["id"] != entry_id, True)
        # All entries are at _now()==1_800_000_000; moving time +40 days with older_than_days=30 deletes all.
        old = sim._now
        sim._now = lambda: old() + 40 * 86400
        self.assertEqual(sim.maintenance_log_delete_older(30, 999), (404, {"detail": "Printer not found"}))
        self.assertEqual(sim.maintenance_log_delete_older(0), (422, {"detail": "Invalid request"}))
        # 1 day keeps entries; 30 days removes them.
        self.assertEqual(sim.maintenance_log_delete_older(45, printer["id"]), (200, {"deleted": 0}))
        self.assertEqual(sim.maintenance_log_delete_older(30, printer["id"]), (200, {"deleted": 2}))
        self.assertEqual(sim.maintenance_printer_log(printer["id"])[1]["total"], 0)

    def test_summary_hours_and_permissions(self) -> None:
        self.setup_auth()
        admin_jwt = self.login()
        p1 = self.make_printer("Printer One", "SER0001")
        p2 = self.make_printer("Printer Two", "SER0002")
        self.assertEqual(sim.printers_update(p2["id"], {"is_active": False})[0], 200)
        con = sim.db_connect()
        con.execute("UPDATE printers SET runtime_seconds = 7200 WHERE id = ?", (p1["id"],))
        con.commit()
        con.close()
        ov = self.overview(p1["id"])
        self.assertEqual((ov["due_count"], ov["warning_count"]), (0, 0))
        status, summary = sim.maintenance_summary()
        self.assertEqual(status, 200)
        self.assertEqual((summary["total_due"], summary["total_warning"]), (0, 0))
        self.assertEqual(summary["printers_with_issues"], [])
        # Inactive printers are excluded from overview/summary.
        self.assertEqual(len(sim.maintenance_overview()[1]), 1)

        # Set total print hours: offset = max(0, total_hours - runtime_hours); runtime_hours = 2.0.
        self.assertEqual(sim.maintenance_printer_set_hours(p1["id"], 12.5),
                         (200, {"printer_id": p1["id"], "total_hours": 12.5, "runtime_hours": 2.0,
                                "offset_hours": 10.5}))
        self.assertEqual(self.overview(p1["id"])["total_print_hours"], 12.5)
        # At 30 h "Clean Build Plate" (25 h interval) is due; summary reports it.
        self.assertEqual(sim.maintenance_printer_set_hours(p1["id"], 30.0)[0], 200)
        ov = self.overview(p1["id"])
        self.assertEqual((ov["due_count"], ov["warning_count"]), (1, 0))
        status, summary = sim.maintenance_summary()
        self.assertEqual((summary["total_due"], summary["total_warning"]), (1, 0))
        self.assertEqual(summary["printers_with_issues"], [
            {"printer_id": p1["id"], "printer_name": "Printer One", "due_count": 1, "warning_count": 0}])
        item = self.item(ov, "Clean Build Plate")
        self.assertEqual(sim.maintenance_item_perform(item["id"], {}, None)[0], 200)
        self.assertEqual(sim.maintenance_summary()[1]["total_due"], 0)
        self.assertEqual(sim.maintenance_printer_set_hours(p1["id"], 1.0)[1]["offset_hours"], 0.0)
        self.assertEqual(sim.maintenance_printer_set_hours(999, 1.0)[0], 404)
        self.assertEqual(sim.maintenance_printer_set_hours(p1["id"], float("nan"))[0], 422)

        # Permission gate: custom group without maintenance perms; API-key scopes.
        status, group = sim.groups_create({"name": "No Maint", "permissions": ["printers:read"]})
        self.assertEqual(status, 201, group)
        status, _ = sim.users_create({"username": "limited", "password": USER_PASSWORD, "role": "user",
                                      "group_ids": [group["id"]]})
        self.assertEqual(status, 201)
        low_jwt = self.login("limited", USER_PASSWORD)
        res = sim.authorize(f"Bearer {low_jwt}", None, ("maintenance:read",))
        self.assertEqual((res["status"], res["detail"]), (403, "Missing required permissions: maintenance:read"))
        caller = sim.authorize(f"Bearer {admin_jwt}", None, ("api_keys:create",))["caller"]
        status, ro_key = sim.api_keys_create(caller, {"name": "maint-read", "can_read_status": True,
                                                       "can_manage_maintenance": False})
        self.assertEqual(status, 201, ro_key)
        self.assertTrue(sim.authorize(None, ro_key["key"], ("maintenance:read",))["allowed"])
        res = sim.authorize(None, ro_key["key"], ("maintenance:update",))
        self.assertEqual((res["status"], "can_manage_maintenance" in res["detail"]), (403, True))
        status, rw_key = sim.api_keys_create(caller, {"name": "maint-rw", "can_manage_maintenance": True})
        self.assertEqual(status, 201, rw_key)
        for perm in ("maintenance:read", "maintenance:create", "maintenance:update", "maintenance:delete"):
            self.assertTrue(sim.authorize(None, rw_key["key"], (perm,))["allowed"], perm)


class MaintenanceHttpTests(MaintenanceTestCase):
    def http(self, method: str, path: str, payload=None, token: str | None = None, api_key: str | None = None):
        data = None if payload is None else json.dumps(payload).encode()
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, method=method)
        if payload is not None:
            req.add_header("Content-Type", "application/json")
        if token:
            req.add_header("Authorization", "Bearer " + token)
        if api_key:
            req.add_header("X-API-Key", api_key)
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                raw = resp.read().decode()
                return resp.status, (json.loads(raw) if raw else None)
        except urllib.error.HTTPError as exc:
            try:
                raw = exc.read().decode()
                return exc.code, (json.loads(raw) if raw else None)
            finally:
                exc.close()

    def setUp(self) -> None:
        super().setUp()
        self.server = sim.ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        super().tearDown()

    def test_http_routes(self) -> None:
        self.setup_auth()
        jwt_token = self.login()
        status, printer = self.http("POST", "/api/v1/printers", {
            "name": "X1C", "serial_number": "SER0001", "ip_address": "192.168.88.101", "access_code": "123"},
            jwt_token)
        self.assertEqual(status, 200, printer)
        status, types = self.http("GET", "/api/v1/maintenance/types", token=jwt_token)
        self.assertEqual((status, len(types)), (200, 9))
        status, ov = self.http("GET", f"/api/v1/maintenance/printers/{printer['id']}", token=jwt_token)
        self.assertEqual((status, ov["due_count"], len(ov["maintenance_items"])), (200, 0, 9))
        item_id = ov["maintenance_items"][0]["id"]
        status, done = self.http("POST", f"/api/v1/maintenance/items/{item_id}/perform", {"notes": "done"},
                                 token=jwt_token)
        self.assertEqual((status, done["last_performed_at"] is not None), (200, True))
        status, page = self.http("GET", f"/api/v1/maintenance/printers/{printer['id']}/log?limit=10&offset=0",
                                 token=jwt_token)
        self.assertEqual((status, page["total"], page["items"][0]["notes"]), (200, 1, "done"))
        status, hist = self.http("GET", f"/api/v1/maintenance/items/{item_id}/history", token=jwt_token)
        self.assertEqual((status, len(hist), hist[0]["notes"]), (200, 1, "done"))
        status, item = self.http("PATCH", f"/api/v1/maintenance/items/{item_id}", {"custom_interval_hours": 50},
                                 token=jwt_token)
        self.assertEqual((status, item["custom_interval_hours"]), (200, 50.0))
        status, summary = self.http("GET", "/api/v1/maintenance/summary", token=jwt_token)
        self.assertEqual((status, summary["total_due"]), (200, 0))
        status, overview = self.http("GET", "/api/v1/maintenance/overview", token=jwt_token)
        self.assertEqual((status, len(overview)), (200, 1))
        status, custom = self.http("POST", "/api/v1/maintenance/types", {"name": "Custom", "interval_type": "days"},
                                   jwt_token)
        self.assertEqual((status, custom["interval_type"]), (200, "days"))
        status, assigned = self.http("POST", f"/api/v1/maintenance/printers/{printer['id']}/assign/{custom['id']}",
                                     token=jwt_token)
        self.assertEqual((status, assigned["maintenance_type"]["name"]), (200, "Custom"))
        status, patched = self.http("PATCH", f"/api/v1/maintenance/types/{custom['id']}", {"icon": "Star"}, jwt_token)
        self.assertEqual((status, patched["icon"]), (200, "Star"))
        status, hours = self.http("PATCH", f"/api/v1/maintenance/printers/{printer['id']}/hours?total_hours=7.5",
                                  token=jwt_token)
        self.assertEqual((status, hours["total_hours"], hours["offset_hours"]), (200, 7.5, 7.5))
        r = self.http("PATCH", f"/api/v1/maintenance/printers/{printer['id']}/hours", token=jwt_token)
        self.assertEqual(r[0], 422)
        r = self.http("DELETE", f"/api/v1/maintenance/items/{assigned['id']}", token=jwt_token)
        self.assertEqual((r[0], r[1]), (200, {"status": "removed"}))
        r = self.http("DELETE", f"/api/v1/maintenance/types/{custom['id']}", token=jwt_token)
        self.assertEqual((r[0], r[1]), (200, {"status": "deleted"}))
        r = self.http("POST", "/api/v1/maintenance/types/restore-defaults", token=jwt_token)
        self.assertEqual((r[0], r[1]), (200, {"restored": 0}))
        entry_id = page["items"][0]["id"]
        r = self.http("DELETE", f"/api/v1/maintenance/log/{entry_id}", token=jwt_token)
        self.assertEqual((r[0], r[1]), (200, {"status": "deleted", "id": entry_id}))
        r = self.http("DELETE", "/api/v1/maintenance/log?older_than_days=0", token=jwt_token)
        self.assertEqual(r[0], 422)
        r = self.http("DELETE", "/api/v1/maintenance/log?older_than_days=30", token=jwt_token)
        self.assertEqual((r[0], r[1]), (200, {"deleted": 0}))
        r = self.http("DELETE", f"/api/v1/maintenance/printers/{printer['id']}/log?older_than_days=30", token=jwt_token)
        self.assertEqual((r[0], r[1]), (200, {"deleted": 0}))
        self.assertEqual(self.http("GET", "/api/v1/maintenance/types")[0], 401)
        self.assertEqual(self.http("GET", "/api/v1/maintenance/types", token="bearer nope")[0], 401)
        self.assertEqual(self.http("GET", "/api/v1/maintenance/nope", token=jwt_token)[0], 404)

    def raw_get(self, path: str, token: str | None = None):
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", method="GET")
        if token:
            req.add_header("Authorization", "Bearer " + token)
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                return resp.status, resp.headers, resp.read()
        except urllib.error.HTTPError as exc:
            try:
                return exc.code, exc.headers, exc.read()
            finally:
                exc.close()

    def test_csv_exports(self) -> None:
        self.setup_auth()
        jwt_token = self.login()
        status, printer = self.http("POST", "/api/v1/printers", {
            "name": "X1C", "serial_number": "SER0001", "ip_address": "192.168.88.101", "access_code": "123"},
            jwt_token)
        self.assertEqual(status, 200, printer)
        _, ov = self.http("GET", f"/api/v1/maintenance/printers/{printer['id']}", token=jwt_token)
        item_id = ov["maintenance_items"][0]["id"]
        self.assertEqual(self.http("POST", f"/api/v1/maintenance/items/{item_id}/perform",
                                   {"notes": "=SUM(A1)"}, token=jwt_token)[0], 200)
        self.assertEqual(self.http("POST", f"/api/v1/maintenance/items/{item_id}/perform",
                                   {"notes": "Cleaned, greased"}, token=jwt_token)[0], 200)

        status, headers, body = self.raw_get(f"/api/v1/maintenance/printers/{printer['id']}/log/export", jwt_token)
        self.assertEqual(status, 200)
        self.assertEqual(headers.get("Content-Type"), "text/csv; charset=utf-8")
        disp = headers.get("Content-Disposition")
        self.assertRegex(disp, r'^attachment; filename="maintenance_log_X1C_\d{8}_\d{6}\.csv"; filename\*=UTF-8\'\'maintenance_log_X1C_\d{8}_\d{6}\.csv$')
        self.assertTrue(body.startswith(b"\xef\xbb\xbf"))
        text = body.decode("utf-8-sig")
        lines = text.split("\r\n")
        self.assertEqual(lines[0], "Performed at (UTC),Printer,Task,Performed by,Print hours,Comment")
        self.assertIn('"Cleaned, greased"', text)
        self.assertIn("'=SUM(A1)", text)  # formula-like text is kept as text
        self.assertTrue(lines[1].startswith("20"))
        self.assertIn("Z,X1C,Clean Carbon Rods,admin,0.0,", lines[1])
        self.assertEqual(len([line for line in lines if line]), 3)  # header + 2 resets

        status, headers, body = self.raw_get("/api/v1/maintenance/log/export", jwt_token)
        self.assertEqual(status, 200)
        self.assertIn('filename="maintenance_log_all_', headers.get("Content-Disposition"))
        self.assertIn(b"X1C,Clean Carbon Rods,admin,0.0,", body)
        self.assertEqual(self.raw_get("/api/v1/maintenance/log/export")[0], 401)
        self.assertEqual(self.raw_get("/api/v1/maintenance/printers/999/log/export", jwt_token)[0], 404)
        # Delete one log entry, export shrinks; deleting older-than also removes linked history.
        _, page = self.http("GET", f"/api/v1/maintenance/printers/{printer['id']}/log", token=jwt_token)
        self.assertEqual(self.http("DELETE", f"/api/v1/maintenance/log/{page['items'][0]['id']}", token=jwt_token)[0], 200)
        status, _, body = self.raw_get(f"/api/v1/maintenance/printers/{printer['id']}/log/export", jwt_token)
        self.assertEqual(status, 200)
        self.assertEqual(len([line for line in body.decode("utf-8-sig").split("\r\n") if line]), 2)


def clean_plate_id(ov: dict) -> int:
    return next(i["maintenance_type_id"] for i in ov["maintenance_items"]
                if i["maintenance_type_name"] == "Clean Build Plate")


if __name__ == "__main__":
    unittest.main()
