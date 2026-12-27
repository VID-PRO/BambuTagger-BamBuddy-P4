"""Tests for the host simulator's auth core (tools/simulate_p4.py).

These pin the Phase-1b contract shared with the ESP32-P4 firmware
(components/bam_auth + main/http_api.cpp): passlib-compatible pbkdf2_sha256
hashes, HS256 JWTs with jti revocation, setup/login/me/logout/disable,
rate limiting and the upstream-compatible SQLite schema.
"""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

# Generated once with passlib 1.7.4: pbkdf2_sha256.hash("Admin123!").
PASSLIB_REF_HASH = "$pbkdf2-sha256$29000$lFJKaW3NOSeEsFZqTQmB0A$J8uhhJ2gxf8nvQWwdT6MdjXz2C42wNgIft.HH6L/Cds"
ADMIN_PASSWORD = "Admin123!"


class SimAuthTestCase(unittest.TestCase):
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

    def setup_admin(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD}
        )
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"auth_enabled": True, "admin_created": True})

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50"):
        return sim.auth_login({"username": username, "password": password}, ip)


class PasswordHashTests(SimAuthTestCase):
    def test_verifies_passlib_hash(self) -> None:
        self.assertTrue(sim.password_hash_verify(ADMIN_PASSWORD, PASSLIB_REF_HASH))
        self.assertFalse(sim.password_hash_verify("wrong", PASSLIB_REF_HASH))

    def test_created_hash_uses_passlib_format(self) -> None:
        encoded = sim.password_hash_create(ADMIN_PASSWORD)
        self.assertTrue(encoded.startswith("$pbkdf2-sha256$29000$"))
        self.assertEqual(len(encoded.split("$")), 5)
        self.assertTrue(sim.password_hash_verify(ADMIN_PASSWORD, encoded))
        self.assertFalse(sim.password_hash_verify(ADMIN_PASSWORD + "x", encoded))

    def test_rejects_malformed_hashes(self) -> None:
        for bad in ("", "plain", "$pbkdf2-sha256$0$AA$AA", "$pbkdf2-sha256$29000$!!$!!",
                    "$pbkdf2-sha256$29000$AAAA$AAAA", "$other$29000$AAAA$AAAA"):
            self.assertFalse(sim.password_hash_verify("x", bad), bad)

    def test_roundtrip_is_not_deterministic(self) -> None:
        a = sim.password_hash_create(ADMIN_PASSWORD)
        b = sim.password_hash_create(ADMIN_PASSWORD)
        self.assertNotEqual(a, b)


class JwtTests(SimAuthTestCase):
    def test_claims_and_tamper_detection(self) -> None:
        token = sim.jwt_create("admin", 1_800_000_000, 60, "abc123")
        claims = sim.jwt_decode_verify(token)
        self.assertEqual(claims, {"sub": "admin", "jti": "abc123", "iat": 1_800_000_000, "exp": 1_800_003_600})

        header, payload, signature = token.split(".")
        forged_payload = sim._b64url_encode(
            sim.json.dumps({"sub": "evil", "exp": 1_800_003_600, "jti": "abc123", "iat": 1_800_000_000}).encode()
        )
        self.assertIsNone(sim.jwt_decode_verify(f"{header}.{forged_payload}.{signature}"))
        # Flip the first base64url character (always to a different one). The
        # final character of a 32-byte signature only carries 4 significant
        # bits (the low 2 bits are ignored padding), so flipping it can decode
        # to the very same bytes and is not a reliable tamper.
        flipped = "A" if signature[0] != "A" else "B"
        tampered_signature = flipped + signature[1:]
        self.assertNotEqual(tampered_signature, signature)
        self.assertIsNone(sim.jwt_decode_verify(f"{header}.{payload}.{tampered_signature}"))
        self.assertIsNone(sim.jwt_decode_verify(token, secret="other-secret"))
        # alg=none style header must be rejected even when correctly signed.
        none_header = sim._b64url_encode(b'{"alg":"none","typ":"JWT"}')
        self.assertIsNone(sim.jwt_decode_verify(f"{none_header}.{payload}.{signature}"))
        self.assertIsNone(sim.jwt_decode_verify("not-a-jwt"))


class AuthFlowTests(SimAuthTestCase):
    def test_status_before_setup(self) -> None:
        self.assertEqual(sim.auth_status(), {"auth_enabled": False, "requires_setup": True})
        status, body = sim.auth_setup({"auth_enabled": False})
        self.assertEqual((status, body), (200, {"auth_enabled": False, "admin_created": False}))
        self.assertEqual(sim.auth_status(), {"auth_enabled": False, "requires_setup": False})

    def test_default_groups_seeded_from_upstream_json(self) -> None:
        con = sim.db_connect()
        try:
            names = [r["name"] for r in con.execute("SELECT name FROM groups ORDER BY name")]
            admin_group = con.execute("SELECT * FROM groups WHERE name='Administrators'").fetchone()
            version = con.execute("SELECT value FROM bam_meta WHERE key='schema_version'").fetchone()[0]
            tables = con.execute(
                "SELECT count(*) FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'"
            ).fetchone()[0]
        finally:
            con.close()
        self.assertEqual(names, ["Administrators", "Operators", "Viewers"])
        self.assertEqual(admin_group["is_system"], 1)
        self.assertGreater(len(sim.json.loads(admin_group["permissions"])), 100)
        self.assertEqual(version, "14")
        self.assertEqual(tables, 29)

    def test_setup_validation(self) -> None:
        status, body = sim.auth_setup({"auth_enabled": True})
        self.assertEqual(status, 400)
        self.assertIn("Admin username and password are required", body["detail"])

        for password, expected in (
            ("alllower1!", "uppercase"),
            ("ALLUPPER1!", "lowercase"),
            ("NoDigits!!", "digit"),
            ("NoSpecial1", "special"),
        ):
            status, body = sim.auth_setup(
                {"auth_enabled": True, "admin_username": "admin", "admin_password": password}
            )
            self.assertEqual(status, 400, password)
            self.assertIn(expected, body["detail"])

        status, _ = sim.auth_setup({"auth_enabled": "yes"})
        self.assertEqual(status, 422)

        self.setup_admin()
        status, body = sim.auth_setup({"auth_enabled": True})
        self.assertEqual(status, 403)
        self.assertIn("already configured", body["detail"])
        self.assertEqual(sim.auth_status(), {"auth_enabled": True, "requires_setup": False})

    def test_login_me_logout_flow(self) -> None:
        status, body, www = self.login()
        self.assertEqual((status, body["detail"]), (400, "Authentication is not enabled"))
        self.assertFalse(www)

        self.setup_admin()

        status, body, www = self.login(password="wrong")
        self.assertEqual((status, body["detail"]), (401, "Incorrect username or password"))
        self.assertTrue(www)

        status, body, www = self.login(username="ADMIN")
        self.assertEqual(status, 200, body)
        self.assertFalse(www)
        self.assertEqual(body["token_type"], "bearer")
        self.assertFalse(body["requires_2fa"])
        self.assertIsNone(body["pre_auth_token"])
        user = body["user"]
        self.assertEqual(user["username"], "admin")
        self.assertTrue(user["is_admin"])
        self.assertEqual(user["role"], "admin")
        self.assertEqual(user["auth_source"], "local")
        self.assertIsNone(user["email"])
        self.assertIsNone(user["filament_policies"])
        self.assertEqual([g["name"] for g in user["groups"]], ["Administrators"])
        self.assertEqual(user["permissions"], sorted(user["permissions"]))
        self.assertIn("settings:update", user["permissions"])
        self.assertNotIn(" ", user["created_at"])
        self.assertIn("T", user["created_at"])

        token = body["access_token"]
        self.assertEqual(token.count("."), 2)

        status, me, www = sim.auth_me(f"Bearer {token}")
        self.assertEqual(status, 200)
        self.assertEqual(me, user)
        self.assertFalse(www)

        # Missing / malformed credentials.
        self.assertEqual(sim.auth_me(None)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(sim.auth_me("Bearer nope")[:2], (401, {"detail": "Could not validate credentials"}))
        self.assertEqual(sim.auth_me("Bearer bb_abc")[:2], (401, {"detail": "Invalid API key"}))

        # Logout revokes the jti; the same token is rejected afterwards.
        status, body = sim.auth_logout(f"Bearer {token}")
        self.assertEqual((status, body), (200, {"message": "Logged out successfully"}))
        self.assertEqual(sim.auth_me(f"Bearer {token}")[:2], (401, {"detail": "Could not validate credentials"}))
        # Logout without/with invalid token is still 200 (idempotent).
        self.assertEqual(sim.auth_logout(None), (200, {"message": "Logged out successfully"}))

        # A fresh login yields a different jti and works again.
        status, body, _ = self.login()
        self.assertEqual(status, 200)
        self.assertNotEqual(body["access_token"], token)
        self.assertEqual(sim.auth_me(f"Bearer {body['access_token']}")[0], 200)

    def test_expired_token_rejected_but_logout_still_revokes(self) -> None:
        self.setup_admin()
        expired = sim.jwt_create("admin", sim._now() - 7200, 60, "expiredjti0001")
        self.assertEqual(sim.auth_me(f"Bearer {expired}")[:2], (401, {"detail": "Could not validate credentials"}))
        status, _ = sim.auth_logout(f"Bearer {expired}")
        self.assertEqual(status, 200)
        con = sim.db_connect()
        try:
            row = con.execute(
                "SELECT token_type, username FROM auth_ephemeral_tokens WHERE token='expiredjti0001'"
            ).fetchone()
        finally:
            con.close()
        self.assertEqual((row["token_type"], row["username"]), ("revoked_jti", "admin"))

    def test_rate_limit_per_username_and_success_clears(self) -> None:
        self.setup_admin()
        for _ in range(4):
            self.assertEqual(self.login(password="wrong")[0], 401)
        # Successful login clears the failure bucket.
        self.assertEqual(self.login()[0], 200)
        for _ in range(9):
            self.assertEqual(self.login(password="wrong")[0], 401)
        self.assertEqual(self.login()[0], 200)  # 9 failures still below 10

        for _ in range(10):
            status, _, _ = self.login(password="wrong", ip="10.0.0.1")
            self.assertEqual(status, 401)
        status, body, _ = self.login(ip="10.0.0.1")  # correct password, but username bucket locked
        self.assertEqual(status, 429)
        self.assertEqual(body["detail"], "Too many failed attempts. Please try again later.")
        # A different username from another IP still works (rate limit is per bucket).
        status, _, _ = sim.auth_login({"username": "admin", "password": "wrong"}, "10.0.0.2")
        self.assertEqual(status, 429)

    def test_per_ip_bucket(self) -> None:
        self.setup_admin()
        for i in range(20):
            self.assertEqual(self.login(username=f"user{i}", password="wrong", ip="10.9.9.9")[0], 401)
        # 20 failures from the same IP lock the IP even for the real admin username.
        status, body, _ = self.login(ip="10.9.9.9")
        self.assertEqual(status, 429)
        # Another IP is unaffected for the admin username (no username failures yet).
        self.assertEqual(self.login(ip="10.9.9.10")[0], 200)

    def test_disable_requires_admin(self) -> None:
        self.setup_admin()
        con = sim.db_connect()
        try:
            con.execute(
                "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, "
                "updated_at, password_changed_at) VALUES ('bob', NULL, ?, 'user', 'local', 1, CURRENT_TIMESTAMP, "
                "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (sim.password_hash_create("Bobpass1!"),),
            )
            bob_id = con.execute("SELECT id FROM users WHERE username='bob'").fetchone()[0]
            con.execute(
                "INSERT INTO user_groups (user_id, group_id) SELECT ?, id FROM groups WHERE name='Viewers'", (bob_id,)
            )
            con.commit()
        finally:
            con.close()

        bob_token = self.login("bob", "Bobpass1!")[1]["access_token"]
        status, body, www = sim.auth_disable(f"Bearer {bob_token}")
        self.assertEqual((status, body["detail"]), (403, "Only admins can disable authentication"))
        self.assertFalse(www)

        admin_token = self.login()[1]["access_token"]
        self.assertEqual(sim.auth_disable(None)[:2], (401, {"detail": "Authentication required"}))
        status, body, www = sim.auth_disable(f"Bearer {admin_token}")
        self.assertEqual(status, 200)
        self.assertEqual(body, {"message": "Authentication disabled successfully", "auth_enabled": False})
        self.assertEqual(sim.auth_status(), {"auth_enabled": False, "requires_setup": False})
        self.assertEqual(self.login()[0], 400)

    def test_token_survives_simulated_reboot(self) -> None:
        self.setup_admin()
        token = self.login()[1]["access_token"]
        secret = sim.STATE["jwt_secret"]
        # Simulated reboot: drop RAM state, reload DB + persisted secret.
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.assertEqual(sim.STATE["jwt_secret"], secret)
        self.assertEqual(sim.auth_me(f"Bearer {token}")[0], 200)

    def test_no_sd_card(self) -> None:
        sim.STATE["sd_mounted"] = False
        self.assertEqual(sim.auth_status(), {"auth_enabled": False, "requires_setup": True})
        self.assertEqual(sim.auth_setup({"auth_enabled": True})[0], 503)
        self.assertEqual(self.login()[:2], (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.auth_me("Bearer x")[:2], (503, {"detail": sim.STORAGE_NOT_READY}))
        self.assertEqual(sim.auth_logout("Bearer x"), (200, {"message": "Logged out successfully"}))
        self.assertEqual(sim.auth_disable(None)[0], 503)


if __name__ == "__main__":
    unittest.main()
