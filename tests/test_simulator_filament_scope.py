"""Tests for filament scope policies (#3522): /auth/me + user responses'
filament_policies (JWT, user list/get, API-key owner), block/allow rules with
material canonicalisation and slicer filament ids, and the 403 check on
POST /api/v1/queue (including filament overrides)."""
from __future__ import annotations

import io
import json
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
from test_simulator_queue import _Http, make_3mf, multipart  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


def make_sliced_3mf(filaments: list[tuple[int, str, str, str]], printer_model: str = "X1C") -> bytes:
    """3MF whose slice_info lists filaments with numeric ids (requirement parser)."""
    parts = ['<?xml version="1.0" encoding="UTF-8"?><config><plate>',
             '<metadata key="prediction" value="3600"/><metadata key="weight" value="12.5"/>']
    for fid, ftype, color, used in filaments:
        parts.append(f'<filament id="{fid}" type="{ftype}" color="{color}" used_g="{used}" used_m="1"/>')
    parts.append("</plate></config>")
    settings = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": "Job",
                "printer_model": printer_model}
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
    return buf.getvalue()


class FilamentScopeTestCase(unittest.TestCase):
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
        st, printer = sim.printers_create({"name": "Alpha", "serial_number": "00FS000001",
                                           "ip_address": "192.168.88.101", "access_code": "12345678",
                                           "model": "X1C"})
        self.assertEqual(st, 200, printer)
        self.printer = int(printer["id"])
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.admin_token = self.login("admin", ADMIN_PASSWORD, "192.168.88.50")
        self.admin_id = int(sim.users_list()[1][0]["id"])

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def login(self, username: str, password: str, ip: str = "192.168.88.60") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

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

    def upload(self, filaments: list[tuple[str, str, str]], filename: str) -> int:
        numbered = [(idx, ftype, color, used) for idx, (ftype, color, used) in enumerate(filaments, start=1)]
        body, ctype = multipart(filename, make_sliced_3mf(numbered))
        st, data, _ = self.req("POST", "/api/v1/archives/upload", raw=body,
                               token=self.admin_token, ctype=ctype)
        self.assertEqual(st, 200, data)
        return int(data["id"])

    def make_user(self, name: str, *, rules: list[dict], mode: str = "block",
                  restrict: bool = True, perms: list[str] | None = None) -> tuple[str, int, int]:
        permissions = perms or ["queue:create", "queue:read_all", "archives:read_all",
                                "archives:reprint_all", "api_keys:create"]
        st, group = sim.groups_create({"name": f"g-{name}", "permissions": permissions,
                                       "restrict_filaments": restrict, "filament_rule_mode": mode,
                                       "filament_rules": rules})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": name, "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        return self.login(name, USER_PASSWORD, f"192.168.88.{70 + int(user['id'])}"), int(user["id"]), int(group["id"])

    def test_filament_policies_in_responses(self) -> None:
        token, uid, gid = self.make_user(
            "blocker", rules=[{"match": "material", "value": " petg "},
                              {"match": "filament_id", "value": "GFG03"}])
        expected = [{"group": "g-blocker", "mode": "block",
                     "rules": [{"match": "material", "value": "PETG"},
                               {"match": "filament_id", "value": "GFG03"}]}]
        st, me, _ = self.req("GET", "/api/v1/auth/me", token=token)
        self.assertEqual((st, me["filament_policies"]), (200, expected))
        st, admin_me, _ = self.req("GET", "/api/v1/auth/me", token=self.admin_token)
        self.assertEqual((st, admin_me["filament_policies"]), (200, None))
        st, got, _ = self.req("GET", f"/api/v1/users/{uid}", token=self.admin_token)
        self.assertEqual((st, got["filament_policies"]), (200, expected))
        st, users, _ = self.req("GET", "/api/v1/users", token=self.admin_token)
        entry = next(u for u in users if u["id"] == uid)
        self.assertEqual(entry["filament_policies"], expected)
        # API key /auth/me reports its owner's policies.
        u1_caller = sim.authorize(f"Bearer {token}", None, ())["caller"]
        st, key = sim.api_keys_create(u1_caller, {"name": "scope-key"})
        self.assertEqual(st, 201, key)
        st, key_me, _ = self.req("GET", "/api/v1/auth/me", api_key=key["key"])
        self.assertEqual((st, key_me["filament_policies"]), (200, expected))
        # A group without restrict_filaments, or an admin, stays unrestricted.
        tok2, _, _ = self.make_user("free", rules=[{"match": "material", "value": "PETG"}], restrict=False)
        self.assertEqual(self.req("GET", "/api/v1/auth/me", token=tok2)[1]["filament_policies"], None)
        # Allow mode is reflected in the policy shape too.
        tok3, _, _ = self.make_user("allower", mode="allow",
                                    rules=[{"match": "material", "value": "PLA"}])
        self.assertEqual(self.req("GET", "/api/v1/auth/me", token=tok3)[1]["filament_policies"],
                         [{"group": "g-allower", "mode": "allow",
                           "rules": [{"match": "material", "value": "PLA"}]}])

    def test_rule_matching_helpers(self) -> None:
        block_petg = [{"mode": "block", "rules": [{"match": "material", "value": "PETG"}]}]
        allow_pla = [{"mode": "allow", "rules": [{"match": "material", "value": "PLA"}]}]
        self.assertTrue(sim._filament_scope_allows(None, "PETG", None))
        self.assertFalse(sim._filament_scope_allows(block_petg, "petg", None))
        self.assertTrue(sim._filament_scope_allows(block_petg, "PLA", None))
        self.assertFalse(sim._filament_scope_allows(allow_pla, "PETG", None))
        self.assertTrue(sim._filament_scope_allows(allow_pla, "PLA", None))
        # A filament with neither type nor id can't be judged -> allowed.
        self.assertTrue(sim._filament_scope_allows(allow_pla, "", None))
        self.assertTrue(sim._filament_scope_allows(allow_pla, None, "  "))
        # Material family PA-CF / PA12-CF / PAHT-CF count as one.
        pa12 = [{"mode": "block", "rules": [{"match": "material", "value": "PA12-CF"}]}]
        self.assertFalse(sim._filament_scope_allows(pa12, "PA-CF", None))
        self.assertFalse(sim._filament_scope_allows(pa12, "PAHT-CF", None))
        self.assertTrue(sim._filament_scope_allows(pa12, "PLA", None))
        # Material is not substring-matched: PETG-CF is not PETG.
        self.assertTrue(sim._filament_scope_allows(block_petg, "PETG-CF", None))
        # Filament id rules are case-insensitive and exact.
        fid_rule = [{"mode": "block", "rules": [{"match": "filament_id", "value": "GFG03"}]}]
        self.assertFalse(sim._filament_scope_allows(fid_rule, "PLA", "gfg03"))
        self.assertTrue(sim._filament_scope_allows(fid_rule, "PETG", "GFA01"))
        # Union of restricted groups: any policy allowing wins.
        union = block_petg + allow_pla
        self.assertTrue(sim._filament_scope_allows(union, "PLA", None))  # both allow
        self.assertTrue(sim._filament_scope_allows(union, "ABS", None))  # block-PETG policy allows ABS
        self.assertFalse(sim._filament_scope_allows(union, "PETG", None))  # both deny
        self.assertFalse(sim._filament_scope_allows([], "PLA", None))  # NO_FILAMENTS

    def test_queue_create_filament_checks(self) -> None:
        a_pla = self.upload([("PLA", "#FF0000", "10.0")], "pla.3mf")
        a_petg = self.upload([("PETG", "#00FF00", "8.0"), ("PLA", "#FF0000", "2.0")], "petg.3mf")
        a_pa = self.upload([("PA-CF", "#000000", "5.0")], "pa.3mf")
        block_token, uid, gid = self.make_user(
            "blocker", rules=[{"match": "material", "value": "PETG"},
                              {"match": "filament_id", "value": "GFG03"}])
        # Admin unrestricted.
        st, body, _ = self.req("POST", "/api/v1/queue", token=self.admin_token,
                               payload={"archive_id": a_petg, "target_model": "X1C"})
        self.assertEqual(st, 200, body)
        # Block PETG -> 403 naming PETG (both PETG+PLA file judged; only PETG named).
        self.assertEqual(self.req("POST", "/api/v1/queue", token=block_token,
                                  payload={"archive_id": a_petg, "target_model": "X1C"})[:2],
                         (403, {"detail": "Your group can't print with: PETG"}))
        st, body, _ = self.req("POST", "/api/v1/queue", token=block_token,
                               payload={"archive_id": a_pla, "target_model": "X1C"})
        self.assertEqual(st, 200, body)
        # Rule for material PA12-CF also blocks PA-CF (canonical family).
        pa_token, _, _ = self.make_user("pablock", rules=[{"match": "material", "value": "PA12-CF"}])
        self.assertEqual(self.req("POST", "/api/v1/queue", token=pa_token,
                                  payload={"archive_id": a_pa, "target_model": "X1C"})[:2],
                         (403, {"detail": "Your group can't print with: PA-CF"}))
        # API key owner's filament rules apply to the key's queue calls.
        u1_caller = sim.authorize(f"Bearer {block_token}", None, ())["caller"]
        st, key = sim.api_keys_create(u1_caller, {"name": "key"})
        self.assertEqual(st, 201, key)
        self.assertEqual(self.req("POST", "/api/v1/queue", api_key=key["key"],
                                  payload={"archive_id": a_petg, "target_model": "X1C"})[:2],
                         (403, {"detail": "Your group can't print with: PETG"}))
        # Filament-id rule blocks an override forced onto a matching id.
        st, body, _ = self.req("POST", "/api/v1/queue", token=block_token,
                               payload={"archive_id": a_pla, "target_model": "X1C",
                                        "filament_overrides": [{"slot_id": 1, "type": "PLA",
                                                                "force_color_match": True,
                                                                "tray_info_idx": "GFG03"}]})
        self.assertEqual((st, body), (403, {"detail": "Your group can't print with: PLA (GFG03)"}))
        # Allow-mode group: PLA permitted, PETG refused.
        allow_token, _, _ = self.make_user("allower", mode="allow",
                                           rules=[{"match": "material", "value": "PLA"}])
        st, body, _ = self.req("POST", "/api/v1/queue", token=allow_token,
                               payload={"archive_id": a_pla, "target_model": "X1C"})
        self.assertEqual(st, 200, body)
        self.assertEqual(self.req("POST", "/api/v1/queue", token=allow_token,
                                  payload={"archive_id": a_petg, "target_model": "X1C"})[:2],
                         (403, {"detail": "Your group can't print with: PETG"}))


if __name__ == "__main__":
    unittest.main()
