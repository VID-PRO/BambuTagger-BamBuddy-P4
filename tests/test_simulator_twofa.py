"""Tests for Phase-1d TOTP 2FA in the host simulator (tools/simulate_p4.py).

Pins the contract shared with components/bam_auth/bam_auth_totp.cpp and the
upstream api/routes/mfa.py TOTP subset: setup/enable/disable/regenerate backup
codes, login pre-auth challenge, verify (TOTP + backup codes), replay guard.
"""
from __future__ import annotations

import base64
import hashlib
import re
import struct
import sys
import tempfile
import time
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"


def decode_gray_png(blob: bytes) -> tuple[int, int, list[bytes]]:
    """Decodes the simulator's filter-0 8-bit grayscale PNGs (no external libs)."""
    assert blob[:8] == b"\x89PNG\r\n\x1a\n", blob[:8]
    width = height = 0
    idat = b""
    pos = 8
    while pos < len(blob):
        length = struct.unpack(">I", blob[pos:pos + 4])[0]
        tag = blob[pos + 4:pos + 8]
        data = blob[pos + 8:pos + 8 + length]
        crc = struct.unpack(">I", blob[pos + 8 + length:pos + 12 + length])[0]
        assert crc == (zlib.crc32(tag + data) & 0xFFFFFFFF), tag
        if tag == b"IHDR":
            width, height, depth, ctype, comp, filt, interlace = struct.unpack(">IIBBBBB", data)
            assert (depth, ctype, comp, filt, interlace) == (8, 0, 0, 0, 0)
        elif tag == b"IDAT":
            idat += data
        pos += 12 + length
    raw = zlib.decompress(idat)
    assert len(raw) == height * (width + 1), (len(raw), width, height)
    rows: list[bytes] = []
    for y in range(height):
        assert raw[y * (width + 1)] == 0  # filter type None
        rows.append(raw[y * (width + 1) + 1:(y + 1) * (width + 1)])
    return width, height, rows
# RFC 6238 test secret "12345678901234567890" (SHA-1 test vector).
RFC_SECRET_B32 = "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"


class TwoFATestCase(unittest.TestCase):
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
        self.shift = 0
        sim._now = lambda: int(time.time()) + self.shift

    def tearDown(self) -> None:
        sim._now = self._orig_now
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    def setup_admin(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD}
        )
        self.assertEqual(status, 200, body)

    def login(self) -> tuple[int, dict, bool]:
        return sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")

    def token(self) -> str:
        status, body, _ = self.login()
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def next_code(self, secret: str) -> str:
        """Moves the simulated clock one 30 s step forward and returns its TOTP code."""
        self.shift += 30
        code = sim.totp_code_for_counter(secret, sim._now() // 30)
        self.assertIsNotNone(code)
        return code

    def enable_2fa(self) -> tuple[str, str, list[str]]:
        token = self.token()
        status, setup, _ = sim.auth_2fa_totp_setup(f"Bearer {token}", {})
        self.assertEqual(status, 200, setup)
        secret = setup["secret"]
        code = self.next_code(secret)
        status, body, _ = sim.auth_2fa_totp_enable(f"Bearer {token}", {"code": code})
        self.assertEqual(status, 200, body)
        return token, secret, body["backup_codes"]


class TotpEngineTests(TwoFATestCase):
    def test_rfc6238_vectors(self) -> None:
        # RFC 6238 Appendix B (SHA-1, 8 digits): T=59 -> 94287082, T=1111111109 -> 07081804.
        # pyotp/Bambuddy use the last 6 digits (mod 1e6).
        self.assertEqual(sim.totp_code_for_counter(RFC_SECRET_B32, 59 // 30), "287082")
        self.assertEqual(sim.totp_code_for_counter(RFC_SECRET_B32, 1111111109 // 30), "081804")
        self.assertEqual(sim.totp_code_for_counter(RFC_SECRET_B32, -1), None)
        self.assertEqual(sim.totp_match_counter(RFC_SECRET_B32, "287082", now=59), 1)
        # Window +-1 step: the code for step 1 matches at step 2 (now=60..89) and step 0 (now<30).
        self.assertEqual(sim.totp_match_counter(RFC_SECRET_B32, "287082", now=60), 1)
        self.assertEqual(sim.totp_match_counter(RFC_SECRET_B32, "287082", now=29), 1)
        self.assertIsNone(sim.totp_match_counter(RFC_SECRET_B32, "287082", now=90))
        self.assertIsNone(sim.totp_match_counter(RFC_SECRET_B32, "28708", now=59))
        self.assertIsNone(sim.totp_match_counter(RFC_SECRET_B32, "abcdef", now=59))

    def test_base32_roundtrip(self) -> None:
        data = bytes(range(20))
        encoded = sim._b32_encode(data)
        self.assertEqual(len(encoded), 32)
        self.assertEqual(sim._b32_decode(encoded), data)
        self.assertEqual(sim._b32_decode(encoded.lower()), data)
        self.assertIsNone(sim._b32_decode("not-base32!"))
        secret = sim.totp_generate_secret()
        self.assertEqual(len(secret), 32)
        self.assertTrue(re.fullmatch(r"[A-Z2-7]{32}", secret))


class TwoFAFlowTests(TwoFATestCase):
    def test_status_requires_jwt(self) -> None:
        self.setup_admin()
        self.assertEqual(sim.auth_2fa_status(None)[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(sim.auth_2fa_status("Bearer bb_abc")[0], 401)
        self.assertEqual(sim.auth_2fa_status("Bearer bogus")[0], 401)
        status, body, www = sim.auth_2fa_status(f"Bearer {self.token()}")
        self.assertEqual((status, body, www), (200, {"totp_enabled": False, "email_otp_enabled": False, "backup_codes_remaining": 0}, False))

    def test_qr_encoder_reference_vectors(self) -> None:
        # Matrix SHA-256 pins the byte-mode ECC-M encoder (verified identical to
        # python-qrcode 8.3.1 for each version 1..12 and all masks).
        cases = [
            ("otpauth://totp/Bambuddy%3Aadmin?secret=JBSWY3DPEHPK3PXPJBSWY3DPEHPK3PXP&issuer=Bambuddy",
             6, 41, "4a09b9b858e651b53fb382bcbb59a7014882364eab08b97c4d266ea1056f189a"),
            ("a" * 287, 12, 65, "fcc00dd96f067e6732d3890b2d4cf566358ee13532ef0819aa7a882cbb4c800f"),
            ("aaaaaaaaaaaaaaa", 2, 25, "1ff28dc40751f44298d179fb7f3d8f732e2c62034985299e5d768df0263f59d9"),
        ]
        for uri, version, size, digest in cases:
            res = sim.qr_encode_modules(uri)
            self.assertIsNotNone(res)
            got_version, modules = res
            self.assertEqual((got_version, len(modules)), (version, size))
            text = "\n".join("".join("1" if cell else "0" for cell in row) for row in modules)
            self.assertEqual(hashlib.sha256(text.encode()).hexdigest(), digest, uri[:20])
        self.assertIsNone(sim.qr_encode_modules("a" * 288))  # beyond version 12-M byte capacity
        small = sim.qr_encode_modules("aaaaaaaaaaaaaaa")[1]
        png = sim.qr_png_bytes(small)
        width, height, rows = decode_gray_png(png)
        self.assertEqual((width, height), ((25 + 4) * 6, (25 + 4) * 6))
        self.assertEqual(rows[0][0], 255)
        self.assertEqual(rows[2 * 6][2 * 6], 0 if small[0][0] else 255)  # top-left finder corner

    def test_setup_enable_login_verify_replay_and_backup(self) -> None:
        self.setup_admin()
        token = self.token()

        status, setup, _ = sim.auth_2fa_totp_setup(f"Bearer {token}", None)
        self.assertEqual(status, 200, setup)
        secret = setup["secret"]
        self.assertTrue(re.fullmatch(r"[A-Z2-7]{32}", secret))
        self.assertEqual(setup["issuer"], "Bambuddy")
        self.assertTrue(setup["otpauth_uri"].startswith(f"otpauth://totp/Bambuddy%3Aadmin?secret={secret}&issuer=Bambuddy"))
        # qr_code_b64 is a base64 PNG (box_size=6, border=2, ECC M) of the URI.
        qr_uri = setup["otpauth_uri"]
        version, modules = sim.qr_encode_modules(qr_uri)
        self.assertEqual((version, len(modules)), (6, 41))
        png = base64.b64decode(setup["qr_code_b64"], validate=True)
        width, height, rows = decode_gray_png(png)
        dim = (len(modules) + 4) * 6
        self.assertEqual((width, height), (dim, dim))
        self.assertEqual(png[:8], b"\x89PNG\r\n\x1a\n")
        for my, row in enumerate(modules):
            for mx, dark in enumerate(row):
                px = (2 + mx) * 6 + 3
                py = (2 + my) * 6 + 3
                self.assertEqual(rows[py][px], 0 if dark else 255)
        self.assertEqual(rows[0][0], 255)  # quiet zone
        self.assertEqual(rows[dim - 1][dim - 1], 255)
        status, body, _ = sim.auth_2fa_status(f"Bearer {token}")
        self.assertFalse(body["totp_enabled"])  # still pending

        status, body, _ = sim.auth_2fa_totp_enable(f"Bearer {token}", {"code": "12ab"})
        self.assertEqual((status, body["detail"]), (422, "TOTP code must be exactly 6 digits"))

        good = self.next_code(secret)
        bad = f"{(int(good) + 1) % 1000000:06d}"
        status, body, _ = sim.auth_2fa_totp_enable(f"Bearer {token}", {"code": bad})
        self.assertEqual((status, body["detail"]), (400, "Invalid TOTP code"))
        # Replay of the just-used code for setup/enable is rejected once enabled.
        status, body, _ = sim.auth_2fa_totp_enable(f"Bearer {token}", {"code": good})
        self.assertEqual(status, 200, body)
        self.assertEqual(body["message"], "TOTP enabled successfully. Store your backup codes in a safe place.")
        codes = body["backup_codes"]
        self.assertEqual(len(codes), 10)
        self.assertEqual(len(set(codes)), 10)
        self.assertTrue(all(re.fullmatch(r"[A-Z0-9]{8}", c) for c in codes))

        status, st, _ = sim.auth_2fa_status(f"Bearer {token}")
        self.assertEqual(st, {"totp_enabled": True, "email_otp_enabled": False, "backup_codes_remaining": 10})

        # Login now returns a 2FA challenge instead of a token.
        status, login, www = self.login()
        self.assertEqual(status, 200)
        self.assertEqual(login["requires_2fa"], True)
        self.assertIsNone(login["access_token"])
        self.assertIsNone(login["user"])
        self.assertEqual(login["two_fa_methods"], ["totp", "backup"])
        pre_token = login["pre_auth_token"]
        self.assertFalse(www)

        # Replaying the enable code is rejected (replay guard).
        status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": good})
        self.assertEqual((status, body["detail"]), (400, "TOTP code already used"))

        # Invalid inputs.
        self.assertEqual(sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": "abc"})[:2],
                         (422, {"detail": "Code must be 6-8 alphanumeric characters"}))
        self.assertEqual(sim.auth_2fa_verify({"pre_auth_token": "nope", "code": "123456"})[:2],
                         (401, {"detail": "Invalid or expired pre-auth token"}))
        status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": "000000"})
        if good != "000000":
            self.assertEqual((status, body["detail"]), (401, "Invalid TOTP code"))
        status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": "123456", "method": "email"})
        self.assertEqual((status, body["detail"]), (401, "No valid OTP code found. Request a new one."))

        # Valid TOTP code from the next step completes the login.
        code2 = self.next_code(secret)
        status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": code2, "method": "totp"})
        self.assertEqual(status, 200, body)
        self.assertEqual(body["token_type"], "bearer")
        self.assertTrue(body["access_token"].count(".") == 2)
        self.assertEqual(body["user"]["username"], "admin")
        self.assertIsNotNone(sim._resolve_token_user(body["access_token"]))
        # The pre-auth token was consumed.
        self.assertEqual(sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": code2})[:2],
                         (401, {"detail": "Invalid or expired pre-auth token"}))

        # Backup code login (lowercase input is normalised) consumes the code.
        _, login2, _ = self.login()
        status, body, _ = sim.auth_2fa_verify(
            {"pre_auth_token": login2["pre_auth_token"], "code": codes[0].lower(), "method": "backup"}
        )
        self.assertEqual(status, 200, body)
        self.assertEqual(body["user"]["username"], "admin")
        status, st, _ = sim.auth_2fa_status(f"Bearer {body['access_token']}")
        self.assertEqual(st["backup_codes_remaining"], 9)
        # Reusing the same backup code fails.
        _, login3, _ = self.login()
        self.assertEqual(sim.auth_2fa_verify(
            {"pre_auth_token": login3["pre_auth_token"], "code": codes[0], "method": "backup"}
        )[:2], (401, {"detail": "Invalid backup code"}))
        # Another backup code still works with the same (not consumed on failure) pre-auth token.
        status, body, _ = sim.auth_2fa_verify(
            {"pre_auth_token": login3["pre_auth_token"], "code": codes[1], "method": "backup"}
        )
        self.assertEqual(status, 200, body)
        jwt_token = body["access_token"]

        # Regenerate backup codes (requires a valid backup code or TOTP code).
        status, body, _ = sim.auth_2fa_totp_regenerate(f"Bearer {jwt_token}", {"code": "WRONG123"})
        self.assertEqual((status, body["detail"]), (400, "Invalid TOTP or backup code"))
        status, body, _ = sim.auth_2fa_totp_regenerate(f"Bearer {jwt_token}", {"code": codes[2]})
        self.assertEqual(status, 200, body)
        self.assertEqual(len(body["backup_codes"]), 10)
        self.assertEqual(body["message"], "Backup codes regenerated. Store them safely \u2014 they will not be shown again.")
        new_codes = body["backup_codes"]
        # Old unused code no longer works.
        _, login4, _ = self.login()
        self.assertEqual(sim.auth_2fa_verify(
            {"pre_auth_token": login4["pre_auth_token"], "code": codes[3], "method": "backup"}
        )[0], 401)
        # New codes work.
        status, body, _ = sim.auth_2fa_verify(
            {"pre_auth_token": login4["pre_auth_token"], "code": new_codes[0], "method": "backup"}
        )
        self.assertEqual(status, 200, body)

        # Setup replacement while active requires the current TOTP code.
        status, body, _ = sim.auth_2fa_totp_setup(f"Bearer {jwt_token}", {})
        self.assertEqual((status, body["detail"]), (400, "Current TOTP code required to replace an active authenticator"))
        code3 = self.next_code(secret)
        status, body, _ = sim.auth_2fa_totp_setup(f"Bearer {jwt_token}", {"code": code3})
        self.assertEqual(status, 200, body)
        secret2 = body["secret"]
        self.assertNotEqual(secret, secret2)

        # Replacing the active secret disables 2FA until the new pending secret is enabled.
        status, login5, _ = self.login()
        self.assertFalse(login5["requires_2fa"])
        self.assertTrue(login5["access_token"])
        code4 = self.next_code(secret2)
        status, enable2, _ = sim.auth_2fa_totp_enable(f"Bearer {jwt_token}", {"code": code4})
        self.assertEqual(status, 200, enable2)
        codes2 = enable2["backup_codes"]

        # Disable: old backup codes are gone, wrong codes fail, a fresh backup code works.
        status, body, _ = sim.auth_2fa_totp_disable(f"Bearer {jwt_token}", {"code": new_codes[1]})
        self.assertEqual((status, body["detail"]), (400, "Invalid code"))
        status, body, _ = sim.auth_2fa_totp_disable(f"Bearer {jwt_token}", {"code": "WRONG999"})
        self.assertEqual((status, body["detail"]), (400, "Invalid code"))
        status, body, _ = sim.auth_2fa_totp_disable(f"Bearer {jwt_token}", {"code": codes2[0]})
        self.assertEqual((status, body), (200, {"message": "TOTP disabled"}))
        status, st, _ = sim.auth_2fa_status(f"Bearer {jwt_token}")
        self.assertEqual(st, {"totp_enabled": False, "email_otp_enabled": False, "backup_codes_remaining": 0})
        # Login without 2FA returns a token directly again.
        status, body, _ = self.login()
        self.assertFalse(body["requires_2fa"])
        self.assertTrue(body["access_token"])

    def test_disable_requires_enabled_totp(self) -> None:
        self.setup_admin()
        token = self.token()
        self.assertEqual(sim.auth_2fa_totp_disable(f"Bearer {token}", {"code": "123456"})[:2],
                         (400, {"detail": "TOTP is not enabled"}))
        self.assertEqual(sim.auth_2fa_totp_regenerate(f"Bearer {token}", {"code": "123456"})[:2],
                         (400, {"detail": "TOTP is not enabled"}))
        self.assertEqual(sim.auth_2fa_totp_enable(f"Bearer {token}", {"code": "123456"})[:2],
                         (400, {"detail": "TOTP setup not initiated. Call /auth/2fa/totp/setup first."}))

    def test_challenge_cookie_binding(self) -> None:
        self.setup_admin()
        self.enable_2fa()
        _, login, _ = self.login()
        pre_token = login["pre_auth_token"]

        # Simulate the HTTP layer binding the token to a challenge cookie.
        import secrets as _secrets

        challenge = _secrets.token_urlsafe(32)
        con = sim.db_connect()
        try:
            con.execute("UPDATE auth_ephemeral_tokens SET challenge_id = ? WHERE token = ?", (challenge, pre_token))
            con.commit()
        finally:
            con.close()
        # Need a fresh code for the current step (+1).
        con = db = sim.db_connect()
        try:
            secret = con.execute("SELECT secret FROM user_totp WHERE user_id = 1").fetchone()["secret"]
        finally:
            con.close()
        code = self.next_code(secret)
        # Missing or wrong cookie is rejected without consuming the token.
        self.assertEqual(sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": code})[:2],
                         (401, {"detail": "Invalid or expired pre-auth token"}))
        self.assertEqual(sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": code}, challenge="wrong")[:2],
                         (401, {"detail": "Invalid or expired pre-auth token"}))
        status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": code}, challenge=challenge)
        self.assertEqual(status, 200, body)
        self.assertNotIn("code", body)

    def test_verify_rate_limit(self) -> None:
        self.setup_admin()
        self.enable_2fa()
        _, login, _ = self.login()
        pre_token = login["pre_auth_token"]
        for _ in range(5):
            status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": "000000"})
            self.assertEqual(status, 401, body)
        status, body, _ = sim.auth_2fa_verify({"pre_auth_token": pre_token, "code": "000000"})
        self.assertEqual((status, body["detail"]), (429, "Too many failed attempts. Please try again later."))


if __name__ == "__main__":
    unittest.main()
