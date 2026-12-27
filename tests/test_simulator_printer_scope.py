"""Tests for Phase-2c printer scopes (upstream #1727): group/API-key printer id
validation + persistence, per-request printer scope resolution (restricted
groups via printers + granted locations, API-key allowlist intersected with its
owner), scope enforcement on /api/v1/printers and /api/v1/printer-locations,
location access-change admin guard, printer secret visibility, and printer-id
cleanup on delete."""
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
from test_simulator_library import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
LOCATION_SCOPE_403 = "This location also holds printers you can't access, so only someone who can see them all may change it."


class PrinterScopeTestCase(unittest.TestCase):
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
        n = 0
        for name, location in (("Alpha", "Lab"), ("Bravo", "Lab"), ("Charlie", "Office"), ("Delta", None)):
            n += 1
            st, body = sim.printers_create({
                "name": name, "serial_number": f"00SC00000{n}", "ip_address": f"192.168.88.{100 + n}",
                "access_code": "12345678", "location": location,
            })
            self.assertEqual(st, 200, body)
            setattr(self, f"p{n}", body["id"])
        sim.auth_setup({"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.admin_token = self.login("admin", ADMIN_PASSWORD)
        self.admin_id = int(sim.users_list()[1][0]["id"])

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object | None = None,
            headers: dict[str, str] | None = None, token: str | None = None,
            api_key: str | None = None):
        hdrs = dict(headers or {})
        raw = None
        if payload is not None:
            raw = json.dumps(payload).encode("utf-8")
            hdrs.setdefault("Content-Type", "application/json")
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        if api_key:
            hdrs["X-API-Key"] = api_key
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def make_group(self, name: str, permissions: list[str], *, restrict_printers: bool = False,
                   printer_ids: list[int] | None = None, locations: list[str] | None = None) -> dict:
        payload: dict[str, object] = {"name": name, "permissions": permissions,
                                      "restrict_printers": restrict_printers}
        if printer_ids is not None:
            payload["printer_ids"] = printer_ids
        if locations is not None:
            payload["locations"] = locations
        st, body = sim.groups_create(payload)
        self.assertEqual(st, 201, body)
        return body

    def make_user(self, username: str, group_ids: list[int], ip: str = "192.168.88.60") -> tuple[str, int]:
        st, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                     "group_ids": group_ids})
        self.assertEqual(st, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def make_key(self, token: str | None, payload: dict) -> dict:
        st, body, _ = self.req("POST", "/api/v1/api-keys", payload=payload, token=token or self.admin_token)
        self.assertEqual(st, 201, body)
        return body

    def names(self, body: list[dict]) -> list[str]:
        return [p["name"] for p in body]

    def test_group_and_api_key_printer_ids(self) -> None:
        # Group: unknown ids -> 400 sorted unique missing; valid ids persisted sorted/deduped.
        st, body, _ = self.req("POST", "/api/v1/groups", token=self.admin_token, payload={
            "name": "Bad", "permissions": ["printers:read"], "restrict_printers": True,
            "printer_ids": [self.p3, 999, self.p3, 888],
        })
        self.assertEqual((st, body), (400, {"detail": "Invalid printers: 888, 999"}))
        st, group, _ = self.req("POST", "/api/v1/groups", token=self.admin_token, payload={
            "name": "LabTeam", "permissions": ["printers:read"], "restrict_printers": True,
            "printer_ids": [self.p3, self.p1, self.p3],
        })
        self.assertEqual(st, 201, group)
        self.assertEqual(group["printer_ids"], [self.p1, self.p3])
        gid = group["id"]
        st, got, _ = self.req("GET", f"/api/v1/groups/{gid}", token=self.admin_token)
        self.assertEqual((st, got["printer_ids"]), (200, [self.p1, self.p3]))
        st, upd, _ = self.req("PATCH", f"/api/v1/groups/{gid}", token=self.admin_token,
                              payload={"printer_ids": [self.p2]})
        self.assertEqual((st, upd["printer_ids"]), (200, [self.p2]))
        st, upd, _ = self.req("PATCH", f"/api/v1/groups/{gid}", token=self.admin_token,
                              payload={"printer_ids": None, "description": "x"})
        self.assertEqual((st, upd["printer_ids"]), (200, [self.p2]))
        st, upd, _ = self.req("PATCH", f"/api/v1/groups/{gid}", token=self.admin_token,
                              payload={"printer_ids": [999]})
        self.assertEqual((st, upd), (400, {"detail": "Invalid printers: 999"}))
        st, upd, _ = self.req("PATCH", f"/api/v1/groups/{gid}", token=self.admin_token,
                              payload={"printer_ids": []})
        self.assertEqual((st, upd["printer_ids"]), (200, []))

        # API keys: same validation; null = all printers, [] = none, list order kept.
        st, body, _ = self.req("POST", "/api/v1/api-keys", token=self.admin_token,
                               payload={"name": "bad", "printer_ids": [self.p1, 777]})
        self.assertEqual((st, body), (400, {"detail": "Invalid printers: 777"}))
        keys: list[dict] = []
        for name, pids in (("all", None), ("some", [self.p2, self.p1]), ("none", [])):
            payload: dict[str, object] = {"name": name}
            if pids is not None:
                payload["printer_ids"] = pids
            keys.append(self.make_key(None, payload))
        self.assertEqual([k["printer_ids"] for k in keys], [None, [self.p2, self.p1], []])
        kid = keys[1]["id"]
        st, got, _ = self.req("GET", f"/api/v1/api-keys/{kid}", token=self.admin_token)
        self.assertEqual((st, got["printer_ids"]), (200, [self.p2, self.p1]))
        st, upd, _ = self.req("PATCH", f"/api/v1/api-keys/{kid}", token=self.admin_token,
                              payload={"printer_ids": [self.p3]})
        self.assertEqual((st, upd["printer_ids"]), (200, [self.p3]))
        st, upd, _ = self.req("PATCH", f"/api/v1/api-keys/{kid}", token=self.admin_token,
                              payload={"printer_ids": None, "name": "some2"})
        self.assertEqual((st, upd["printer_ids"], upd["name"]), (200, [self.p3], "some2"))
        st, upd, _ = self.req("PATCH", f"/api/v1/api-keys/{kid}", token=self.admin_token,
                              payload={"printer_ids": [self.p1, 404]})
        self.assertEqual((st, upd), (400, {"detail": "Invalid printers: 404"}))
        st, upd, _ = self.req("PATCH", f"/api/v1/api-keys/{kid}", token=self.admin_token,
                              payload={"printer_ids": []})
        self.assertEqual((st, upd["printer_ids"]), (200, []))

    def test_printer_scope_listing_and_secrets(self) -> None:
        g1 = self.make_group("Team1", ["printers:read", "printers:update", "printers:delete"],
                             restrict_printers=True, printer_ids=[self.p1], locations=["Office"])
        u1_token, u1_id = self.make_user("u1", [g1["id"]], "192.168.88.61")
        g2 = self.make_group("Wide", ["printers:read"], restrict_printers=False, printer_ids=[self.p2])
        u2_token, _ = self.make_user("u2", [g2["id"]], "192.168.88.62")
        g3 = self.make_group("Empty", ["printers:read"], restrict_printers=True, printer_ids=[])
        u3_token, _ = self.make_user("u3", [g3["id"]], "192.168.88.63")
        # Union of two restricted groups (one printer list, one granted location).
        g4 = self.make_group("LabLoc", ["printers:read"], restrict_printers=True, locations=["Lab"])
        u4_token, _ = self.make_user("u4", [g1["id"], g4["id"]], "192.168.88.64")

        all_names = ["Alpha", "Bravo", "Charlie", "Delta"]
        st, body, _ = self.req("GET", "/api/v1/printers", token=self.admin_token)
        self.assertEqual((st, self.names(body)), (200, all_names))
        self.assertTrue(all("access_code" in p for p in body))
        # u1: P1 (picked) + P3 (location Office); printer:update -> sees access_code.
        st, body, _ = self.req("GET", "/api/v1/printers", token=u1_token)
        self.assertEqual((st, self.names(body)), (200, ["Alpha", "Charlie"]))
        self.assertTrue(all(p["access_code"] == "12345678" for p in body))
        # u2: group is not restricted -> all printers; read-only JWT -> no access_code.
        st, body, _ = self.req("GET", "/api/v1/printers", token=u2_token)
        self.assertEqual((st, self.names(body)), (200, all_names))
        self.assertTrue(all("access_code" not in p for p in body))
        st, body, _ = self.req("GET", f"/api/v1/printers/{self.p1}", token=u2_token)
        self.assertEqual(st, 200)
        self.assertNotIn("access_code", body)
        # u3: restricted to no printers.
        st, body, _ = self.req("GET", "/api/v1/printers", token=u3_token)
        self.assertEqual((st, body), (200, []))
        self.assertEqual(self.req("GET", f"/api/v1/printers/{self.p1}", token=u3_token)[:2],
                         (404, {"detail": "Printer not found"}))
        # u4: union of both restricted groups -> P1, P2, P3.
        st, body, _ = self.req("GET", "/api/v1/printers", token=u4_token)
        self.assertEqual((st, self.names(body)), (200, ["Alpha", "Bravo", "Charlie"]))

        # Out-of-scope printer ids are 404 for reads/updates/deletes.
        self.assertEqual(self.req("GET", f"/api/v1/printers/{self.p2}", token=u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/printers/{self.p2}", token=u1_token,
                                  payload={"name": "Hacked"})[:2],
                         (404, {"detail": "Printer not found"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/printers/{self.p2}", token=u1_token)[:2],
                         (404, {"detail": "Printer not found"}))
        st, body, _ = self.req("PATCH", f"/api/v1/printers/{self.p1}", token=u1_token,
                               payload={"name": "Alpha2"})
        self.assertEqual((st, body["name"]), (200, "Alpha2"))
        self.req("PATCH", f"/api/v1/printers/{self.p1}", token=self.admin_token, payload={"name": "Alpha"})

        # API key owner scoping: key list is intersected with its owner's scope.
        owner_caller = sim.authorize(f"Bearer {u1_token}", None, ())["caller"]
        for pids, expected, p1_status, p3_status in (
                ([self.p1, self.p2], ["Alpha"], 200, 404),
                (None, ["Alpha", "Charlie"], 200, 200),
                ([], [], 404, 404)):
            payload: dict[str, object] = {"name": f"key-{pids}"}
            if pids is not None:
                payload["printer_ids"] = pids
            st, created = sim.api_keys_create(owner_caller, payload)
            self.assertEqual(st, 201, created)
            full_key = created["key"]
            st, body, _ = self.req("GET", "/api/v1/printers", api_key=full_key)
            self.assertEqual((st, self.names(body)), (200, expected), pids)
            self.assertTrue(all("access_code" not in p for p in body))
            self.assertEqual(self.req("GET", f"/api/v1/printers/{self.p1}", api_key=full_key)[0],
                             p1_status, pids)
            self.assertEqual(self.req("GET", f"/api/v1/printers/{self.p3}", api_key=full_key)[0],
                             p3_status, pids)
            # P2 is in none of the owner's scopes, even when the key names it.
            self.assertEqual(self.req("GET", f"/api/v1/printers/{self.p2}", api_key=full_key)[0], 404)

    def test_printer_delete_cleans_scope_references(self) -> None:
        key = self.make_key(None, {"name": "cleanup", "printer_ids": [self.p2, self.p4]})
        g1 = self.make_group("Team1", ["printers:read"], restrict_printers=True,
                             printer_ids=[self.p2, self.p1])
        g2 = self.make_group("Office", ["printers:read"], restrict_printers=True, locations=["Office"])
        u_token, _ = self.make_user("u1", [g1["id"], g2["id"]], "192.168.88.61")
        st, body, _ = self.req("GET", "/api/v1/printers", token=u_token)
        self.assertEqual(self.names(body), ["Alpha", "Bravo", "Charlie"])

        st, _, _ = self.req("DELETE", f"/api/v1/printers/{self.p2}", token=self.admin_token)
        self.assertEqual(st, 200)
        st, got, _ = self.req("GET", f"/api/v1/api-keys/{key['id']}", token=self.admin_token)
        self.assertEqual(got["printer_ids"], [self.p4])
        st, got, _ = self.req("GET", f"/api/v1/groups/{g1['id']}", token=self.admin_token)
        self.assertEqual(got["printer_ids"], [self.p1])
        st, body, _ = self.req("GET", "/api/v1/printers", token=u_token)
        self.assertEqual(self.names(body), ["Alpha", "Charlie"])
        st, _, _ = self.req("DELETE", f"/api/v1/printers/{self.p4}", token=self.admin_token)
        self.assertEqual(st, 200)
        st, got, _ = self.req("GET", f"/api/v1/api-keys/{key['id']}", token=self.admin_token)
        self.assertEqual(got["printer_ids"], [])
        # Deleting the last printer a group picked empties its list (not unrestricted).
        st, _, _ = self.req("DELETE", f"/api/v1/printers/{self.p1}", token=self.admin_token)
        self.assertEqual(st, 200)
        st, body, _ = self.req("GET", "/api/v1/printers", token=u_token)
        self.assertEqual(self.names(body), ["Charlie"])

    def test_printer_update_location_access_change(self) -> None:
        g1 = self.make_group("Team1", ["printers:read", "printers:update"],
                             restrict_printers=True, printer_ids=[self.p1], locations=["Office"])
        u_token, _ = self.make_user("u1", [g1["id"]], "192.168.88.61")
        move_err = (403, {"detail": "Moving this printer to another location changes which groups can access "
                                    "it. Only an admin can do that."})
        # P1 Lab -> Office (granted location): non-admin 403.
        self.assertEqual(self.req("PATCH", f"/api/v1/printers/{self.p1}", token=u_token,
                                  payload={"location": "Office"})[:2], move_err)
        # P3 Office (granted) -> Lab: leaving a granted location also changes access.
        self.assertEqual(self.req("PATCH", f"/api/v1/printers/{self.p3}", token=u_token,
                                  payload={"location": "Lab"})[:2], move_err)
        # Out-of-scope printer is 404 before the admin guard.
        self.assertEqual(self.req("PATCH", f"/api/v1/printers/{self.p2}", token=u_token,
                                  payload={"location": "Office"})[:2],
                         (404, {"detail": "Printer not found"}))
        # Ungoverned location change is allowed for the in-scope non-admin.
        st, body, _ = self.req("PATCH", f"/api/v1/printers/{self.p1}", token=u_token,
                               payload={"location": "Garage"})
        self.assertEqual((st, body["location"]), (200, "Garage"))
        # Admin may move across granted locations.
        st, body, _ = self.req("PATCH", f"/api/v1/printers/{self.p1}", token=self.admin_token,
                               payload={"location": "Office"})
        self.assertEqual((st, body["location"]), (200, "Office"))
        # API keys cannot hold printers:update (admin-class permission).
        key = self.make_key(None, {"name": "k"})
        self.assertEqual(self.req("PATCH", f"/api/v1/printers/{self.p1}", api_key=key["key"],
                                  payload={"location": "Lab"})[0], 403)

    def test_printer_locations_scope(self) -> None:
        st, shelf = sim.printer_locations_create({"name": "Shelf", "icon": "home", "color": "#112233"})
        self.assertEqual(st, 201, shelf)
        g1 = self.make_group("Team1", ["printers:read", "printers:update"],
                             restrict_printers=True, printer_ids=[self.p1], locations=["Office"])
        u_token, _ = self.make_user("u1", [g1["id"]], "192.168.88.61")
        g2 = self.make_group("Wide", ["printers:read"], restrict_printers=False)
        u2_token, _ = self.make_user("u2", [g2["id"]], "192.168.88.62")

        st, locs, _ = self.req("GET", "/api/v1/printer-locations", token=self.admin_token)
        self.assertEqual([(l["name"], l["printer_count"]) for l in locs],
                         [("Lab", 2), ("Office", 1), ("Shelf", 0)])
        st, locs, _ = self.req("GET", "/api/v1/printer-locations", token=u2_token)
        self.assertEqual([(l["name"], l["printer_count"]) for l in locs],
                         [("Lab", 2), ("Office", 1), ("Shelf", 0)])
        # Restricted caller sees only locations holding in-scope printers, counted in scope.
        st, locs, _ = self.req("GET", "/api/v1/printer-locations", token=u_token)
        self.assertEqual((st, [(l["name"], l["printer_count"]) for l in locs]),
                         (200, [("Lab", 1), ("Office", 1)]))

        # Mixed location (Lab holds out-of-scope P2) cannot be changed.
        self.assertEqual(self.req("PATCH", "/api/v1/printer-locations", token=u_token,
                                  payload={"name": "Lab", "icon": "house"})[:2],
                         (403, {"detail": LOCATION_SCOPE_403}))
        # Location with no in-scope printers is 404.
        self.assertEqual(self.req("PATCH", "/api/v1/printer-locations", token=u_token,
                                  payload={"name": "Shelf", "icon": "house"})[:2],
                         (404, {"detail": "Location not found"}))
        # Office contains only in-scope P3; restyle + rename allowed (grants follow the rename).
        st, loc, _ = self.req("PATCH", "/api/v1/printer-locations", token=u_token,
                              payload={"name": "Office", "icon": "house", "color": "#00ff00"})
        self.assertEqual((st, loc["name"], loc["printer_count"]), (200, "Office", 1))
        st, loc, _ = self.req("PATCH", "/api/v1/printer-locations", token=u_token,
                              payload={"name": "Office", "new_name": "Office2"})
        self.assertEqual((st, loc["name"]), (200, "Office2"))
        st, locs, _ = self.req("GET", "/api/v1/printer-locations", token=u_token)
        self.assertEqual([(l["name"], l["printer_count"]) for l in locs],
                         [("Lab", 1), ("Office2", 1)])

        # Delete: out-of-scope names are dropped; mixed in-scope name -> 403.
        self.assertEqual(self.req("POST", "/api/v1/printer-locations/delete", token=u_token,
                                  payload={"names": ["Shelf"]})[:2],
                         (200, {"deleted": 0, "printers_ungrouped": 0}))
        self.assertEqual(self.req("POST", "/api/v1/printer-locations/delete", token=u_token,
                                  payload={"names": ["Shelf", "Lab"]})[:2],
                         (403, {"detail": LOCATION_SCOPE_403}))
        # A granted location cannot be deleted by a non-admin (access change).
        self.assertEqual(self.req("POST", "/api/v1/printer-locations/delete", token=u_token,
                                  payload={"names": ["Office2"]})[0], 403)
        # Adding an in-scope solo printer/location lets the non-admin delete it.
        st, p5 = sim.printers_create({"name": "Echo", "serial_number": "00SC000005",
                                      "ip_address": "192.168.88.105", "access_code": "12345678",
                                      "location": "Solo"})
        self.assertEqual(st, 200, p5)
        st, grp, _ = self.req("PATCH", f"/api/v1/groups/{g1['id']}", token=self.admin_token,
                              payload={"printer_ids": [self.p1, p5["id"]]})
        self.assertEqual(st, 200, grp)
        st, res, _ = self.req("POST", "/api/v1/printer-locations/delete", token=u_token,
                              payload={"names": ["Solo"]})
        self.assertEqual((st, res), (200, {"deleted": 1, "printers_ungrouped": 1}))
        self.assertEqual(sim.printers_get(p5["id"], False)[1]["location"], None)

        # Assign: out-of-scope id -> 404 with sorted missing list; granted location -> 403.
        self.assertEqual(self.req("POST", "/api/v1/printer-locations/assign", token=u_token,
                                  payload={"printer_ids": [self.p2], "location": "Lab"})[:2],
                         (404, {"detail": "Printer not found: 2"}))
        self.assertEqual(self.req("POST", "/api/v1/printer-locations/assign", token=u_token,
                                  payload={"printer_ids": [self.p1, self.p2], "location": "Lab"})[:2],
                         (404, {"detail": "Printer not found: 2"}))
        self.assertEqual(self.req("POST", "/api/v1/printer-locations/assign", token=u_token,
                                  payload={"printer_ids": [self.p1], "location": "Office2"})[0], 403)
        st, res, _ = self.req("POST", "/api/v1/printer-locations/assign", token=u_token,
                              payload={"printer_ids": [self.p1], "location": "Garage"})
        self.assertEqual((st, res), (200, {"moved": 1}))
        self.assertEqual(sim.printers_get(self.p1, False)[1]["location"], "Garage")


if __name__ == "__main__":
    unittest.main()
