"""Tests for Phase-2c external sidebar links (CRUD + reorder) in the simulator."""
from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


class ExternalLinksTestCase(unittest.TestCase):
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

    def test_crud_reorder_and_validation(self) -> None:
        self.assertEqual(sim.external_links_list(), (200, []))
        status, first = sim.external_links_create({"name": "Orders", "url": "https://orders.example.test/app"})
        self.assertEqual(status, 200, first)
        self.assertEqual((first["name"], first["url"], first["icon"], first["open_in_new_tab"],
                          first["custom_icon"], first["sort_order"], first["badge_count"]),
                         ("Orders", "https://orders.example.test/app", "link", False, None, 0, None))
        self.assertIn("T", first["created_at"])
        status, second = sim.external_links_create({
            "name": "Wiki", "url": "http://wiki.local/", "icon": "book", "open_in_new_tab": True})
        self.assertEqual((status, second["icon"], second["open_in_new_tab"], second["sort_order"]),
                         (200, "book", True, 1))
        for bad in (None, {}, {"name": "X"}, {"url": "https://x"}, {"name": "", "url": "https://x"},
                    {"name": "X" * 51, "url": "https://x"}, {"name": "X", "url": "ftp://x"},
                    {"name": "X", "url": "javascript:alert(1)"}, {"name": "X", "url": "https://x", "icon": "i" * 51},
                    {"name": "X", "url": "https://x", "icon": 5},
                    {"name": "X", "url": "https://x", "open_in_new_tab": "yes"}):
            self.assertEqual(sim.external_links_create(bad)[0], 422, bad)

        self.assertEqual([l["name"] for l in sim.external_links_list()[1]], ["Orders", "Wiki"])
        self.assertEqual(sim.external_links_get(second["id"]), (200, second))
        self.assertEqual(sim.external_links_get(999), (404, {"detail": "External link not found"}))
        status, updated = sim.external_links_update(second["id"], {
            "name": "Team Wiki", "url": "https://wiki.example.test", "icon": "", "open_in_new_tab": False,
            "sort_order": 99})
        self.assertEqual(status, 200, updated)
        self.assertEqual((updated["name"], updated["url"], updated["icon"], updated["open_in_new_tab"],
                          updated["sort_order"], updated["badge_count"]),
                         ("Team Wiki", "https://wiki.example.test", "", False, 1, None))
        # Null values are ignored for non-nullable columns.
        self.assertEqual(sim.external_links_update(second["id"], {
            "name": None, "url": None, "icon": None, "open_in_new_tab": None})[1]["name"], "Team Wiki")
        for bad in (None, {"name": ""}, {"url": "ftp://x"}, {"icon": "i" * 51}, {"open_in_new_tab": 1}):
            self.assertEqual(sim.external_links_update(second["id"], bad)[0], 422, bad)
        self.assertEqual(sim.external_links_update(999, {"name": "x"})[0], 404)

        status, reordered = sim.external_links_reorder({"ids": [second["id"], 999, first["id"]]})
        self.assertEqual(status, 200)
        self.assertEqual([(l["id"], l["sort_order"]) for l in reordered],
                         [(second["id"], 0), (first["id"], 2)])
        self.assertEqual([l["name"] for l in sim.external_links_list()[1]], ["Team Wiki", "Orders"])
        for bad in (None, {}, {"ids": "1"}, {"ids": [1, "2"]}):
            self.assertEqual(sim.external_links_reorder(bad)[0], 422, bad)

        self.assertEqual(sim.external_links_delete(first["id"]), (200, {"message": "External link 'Orders' deleted"}))
        self.assertEqual(sim.external_links_delete(first["id"]), (404, {"detail": "External link not found"}))

    def test_permissions(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        status, login, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(status, 200, login)
        admin_jwt = login["access_token"]
        caller = sim.authorize(f"Bearer {admin_jwt}", None, ("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "sidebar", "can_read_status": True})
        self.assertEqual(status, 201, key)
        self.assertTrue(sim.authorize(None, key["key"], ("external_links:read",))["allowed"])
        for perm in ("external_links:create", "external_links:update", "external_links:delete"):
            res = sim.authorize(None, key["key"], (perm,))
            self.assertEqual(res["status"], 403, perm)
        status, group = sim.groups_create({"name": "No Links", "permissions": ["printers:read"]})
        self.assertEqual(status, 201, group)
        status, _ = sim.users_create({"username": "limited", "password": USER_PASSWORD, "role": "user",
                                      "group_ids": [group["id"]]})
        self.assertEqual(status, 201)
        status, login, _ = sim.auth_login({"username": "limited", "password": USER_PASSWORD}, "192.168.88.51")
        self.assertEqual(status, 200, login)
        res = sim.authorize(f"Bearer {login['access_token']}", None, ("external_links:read",))
        self.assertEqual((res["status"], res["detail"]), (403, "Missing required permissions: external_links:read"))


if __name__ == "__main__":
    unittest.main()
