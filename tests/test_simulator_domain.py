"""Tests for the Phase-2 simulator domain core (tools/simulate_p4.py).

Pins the contract shared with components/bam_domain/bam_domain.cpp and the
HTTP layer: printers, inventory locations, spool inventory (subset of the
upstream models/routes) and their permission gates.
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


class DomainTestCase(unittest.TestCase):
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

    def login_admin(self) -> str:
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        status, body, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def auth(self, token: str | None = None, api_key: str | None = None, perms: tuple[str, ...] = (),
             admin: bool = False) -> dict:
        return sim.authorize(f"Bearer {token}" if token else None, api_key, perms, require_admin=admin)

    def make_printer(self, **overrides) -> dict:
        payload = {"name": "X1C", "serial_number": "01P00A000000001", "ip_address": "192.168.88.101",
                   "access_code": "12345678"}
        payload.update(overrides)
        status, body = sim.printers_create(payload)
        self.assertEqual(status, 200, body)
        return body


class PrinterTests(DomainTestCase):
    def test_create_list_get_patch_delete(self) -> None:
        self.login_admin()
        created = self.make_printer(model="X1C", location="Lab A", auto_archive=False, plate_capacity=4)
        self.assertEqual(created["name"], "X1C")
        self.assertEqual(created["serial_number"], "01P00A000000001")
        self.assertEqual(created["access_code"], "12345678")  # writers/creators see the secret
        self.assertEqual(created["model"], "X1C")
        self.assertEqual(created["location"], "Lab A")
        self.assertFalse(created["auto_archive"])
        self.assertTrue(created["is_active"])
        self.assertEqual(created["nozzle_count"], 1)
        self.assertTrue(created["supports_nozzle_flow_type"])
        self.assertEqual(created["print_hours_offset"], 0.0)
        self.assertIsNone(created["wear_cost_per_hour"])
        self.assertIsNone(created["dispatch_priority"])
        self.assertIsNone(created["require_plate_clear"])
        self.assertIsNone(created["wled_config"])
        self.assertIsNone(created["plate_detection_roi"])
        self.assertEqual(created["plate_capacity"], 4)
        self.assertIsNone(created["plates_remaining"])
        self.assertTrue(created["plate_changer_show_count"])
        self.assertIn("T", created["created_at"])
        pid = created["id"]

        status, listed = sim.printers_list(include_secrets=True)
        self.assertEqual(status, 200)
        self.assertEqual([p["name"] for p in listed], ["X1C"])
        self.assertEqual(listed[0]["access_code"], "12345678")
        status, hidden = sim.printers_list(include_secrets=False)
        self.assertNotIn("access_code", hidden[0])
        self.assertEqual(sim.printers_get(pid, include_secrets=False)[1].get("access_code"), None)
        self.assertEqual(sim.printers_get(999, True), (404, {"detail": "Printer not found"}))

        # Second printer sorts before X1C by name.
        self.make_printer(name="A1 mini", serial_number="0309BA000000002", ip_address="printer.local")
        self.assertEqual([p["name"] for p in sim.printers_list(True)[1]], ["A1 mini", "X1C"])

        status, updated = sim.printers_update(pid, {
            "name": "X1C 2", "model": "X1 Carbon", "is_active": False, "wear_cost_per_hour": 0.35,
            "dispatch_priority": 5, "require_plate_clear": True,
        })
        self.assertEqual(status, 200, updated)
        self.assertEqual(updated["name"], "X1C 2")
        self.assertEqual(updated["model"], "X1 Carbon")
        self.assertFalse(updated["is_active"])
        self.assertEqual(updated["wear_cost_per_hour"], 0.35)
        self.assertEqual(updated["dispatch_priority"], 5)
        self.assertTrue(updated["require_plate_clear"])
        # Turning on the plate changer starts full when no remaining count was supplied.
        status, updated = sim.printers_update(pid, {"plate_capacity": 6})
        self.assertEqual((status, updated["plates_remaining"]), (200, 6))
        status, updated = sim.printers_update(pid, {"plates_remaining": 5})
        self.assertEqual((status, updated["plates_remaining"]), (200, 5))
        status, body = sim.printers_update(pid, {"plates_remaining": 7})
        self.assertEqual((status, body["detail"]), (400, "plates_remaining cannot exceed plate_capacity"))
        self.assertEqual(sim.printers_update(999, {"name": "x"})[0], 404)

        status, body = sim.printers_delete(pid)
        self.assertEqual((status, body), (200, {"message": "Printer deleted successfully"}))
        self.assertEqual(sim.printers_get(pid, True)[0], 404)
        self.assertEqual(sim.printers_delete(pid)[0], 404)

    def test_create_validation_and_duplicates(self) -> None:
        self.login_admin()
        self.make_printer()
        status, body = sim.printers_create({"name": "Dup", "serial_number": "01P00A000000001",
                                            "ip_address": "192.168.88.102", "access_code": "12345678"})
        self.assertEqual((status, body["detail"]), (400, "Printer with this serial number already exists"))
        base = {"name": "P", "serial_number": "S", "ip_address": "10.0.0.2", "access_code": "1"}
        for patch in ({"name": ""}, {"access_code": ""}, {"ip_address": ""}, {"name": 5}, {"ip_address": "x" * 254}):
            payload = dict(base, **patch)
            self.assertEqual(sim.printers_create(payload)[0], 422, patch)
        self.assertEqual(sim.printers_create(None)[0], 422)
        self.assertEqual(sim.printers_create(dict(base, serial_number="S2", plate_capacity=0))[0], 422)
        self.assertEqual(sim.printers_create(dict(base, serial_number="S3", plate_capacity=2, plates_remaining=3))[0], 400)
        self.assertEqual(sim.printers_create(dict(base, serial_number="S4", auto_archive="yes"))[0], 422)
        self.assertEqual(sim.printers_create(dict(base, serial_number="S5", camera_rotation=1.5))[0], 422)

    def test_permissions(self) -> None:
        token = self.login_admin()
        res = self.auth(None, perms=("printers:read",))
        self.assertEqual(res["status"], 401)
        self.assertTrue(self.auth(token, perms=("printers:read",))["allowed"])
        self.assertTrue(self.auth(token, perms=("printers:create",))["allowed"])
        self.assertTrue(self.auth(token, perms=("printers:update",))["allowed"])
        self.assertTrue(self.auth(token, perms=("printers:delete",))["allowed"])
        # API key with can_read_status may read printers, not create them (unmapped admin op).
        caller = self.auth(token, perms=("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "watch", "can_read_status": True})
        self.assertEqual(status, 201)
        self.assertTrue(self.auth(None, key["key"], ("printers:read",))["allowed"])
        res = self.auth(None, key["key"], ("printers:create",))
        self.assertEqual((res["status"], res["detail"]), (403, "API keys cannot be used for administrative operations"))


class LocationTests(DomainTestCase):
    def test_crud(self) -> None:
        self.login_admin()
        status, lab = sim.locations_create({"name": "  Lab A  ", "identifier": "shelf-1"})
        self.assertEqual(status, 201, lab)
        self.assertEqual(lab["name"], "Lab A")
        self.assertEqual(lab["identifier"], "shelf-1")
        self.assertEqual(lab["spool_count"], 0)
        self.assertIn("T", lab["created_at"])
        for name in ("Drybox 2", "Drybox 10"):
            self.assertEqual(sim.locations_create({"name": name})[0], 201)
        status, body = sim.locations_create({"name": " drybox 2 "})
        self.assertEqual((status, body["detail"]), (409, "A location with this name already exists"))
        self.assertEqual(sim.locations_create({"name": "   "})[0], 422)
        self.assertEqual(sim.locations_create({"name": 5})[0], 422)
        self.assertEqual(sim.locations_create({"name": "X", "identifier": "i" * 101})[0], 422)

        status, listed = sim.locations_list()
        self.assertEqual(status, 200)
        self.assertEqual([loc["name"] for loc in listed], ["Drybox 10", "Drybox 2", "Lab A"])

        # Rename cascades to assigned spools.
        drybox10 = listed[0]["id"]
        drybox2 = listed[1]["id"]
        status, spool = sim.spools_create({"material": "PLA", "location_id": drybox10})
        self.assertEqual(status, 200, spool)
        self.assertEqual(spool["location_id"], drybox10)
        self.assertEqual(spool["storage_location"], "Drybox 10")
        status, renamed = sim.locations_update(drybox10, {"name": "Shelf 1", "identifier": "top"})
        self.assertEqual(status, 200, renamed)
        self.assertEqual((renamed["name"], renamed["identifier"], renamed["spool_count"]), ("Shelf 1", "top", 1))
        self.assertEqual(sim.spools_get(spool["id"])[1]["storage_location"], "Shelf 1")
        status, body = sim.locations_update(drybox2, {"name": "shelf 1"})
        self.assertEqual(status, 409)
        self.assertEqual(sim.locations_update(drybox2, {"name": "  "})[0], 422)
        self.assertEqual(sim.locations_update(999, {"name": "x"})[0], 404)

        # Deleting a location with assigned spools is refused (409).
        status, body = sim.locations_delete(drybox10)
        self.assertEqual((status, body["detail"]), (409, "Location has spools assigned and cannot be deleted"))
        # After the spool is removed, deletion succeeds.
        self.assertEqual(sim.spools_delete(spool["id"])[0], 200)
        self.assertEqual(sim.locations_delete(drybox10), (200, {"status": "deleted"}))
        self.assertEqual(sim.locations_delete(drybox10), (404, {"detail": "Location not found"}))


class SpoolTests(DomainTestCase):
    def test_create_defaults_and_full(self) -> None:
        self.login_admin()
        status, minimal = sim.spools_create({"material": "PLA"})
        self.assertEqual(status, 200, minimal)
        self.assertEqual(minimal["material"], "PLA")
        self.assertEqual(minimal["subtype"], "")
        self.assertEqual(minimal["rgba"], None)
        self.assertEqual(minimal["label_weight"], 1000)
        self.assertEqual(minimal["core_weight"], 250)
        self.assertEqual(minimal["weight_used"], 0)
        self.assertFalse(minimal["weight_locked"])
        self.assertEqual(minimal["storage_location"], "")
        self.assertIsNone(minimal["location_id"])
        self.assertEqual(minimal["k_profiles"], [])
        self.assertEqual(minimal["suppliers"], [])
        self.assertIn("T", minimal["created_at"])

        status, full = sim.spools_create({
            "material": "PETG", "subtype": "HF", "color_name": "Jade White", "rgba": "FFFFFFFF",
            "extra_colors": "#FF0000, 00ff00", "effect_type": "Silk", "brand": "Bambu Lab",
            "label_weight": 1000, "core_weight": 250, "weight_used": 120.5, "weight_used_baseline": 10,
            "slicer_filament": "GFA01", "slicer_filament_name": "Bambu PLA Basic", "nozzle_temp_min": 190,
            "nozzle_temp_max": 230, "note": "dry", "added_full": True, "category": "Solid",
            "low_stock_threshold_pct": 20, "material_number": " 15 ", "cost_per_kg": 24.99,
            "last_dried_at": "2026-12-20T10:00:00", "tag_uid": "TAG1", "tray_uuid": "TRAY1",
            "data_origin": "manual", "tag_type": "nfc",
        })
        self.assertEqual(status, 200, full)
        self.assertEqual(full["extra_colors"], "ff0000,00ff00")
        self.assertEqual(full["effect_type"], "silk")
        self.assertEqual(full["weight_used"], 120.5)
        self.assertTrue(full["weight_locked"])  # used weight entered on create is locked
        self.assertEqual(full["material_number"], "15")
        self.assertEqual(full["last_dried_at"], "2026-12-20T10:00:00")
        self.assertTrue(full["added_full"])
        self.assertEqual(full["cost_per_kg"], 24.99)
        self.assertEqual(full["nozzle_temp_min"], 190)
        self.assertEqual(full["slicer_filament"], "GFA01")

        # Explicit weight_locked=false wins over the auto-lock.
        status, unlocked = sim.spools_create({"material": "ABS", "weight_used": 5, "weight_locked": False})
        self.assertEqual(status, 200, unlocked)
        self.assertFalse(unlocked["weight_locked"])

    def test_validation(self) -> None:
        self.login_admin()
        for payload in (None, {}, {"material": ""}, {"material": "x" * 51}, {"material": 5}):
            self.assertEqual(sim.spools_create(payload)[0], 422, payload)
        for patch in ({"rgba": "XYZ"}, {"rgba": "FFFF"}, {"extra_colors": "zzzzzz"}, {"extra_colors": "aa,bb,cc,dd,ee,ff,11,22,33"},
                      {"effect_type": "glitter"}, {"weight_used": -1}, {"cost_per_kg": -1},
                      {"low_stock_threshold_pct": 0}, {"low_stock_threshold_pct": 100}, {"label_weight": 1.5},
                      {"added_full": "yes"}, {"last_dried_at": "soon"}):
            payload = {"material": "PLA", **patch}
            self.assertEqual(sim.spools_create(payload)[0], 422, patch)

    def test_location_resolution_get_patch_list_delete(self) -> None:
        token = self.login_admin()
        _, loc = sim.locations_create({"name": "Drybox 10"})
        _, spool = sim.spools_create({"material": "PLA", "brand": "B", "color_name": "Red", "location_id": loc["id"]})
        self.assertEqual(spool["location_id"], loc["id"])
        self.assertEqual(spool["storage_location"], "Drybox 10")
        # storage_location resolves by case-insensitive name.
        _, by_name = sim.spools_create({"material": "PLA", "brand": "A", "storage_location": "drybox 10"})
        self.assertEqual(by_name["location_id"], loc["id"])
        self.assertEqual(by_name["storage_location"], "Drybox 10")
        # Unknown free-text storage_location auto-creates a Location row (upstream
        # resolve_location_by_name(create=True), needed for WLED shelf locations).
        _, unknown = sim.spools_create({"material": "PLA", "storage_location": "Nowhere"})
        self.assertIsNotNone(unknown["location_id"])
        self.assertEqual(unknown["storage_location"], "Nowhere")
        self.assertIn("Nowhere", [loc["name"] for loc in sim.locations_list()[1]])
        status, body = sim.spools_create({"material": "PLA", "location_id": 9999})
        self.assertEqual((status, body["detail"]), (400, "Location 9999 not found"))
        self.assertEqual(sim.spools_create({"material": "PLA", "location_id": 0})[0], 422)
        self.assertEqual(sim.locations_list()[1][0]["spool_count"], 2)

        sid = spool["id"]
        status, updated = sim.spools_update(sid, {"brand": "NewBrand", "note": "hello", "weight_used": 42})
        self.assertEqual(status, 200, updated)
        self.assertEqual(updated["brand"], "NewBrand")
        self.assertEqual(updated["note"], "hello")
        self.assertEqual(updated["weight_used"], 42)
        self.assertTrue(updated["weight_locked"])  # auto-lock on weight_used edit
        status, updated = sim.spools_update(sid, {"last_dried_at": "2026-12-25T08:30:00"})
        self.assertEqual(status, 200)
        self.assertEqual(updated["last_dried_at"], "2026-12-25T08:30:00")
        self.assertIsNone(updated["last_dried_temp"])
        self.assertIsNone(updated["last_dried_hours"])
        # Move to another location, then clear it.
        status, updated = sim.spools_update(sid, {"storage_location": "drybox 10"})
        self.assertEqual((status, updated["location_id"], updated["storage_location"]), (200, loc["id"], "Drybox 10"))
        status, updated = sim.spools_update(sid, {"location_id": None})
        self.assertEqual((status, updated["location_id"], updated["storage_location"]), (200, None, ""))
        self.assertEqual(sim.spools_update(9999, {"brand": "x"})[0], 404)
        self.assertEqual(sim.spools_update(sid, {"weight_used": -5})[0], 422)
        self.assertEqual(sim.spools_update(sid, {"material": ""})[0], 422)

        # List order: material, brand, color_name (only PLA spools with brands A/B/"" exist here).
        status, listed = sim.spools_list()
        self.assertEqual(status, 200)
        self.assertEqual([s["brand"] for s in listed], ["", "A", "NewBrand"])
        self.assertEqual(sim.spools_get(sid)[0], 200)
        self.assertEqual(sim.spools_get(9999), (404, {"detail": "Spool not found"}))
        self.assertEqual(sim.spools_delete(sid), (200, {"status": "deleted"}))
        self.assertEqual(sim.spools_get(sid)[0], 404)
        self.assertEqual(sim.spools_delete(sid)[0], 404)

        # Archived spools are hidden unless include_archived=true; location counts ignore them.
        con = sim.db_connect()
        try:
            con.execute("UPDATE spool SET archived_at = CURRENT_TIMESTAMP WHERE id = ?", (by_name["id"],))
            con.commit()
        finally:
            con.close()
        self.assertNotIn(by_name["id"], [s["id"] for s in sim.spools_list(False)[1]])
        self.assertIn(by_name["id"], [s["id"] for s in sim.spools_list(True)[1]])
        self.assertEqual(sim.locations_list()[1][0]["spool_count"], 0)
        self.assertEqual(sim.locations_delete(loc["id"]), (200, {"status": "deleted"}))

    def test_permissions(self) -> None:
        token = self.login_admin()
        caller = self.auth(token, perms=("api_keys:create",))["caller"]
        status, reader = sim.api_keys_create(caller, {"name": "ro", "can_read_status": True, "can_manage_inventory": False})
        self.assertEqual(status, 201)
        self.assertTrue(self.auth(None, reader["key"], ("inventory:read",))["allowed"])
        res = self.auth(None, reader["key"], ("inventory:update",))
        self.assertEqual((res["status"], res["detail"]), (403, "API key does not have 'can_manage_inventory' permission"))
        status, writer = sim.api_keys_create(caller, {"name": "rw", "can_manage_inventory": True})
        self.assertEqual(status, 201)
        self.assertTrue(self.auth(None, writer["key"], ("inventory:update",))["allowed"])
        self.assertTrue(self.auth(None, writer["key"], ("inventory:read",))["allowed"])


if __name__ == "__main__":
    unittest.main()
