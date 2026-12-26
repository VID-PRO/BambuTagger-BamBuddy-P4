"""Tests for the Phase-1c simulator admin core (tools/simulate_p4.py).

Covers the contract shared with components/bam_auth/bam_auth_admin.cpp and
main/http_api.cpp: permission gate, API keys (CRUD, authentication, effective
permissions), user CRUD + own password change, groups CRUD + membership.
"""
from __future__ import annotations

import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"


class SimAdminTestCase(unittest.TestCase):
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

    # -- helpers ---------------------------------------------------------------

    def setup_admin(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD}
        )
        self.assertEqual(status, 200, body)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD) -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def auth(self, token: str | None = None, api_key: str | None = None, perms: tuple[str, ...] = (),
             any_perm: bool = False, admin: bool = False) -> dict:
        authorization = f"Bearer {token}" if token else None
        return sim.authorize(authorization, api_key, perms, require_any=any_perm, require_admin=admin)

    def admin_caller(self, token: str | None = None) -> dict:
        token = token or self.login()
        res = self.auth(token, perms=("api_keys:create",))
        self.assertTrue(res["allowed"], res)
        return res["caller"]

    def create_api_key(self, caller: dict, **overrides) -> dict:
        payload = {"name": "test-key"}
        payload.update(overrides)
        status, body = sim.api_keys_create(caller, payload)
        self.assertEqual(status, 201, body)
        return body

    def create_user(self, username: str, password: str = USER_PASSWORD, **extra) -> dict:
        payload = {"username": username, "password": password}
        payload.update(extra)
        status, body = sim.users_create(payload)
        self.assertEqual(status, 201, body)
        return body


class PermissionGateTests(SimAdminTestCase):
    def test_auth_disabled_allows_everything(self) -> None:
        res = self.auth(perms=("settings:update",), admin=True)
        self.assertTrue(res["allowed"])
        self.assertFalse(res["caller"]["auth_enabled"])
        self.assertFalse(res["caller"]["has_user"])

    def test_jwt_permission_checks(self) -> None:
        self.setup_admin()
        res = self.auth(perms=("users:read",))
        self.assertEqual((res["status"], res["detail"], res["www"]), (401, "Authentication required", True))
        self.assertEqual(self.auth("bogus", perms=("users:read",))["status"], 401)

        token = self.login()
        admin = self.auth(token, perms=("users:read",), admin=True)
        self.assertTrue(admin["allowed"])
        self.assertEqual(admin["caller"]["username"], "admin")
        self.assertTrue(admin["caller"]["is_admin"])

        # Non-admin user in Viewers: no users:read, no admin role.
        self.create_user("viewer", group_ids=[self.group_id("Viewers")])
        viewer_token = self.login("viewer", USER_PASSWORD)
        res = self.auth(viewer_token, perms=("users:read",))
        self.assertEqual((res["status"], res["detail"]), (403, "Missing required permissions: users:read"))
        res = self.auth(viewer_token, admin=True)
        self.assertEqual((res["status"], res["detail"]), (403, "Requires admin role"))

    def test_any_permission(self) -> None:
        self.setup_admin()
        # Custom group holding only the slim user listing permission.
        status, group = sim.groups_create({"name": "Slim Readers", "permissions": ["users:read_slim"]})
        self.assertEqual(status, 201, group)
        self.create_user("ops", group_ids=[group["id"]])
        ops_token = self.login("ops", USER_PASSWORD)
        res = self.auth(ops_token, perms=("users:read_slim", "users:read"), any_perm=True)
        self.assertTrue(res["allowed"], res)
        res = self.auth(ops_token, perms=("users:read", "users:delete"), any_perm=True)
        self.assertEqual(res["status"], 403)
        self.assertEqual(res["detail"], "Missing required permissions: users:read, users:delete")

    def group_id(self, name: str) -> int:
        status, groups = sim.groups_list()
        self.assertEqual(status, 200)
        return next(g["id"] for g in groups if g["name"] == name)

    def test_settings_gate_permissions(self) -> None:
        self.setup_admin()
        viewer = self.create_user("viewer", group_ids=[self.group_id("Viewers")])
        viewer_token = self.login("viewer", USER_PASSWORD)
        # Viewers default has settings:read? Upstream Viewers keeps settings:read.
        res = self.auth(viewer_token, perms=("settings:read",))
        self.assertTrue(res["allowed"], res)
        res = self.auth(viewer_token, perms=("settings:update",))
        self.assertEqual(res["status"], 403)


class ApiKeyTests(SimAdminTestCase):
    def test_create_list_get_update_delete(self) -> None:
        self.setup_admin()
        token = self.login()
        caller = self.admin_caller(token)
        created = self.create_api_key(
            caller, name="kiosk", can_control_printer=True, can_read_status=True, can_queue=True
        )
        full_key = created["key"]
        self.assertTrue(full_key.startswith("bb_"))
        self.assertEqual(len(full_key), 46)
        self.assertEqual(created["key_prefix"], full_key[:8] + "...")
        self.assertEqual(created["user_id"], caller["user_id"])
        self.assertTrue(created["enabled"])
        self.assertEqual(created["printer_ids"], None)
        self.assertEqual(created["expires_at"], None)
        self.assertTrue(created["can_read_status"])
        self.assertFalse(created["can_access_cloud"])
        self.assertIn("T", created["created_at"])
        response_keys = list(created.keys())
        self.assertEqual(response_keys[-1], "key")  # full key only in creation response

        status, listed = sim.api_keys_list()
        self.assertEqual(status, 200)
        self.assertEqual(len(listed), 1)
        self.assertNotIn("key", listed[0])
        self.assertNotIn("key_hash", listed[0])
        self.assertEqual(listed[0]["id"], created["id"])

        status, fetched = sim.api_keys_get(created["id"])
        self.assertEqual((status, fetched["name"]), (200, "kiosk"))

        status, updated = sim.api_keys_update(
            created["id"], {"name": "kiosk-2", "can_control_printer": False, "enabled": True}
        )
        self.assertEqual(status, 200)
        self.assertEqual(updated["name"], "kiosk-2")
        self.assertFalse(updated["can_control_printer"])
        self.assertNotIn("key", updated)

        self.assertEqual(sim.api_keys_get(9999), (404, {"detail": "API key not found"}))
        self.assertEqual(sim.api_keys_update(9999, {"name": "x"})[0], 404)

        # Disable -> authentication fails, then re-enable works.
        self.assertEqual(sim.api_keys_update(created["id"], {"enabled": False})[0], 200)
        self.assertEqual(sim.api_key_authenticate(full_key)[0], "invalid")
        self.assertEqual(sim.api_keys_update(created["id"], {"enabled": True})[0], 200)
        self.assertEqual(sim.api_key_authenticate(full_key)[0], "ok")

        # Expired keys are rejected.
        past = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(time.time() - 3600))
        self.assertEqual(sim.api_keys_update(created["id"], {"expires_at": past})[0], 200)
        self.assertEqual(sim.api_key_authenticate(full_key)[0], "invalid")

        status, body = sim.api_keys_delete(created["id"])
        self.assertEqual((status, body), (200, {"message": "API key deleted"}))
        self.assertEqual(sim.api_keys_get(created["id"])[0], 404)
        self.assertEqual(sim.api_keys_delete(created["id"])[0], 404)
        self.assertEqual(sim.api_key_authenticate(full_key)[0], "invalid")

    def test_create_validation(self) -> None:
        self.setup_admin()
        caller = self.admin_caller()
        self.assertEqual(sim.api_keys_create(caller, {})[0], 422)
        self.assertEqual(sim.api_keys_create(caller, {"name": ""})[0], 422)
        self.assertEqual(sim.api_keys_create(caller, {"name": "x", "can_queue": "yes"})[0], 422)
        self.assertEqual(sim.api_keys_create(caller, {"name": "x", "printer_ids": "1"})[0], 422)
        self.assertEqual(sim.api_keys_create(caller, {"name": "x", "expires_at": "soon"})[0], 422)
        status, body = sim.api_keys_create(caller, {"name": "x", "printer_ids": [1, 2]})
        self.assertEqual((status, body["detail"]), (400, "Invalid printers: 1, 2"))
        status, body = sim.api_keys_create(caller, {"name": "x", "can_access_cloud": True})
        self.assertEqual(status, 201)  # owner exists, so the cloud scope is allowed
        # Auth disabled -> no owner, cloud scope refused.
        con = sim.db_connect()
        try:
            sim._set_setting(con, "auth_enabled", "false")
            con.commit()
        finally:
            con.close()
        disabled_caller = self.auth(admin=True)["caller"]
        self.assertFalse(disabled_caller["has_user"])
        status, body = sim.api_keys_create(disabled_caller, {"name": "x", "can_access_cloud": True})
        self.assertEqual(status, 400)
        self.assertIn("can_access_cloud requires authentication", body["detail"])

    def test_api_key_authentication_and_permissions(self) -> None:
        self.setup_admin()
        caller = self.admin_caller()
        created = self.create_api_key(caller, name="auto", can_read_status=True, can_queue=True, can_control_printer=False)
        key = created["key"]

        # settings:read is mapped to can_read_status -> allowed via X-API-Key and Bearer bb_.
        res = self.auth(api_key=key, perms=("settings:read",))
        self.assertTrue(res["allowed"], res)
        self.assertTrue(res["caller"]["via_api_key"])
        self.assertEqual(res["caller"]["username"], "admin")
        self.assertTrue(res["caller"]["has_user"])
        self.assertTrue(self.auth(key, perms=("settings:read",))["allowed"])

        # settings:update is administrative -> denied for API keys.
        res = self.auth(api_key=key, perms=("settings:update",))
        self.assertEqual((res["status"], res["detail"]), (403, "API keys cannot be used for administrative operations"))
        # API keys cannot pass admin checks.
        res = self.auth(api_key=key, admin=True)
        self.assertEqual((res["status"], res["detail"]), (403, "Admin operations require a user role; API keys cannot be admins"))
        # users:read_slim maps to can_read_status; users:read does not.
        self.assertTrue(self.auth(api_key=key, perms=("users:read_slim",))["allowed"])
        res = self.auth(api_key=key, perms=("users:read",))
        self.assertEqual(res["status"], 403)
        # pipelines:run needs can_queue AND can_manage_library (both true here).
        self.assertTrue(self.auth(api_key=key, perms=("pipelines:run",))["allowed"])
        # A key without can_read_status fails with the missing flag named.
        no_read = self.create_api_key(caller, name="no-read", can_read_status=False)
        res = self.auth(api_key=no_read["key"], perms=("settings:read",))
        self.assertEqual((res["status"], res["detail"]), (403, "API key does not have 'can_read_status' permission"))

        # Missing/unknown API key falls through to Bearer, then to 401.
        res = self.auth(api_key="bb_doesnotexist", perms=("settings:read",))
        self.assertEqual((res["status"], res["detail"], res["www"]), (401, "Authentication required", True))
        res = self.auth("bb_doesnotexist", perms=("settings:read",))
        self.assertEqual((res["status"], res["detail"]), (401, "Invalid API key"))

        # /auth/me with X-API-Key and Bearer bb_.
        status, me, www = sim.auth_me(None, key)
        self.assertEqual(status, 200)
        self.assertFalse(www)
        self.assertEqual(me["username"], "admin")
        self.assertEqual(me["id"], caller["user_id"])
        self.assertFalse(me["is_admin"])
        self.assertEqual(me["role"], "user")
        self.assertEqual(me["groups"], [])
        self.assertIsNone(me["email"])
        self.assertEqual(me["permissions"], sorted(me["permissions"]))
        self.assertIn("settings:read", me["permissions"])
        self.assertNotIn("settings:update", me["permissions"])
        self.assertNotIn("users:read", me["permissions"])
        self.assertEqual(me["created_at"], created["created_at"])
        self.assertEqual(sim.auth_me(f"Bearer {key}")[:2], (200, me))
        # Invalid X-API-Key falls through to Bearer (missing -> "Authentication required").
        self.assertEqual(sim.auth_me(None, "bb_invalid")[:2], (401, {"detail": "Authentication required"}))
        # JWT still works via /me.
        self.assertEqual(sim.auth_me(f"Bearer {self.login()}")[0], 200)

    def test_ownerless_key_and_inactive_owner(self) -> None:
        self.setup_admin()
        full_key = "bb_" + sim._b64url_encode(b"0123456789abcdef0123456789abcdef")
        con = sim.db_connect()
        try:
            con.execute(
                "INSERT INTO api_keys (name, key_hash, key_prefix, user_id, can_read_status, enabled, created_at) "
                "VALUES ('legacy', ?, ?, NULL, 1, 1, CURRENT_TIMESTAMP)",
                (sim.password_hash_create(full_key), full_key[:8] + "..."),
            )
            con.commit()
        finally:
            con.close()
        self.assertEqual(sim.api_key_authenticate(full_key)[0], "ok")
        res = self.auth(api_key=full_key, perms=("settings:read",))
        self.assertTrue(res["allowed"])
        self.assertFalse(res["caller"]["has_user"])
        self.assertEqual(res["caller"]["username"], "api-key:" + full_key[:8] + "...")
        status, me, _ = sim.auth_me(None, full_key)
        self.assertEqual(status, 200)
        self.assertEqual(me["id"], 0)
        self.assertEqual(me["username"], "api-key:" + full_key[:8] + "...")
        self.assertEqual(me["auth_source"], "local")
        self.assertIn("settings:read", me["permissions"])

        # Deactivating the owner makes an owned key fail closed.
        caller = self.admin_caller()
        owned = self.create_api_key(caller, name="owned")
        self.create_user("admin2", role="admin")  # so admin is no longer the last admin
        self.assertEqual(sim.users_update(caller["user_id"], {"is_active": False})[0], 200)
        self.assertEqual(sim.api_key_authenticate(owned["key"])[0], "owner_inactive")
        res = self.auth(api_key=owned["key"], perms=("settings:read",))
        self.assertEqual((res["status"], res["detail"]), (403, "API key owner is deactivated or no longer exists"))
        self.assertEqual(sim.auth_me(None, owned["key"])[:2], (403, {"detail": "API key owner is deactivated or no longer exists"}))
        # Reactivating the owner brings the key back.
        self.assertEqual(sim.users_update(caller["user_id"], {"is_active": True})[0], 200)
        self.assertEqual(sim.api_key_authenticate(owned["key"])[0], "ok")


class UsersAdminTests(SimAdminTestCase):
    def test_create_list_get_slim(self) -> None:
        self.setup_admin()
        operator_group = None
        _, groups = sim.groups_list()
        operator_group = next(g["id"] for g in groups if g["name"] == "Operators")
        bob = self.create_user("bob", email="bob@example.com", group_ids=[operator_group])
        self.assertEqual(bob["username"], "bob")
        self.assertEqual(bob["email"], "bob@example.com")
        self.assertEqual(bob["role"], "user")
        self.assertFalse(bob["is_admin"])
        self.assertTrue(bob["is_active"])
        self.assertEqual([g["name"] for g in bob["groups"]], ["Operators"])
        self.assertIn("printers:read", bob["permissions"])
        self.assertNotIn("password_hash", bob)

        status, users = sim.users_list()
        self.assertEqual(status, 200)
        self.assertEqual([u["username"] for u in users], ["admin", "bob"])
        status, slim = sim.users_list(True)
        self.assertEqual(status, 200)
        self.assertEqual(slim, [{"id": users[0]["id"], "username": "admin"}, {"id": bob["id"], "username": "bob"}])

        self.assertEqual(sim.users_get(bob["id"])[1], bob)
        self.assertEqual(sim.users_get(4242), (404, {"detail": "User not found"}))
        # Login with the new user works and /me reports the group permissions.
        token = self.login("bob", USER_PASSWORD)
        status, me, _ = sim.auth_me(f"Bearer {token}")
        self.assertEqual(status, 200)
        self.assertEqual(me["username"], "bob")
        self.assertEqual(me["permissions"], bob["permissions"])

    def test_create_validation_and_role_follows_groups(self) -> None:
        self.setup_admin()
        self.assertEqual(sim.users_create({"username": "nopass"})[0], 400)
        self.assertEqual(sim.users_create({"username": "x", "password": "weak"})[0], 422)
        self.assertEqual(sim.users_create({"username": "x", "password": "Validpass1!"})[0], 201)
        status, body = sim.users_create({"username": "X", "password": "Validpass1!"})
        self.assertEqual((status, body["detail"]), (400, "Username already exists"))
        status, body = sim.users_create({"username": "y", "password": "Validpass1!", "role": "root"})
        self.assertEqual((status, body["detail"]), (400, "Role must be 'admin' or 'user'"))
        status, body = sim.users_create({"username": "y", "password": "Validpass1!", "group_ids": [9999]})
        self.assertEqual((status, body["detail"]), (400, "One or more group IDs are invalid"))

        # role=admin without group_ids joins Administrators.
        admin2 = self.create_user("admin2", role="admin")
        self.assertEqual(admin2["role"], "admin")
        self.assertTrue(admin2["is_admin"])
        self.assertEqual([g["name"] for g in admin2["groups"]], ["Administrators"])
        # role=user + Administrators group -> role becomes admin.
        _, groups = sim.groups_list()
        admin_group = next(g["id"] for g in groups if g["name"] == "Administrators")
        viewers = next(g["id"] for g in groups if g["name"] == "Viewers")
        promoted = self.create_user("promoted", role="user", group_ids=[admin_group])
        self.assertEqual(promoted["role"], "admin")
        # role=admin + explicit non-admin group -> role becomes user (groups win).
        demoted = self.create_user("demoted", role="admin", group_ids=[viewers])
        self.assertEqual(demoted["role"], "user")
        self.assertFalse(demoted["is_admin"])
        # Email uniqueness (case-insensitive) and invalid types.
        self.assertEqual(self.create_user("mail1", email="Same@Example.com")["email"], "Same@Example.com")
        status, body = sim.users_create({"username": "mail2", "password": "Validpass1!", "email": "same@example.COM"})
        self.assertEqual((status, body["detail"]), (400, "Email already exists"))
        self.assertEqual(sim.users_create({"username": 5, "password": "Validpass1!"})[0], 422)
        self.assertEqual(sim.users_create({"username": "z", "password": "Validpass1!", "group_ids": "1"})[0], 422)

    def test_update_user(self) -> None:
        self.setup_admin()
        bob = self.create_user("bob", email="bob@example.com")
        # role-only change adds Administrators membership and role.
        status, updated = sim.users_update(bob["id"], {"role": "admin"})
        self.assertEqual(status, 200, updated)
        self.assertEqual(updated["role"], "admin")
        self.assertTrue(updated["is_admin"])
        self.assertIn("Administrators", [g["name"] for g in updated["groups"]])
        # groups win over role when both are sent.
        status, updated = sim.users_update(bob["id"], {"role": "admin", "group_ids": []})
        self.assertEqual(status, 200)
        self.assertEqual(updated["role"], "user")
        self.assertEqual(updated["groups"], [])
        # rename + duplicate checks.
        status, updated = sim.users_update(bob["id"], {"username": "bobby"})
        self.assertEqual((status, updated["username"]), (200, "bobby"))
        status, body = sim.users_update(bob["id"], {"username": "ADMIN"})
        self.assertEqual((status, body["detail"]), (400, "Username already exists"))
        # email: null leaves unchanged, "" removes, duplicate rejected.
        status, updated = sim.users_update(bob["id"], {"email": None})
        self.assertEqual(updated["email"], "bob@example.com")
        self.assertEqual(sim.users_update(bob["id"], {"email": "admin@example.com"})[0], 200)
        status, body = sim.users_update(self.login_user_id(), {"email": "admin@example.com"})
        self.assertEqual((status, body["detail"]), (400, "Email already exists"))
        status, updated = sim.users_update(bob["id"], {"email": ""})
        self.assertIsNone(updated["email"])
        # password set (complexity enforced) + login with the new password.
        self.assertEqual(sim.users_update(bob["id"], {"password": "weak"})[0], 422)
        status, _ = sim.users_update(bob["id"], {"password": "Newpass12!"})
        self.assertEqual(status, 200)
        self.assertEqual(sim.auth_login({"username": "bobby", "password": USER_PASSWORD}, "10.1.1.1")[0], 401)
        self.assertEqual(sim.auth_login({"username": "bobby", "password": "Newpass12!"}, "10.1.1.1")[0], 200)
        # deactivate/reactivate.
        status, updated = sim.users_update(bob["id"], {"is_active": False})
        self.assertEqual((status, updated["is_active"]), (200, False))
        self.assertEqual(sim.auth_login({"username": "bobby", "password": "Newpass12!"}, "10.1.1.1")[0], 401)
        self.assertEqual(sim.users_update(bob["id"], {"is_active": True})[1]["is_active"], True)
        self.assertEqual(sim.users_update(9999, {"is_active": True})[0], 404)
        self.assertEqual(sim.users_update(bob["id"], {"role": "boss"})[0], 400)
        self.assertEqual(sim.users_update(bob["id"], {"is_active": "yes"})[0], 422)

    def login_user_id(self) -> int:
        con = sim.db_connect()
        try:
            return int(con.execute("SELECT id FROM users WHERE username = 'admin'").fetchone()["id"])
        finally:
            con.close()

    def test_last_admin_protection_and_delete(self) -> None:
        self.setup_admin()
        admin_id = self.login_user_id()
        for payload, detail in (
            ({"is_active": False}, "Cannot deactivate the last admin user"),
            ({"role": "user"}, "Cannot remove admin rights from the last admin user"),
            ({"group_ids": []}, "Cannot remove admin rights from the last admin user"),
        ):
            status, body = sim.users_update(admin_id, payload)
            self.assertEqual((status, body["detail"]), (400, detail), payload)

        status, body = sim.users_delete({"has_user": True, "user_id": admin_id}, admin_id)
        self.assertEqual((status, body["detail"]), (400, "Cannot delete the last admin user"))

        # With a second admin, deactivation/demotion/deletion of one is allowed.
        second = self.create_user("admin2", role="admin")
        status, body = sim.users_delete({"has_user": True, "user_id": admin_id}, second["id"])
        self.assertEqual((status, body), (204, None))
        self.assertEqual(sim.users_get(second["id"]), (404, {"detail": "User not found"}))
        # Cannot delete yourself (when another admin exists).
        third = self.create_user("admin3", role="admin")
        self.assertEqual(sim.users_delete({"has_user": True, "user_id": admin_id}, admin_id), (400, {"detail": "Cannot delete your own account"}))
        self.assertEqual(sim.users_delete({"has_user": True, "user_id": third["id"]}, third["id"]), (400, {"detail": "Cannot delete your own account"}))

        # Deleting a user also removes their API keys.
        bob = self.create_user("bob")
        caller = {"has_user": True, "user_id": bob["id"]}
        key = self.create_api_key(caller, name="bob-key")
        self.assertEqual(sim.users_delete({"has_user": True, "user_id": admin_id}, bob["id"]), (204, None))
        self.assertEqual(sim.api_key_authenticate(key["key"])[0], "invalid")
        self.assertEqual(sim.api_keys_get(key["id"])[0], 404)

    def test_change_own_password(self) -> None:
        self.setup_admin()
        token = self.login()
        # No bearer / API key / bad token.
        self.assertEqual(sim.users_change_password(None, {})[:2], (401, {"detail": "Authentication required to change password"}))
        self.assertEqual(sim.users_change_password("Bearer bb_x", {})[0], 401)
        # Validation.
        status, body, _ = sim.users_change_password(f"Bearer {token}", {"current_password": ADMIN_PASSWORD, "new_password": "short"})
        self.assertEqual(status, 422)
        status, body, _ = sim.users_change_password(f"Bearer {token}", {"current_password": ADMIN_PASSWORD, "new_password": "weakpassword"})
        self.assertEqual(status, 422)
        # Wrong current password (400) and rate limit after 5 failures.
        for _ in range(5):
            status, body, _ = sim.users_change_password(f"Bearer {token}", {"current_password": "Wrong123!", "new_password": "Newpass12!"})
            self.assertEqual((status, body["detail"]), (400, "Current password is incorrect"))
        status, body, _ = sim.users_change_password(f"Bearer {token}", {"current_password": ADMIN_PASSWORD, "new_password": "Newpass12!"})
        self.assertEqual((status, body["detail"]), (429, "Too many failed attempts. Please try again later."))

        # Fresh fixture user for the success path.
        con = sim.db_connect()
        try:
            con.execute("DELETE FROM auth_rate_limit_events")
            con.commit()
        finally:
            con.close()
        status, body, www = sim.users_change_password(f"Bearer {token}", {"current_password": ADMIN_PASSWORD, "new_password": "Newpass12!"})
        self.assertEqual((status, body, www), (200, {"message": "Password changed successfully"}, False))
        # Presented token revoked; old password rejected; new password works.
        self.assertEqual(sim.auth_me(f"Bearer {token}")[0], 401)
        self.assertEqual(sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "10.1.1.2")[0], 401)
        new_token = self.login("admin", "Newpass12!")
        self.assertEqual(sim.auth_me(f"Bearer {new_token}")[0], 200)

    def test_auth_disabled_change_password_requires_token(self) -> None:
        con = sim.db_connect()
        try:
            sim._set_setting(con, "auth_enabled", "false")
            con.commit()
        finally:
            con.close()
        self.assertEqual(sim.users_change_password(None, {})[0], 401)


class GroupsAdminTests(SimAdminTestCase):
    def test_permissions_catalog_and_seeded_groups(self) -> None:
        self.setup_admin()
        status, catalog = sim.groups_permissions()
        self.assertEqual(status, 200)
        self.assertEqual(len(catalog["all_permissions"]), 120)
        self.assertEqual(len(catalog["categories"]), 27)
        self.assertEqual(len({c["name"] for c in catalog["categories"]}), 27)
        first = catalog["categories"][0]
        self.assertEqual(first["name"], "Printers")
        self.assertEqual(first["permissions"][0], {"value": "printers:read", "label": "Read Printers"})
        flat = [p["value"] for c in catalog["categories"] for p in c["permissions"]]
        self.assertEqual(flat, catalog["all_permissions"])
        self.assertIn("List User Names", next(p["label"] for c in catalog["categories"] for p in c["permissions"] if p["value"] == "users:read_slim"))
        self.assertEqual(sim.permissions_catalog()["api_key_scopes"]["settings:read"], ["can_read_status"])
        self.assertNotIn("settings:update", sim.permissions_catalog()["api_key_scopes"])

        status, groups = sim.groups_list()
        self.assertEqual(status, 200)
        self.assertEqual([g["name"] for g in groups], ["Administrators", "Operators", "Viewers"])
        admin_group = groups[0]
        self.assertTrue(admin_group["is_system"])
        self.assertEqual(admin_group["user_count"], 1)
        self.assertEqual(admin_group["permissions"], catalog["all_permissions"])
        self.assertEqual(admin_group["printer_ids"], [])
        self.assertEqual(admin_group["locations"], [])
        self.assertFalse(admin_group["restrict_printers"])
        self.assertEqual(admin_group["filament_rule_mode"], "block")
        self.assertIn("T", admin_group["created_at"])
        self.assertNotIn("users", admin_group)  # list is GroupResponse without users

        status, detail = sim.groups_get(admin_group["id"])
        self.assertEqual(status, 200)
        self.assertEqual(detail["users"], [{"id": self.login_user_id(), "username": "admin", "is_active": True}])

    def login_user_id(self) -> int:
        con = sim.db_connect()
        try:
            return int(con.execute("SELECT id FROM users WHERE username = 'admin'").fetchone()["id"])
        finally:
            con.close()

    def test_create_update_delete_group(self) -> None:
        self.setup_admin()
        status, group = sim.groups_create({
            "name": "Lab Team",
            "description": "Lab printers",
            "permissions": ["printers:read", "queue:create"],
            "locations": ["  Lab A ", "Lab A", "", "Lab B"],
            "filament_rule_mode": "allow",
            "filament_rules": [
                {"match": "material", "value": " PLA "},
                {"match": "material", "value": "PLA"},
                {"match": "filament_id", "value": "GFA01"},
            ],
        })
        self.assertEqual(status, 201, group)
        self.assertEqual(group["name"], "Lab Team")
        self.assertFalse(group["is_system"])
        self.assertEqual(group["permissions"], ["printers:read", "queue:create"])
        self.assertEqual(group["locations"], ["Lab A", "Lab B"])
        self.assertEqual(group["filament_rule_mode"], "allow")
        self.assertEqual(group["filament_rules"], [
            {"match": "material", "value": "PLA"}, {"match": "filament_id", "value": "GFA01"}
        ])
        self.assertEqual(group["user_count"], 0)
        gid = group["id"]

        # Validation.
        self.assertEqual(sim.groups_create({"name": "Lab Team"}), (400, {"detail": "Group name already exists"}))
        self.assertEqual(sim.groups_create({"name": "Other", "permissions": ["nope:x", "printers:read"]}),
                         (400, {"detail": "Invalid permissions: nope:x"}))
        self.assertEqual(sim.groups_create({"name": "Other", "printer_ids": [3]}), (400, {"detail": "Invalid printers: 3"}))
        self.assertEqual(sim.groups_create({"name": "Other", "locations": ["x" * 101]}),
                         (400, {"detail": "Location names are at most 100 characters"}))
        self.assertEqual(sim.groups_create({"name": "Other", "filament_rule_mode": "maybe"})[0], 422)
        self.assertEqual(sim.groups_create({"name": "Other", "filament_rules": [{"match": "x", "value": "y"}]})[0], 422)
        status, body = sim.groups_create({"name": "Administrators", "restrict_printers": True})
        self.assertEqual((status, body["detail"]), (400, "Administrators always see every printer"))

        # Update.
        status, updated = sim.groups_update(gid, {
            "name": "Lab Team 2",
            "description": "Updated",
            "permissions": ["printers:read"],
            "locations": ["Lab C"],
            "filament_rules": [],
            "restrict_printers": True,
        })
        self.assertEqual(status, 200, updated)
        self.assertEqual(updated["name"], "Lab Team 2")
        self.assertEqual(updated["description"], "Updated")
        self.assertEqual(updated["permissions"], ["printers:read"])
        self.assertEqual(updated["locations"], ["Lab C"])
        self.assertEqual(updated["filament_rules"], [])
        self.assertTrue(updated["restrict_printers"])
        # System group protections.
        _, groups = sim.groups_list()
        admin_group = next(g for g in groups if g["name"] == "Administrators")
        self.assertEqual(sim.groups_update(admin_group["id"], {"name": "Root"})[1], {"detail": "Cannot rename system groups"})
        self.assertEqual(sim.groups_update(admin_group["id"], {"permissions": []})[1], {"detail": "Cannot modify permissions of system groups"})
        self.assertEqual(sim.groups_update(admin_group["id"], {"restrict_printers": True})[1], {"detail": "Administrators always see every printer"})
        self.assertEqual(sim.groups_update(admin_group["id"], {"restrict_filaments": True})[1], {"detail": "Administrators can always use every filament"})
        self.assertEqual(sim.groups_delete(admin_group["id"]), (400, {"detail": "Cannot delete system groups"}))
        self.assertEqual(sim.groups_update(9999, {"name": "x"})[0], 404)
        self.assertEqual(sim.groups_delete(9999)[0], 404)

        # Delete.
        self.assertEqual(sim.groups_delete(gid), (204, None))
        self.assertEqual(sim.groups_get(gid), (404, {"detail": "Group not found"}))

    def test_membership_and_role_sync(self) -> None:
        self.setup_admin()
        bob = self.create_user("bob")
        self.assertEqual(bob["permissions"], [])
        # Adding to Operators grants its permissions via /me.
        _, groups = sim.groups_list()
        operators = next(g["id"] for g in groups if g["name"] == "Operators")
        admin_group = next(g["id"] for g in groups if g["name"] == "Administrators")
        self.assertEqual(sim.groups_add_user(operators, bob["id"]), (204, None))
        status, me, _ = sim.auth_me(f"Bearer {self.login('bob', USER_PASSWORD)}")
        self.assertEqual(status, 200)
        self.assertIn("printers:read", me["permissions"])
        self.assertFalse(me["is_admin"])
        self.assertEqual(sim.groups_add_user(operators, bob["id"]), (400, {"detail": "User is already in this group"}))
        self.assertEqual(sim.groups_add_user(9999, bob["id"]), (404, {"detail": "Group not found"}))
        self.assertEqual(sim.groups_add_user(operators, 9999), (404, {"detail": "User not found"}))

        # Adding to Administrators flips role; removing the second admin is fine.
        self.assertEqual(sim.groups_add_user(admin_group, bob["id"]), (204, None))
        self.assertEqual(sim.users_get(bob["id"])[1]["role"], "admin")
        self.assertEqual(sim.groups_remove_user(admin_group, bob["id"]), (204, None))
        self.assertEqual(sim.users_get(bob["id"])[1]["role"], "user")
        self.assertEqual(sim.groups_remove_user(admin_group, bob["id"]), (400, {"detail": "User is not in this group"}))

        # Removing the last active admin from Administrators is refused.
        admin_id = self.login_user_id()
        status, body = sim.groups_remove_user(admin_group, admin_id)
        self.assertEqual((status, body["detail"]), (400, "Cannot remove admin rights from the last admin user"))


if __name__ == "__main__":
    unittest.main()
