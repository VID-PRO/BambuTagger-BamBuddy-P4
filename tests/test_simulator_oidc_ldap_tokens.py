"""OIDC provider management, LDAP settings/test and long-lived camera tokens."""
from __future__ import annotations

import importlib.util
import json
import socket
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_archives import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"


class OidcLdapTokensTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=None)
        sim.init_db()
        sim._load_or_create_jwt_secret()
        status, body = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                       "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        self.http = _Http()
        self.token = self.login("admin", ADMIN_PASSWORD)
        self.admin_id = self.db_user_id("admin")
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(5)
        self.listen_port = self.listener.getsockname()[1]
        self._listen_stop = False
        self._listen_thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._listen_thread.start()

    def _accept_loop(self) -> None:
        self.listener.settimeout(0.2)
        while not self._listen_stop:
            try:
                conn, _ = self.listener.accept()
                conn.close()
            except OSError:
                continue

    def tearDown(self) -> None:
        self._listen_stop = True
        self.listener.close()
        self._listen_thread.join(timeout=2)
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------
    def send(self, method: str, path: str, payload: object = None, token: str | None = None,
             headers: dict[str, str] | None = None):
        body = None if payload is None else json.dumps(payload).encode("utf-8")
        hdrs = dict(headers or {})
        if body is not None:
            hdrs["Content-Type"] = "application/json"
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, resp_headers, raw = self.http.request(method, path, body, hdrs)
        data = json.loads(raw.decode("utf-8")) if raw else None
        return status, data, resp_headers

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return str(body["access_token"])

    def db_user_id(self, username: str) -> int:
        con = sim.db_connect()
        try:
            return int(con.execute("SELECT id FROM users WHERE username = ?", (username,)).fetchone()[0])
        finally:
            con.close()

    def create_user(self, username: str, password: str, permissions: list[str] | None = None,
                    email: str | None = None) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, "
                "updated_at, password_changed_at) VALUES (?, ?, ?, 'user', 'local', 1, CURRENT_TIMESTAMP, "
                "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (username, email, sim.password_hash_create(password)))
            uid = int(cur.lastrowid)
            if permissions:
                gid = con.execute(
                    "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                    "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                    "VALUES (?, 'g', ?, 0, 0, 0, 'block', CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                    (f"grp_{username}", json.dumps(permissions))).lastrowid
                con.execute("INSERT INTO user_groups (user_id, group_id) VALUES (?, ?)", (uid, gid))
            con.commit()
            return uid
        finally:
            con.close()

    # -- LDAP ------------------------------------------------------------------
    def test_ldap_settings_mask_secret_and_test_connection(self) -> None:
        # Fresh: no URL configured.
        status, body, _ = self.send("POST", "/api/v1/auth/ldap/test", {}, self.token)
        self.assertEqual((status, body), (200, {"success": False, "message": "LDAP server URL is not configured"}))
        self.assertEqual(self.send("POST", "/api/v1/auth/ldap/test", {}, None)[0], 401)

        status, settings, _ = self.send("PUT", "/api/v1/settings", {
            "ldap_enabled": True,
            "ldap_server_url": f"ldap://127.0.0.1:{self.listen_port}",
            "ldap_bind_dn": "cn=admin,dc=example,dc=test",
            "ldap_bind_password": "s3cret-pass",
            "ldap_search_base": "dc=example,dc=test",
            "ldap_security": "starttls",
        }, self.token)
        self.assertEqual(status, 200, settings)
        self.assertEqual(settings["ldap_bind_password"], "")
        self.assertEqual(settings["ldap_server_url"], f"ldap://127.0.0.1:{self.listen_port}")
        self.assertTrue(settings["ldap_enabled"])
        self.assertEqual(settings["ldap_user_filter"], "(sAMAccountName={username})")
        status, got, _ = self.send("GET", "/api/v1/settings", token=self.token)
        self.assertEqual(got["ldap_bind_password"], "")
        con = sim.db_connect()
        try:
            self.assertEqual(sim._setting_get(con, "ldap_bind_password"), "s3cret-pass")
        finally:
            con.close()
        # Saving an empty password keeps the stored secret.
        self.send("PUT", "/api/v1/settings", {"ldap_bind_password": "", "ldap_auto_provision": True}, self.token)
        con = sim.db_connect()
        try:
            self.assertEqual(sim._setting_get(con, "ldap_bind_password"), "s3cret-pass")
        finally:
            con.close()
        self.assertEqual(self.send("GET", "/api/v1/auth/ldap/status"),
                         (200, {"ldap_enabled": True, "ldap_configured": True},
                          self.send("GET", "/api/v1/auth/ldap/status")[2]))

        # Stored settings work; local TCP listener accepts the connectivity probe.
        status, body, _ = self.send("POST", "/api/v1/auth/ldap/test", {}, self.token)
        self.assertEqual((status, body), (200, {"success": True, "message": "LDAP connection successful"}))
        # Form override, changed destination without password -> re-entry message.
        status, body, _ = self.send("POST", "/api/v1/auth/ldap/test", {
            "ldap_server_url": "ldap://127.0.0.1:1"}, self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["success"])
        self.assertIn("Enter the LDAP bind password again: ldap_server_url changed", body["message"])
        status, body, _ = self.send("POST", "/api/v1/auth/ldap/test", {
            "ldap_server_url": "ldap://127.0.0.1:1", "ldap_bind_password": "newpass"}, self.token)
        self.assertEqual((status, body), (200, {"success": False, "message": "LDAP connection failed"}))
        status, body, _ = self.send("POST", "/api/v1/auth/ldap/test", {
            "ldap_server_url": "http://example.test", "ldap_bind_password": "newpass"}, self.token)
        self.assertEqual((status, body), (200, {"success": False, "message": "Invalid LDAP server URL"}))
        self.assertEqual(self.send("POST", "/api/v1/auth/ldap/test", {"ldap_server_url": 5}, self.token)[0], 422)

        # Directory search/provision are gated + explicit about deferred directory access.
        status, body, _ = self.send("GET", "/api/v1/auth/ldap/search?q=a", token=self.token)
        self.assertEqual((status, body), (400, {"detail": "Query must be at least 2 characters"}))
        status, body, _ = self.send("GET", "/api/v1/auth/ldap/search?q=alice", token=self.token)
        self.assertEqual(status, 503)
        self.assertIn("not implemented", body["detail"])
        status, body, _ = self.send("POST", "/api/v1/auth/ldap/provision", {"username": "alice"}, self.token)
        self.assertEqual(status, 503)
        self.assertEqual(self.send("POST", "/api/v1/auth/ldap/provision", {"username": ""}, self.token)[0], 422)
        self.create_user("bob", "Bobpass123!")
        bob = self.login("bob", "Bobpass123!")
        self.assertEqual(self.send("POST", "/api/v1/auth/ldap/test", {}, bob)[0], 403)
        # Disabled LDAP -> search answers 400.
        self.send("PUT", "/api/v1/settings", {"ldap_enabled": False}, self.token)
        self.assertEqual(self.send("GET", "/api/v1/auth/ldap/search?q=alice", token=self.token),
                         (400, {"detail": "LDAP is not enabled"},
                          self.send("GET", "/api/v1/auth/ldap/search?q=alice", token=self.token)[2]))

    # -- OIDC ------------------------------------------------------------------
    def test_oidc_provider_crud_secret_encryption_and_autologin(self) -> None:
        self.assertEqual(self.send("GET", "/api/v1/auth/oidc/providers")[:2], (200, []))
        self.assertEqual(self.send("GET", "/api/v1/auth/oidc/providers/all")[0], 401)
        self.create_user("bob", "Bobpass123!")
        bob = self.login("bob", "Bobpass123!")
        payload = {
            "name": "PocketID", "issuer_url": "https://id.example.test/",
            "client_id": "bambuddy", "client_secret": "super-secret",
            "scopes": "openid email profile", "group_mapping": {"admins": "Administrators"},
            "is_autologin": True, "autologin_remember": True,
        }
        self.assertEqual(self.send("POST", "/api/v1/auth/oidc/providers", payload, bob)[0], 403)
        for bad in (
            payload | {"issuer_url": "http://id.example.test"},
            payload | {"issuer_url": "https://127.0.0.1/id"},
            payload | {"scopes": "email profile"},
            payload | {"auto_link_existing_accounts": True, "require_email_verified": False},
            payload | {"group_mapping": {"admins": "MissingGroup"}},
            payload | {"default_group_id": 99999},
            payload | {"email_claim": "bad claim"},
            payload | {"name": ""},
        ):
            self.assertEqual(self.send("POST", "/api/v1/auth/oidc/providers", bad, self.token)[0], 422, bad)

        status, created, _ = self.send("POST", "/api/v1/auth/oidc/providers", payload, self.token)
        self.assertEqual(status, 201, created)
        self.assertEqual(created["name"], "PocketID")
        self.assertEqual(created["issuer_url"], "https://id.example.test")
        self.assertEqual(created["group_mapping"], {"admins": "Administrators"})
        self.assertNotIn("client_secret", created)
        self.assertFalse(created["has_icon"])
        self.assertFalse(created["is_env_managed"])
        pid = created["id"]
        con = sim.db_connect()
        try:
            stored = con.execute("SELECT client_secret FROM oidc_providers WHERE id = ?", (pid,)).fetchone()[0]
            if importlib.util.find_spec("cryptography") is not None:
                self.assertTrue(stored.startswith("fernet:"), stored)
                self.assertNotIn("super-secret", stored)
            else:
                self.assertEqual(stored, "super-secret")
        finally:
            con.close()

        # Public list exposes only the slim shape; enabled provider is autologin target.
        status, public, _ = self.send("GET", "/api/v1/auth/oidc/providers")
        self.assertEqual((status, public), (200, [{"id": pid, "name": "PocketID", "has_icon": False,
                                                    "is_autologin": True}]))
        status, adv, _ = self.send("GET", "/api/v1/auth/advanced-auth/status")
        self.assertEqual((adv["autologin_provider_id"], adv["autologin_remember"]), (pid, True))
        status, all_providers, _ = self.send("GET", "/api/v1/auth/oidc/providers/all", token=self.token)
        self.assertEqual((status, len(all_providers)), (200, 1))
        self.assertEqual(all_providers[0]["scopes"], "openid email profile")

        # Update keeps the secret unless a new one is supplied; duplicate name 409.
        status, updated, _ = self.send("PUT", f"/api/v1/auth/oidc/providers/{pid}",
                                       {"scopes": "openid email", "client_id": "new-client"}, self.token)
        self.assertEqual(status, 200, updated)
        self.assertEqual((updated["scopes"], updated["client_id"]), ("openid email", "new-client"))
        con = sim.db_connect()
        try:
            stored2 = con.execute("SELECT client_secret FROM oidc_providers WHERE id = ?", (pid,)).fetchone()[0]
            self.assertEqual(stored2, stored)
        finally:
            con.close()
        status, second, _ = self.send("POST", "/api/v1/auth/oidc/providers", {
            "name": "Keycloak", "issuer_url": "https://kc.example.test", "client_id": "kc",
            "client_secret": "other", "is_autologin": True}, self.token)
        self.assertEqual(status, 201, second)
        status, all_providers, _ = self.send("GET", "/api/v1/auth/oidc/providers/all", token=self.token)
        by_id = {p["id"]: p for p in all_providers}
        self.assertFalse(by_id[pid]["is_autologin"])
        self.assertTrue(by_id[second["id"]]["is_autologin"])
        status, dup, _ = self.send("POST", "/api/v1/auth/oidc/providers", {
            "name": "Keycloak", "issuer_url": "https://kc2.example.test", "client_id": "kc2",
            "client_secret": "x"}, self.token)
        self.assertEqual(status, 409)
        self.assertEqual(self.send("PUT", "/api/v1/auth/oidc/providers/9999", {"name": "x"}, self.token)[0], 404)

        # Disabled providers disappear from the public list.
        self.send("PUT", f"/api/v1/auth/oidc/providers/{second['id']}", {"is_enabled": False}, self.token)
        status, public, _ = self.send("GET", "/api/v1/auth/oidc/providers")
        self.assertEqual([p["id"] for p in public], [pid])
        # No autologin target when the only flagged provider is disabled.
        status, adv, _ = self.send("GET", "/api/v1/auth/advanced-auth/status")
        self.assertIsNone(adv["autologin_provider_id"])

        # OIDC login flow is explicitly deferred, provider delete works.
        self.assertEqual(self.send("GET", f"/api/v1/auth/oidc/authorize/{pid}")[0], 503)
        self.assertEqual(self.send("POST", "/api/v1/auth/oidc/exchange", {}, self.token)[0], 503)
        self.assertEqual(self.send("GET", f"/api/v1/auth/oidc/providers/{pid}/icon")[0], 404)
        status, body, _ = self.send("DELETE", f"/api/v1/auth/oidc/providers/{second['id']}", None, self.token)
        self.assertEqual((status, body), (200, {"message": "Provider deleted successfully"}))
        self.assertEqual(self.send("DELETE", f"/api/v1/auth/oidc/providers/{second['id']}", None, self.token)[0], 404)

        # Linked accounts list/remove.
        con = sim.db_connect()
        try:
            con.execute("INSERT INTO user_oidc_links (user_id, provider_id, provider_email) VALUES (?, ?, ?)",
                        (self.admin_id, pid, "admin@example.test"))
            con.commit()
        finally:
            con.close()
        status, links, _ = self.send("GET", "/api/v1/auth/oidc/links", token=self.token)
        self.assertEqual(status, 200)
        self.assertEqual(links[0]["provider_name"], "PocketID")
        self.assertEqual(links[0]["provider_email"], "admin@example.test")
        status, body, _ = self.send("DELETE", f"/api/v1/auth/oidc/links/{pid}", None, self.token)
        self.assertEqual((status, body), (200, {"message": "OIDC link removed"}))
        self.assertEqual(self.send("DELETE", f"/api/v1/auth/oidc/links/{pid}", None, self.token)[0], 404)
        # OIDC-only account cannot unlink its last login path.
        oidc_uid = self.create_user("oidcuser", "Oidcpass123!")
        oidc_token = self.login("oidcuser", "Oidcpass123!")
        con = sim.db_connect()
        try:
            con.execute("UPDATE users SET auth_source = 'oidc', password_hash = NULL WHERE id = ?", (oidc_uid,))
            con.execute("INSERT INTO user_oidc_links (user_id, provider_id, provider_email) VALUES (?, ?, ?)",
                        (oidc_uid, pid, "oidc@example.test"))
            con.commit()
        finally:
            con.close()
        status, body, _ = self.send("DELETE", f"/api/v1/auth/oidc/links/{pid}", None, oidc_token)
        self.assertEqual(status, 400)
        self.assertIn("only way this account can sign in", body["detail"])

    # -- long-lived camera tokens ----------------------------------------------
    def test_long_lived_camera_tokens_lifecycle(self) -> None:
        self.create_user("bob", "Bobpass123!", ["camera:view"])
        bob_id = self.db_user_id("bob")
        bob = self.login("bob", "Bobpass123!")
        # Non-admin without camera:view is refused.
        self.create_user("carol", "Carolpass123!")
        carol = self.login("carol", "Carolpass123!")
        self.assertEqual(self.send("POST", "/api/v1/auth/tokens",
                                   {"name": "x", "expires_in_days": 5}, carol)[0], 403)
        self.assertEqual(self.send("GET", "/api/v1/auth/tokens", token=carol)[0], 403)
        self.assertEqual(self.send("POST", "/api/v1/auth/tokens",
                                   {"name": "x", "expires_in_days": 5})[0], 401)

        status, created, headers = self.send("POST", "/api/v1/auth/tokens", {
            "name": "Home Assistant", "expires_in_days": 30, "scope": "camera_stream"}, self.token)
        self.assertEqual(status, 201, created)
        self.assertTrue(created["token"].startswith("bblt_"))
        self.assertEqual((created["user_id"], created["scope"]), (self.admin_id, "camera_stream"))
        self.assertEqual(len(created["token"].split("_")[1]), 8)
        self.assertEqual(len(created["token"].split("_")[2]), 32)
        token_id = created["id"]
        con = sim.db_connect()
        try:
            stored = con.execute("SELECT secret_hash, lookup_prefix FROM long_lived_tokens WHERE id = ?",
                                 (token_id,)).fetchone()
            self.assertTrue(stored["secret_hash"].startswith("$pbkdf2-sha256$29000$"))
            self.assertEqual(stored["lookup_prefix"], created["lookup_prefix"])
            self.assertNotIn(created["token"], stored["secret_hash"])
        finally:
            con.close()

        for bad in (
            {"name": "", "expires_in_days": 5},
            {"name": "x", "expires_in_days": 0},
            {"name": "x", "expires_in_days": -1},
            {"name": "x", "expires_in_days": 366},
            {"name": "x", "expires_in_days": "5"},
            {"name": "x", "expires_in_days": 5, "scope": "admin"},
        ):
            self.assertEqual(self.send("POST", "/api/v1/auth/tokens", bad, self.token)[0], 400, bad)

        status, mine, _ = self.send("GET", "/api/v1/auth/tokens", token=self.token)
        self.assertEqual(status, 200)
        self.assertEqual([t["id"] for t in mine], [token_id])
        self.assertNotIn("token", mine[0])
        self.assertEqual(self.send("GET", f"/api/v1/auth/tokens?user_id={bob_id}", token=self.token)[0], 200)
        self.assertEqual(self.send("GET", f"/api/v1/auth/tokens?user_id={self.admin_id}", token=bob)[0], 403)
        self.assertEqual(self.send("GET", "/api/v1/auth/tokens/all", token=bob)[0], 403)

        status, created2, _ = self.send("POST", "/api/v1/auth/tokens", {
            "name": "Kiosk", "expires_in_days": 1, "scope": "camwall"}, bob)
        self.assertEqual(status, 201, created2)
        status, all_tokens, _ = self.send("GET", "/api/v1/auth/tokens/all", token=self.token)
        self.assertEqual({t["id"] for t in all_tokens}, {token_id, created2["id"]})
        self.assertNotIn("token", all_tokens[0])

        # Verification helper checks format/scope/hash/expiry and records last_used_at.
        verified = sim.verify_long_lived_token(created["token"], ("camera_stream", "camwall"))
        self.assertEqual(verified["id"], token_id)
        self.assertIsNotNone(verified["last_used_at"])
        self.assertIsNone(sim.verify_long_lived_token(created["token"], ("camwall",)))
        self.assertIsNone(sim.verify_long_lived_token(created["token"][:-1]))
        self.assertIsNone(sim.verify_long_lived_token("bblt_short_x"))
        self.assertEqual(sim.verify_long_lived_token(created2["token"], ("camwall",))["id"], created2["id"])
        con = sim.db_connect()
        try:
            con.execute("UPDATE long_lived_tokens SET expires_at = '2000-01-01 00:00:00' WHERE id = ?",
                        (created2["id"],))
            con.commit()
        finally:
            con.close()
        self.assertIsNone(sim.verify_long_lived_token(created2["token"], ("camwall",)))

        # Revocation permissions + idempotency.
        self.assertEqual(self.send("DELETE", f"/api/v1/auth/tokens/{token_id}", None, bob)[0], 403)
        self.assertEqual(self.send("DELETE", f"/api/v1/auth/tokens/{token_id}", None, self.token)[0], 204)
        self.assertEqual(self.send("DELETE", f"/api/v1/auth/tokens/{token_id}", None, self.token)[0], 404)
        self.assertEqual(self.send("DELETE", "/api/v1/auth/tokens/9999", None, self.token)[0], 404)
        self.assertIsNone(sim.verify_long_lived_token(created["token"]))
        self.assertEqual(self.send("DELETE", f"/api/v1/auth/tokens/{created2['id']}", None, self.token)[0], 204)
        # Auth disabled -> explicit 403.
        status, body = sim.long_lived_token_create(None, {"name": "x", "expires_in_days": 1})
        self.assertEqual(status, 403)


if __name__ == "__main__":
    unittest.main()
