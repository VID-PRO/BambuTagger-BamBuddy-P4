"""Tests for Phase-1e opaque websocket/media tokens in the host simulator.

Mirrors components/bam_auth/bam_auth_tokens.cpp and upstream core/auth.py:
create_websocket_token / verify_websocket_token_principal / create_media_token /
verify_media_token / principal_may_connect plus POST /api/v1/auth/ws-token and
/api/v1/auth/media-token.
"""
from __future__ import annotations

import re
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
TOKEN_RE = re.compile(r"^[A-Za-z0-9_-]{32}$")


class TokenTestCase(unittest.TestCase):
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

    def tearDown(self) -> None:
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

    def make_user(self, username: str, permissions: list[str] | None = None,
                  group_ids: list[int] | None = None) -> tuple[dict, dict]:
        if permissions is not None:
            status, group = sim.groups_create({"name": username + "-group", "permissions": permissions})
            self.assertEqual(status, 201, group)
            group_ids = [group["id"]]
        status, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": group_ids or []})
        self.assertEqual(status, 201, user)
        return user, {"id": group_ids[0]} if permissions is not None else {}

    def token_row(self, token: str) -> dict:
        con = sim.db_connect()
        try:
            row = con.execute("SELECT * FROM auth_ephemeral_tokens WHERE token = ?", (token,)).fetchone()
            self.assertIsNotNone(row)
            return dict(row)
        finally:
            con.close()

    def admin_caller(self, admin_token: str) -> dict:
        res = sim.authorize(f"Bearer {admin_token}", None, ("api_keys:create", "groups:create", "users:create"))
        self.assertTrue(res["allowed"], res)
        return res["caller"]

    # -- tests -----------------------------------------------------------------

    def test_tokens_when_auth_disabled(self) -> None:
        status, body, www = sim.auth_ws_token(None, None)
        self.assertEqual((status, www), (200, False))
        ws = body["token"]
        self.assertRegex(ws, TOKEN_RE)
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("", None))
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("", None))  # reusable
        self.assertIsNone(sim.verify_media_token(ws))  # token types are isolated
        self.assertFalse(sim.principal_may_connect("", None))
        row = self.token_row(ws)
        self.assertEqual((row["token_type"], row["username"], row["api_key_id"], row["nonce"]),
                         ("websocket", "", None, None))

        status, mbody, www = sim.auth_media_token(None, None)
        self.assertEqual((status, www), (200, False))
        media = mbody["token"]
        self.assertRegex(media, TOKEN_RE)
        self.assertEqual(sim.verify_media_token(media), "")
        self.assertIsNone(sim.verify_websocket_token_principal(media))
        row = self.token_row(media)
        self.assertEqual((row["token_type"], row["username"], row["api_key_id"], row["nonce"]),
                         ("media", "", None, None))

        # Auth is off, so credentials are not inspected and both minters work anonymously.
        status, body2, www = sim.auth_ws_token("Bearer garbage", None)
        self.assertEqual((status, www), (200, False))
        self.assertEqual(sim.verify_websocket_token_principal(body2["token"]), ("", None))

    def test_jwt_tokens_mint_verify_reuse_and_ttl(self) -> None:
        self.setup_auth()
        jwt_token = self.login()
        claims = sim.jwt_decode_verify(jwt_token)
        base = sim._now()
        sim._now = lambda: base  # deterministic created_at/expires_at

        status, body, www = sim.auth_ws_token(f"Bearer {jwt_token}")
        self.assertEqual((status, www), (200, False))
        ws = body["token"]
        self.assertRegex(ws, TOKEN_RE)
        row = self.token_row(ws)
        self.assertEqual((row["token_type"], row["username"], row["api_key_id"], row["nonce"]),
                         ("websocket", "admin", None, None))
        self.assertEqual(row["created_at"], sim._utc_from_epoch(int(claims["iat"])))
        self.assertEqual(row["expires_at"], sim._utc_from_epoch(base + 3600))
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("admin", None))
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("admin", None))  # not consumed
        self.assertTrue(sim.principal_may_connect("admin", None))
        self.assertFalse(sim.principal_may_connect("ghost", None))
        self.assertFalse(sim.principal_may_connect("", None))
        self.assertIsNone(sim.verify_media_token(ws))

        status, mbody, www = sim.auth_media_token(f"Bearer {jwt_token}")
        self.assertEqual((status, www), (200, False))
        media = mbody["token"]
        self.assertRegex(media, TOKEN_RE)
        self.assertNotEqual(media, ws)
        row = self.token_row(media)
        self.assertEqual((row["token_type"], row["username"], row["api_key_id"], row["nonce"]),
                         ("media", "admin", None, None))
        self.assertEqual(row["created_at"], sim._utc_from_epoch(int(claims["iat"])))
        self.assertEqual(row["expires_at"], sim._utc_from_epoch(base + 3600))
        self.assertEqual(sim.verify_media_token(media), "admin")
        self.assertEqual(sim.verify_media_token(media), "admin")  # reusable
        self.assertIsNone(sim.verify_websocket_token_principal(media))

        # Valid just before expiry, invalid at and after expires_at (expires_at > now).
        sim._now = lambda: base + 3599
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("admin", None))
        self.assertEqual(sim.verify_media_token(media), "admin")
        sim._now = lambda: base + 3600
        self.assertIsNone(sim.verify_websocket_token_principal(ws))
        self.assertIsNone(sim.verify_media_token(media))
        sim._now = lambda: base + 9999
        self.assertIsNone(sim.verify_websocket_token_principal(ws))
        self.assertIsNone(sim.verify_media_token(media))

    def test_gates_ws_permission_vs_media_authenticated(self) -> None:
        self.setup_auth()
        # No credentials -> 401 + WWW-Authenticate for both endpoints.
        for fn in (sim.auth_ws_token, sim.auth_media_token):
            status, body, www = fn(None, None)
            self.assertEqual((status, body, www), (401, {"detail": "Authentication required"}, True))
            status, body, www = fn("Bearer bogus.token.value", None)
            self.assertEqual((status, body, www), (401, {"detail": "Could not validate credentials"}, True))
            status, body, www = fn(None, "bb_notarealkey0000")
            self.assertEqual(status, 401)

        # A signed-in user without websocket:connect may load media tokens but not mint WS tokens.
        self.make_user("limited", permissions=["printers:read"])
        limited_jwt = self.login("limited", USER_PASSWORD)
        status, body, www = sim.auth_ws_token(f"Bearer {limited_jwt}")
        self.assertEqual((status, body, www),
                         (403, {"detail": "Missing required permissions: websocket:connect"}, False))
        status, mbody, www = sim.auth_media_token(f"Bearer {limited_jwt}")
        self.assertEqual((status, www), (200, False))
        self.assertEqual(sim.verify_media_token(mbody["token"]), "limited")
        # ...and a media token is not a websocket credential.
        self.assertIsNone(sim.verify_websocket_token_principal(mbody["token"]))

        # Any default group (Viewers included) carries websocket:connect.
        groups = sim.groups_list()[1]
        viewers = next(g["id"] for g in groups if g["name"] == "Viewers")
        self.make_user("viewer", group_ids=[viewers])
        viewer_jwt = self.login("viewer", USER_PASSWORD)
        status, body, _ = sim.auth_ws_token(f"Bearer {viewer_jwt}")
        self.assertEqual(status, 200, body)
        self.assertEqual(sim.verify_websocket_token_principal(body["token"]), ("viewer", None))

    def test_permission_revocation_and_session_outliving(self) -> None:
        self.setup_auth()
        admin_jwt = self.login()
        ws_user, group = self.make_user("wsuser", permissions=["websocket:connect", "printers:read"])
        user_jwt = self.login("wsuser", USER_PASSWORD)
        status, body, _ = sim.auth_ws_token(f"Bearer {user_jwt}")
        self.assertEqual(status, 200, body)
        token = body["token"]
        self.assertEqual(sim.verify_websocket_token_principal(token), ("wsuser", None))
        self.assertTrue(sim.principal_may_connect("wsuser", None))

        # Losing websocket:connect invalidates the principal check, not the token lookup.
        status, _ = sim.groups_update(group["id"], {"permissions": ["printers:read"]})
        self.assertEqual(status, 200)
        self.assertEqual(sim.verify_websocket_token_principal(token), ("wsuser", None))
        self.assertFalse(sim.principal_may_connect("wsuser", None))
        self.assertEqual(sim.auth_ws_token(f"Bearer {user_jwt}")[0], 403)

        # Deactivating the user also fails the principal check (re-login is refused).
        status, _ = sim.users_update(ws_user["id"], {"is_active": False})
        self.assertEqual(status, 200)
        self.assertFalse(sim.principal_may_connect("wsuser", None))

        # A token minted before the current session began is outlived (password_changed_at).
        _, ws_body, _ = sim.auth_ws_token(f"Bearer {admin_jwt}")
        _, media_body, _ = sim.auth_media_token(f"Bearer {admin_jwt}")
        changed = "2030-01-01 00:00:00"
        con = sim.db_connect()
        try:
            con.execute("UPDATE users SET password_changed_at = ? WHERE username = 'admin'", (changed,))
            con.commit()
        finally:
            con.close()
        self.assertIsNone(sim.verify_websocket_token_principal(ws_body["token"]))
        self.assertIsNone(sim.verify_media_token(media_body["token"]))
        # Minted in the same second as the session start is still valid.
        con = sim.db_connect()
        try:
            con.execute("UPDATE auth_ephemeral_tokens SET created_at = ? WHERE token IN (?, ?)",
                        (changed, ws_body["token"], media_body["token"]))
            con.commit()
        finally:
            con.close()
        self.assertEqual(sim.verify_websocket_token_principal(ws_body["token"]), ("admin", None))
        self.assertEqual(sim.verify_media_token(media_body["token"]), "admin")
        # One second earlier is outlived; a token for a deleted user is outlived too.
        con = sim.db_connect()
        try:
            con.execute("UPDATE auth_ephemeral_tokens SET created_at = '2029-12-31 23:59:59' WHERE token = ?",
                        (ws_body["token"],))
            con.commit()
        finally:
            con.close()
        self.assertIsNone(sim.verify_websocket_token_principal(ws_body["token"]))

    def test_password_change_drops_tokens(self) -> None:
        self.setup_auth()
        jwt_token = self.login()
        _, ws_body, _ = sim.auth_ws_token(f"Bearer {jwt_token}")
        _, media_body, _ = sim.auth_media_token(f"Bearer {jwt_token}")
        status, body, www = sim.users_change_password(
            f"Bearer {jwt_token}", {"current_password": ADMIN_PASSWORD, "new_password": "NewAdmin123!"})
        self.assertEqual((status, body, www), (200, {"message": "Password changed successfully"}, False))
        self.assertIsNone(sim.verify_websocket_token_principal(ws_body["token"]))
        self.assertIsNone(sim.verify_media_token(media_body["token"]))
        con = sim.db_connect()
        try:
            left = con.execute(
                "SELECT count(*) FROM auth_ephemeral_tokens WHERE username = 'admin' "
                "AND token_type IN ('websocket', 'media')").fetchone()[0]
        finally:
            con.close()
        self.assertEqual(left, 0)
        # The revoked session JWT can neither mint new tokens nor stay valid.
        self.assertEqual(sim.auth_ws_token(f"Bearer {jwt_token}")[0], 401)
        self.assertEqual(sim.auth_media_token(f"Bearer {jwt_token}")[0], 401)
        self.login("admin", "NewAdmin123!")

    def test_api_key_ws_token_binding_and_media_tokens(self) -> None:
        self.setup_auth()
        admin_jwt = self.login()
        caller = self.admin_caller(admin_jwt)
        status, key = sim.api_keys_create(caller, {"name": "ws-key", "can_read_status": True})
        self.assertEqual(status, 201, key)
        full_key, key_id, prefix = key["key"], key["id"], key["key_prefix"]

        status, body, www = sim.auth_ws_token(None, full_key)
        self.assertEqual((status, www), (200, False))
        ws = body["token"]
        row = self.token_row(ws)
        self.assertEqual((row["token_type"], row["username"], row["api_key_id"], row["nonce"]),
                         ("websocket", "", key_id, prefix))
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("", key_id))
        self.assertTrue(sim.principal_may_connect("", key_id))
        self.assertIsNone(sim.verify_media_token(ws))

        # Bearer bb_... works like X-API-Key and binds to the same key.
        status, body2, _ = sim.auth_ws_token(f"Bearer {full_key}", None)
        self.assertEqual(status, 200, body2)
        self.assertEqual(sim.verify_websocket_token_principal(body2["token"]), ("", key_id))

        # API-key media tokens are anonymous (no per-row ownership identity).
        status, mbody, www = sim.auth_media_token(None, full_key)
        self.assertEqual((status, www), (200, False))
        row = self.token_row(mbody["token"])
        self.assertEqual((row["token_type"], row["username"], row["api_key_id"], row["nonce"]),
                         ("media", "", None, None))
        self.assertEqual(sim.verify_media_token(mbody["token"]), "")

        # Scope: websocket:connect maps to can_read_status; media-token is auth-only.
        status, weak = sim.api_keys_create(caller, {"name": "no-read", "can_read_status": False})
        self.assertEqual(status, 201, weak)
        status, body, www = sim.auth_ws_token(None, weak["key"])
        self.assertEqual((status, www), (403, False))
        self.assertIn("can_read_status", body["detail"])
        self.assertEqual(sim.auth_media_token(None, weak["key"])[0], 200)
        self.assertFalse(sim.principal_may_connect("", weak["id"]))

        # A disabled key kills its websocket token even if the row survives (prefix binding).
        con = sim.db_connect()
        try:
            con.execute("UPDATE api_keys SET enabled = 0 WHERE id = ?", (key_id,))
            con.commit()
        finally:
            con.close()
        self.assertIsNone(sim.verify_websocket_token_principal(ws))
        self.assertIsNone(sim.verify_websocket_token_principal(body2["token"]))
        self.assertFalse(sim.principal_may_connect("", key_id))
        # A token row whose recorded prefix differs from the current key is rejected.
        con = sim.db_connect()
        try:
            con.execute("UPDATE api_keys SET enabled = 1 WHERE id = ?", (key_id,))
            con.execute(
                "INSERT INTO auth_ephemeral_tokens (token, token_type, username, api_key_id, nonce, expires_at, created_at) "
                "VALUES (?, 'websocket', '', ?, ?, ?, CURRENT_TIMESTAMP)",
                ("stale-prefix-token", key_id, "bb_wrong...", sim._utc_from_epoch(sim._now() + 600)),
            )
            con.commit()
        finally:
            con.close()
        self.assertIsNone(sim.verify_websocket_token_principal("stale-prefix-token"))
        self.assertEqual(sim.verify_websocket_token_principal(ws), ("", key_id))  # re-enabled key works again


if __name__ == "__main__":
    unittest.main()
