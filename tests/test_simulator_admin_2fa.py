"""Tests for DELETE /api/v1/auth/2fa/admin/{user_id} (admin 2FA reset)."""
from __future__ import annotations

import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
BOB_PASSWORD = "Bobpass123!"


class AdminDisable2FaTestCase(unittest.TestCase):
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

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def enable_totp(self, username: str, password: str) -> tuple[int, str]:
        jwt_token = self.login(username, password)
        status, setup, _ = sim.auth_2fa_totp_setup(f"Bearer {jwt_token}", None)
        self.assertEqual(status, 200, setup)
        code = sim.totp_code_for_counter(setup["secret"], sim._now() // 30)
        status, body, _ = sim.auth_2fa_totp_enable(f"Bearer {jwt_token}", {"code": code})
        self.assertEqual(status, 200, body)
        return int(next(u["id"] for u in sim.users_list()[1] if u["username"] == username)), jwt_token

    def test_admin_disable_2fa_flow(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        admin_jwt = self.login()
        status, group = sim.groups_create({"name": "WS Users", "permissions": ["websocket:connect"]})
        self.assertEqual(status, 201, group)
        status, bob = sim.users_create({"username": "bob", "password": BOB_PASSWORD, "role": "user",
                                        "group_ids": [group["id"]]})
        self.assertEqual(status, 201, bob)
        bob_id, bob_jwt = self.enable_totp("bob", BOB_PASSWORD)
        bob_ws = sim.auth_ws_token(f"Bearer {bob_jwt}")[1]["token"]
        status, bob_login, _ = sim.auth_login({"username": "bob", "password": BOB_PASSWORD}, "192.168.88.51")
        self.assertEqual((status, bob_login["requires_2fa"]), (200, True))

        # Non-admin JWT and API keys are refused by the admin gate.
        res = sim.auth_2fa_admin_disable(f"Bearer {bob_jwt}", 1, {"admin_password": ADMIN_PASSWORD})
        self.assertEqual((res[0], res[2]), (403, False))
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None, ("api_keys:create",))["caller"]
        _, key = sim.api_keys_create(admin_caller, {"name": "k"})
        self.assertEqual(sim.authorize(None, key["key"], ("users:update",))["allowed"], False)

        # The admin must re-enter their own password; missing or wrong -> 401.
        self.assertEqual(sim.auth_2fa_admin_disable(f"Bearer {admin_jwt}", bob_id, {}),
                         (401, {"detail": "Admin password required"}, False))
        self.assertEqual(sim.auth_2fa_admin_disable(f"Bearer {admin_jwt}", bob_id,
                                                    {"admin_password": "Wrong123!"}),
                         (401, {"detail": "Admin password required"}, False))
        self.assertEqual(sim.auth_2fa_admin_disable(f"Bearer {admin_jwt}", bob_id, {"admin_password": 5})[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(sim.auth_2fa_admin_disable(f"Bearer {admin_jwt}", 999,
                                                    {"admin_password": ADMIN_PASSWORD}),
                         (404, {"detail": "User not found"}, False))

        time.sleep(1.05)  # ensure the new password_changed_at is later than the old JWT iat
        res = sim.auth_2fa_admin_disable(f"Bearer {admin_jwt}", bob_id, {"admin_password": ADMIN_PASSWORD})
        self.assertEqual(res, (200, {"message": "2FA disabled for user", "had_2fa": True}, False))
        # TOTP row gone, password_changed_at bumped, pending tokens dropped.
        self.assertEqual(sim.auth_2fa_status(f"Bearer {bob_jwt}")[0], 401)  # old JWT invalid
        self.assertIsNone(sim.verify_websocket_token_principal(bob_ws))
        con = sim.db_connect()
        try:
            self.assertIsNone(con.execute("SELECT 1 FROM user_totp WHERE user_id = ?", (bob_id,)).fetchone())
            self.assertIsNotNone(con.execute("SELECT password_changed_at FROM users WHERE id = ?",
                                             (bob_id,)).fetchone()[0])
        finally:
            con.close()
        status, bob_login, _ = sim.auth_login({"username": "bob", "password": BOB_PASSWORD}, "192.168.88.51")
        self.assertEqual((status, bob_login.get("requires_2fa", False), bob_login.get("access_token") is not None),
                         (200, False, True))
        # Idempotent: nothing left to remove.
        self.assertEqual(sim.auth_2fa_admin_disable(f"Bearer {admin_jwt}", bob_id,
                                                    {"admin_password": ADMIN_PASSWORD}),
                         (200, {"message": "2FA disabled for user", "had_2fa": False}, False))

    def test_auth_disabled_needs_no_password(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        admin_jwt = self.login()
        status, bob = sim.users_create({"username": "bob", "password": BOB_PASSWORD, "role": "user", "group_ids": []})
        self.assertEqual(status, 201, bob)
        bob_id, _ = self.enable_totp("bob", BOB_PASSWORD)
        status, body, _ = sim.auth_disable(f"Bearer {admin_jwt}")
        self.assertEqual(status, 200, body)
        self.assertEqual(sim.auth_2fa_admin_disable(None, bob_id, {}),
                         (200, {"message": "2FA disabled for user", "had_2fa": True}, False))
        con = sim.db_connect()
        try:
            self.assertIsNone(con.execute("SELECT 1 FROM user_totp WHERE user_id = ?", (bob_id,)).fetchone())
        finally:
            con.close()


if __name__ == "__main__":
    unittest.main()
