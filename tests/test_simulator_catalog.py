"""Tests for Phase-2b simulator features: filament catalog, spool lifecycle and
AMS slot assignments (tools/simulate_p4.py, components/bam_domain).
"""
from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"


class CatalogTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db")
        sim.init_db()
        sim._load_or_create_jwt_secret()

    def tearDown(self) -> None:
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    def admin_token(self) -> str:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        status, body, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def auth(self, token: str | None = None, api_key: str | None = None, perms: tuple[str, ...] = ()) -> dict:
        return sim.authorize(f"Bearer {token}" if token else None, api_key, perms)

    def new_printer(self, name: str = "X1C", serial: str = "SER0001", model: str | None = "X1 Carbon") -> dict:
        status, body = sim.printers_create({"name": name, "serial_number": serial, "ip_address": "192.168.88.101",
                                            "access_code": "12345678", "model": model})
        self.assertEqual(status, 200, body)
        return body

    def new_spool(self, material: str = "PLA", **extra) -> dict:
        payload = {"material": material}
        payload.update(extra)
        status, body = sim.spools_create(payload)
        self.assertEqual(status, 200, body)
        return body


class FilamentTests(CatalogTestCase):
    def test_seed_defaults_idempotent_and_list_order(self) -> None:
        status, body = sim.filaments_seed_defaults()
        self.assertEqual((status, body), (200, {"created": 9, "message": "Created 9 default filaments"}))
        status, body = sim.filaments_seed_defaults()
        self.assertEqual((status, body), (200, {"created": 0, "message": "Created 0 default filaments"}))
        status, items = sim.filaments_list()
        self.assertEqual(status, 200)
        self.assertEqual(len(items), 9)
        self.assertEqual([(f["type"], f["name"]) for f in items], [
            ("ABS", "Bambu ABS"), ("ABS", "Generic ABS"), ("ASA", "Generic ASA"),
            ("PETG", "Bambu PETG Basic"), ("PETG", "Generic PETG"),
            ("PLA", "Bambu PLA Basic"), ("PLA", "Bambu PLA Matte"), ("PLA", "Generic PLA"),
            ("TPU", "Generic TPU"),
        ])
        first = items[0]
        self.assertEqual(first["brand"], "Bambu Lab")
        self.assertEqual(first["color"], None)
        self.assertEqual(first["color_hex"], None)
        self.assertEqual(first["cost_per_kg"], 30.0)
        self.assertEqual(first["spool_weight_g"], 1000.0)
        self.assertEqual(first["currency"], "USD")
        self.assertEqual(first["density"], 1.04)
        self.assertEqual(first["print_temp_min"], 260)
        self.assertEqual(first["print_temp_max"], 280)
        self.assertEqual(first["bed_temp_min"], 90)
        self.assertEqual(first["bed_temp_max"], 100)
        self.assertIn("id", first)
        self.assertIn("T", first["created_at"])
        generic_pla = next(f for f in items if f["name"] == "Generic PLA")
        self.assertIsNone(generic_pla["brand"])
        self.assertEqual(generic_pla["cost_per_kg"], 20.0)

    def test_create_get_patch_delete_and_validation(self) -> None:
        status, minimal = sim.filaments_create({"name": "Prusa PLA", "type": "PLA"})
        self.assertEqual(status, 200, minimal)
        self.assertEqual(minimal["brand"], None)
        self.assertEqual(minimal["color"], None)
        self.assertEqual(minimal["color_hex"], None)
        self.assertEqual(minimal["cost_per_kg"], 25.0)
        self.assertEqual(minimal["spool_weight_g"], 1000.0)
        self.assertEqual(minimal["currency"], "USD")
        self.assertIsNone(minimal["density"])
        self.assertIsNone(minimal["print_temp_min"])

        status, full = sim.filaments_create({
            "name": "Prusament PETG", "type": "PETG", "brand": "Prusa", "color": "Orange", "color_hex": "#FF6600",
            "cost_per_kg": 29.99, "spool_weight_g": 750, "currency": "EUR", "density": 1.27,
            "print_temp_min": 240, "print_temp_max": 260, "bed_temp_min": 80, "bed_temp_max": 90,
        })
        self.assertEqual(status, 200, full)
        self.assertEqual((full["brand"], full["color"], full["color_hex"]), ("Prusa", "Orange", "#FF6600"))
        self.assertEqual((full["cost_per_kg"], full["spool_weight_g"], full["currency"]), (29.99, 750.0, "EUR"))
        self.assertEqual((full["print_temp_min"], full["print_temp_max"], full["bed_temp_min"], full["bed_temp_max"]),
                         (240, 260, 80, 90))
        fid = full["id"]
        self.assertEqual(sim.filaments_get(fid), (200, full))
        self.assertEqual(sim.filaments_get(999), (404, {"detail": "Filament not found"}))

        for bad in (None, {}, {"name": "X"}, {"type": "PLA"}, {"name": "", "type": "PLA"}, {"name": "X", "type": ""},
                    {"name": "X", "type": "PLA", "color_hex": "FF6600"}, {"name": "X", "type": "PLA", "color_hex": "#FF66000"},
                    {"name": "X", "type": "PLA", "color_hex": "#GGGGGG"}, {"name": "X", "type": "PLA", "cost_per_kg": "25"},
                    {"name": "X", "type": "PLA", "currency": ""}, {"name": "X", "type": "PLA", "density": "1.2"},
                    {"name": "X", "type": "PLA", "print_temp_min": "190"}, {"name": "X" * 101, "type": "PLA"}):
            self.assertEqual(sim.filaments_create(bad)[0], 422, bad)

        # Patch: updates, nullable clearing, null ignored for required/defaulted columns.
        status, updated = sim.filaments_update(fid, {
            "name": "Prusament PETG v2", "brand": None, "color_hex": None, "density": None,
            "print_temp_min": None, "cost_per_kg": 31.5, "bed_temp_max": 95, "color": "Red",
        })
        self.assertEqual(status, 200, updated)
        self.assertEqual(updated["name"], "Prusament PETG v2")
        self.assertIsNone(updated["brand"])
        self.assertIsNone(updated["color_hex"])
        self.assertIsNone(updated["density"])
        self.assertIsNone(updated["print_temp_min"])
        self.assertEqual(updated["bed_temp_max"], 95)
        self.assertEqual(updated["color"], "Red")
        self.assertEqual(updated["cost_per_kg"], 31.5)
        self.assertEqual(updated["currency"], "EUR")  # null/absent ignored
        self.assertEqual(updated["spool_weight_g"], 750.0)
        self.assertEqual(updated["print_temp_max"], 260)
        status, unchanged = sim.filaments_update(fid, {})
        self.assertEqual((status, unchanged["name"], unchanged["cost_per_kg"]), (200, "Prusament PETG v2", 31.5))
        self.assertEqual(sim.filaments_update(fid, {"color_hex": "bad"})[0], 422)
        self.assertEqual(sim.filaments_update(fid, {"name": ""})[0], 422)
        self.assertEqual(sim.filaments_update(fid, {"currency": ""})[0], 422)
        self.assertEqual(sim.filaments_update(999, {"name": "x"})[0], 404)

        self.assertEqual(sim.filaments_delete(fid), (200, {"status": "deleted"}))
        self.assertEqual(sim.filaments_get(fid)[0], 404)
        self.assertEqual(sim.filaments_delete(fid)[0], 404)

    def test_by_type_and_calculate_cost(self) -> None:
        sim.filaments_seed_defaults()
        sim.filaments_create({"name": "CF Blend", "type": "PLA-CF"})
        status, pla = sim.filaments_by_type("pla")
        self.assertEqual(status, 200)
        self.assertEqual([f["name"] for f in pla], ["Bambu PLA Basic", "Bambu PLA Matte", "CF Blend", "Generic PLA"])
        status, cf = sim.filaments_by_type("CF")
        self.assertEqual([f["name"] for f in cf], ["CF Blend"])
        self.assertEqual(sim.filaments_by_type("NOPE")[1], [])

        status, fil = sim.filaments_create({"name": "Cost Test", "type": "PLA", "cost_per_kg": 24.5})
        fid = fil["id"]
        self.assertEqual(sim.filaments_calculate_cost(fid, 0)[1]["cost"], 0.0)
        status, calc = sim.filaments_calculate_cost(fid, 1000)
        self.assertEqual((status, calc), (200, {
            "filament_id": fid, "filament_name": "Cost Test", "weight_grams": 1000.0, "cost": 24.5, "currency": "USD"}))
        status, calc = sim.filaments_calculate_cost(fid, 333.3)
        self.assertEqual(calc["cost"], round((333.3 / 1000.0) * 24.5 + 0.0, 2))
        self.assertEqual(sim.filaments_calculate_cost(999, 100)[0], 404)
        self.assertEqual(sim.filaments_calculate_cost(fid, float("inf"))[0], 422)

    def test_permissions(self) -> None:
        token = self.admin_token()
        self.assertTrue(self.auth(token, perms=("filaments:read",))["allowed"])
        self.assertTrue(self.auth(token, perms=("filaments:create",))["allowed"])
        caller = self.auth(token, perms=("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "ro", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertTrue(self.auth(None, key["key"], ("filaments:read",))["allowed"])
        res = self.auth(None, key["key"], ("filaments:create",))
        self.assertEqual((res["status"], res["detail"]), (403, "API keys cannot be used for administrative operations"))


class SpoolLifecycleTests(CatalogTestCase):
    def test_archive_restore_reset_consumed(self) -> None:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        spool = self.new_spool("PLA", weight_used=120.0, label_weight=1000)
        sid = spool["id"]
        self.assertEqual((spool["weight_used"], spool["weight_used_baseline"]), (120.0, 0.0))

        status, reset = sim.spools_reset_consumed(sid)
        self.assertEqual(status, 200)
        self.assertEqual((reset["weight_used"], reset["weight_used_baseline"]), (120.0, 120.0))
        self.assertTrue(reset["weight_locked"])

        printer = self.new_printer()
        status, assignment = sim.assignments_create(1, {"spool_id": sid, "printer_id": printer["id"], "ams_id": 0, "tray_id": 0})
        self.assertEqual(status, 200, assignment)
        self.assertEqual(len(sim.assignments_list()[1]), 1)

        status, archived = sim.spools_archive(sid)
        self.assertEqual(status, 200)
        self.assertIsNotNone(archived["archived_at"])
        self.assertIn("T", archived["archived_at"])
        # Archiving releases the AMS slot and hides the spool from the default list.
        self.assertEqual(sim.assignments_list()[1], [])
        self.assertNotIn(sid, [s["id"] for s in sim.spools_list(False)[1]])
        self.assertIn(sid, [s["id"] for s in sim.spools_list(True)[1]])
        self.assertEqual(sim.spools_get(sid)[1]["archived_at"], archived["archived_at"])

        status, restored = sim.spools_restore(sid)
        self.assertEqual(status, 200)
        self.assertIsNone(restored["archived_at"])
        self.assertIn(sid, [s["id"] for s in sim.spools_list(False)[1]])

        self.assertEqual(sim.spools_archive(9999), (404, {"detail": "Spool not found"}))
        self.assertEqual(sim.spools_restore(9999)[0], 404)
        self.assertEqual(sim.spools_reset_consumed(9999)[0], 404)

    def test_deleting_spool_removes_assignments(self) -> None:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        printer = self.new_printer()
        spool = self.new_spool()
        self.assertEqual(sim.assignments_create(0, {"spool_id": spool["id"], "printer_id": printer["id"],
                                                    "ams_id": 0, "tray_id": 0})[0], 200)
        self.assertEqual(sim.spools_delete(spool["id"])[0], 200)
        self.assertEqual(sim.assignments_list()[1], [])


class AssignmentTests(CatalogTestCase):
    def test_assign_upsert_move_list_delete(self) -> None:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        p1 = self.new_printer("X1C", "SER0001", "X1 Carbon")
        p2 = self.new_printer("A1", "SER0002", None)
        s1 = self.new_spool("PLA", color_name="Red")
        s2 = self.new_spool("PETG", color_name="Black")

        status, a1 = sim.assignments_create(1, {"spool_id": s1["id"], "printer_id": p1["id"], "ams_id": 0, "tray_id": 0})
        self.assertEqual(status, 200, a1)
        self.assertEqual(a1["spool_id"], s1["id"])
        self.assertEqual(a1["printer_id"], p1["id"])
        self.assertEqual(a1["printer_name"], "X1C")
        self.assertEqual((a1["ams_id"], a1["tray_id"]), (0, 0))
        self.assertIsNone(a1["fingerprint_color"])
        self.assertIsNone(a1["fingerprint_type"])
        self.assertEqual(a1["spool"]["material"], "PLA")
        self.assertEqual(a1["spool"]["color_name"], "Red")
        self.assertFalse(a1["configured"])
        self.assertFalse(a1["pending_config"])
        self.assertTrue(a1["printer_offline"])
        self.assertIsNone(a1["ams_label"])
        self.assertEqual(a1["printer_model"], "X1 Carbon")
        self.assertIn("T", a1["created_at"])
        first_id = a1["id"]

        status, listed = sim.assignments_list()
        self.assertEqual(status, 200)
        self.assertEqual(len(listed), 1)
        self.assertEqual(listed[0]["id"], first_id)
        self.assertEqual([a["id"] for a in sim.assignments_list(p1["id"])[1]], [first_id])
        self.assertEqual(sim.assignments_list(p2["id"])[1], [])

        # Assigning another spool to the same slot replaces the occupant (upsert).
        status, replaced = sim.assignments_create(1, {"spool_id": s2["id"], "printer_id": p1["id"], "ams_id": 0, "tray_id": 0})
        self.assertEqual((status, replaced["spool_id"], replaced["id"]), (200, s2["id"], first_id))
        self.assertEqual(len(sim.assignments_list()[1]), 1)

        # A spool can live in several slots without move=true.
        self.assertEqual(sim.assignments_create(1, {"spool_id": s1["id"], "printer_id": p1["id"], "ams_id": 0, "tray_id": 1})[0], 200)
        self.assertEqual(sim.assignments_create(1, {"spool_id": s1["id"], "printer_id": p2["id"], "ams_id": 0, "tray_id": 0})[0], 200)
        self.assertEqual(len(sim.assignments_list()[1]), 3)

        # move=true takes the spool out of every other slot.
        status, moved = sim.assignments_create(1, {"spool_id": s1["id"], "printer_id": p2["id"], "ams_id": 1, "tray_id": 2, "move": True})
        self.assertEqual(status, 200, moved)
        self.assertEqual((moved["printer_id"], moved["ams_id"], moved["tray_id"]), (p2["id"], 1, 2))
        remaining = sim.assignments_list()[1]
        self.assertEqual(len(remaining), 2)
        pairs = {(a["printer_id"], a["ams_id"], a["tray_id"], a["spool_id"]) for a in remaining}
        self.assertEqual(pairs, {
            (p1["id"], 0, 0, s2["id"]),
            (p2["id"], 1, 2, s1["id"]),
        })
        self.assertIsNone(moved["printer_model"])  # A1 has no model

        # Validation / not-found paths.
        self.assertEqual(sim.assignments_create(0, {"spool_id": s1["id"], "printer_id": 999,
                                                     "ams_id": 0, "tray_id": 0}), (404, {"detail": "Printer not found"}))
        self.assertEqual(sim.assignments_create(0, {"spool_id": 999, "printer_id": p1["id"],
                                                     "ams_id": 0, "tray_id": 0}), (404, {"detail": "Spool not found"}))
        for bad in (None, {}, {"spool_id": s1["id"], "printer_id": p1["id"], "ams_id": 0},
                    {"spool_id": 0, "printer_id": p1["id"], "ams_id": 0, "tray_id": 0},
                    {"spool_id": s1["id"], "printer_id": -1, "ams_id": 0, "tray_id": 0},
                    {"spool_id": s1["id"], "printer_id": p1["id"], "ams_id": "0", "tray_id": 0},
                    {"spool_id": s1["id"], "printer_id": p1["id"], "ams_id": 0, "tray_id": 0, "move": "yes"}):
            self.assertEqual(sim.assignments_create(0, bad)[0], 422, bad)

        # Unassign + not found + deleting a printer removes its assignments.
        self.assertEqual(sim.assignments_delete(p2["id"], 1, 2), (200, {"status": "deleted"}))
        self.assertEqual(sim.assignments_delete(p2["id"], 1, 2), (404, {"detail": "Assignment not found"}))
        self.assertEqual(sim.assignments_delete(p1["id"], 9, 9), (404, {"detail": "Assignment not found"}))
        self.assertEqual(len(sim.assignments_list()[1]), 1)
        self.assertEqual(sim.printers_delete(p1["id"])[0], 200)
        self.assertEqual(sim.assignments_list()[1], [])

    def test_archive_spool_cannot_be_assigned(self) -> None:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        printer = self.new_printer()
        spool = self.new_spool()
        self.assertEqual(sim.spools_archive(spool["id"])[0], 200)
        status, body = sim.assignments_create(0, {"spool_id": spool["id"], "printer_id": printer["id"], "ams_id": 0, "tray_id": 0})
        self.assertEqual((status, body["detail"]), (400, "Cannot assign an archived spool"))

    def test_permissions(self) -> None:
        token = self.admin_token()
        caller = self.auth(token, perms=("api_keys:create",))["caller"]
        status, reader = sim.api_keys_create(caller, {"name": "ro", "can_read_status": True, "can_manage_inventory": False})
        self.assertEqual(status, 201)
        self.assertTrue(self.auth(None, reader["key"], ("inventory:view_assignments",))["allowed"])
        res = self.auth(None, reader["key"], ("inventory:update",))
        self.assertEqual((res["status"], res["detail"]), (403, "API key does not have 'can_manage_inventory' permission"))
        status, writer = sim.api_keys_create(caller, {"name": "rw", "can_manage_inventory": True})
        self.assertEqual(status, 201)
        self.assertTrue(self.auth(None, writer["key"], ("inventory:update",))["allowed"])


class PrinterLocationTests(CatalogTestCase):
    def admin_caller(self) -> tuple[str, dict]:
        token = self.admin_token()
        res = self.auth(token, perms=("printers:update",))
        self.assertTrue(res["allowed"], res)
        return token, res["caller"]

    def mk_printer(self, name: str, serial: str, location=None) -> tuple[int, object]:
        payload = {"name": name, "serial_number": serial, "ip_address": "192.168.88.120", "access_code": "12345678"}
        if location is not None:
            payload["location"] = location
        return sim.printers_create(payload)

    def printer_loc(self, name: str):
        return next(p["location"] for p in sim.printers_list(True)[1] if p["name"] == name)

    def mk_user_with_perm(self, username: str = "tech", locations=()) -> tuple[dict, dict]:
        status, group = sim.groups_create({
            "name": username + "-group", "permissions": ["printers:read", "printers:update"],
            "locations": list(locations),
        })
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": username, "password": "TechPass123!", "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        status, body, _ = sim.auth_login({"username": username, "password": "TechPass123!"}, "192.168.88.60")
        self.assertEqual(status, 200, body)
        res = self.auth(body["access_token"], perms=("printers:update",))
        self.assertTrue(res["allowed"], res)
        return group, res["caller"]

    def test_union_natural_sort_and_create(self) -> None:
        self.admin_caller()
        self.assertEqual(self.mk_printer("P1", "SER0001", "  Drybox 10  ")[1]["location"], "Drybox 10")
        self.assertIsNone(self.mk_printer("P2", "SER0002", "   ")[1]["location"])
        self.assertEqual(self.mk_printer("P3", "SER0003", "drybox 2")[0], 200)
        self.assertEqual(self.mk_printer("P4", "SER0004", "Drybox 10")[1]["location"], "Drybox 10")
        self.assertEqual(self.mk_printer("P5", "SER0005", "x" * 101)[0], 422)
        status, _ = sim.printers_create({"name": "P6", "serial_number": "SER0006", "ip_address": "192.168.88.120",
                                         "access_code": "12345678", "location": 5})
        self.assertEqual(status, 422)

        status, items = sim.printer_locations_list()
        self.assertEqual(status, 200)
        self.assertEqual(items, [
            {"id": None, "name": "drybox 2", "icon": None, "color": None, "printer_count": 1},
            {"id": None, "name": "Drybox 10", "icon": None, "color": None, "printer_count": 2},
        ])

        # Creating a row for a typed location adopts it (and keeps its count).
        status, row = sim.printer_locations_create({"name": " Drybox 10 ", "icon": "home", "color": "#112233"})
        self.assertEqual(status, 201, row)
        self.assertEqual((row["name"], row["icon"], row["color"], row["printer_count"]),
                         ("Drybox 10", "home", "#112233", 2))
        self.assertIsInstance(row["id"], int)
        self.assertEqual(sim.printer_locations_create({"name": "Drybox 10"}),
                         (409, {"detail": "A location with this name already exists"}))
        self.assertEqual(sim.printer_locations_create({"name": "DRYBOX 10"})[0], 409)
        # An exact printer-held name is adopted too (only case variants conflict).
        status, adopted = sim.printer_locations_create({"name": "drybox 2"})
        self.assertEqual((status, adopted["name"], adopted["printer_count"]), (201, "drybox 2", 1))
        self.assertIsInstance(adopted["id"], int)
        status, empty = sim.printer_locations_create({"name": "New Shelf", "icon": "  ", "color": ""})
        self.assertEqual(status, 201, empty)
        self.assertEqual((empty["icon"], empty["color"], empty["printer_count"]), (None, None, 0))
        for bad in (None, {}, {"name": ""}, {"name": "   "}, {"name": "x" * 101}, {"name": 3},
                    {"name": "Bad", "icon": "Home"}, {"name": "Bad", "icon": "home_x"},
                    {"name": "Bad", "icon": "a" * 51}, {"name": "Bad", "icon": 5},
                    {"name": "Bad", "color": "112233"}, {"name": "Bad", "color": "#12345"},
                    {"name": "Bad", "color": "#GGGGGG"}, {"name": "Bad", "color": 7}):
            self.assertEqual(sim.printer_locations_create(bad)[0], 422, bad)

        items = sim.printer_locations_list()[1]
        self.assertEqual([i["name"] for i in items], ["drybox 2", "Drybox 10", "New Shelf"])
        self.assertIsInstance(items[0]["id"], int)

    def test_patch_style_rename_and_merge(self) -> None:
        self.admin_caller()
        self.mk_printer("P1", "SER0001", "Home")
        self.mk_printer("P2", "SER0002", "Garage")
        self.mk_printer("P3", "SER0003", "Office")
        # A printer-only location gets a row when styled; its printers stay put.
        status, styled = sim.printer_locations_update({}, {"name": " Home ", "icon": "house", "color": "#00ff00"})
        self.assertEqual(status, 200, styled)
        self.assertEqual((styled["name"], styled["icon"], styled["color"], styled["printer_count"]),
                         ("Home", "house", "#00ff00", 1))
        self.assertEqual(sim.printer_locations_update({}, {"name": "Missing"}),
                         (404, {"detail": "Location not found"}))
        for bad in (None, {}, {"name": None}, {"name": ""}, {"name": "   "}, {"name": 5},
                    {"name": "Home", "new_name": "   "}, {"name": "Home", "new_name": "y" * 101},
                    {"name": "Home", "new_name": 5}, {"name": "Home", "icon": "Bad Icon"},
                    {"name": "Home", "color": "#12345"}, {"name": "Home", "new_name": "x", "icon": []}):
            self.assertEqual(sim.printer_locations_update({}, bad)[0], 422, bad)

        # Rename moves printers and keeps counts.
        status, renamed = sim.printer_locations_update({}, {"name": "Home", "new_name": "  Lab 2  ",
                                                           "icon": "wrench", "color": "#AABBCC"})
        self.assertEqual(status, 200, renamed)
        self.assertEqual((renamed["name"], renamed["icon"], renamed["color"], renamed["printer_count"]),
                         ("Lab 2", "wrench", "#AABBCC", 1))
        self.assertEqual(self.printer_loc("P1"), "Lab 2")
        self.assertEqual(sim.printer_locations_update({}, {"name": "Home"})[0], 404)

        # Absent style keys keep their values; null/blank clears them.
        status, kept = sim.printer_locations_update({}, {"name": "Lab 2"})
        self.assertEqual((status, kept["icon"], kept["color"]), (200, "wrench", "#AABBCC"))
        status, cleared = sim.printer_locations_update({}, {"name": "Lab 2", "icon": None, "color": " "})
        self.assertEqual((status, cleared["icon"], cleared["color"]), (200, None, None))

        # Renaming a typed-only location creates a row under the new name.
        status, moved = sim.printer_locations_update({}, {"name": "Garage", "new_name": "Workshop 3"})
        self.assertEqual((status, moved["name"], moved["printer_count"]), (200, "Workshop 3", 1))
        self.assertIsInstance(moved["id"], int)
        self.assertEqual(self.printer_loc("P2"), "Workshop 3")

        # Case-variant conflicts (rows and printer-held names).
        self.assertEqual(sim.printer_locations_create({"name": "Lab 10"})[0], 201)
        self.assertEqual(sim.printer_locations_update({}, {"name": "Lab 2", "new_name": "Lab 10"})[0], 409)
        self.assertEqual(sim.printer_locations_update({}, {"name": "Lab 2", "new_name": "lab 10"})[0], 409)
        self.assertEqual(sim.printer_locations_update({}, {"name": "Workshop 3", "new_name": "office"})[0], 409)
        # Same name (or null new_name) is a no-op.
        status, same = sim.printer_locations_update({}, {"name": "Lab 2", "new_name": "Lab 2"})
        self.assertEqual((status, same["name"]), (200, "Lab 2"))
        status, same2 = sim.printer_locations_update({}, {"name": "Lab 2", "new_name": None})
        self.assertEqual((status, same2["name"]), (200, "Lab 2"))

    def test_delete_ungroups_printers_and_counts(self) -> None:
        self.admin_caller()
        self.mk_printer("P1", "SER0001", "A")
        self.mk_printer("P2", "SER0002", "A")
        self.mk_printer("P3", "SER0003", "B")
        self.assertEqual(sim.printer_locations_create({"name": "A", "icon": "home"})[0], 201)
        self.assertEqual(sim.printer_locations_create({"name": "Empty"})[0], 201)
        for bad in (None, {}, {"names": []}, {"names": "A"}, {"names": [""]}, {"names": ["  "]}, {"names": [5]},
                    {"names": ["A"] * 501}):
            self.assertEqual(sim.printer_locations_delete({}, bad)[0], 422, bad)
        status, res = sim.printer_locations_delete({}, {"names": [" A ", "Empty", "Missing", "A"]})
        self.assertEqual((status, res), (200, {"deleted": 2, "printers_ungrouped": 2}))
        self.assertIsNone(self.printer_loc("P1"))
        self.assertIsNone(self.printer_loc("P2"))
        self.assertEqual(self.printer_loc("P3"), "B")
        self.assertEqual(sim.printer_locations_list()[1], [
            {"id": None, "name": "B", "icon": None, "color": None, "printer_count": 1}])
        # Deleting a printer-only location ungroups its printers and counts it.
        self.assertEqual(sim.printer_locations_delete({}, {"names": ["B"]}),
                         (200, {"deleted": 1, "printers_ungrouped": 1}))
        self.assertEqual(sim.printer_locations_delete({}, {"names": ["B"]}),
                         (200, {"deleted": 0, "printers_ungrouped": 0}))
        self.assertEqual(sim.printer_locations_list()[1], [])

    def test_assign_moves_and_validates(self) -> None:
        self.admin_caller()
        p1 = self.mk_printer("P1", "SER0001", "Home")[1]
        p2 = self.mk_printer("P2", "SER0002")[1]
        p3 = self.mk_printer("P3", "SER0003", "Other")[1]
        status, res = sim.printer_locations_assign(
            {}, {"printer_ids": [p1["id"], p2["id"], p1["id"]], "location": "  Lab 1  "})
        self.assertEqual((status, res), (200, {"moved": 2}))
        self.assertEqual(self.printer_loc("P1"), "Lab 1")
        self.assertEqual(self.printer_loc("P2"), "Lab 1")
        self.assertEqual(self.printer_loc("P3"), "Other")
        self.assertEqual(sim.printer_locations_list()[1], [
            {"id": None, "name": "Lab 1", "icon": None, "color": None, "printer_count": 2},
            {"id": None, "name": "Other", "icon": None, "color": None, "printer_count": 1},
        ])
        # An exact printer-held name is never a conflict; case variants are.
        self.assertEqual(sim.printer_locations_create({"name": "Office"})[0], 201)
        self.assertEqual(sim.printer_locations_assign({}, {"printer_ids": [p1["id"]], "location": "office"})[0], 409)
        self.assertEqual(sim.printer_locations_assign({}, {"printer_ids": [p1["id"]], "location": "other"})[0], 409)
        self.assertEqual(sim.printer_locations_assign({}, {"printer_ids": [p3["id"], p3["id"]], "location": "Other"}),
                         (200, {"moved": 1}))
        # null / blank clears the location.
        self.assertEqual(sim.printer_locations_assign({}, {"printer_ids": [p1["id"]], "location": "  "}),
                         (200, {"moved": 1}))
        self.assertIsNone(self.printer_loc("P1"))
        self.assertEqual(sim.printer_locations_assign({}, {"printer_ids": [p2["id"]], "location": None}),
                         (200, {"moved": 1}))
        self.assertIsNone(self.printer_loc("P2"))
        # Missing ids are reported sorted and deduped; a failed request changes nothing.
        status, body = sim.printer_locations_assign({}, {"printer_ids": [999, p1["id"], 888], "location": "Lab 1"})
        self.assertEqual((status, body), (404, {"detail": "Printer not found: 888, 999"}))
        self.assertIsNone(self.printer_loc("P1"))
        for bad in (None, {}, {"printer_ids": []}, {"printer_ids": "1"}, {"printer_ids": [1, "2"]},
                    {"printer_ids": [True]}, {"printer_ids": list(range(1, 1002))},
                    {"printer_ids": [p3["id"]], "location": 7}, {"printer_ids": [p3["id"]], "location": "x" * 101}):
            self.assertEqual(sim.printer_locations_assign({}, bad)[0], 422, bad)

    def test_granted_locations_need_admin_and_follow_rename(self) -> None:
        _, admin = self.admin_caller()
        p1 = self.mk_printer("P1", "SER0001", "Lab A")[1]
        p2 = self.mk_printer("P2", "SER0002", "Lab B")[1]
        p3 = self.mk_printer("P3", "SER0003")[1]
        for name in ("Lab A", "Lab B"):
            self.assertEqual(sim.printer_locations_create({"name": name})[0], 201)
        group, tech = self.mk_user_with_perm(locations=["Lab A", "Lab Q"])
        self.assertEqual(group["locations"], ["Lab A", "Lab Q"])

        # Moving a printer out of a granted location, or into one, is admin-only.
        res = sim.printer_locations_assign(tech, {"printer_ids": [p1["id"]], "location": "Lab B"})
        self.assertEqual(res[0], 403)
        self.assertIn("groups " + group["name"] + " can access", res[1]["detail"])
        self.assertEqual(sim.printer_locations_assign(tech, {"printer_ids": [p3["id"]], "location": "Lab A"})[0], 403)
        self.assertIsNone(self.printer_loc("P3"))
        # Grant-free locations can be managed.
        self.assertEqual(sim.printer_locations_assign(tech, {"printer_ids": [p2["id"]], "location": "Lab C"})[0], 200)
        self.assertEqual(sim.printer_locations_assign(tech, {"printer_ids": [p2["id"]], "location": None})[0], 200)
        self.assertEqual(sim.printer_locations_delete(tech, {"names": ["Lab A"]})[0], 403)
        self.assertEqual(sim.printer_locations_delete(tech, {"names": ["Lab C"]}), (200, {"deleted": 0, "printers_ungrouped": 0}))
        # Renaming into a granted name is an access change (admin-only).
        self.assertEqual(sim.printer_locations_update(tech, {"name": "Lab A", "new_name": "Lab Q"})[0], 403)
        # Renaming a granted location carries the grant along.
        status, moved = sim.printer_locations_update(tech, {"name": "Lab A", "new_name": "Lab Z"})
        self.assertEqual((status, moved["name"], moved["printer_count"]), (200, "Lab Z", 1))
        self.assertEqual(sim.groups_get(group["id"])[1]["locations"], ["Lab Q", "Lab Z"])
        self.assertEqual(self.printer_loc("P1"), "Lab Z")
        # Admins may move across granted locations and rename into granted names.
        self.assertEqual(sim.printer_locations_assign(admin, {"printer_ids": [p1["id"]], "location": "Lab B"}),
                         (200, {"moved": 1}))
        status, merged = sim.printer_locations_update(admin, {"name": "Lab B", "new_name": "Lab Q"})
        self.assertEqual((status, merged["name"], merged["printer_count"]), (200, "Lab Q", 1))
        self.assertEqual(self.printer_loc("P1"), "Lab Q")
        self.assertEqual(sim.groups_get(group["id"])[1]["locations"], ["Lab Q", "Lab Z"])
        # Deleting a granted location (admin) also drops its grants.
        status, res = sim.printer_locations_delete(admin, {"names": ["Lab Z"]})
        self.assertEqual((status, res), (200, {"deleted": 1, "printers_ungrouped": 0}))
        self.assertEqual(sim.groups_get(group["id"])[1]["locations"], ["Lab Q"])


if __name__ == "__main__":
    unittest.main()
