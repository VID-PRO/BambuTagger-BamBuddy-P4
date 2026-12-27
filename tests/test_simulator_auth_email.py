"""SMTP, advanced auth, password reset, email OTP and TOTP secret encryption.

Covers the Phase-1e rest slice in the simulator against the pinned upstream
contracts (api/routes/auth.py, api/routes/mfa.py, services/email_service.py,
core/encryption.py). Uses a tiny local fake SMTP server so no real mail is sent.
"""
from __future__ import annotations

import email
import email.policy
import importlib.util
import json
import re
import socket
import socketserver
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


class _SmtpServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, addr, handler) -> None:
        super().__init__(addr, handler)
        self.messages: list[bytes] = []


class _SmtpHandler(socketserver.StreamRequestHandler):
    def handle(self) -> None:  # noqa: C901 - tiny protocol switch
        self.wfile.write(b"220 fake ESMTP\r\n")
        while True:
            line = self.rfile.readline()
            if not line:
                break
            cmd = line.decode("utf-8", "replace").strip()
            upper = cmd.upper()
            if upper.startswith("EHLO"):
                self.wfile.write(b"250-fake\r\n250 OK\r\n")
            elif upper.startswith("HELO"):
                self.wfile.write(b"250 OK\r\n")
            elif upper.startswith("MAIL FROM") or upper.startswith("RCPT TO"):
                self.wfile.write(b"250 OK\r\n")
            elif upper == "DATA":
                self.wfile.write(b"354 End data with <CR><LF>.<CR><LF>\r\n")
                chunks: list[bytes] = []
                while True:
                    data_line = self.rfile.readline()
                    if not data_line or data_line in (b".\r\n", b".\n"):
                        break
                    if data_line.startswith(b".."):
                        data_line = data_line[1:]
                    chunks.append(data_line)
                self.server.messages.append(b"".join(chunks))
                self.wfile.write(b"250 OK\r\n")
            elif upper == "QUIT":
                self.wfile.write(b"221 Bye\r\n")
                break
            else:
                self.wfile.write(b"250 OK\r\n")


class AuthEmailTestCase(unittest.TestCase):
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
        self.smtp = _SmtpServer(("127.0.0.1", 0), _SmtpHandler)
        self.smtp_port = self.smtp.server_address[1]
        self.smtp_thread = threading.Thread(target=self.smtp.serve_forever, daemon=True)
        self.smtp_thread.start()
        self.token = self.login("admin", ADMIN_PASSWORD)
        self.admin_id = self.db_user_id("admin")
        self.set_email("admin", "admin@example.test")

    def tearDown(self) -> None:
        self.smtp.shutdown()
        self.smtp.server_close()
        self.smtp_thread.join(timeout=5)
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
        assert body.get("access_token")
        return str(body["access_token"])

    def db_user_id(self, username: str) -> int:
        con = sim.db_connect()
        try:
            return int(con.execute("SELECT id FROM users WHERE username = ?", (username,)).fetchone()[0])
        finally:
            con.close()

    def set_email(self, username: str, email_addr: str | None) -> None:
        con = sim.db_connect()
        try:
            con.execute("UPDATE users SET email = ? WHERE username = ?", (email_addr, username))
            con.commit()
        finally:
            con.close()

    def smtp_config(self, **overrides: object) -> dict:
        config = {
            "smtp_host": "127.0.0.1",
            "smtp_port": self.smtp_port,
            "smtp_security": "none",
            "smtp_auth_enabled": False,
            "smtp_from_email": "bambuddy@example.test",
            "smtp_from_name": "BambuTagger Test",
        }
        config.update(overrides)
        return config

    def save_smtp(self, **overrides: object) -> None:
        status, body, _ = self.send("POST", "/api/v1/auth/smtp", self.smtp_config(**overrides), self.token)
        self.assertEqual(status, 200, body)

    def enable_advanced(self) -> None:
        self.save_smtp()
        status, body, _ = self.send("POST", "/api/v1/auth/advanced-auth/enable", None, self.token)
        self.assertEqual(status, 200, body)

    def create_user(self, username: str, password: str, email_addr: str | None = None) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, "
                "updated_at, password_changed_at) VALUES (?, ?, ?, 'user', 'local', 1, CURRENT_TIMESTAMP, "
                "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (username, email_addr, sim.password_hash_create(password)),
            )
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def last_message(self) -> email.message.EmailMessage:
        self.assertTrue(self.smtp.messages, "no SMTP message captured")
        msg = email.message_from_bytes(self.smtp.messages[-1], policy=email.policy.default)
        return msg

    def plain_text(self, msg) -> str:
        part = msg.get_body(preferencelist=("plain",))
        return part.get_content() if part is not None else ""

    def extract_code(self, text: str, label: str) -> str:
        match = re.search(label + r"\s*(\d{6})", text)
        self.assertIsNotNone(match, text)
        return match.group(1)

    # -- SMTP settings ---------------------------------------------------------
    def test_smtp_settings_crud_validation_and_password_keep(self) -> None:
        status, body, _ = self.send("GET", "/api/v1/auth/smtp", token=self.token)
        self.assertEqual((status, body), (200, None))

        # Non-admin and anonymous are refused.
        self.assertEqual(self.send("GET", "/api/v1/auth/smtp")[0], 401)
        self.create_user("bob", "Bobpass123!")
        bob = self.login("bob", "Bobpass123!")
        self.assertEqual(self.send("GET", "/api/v1/auth/smtp", token=bob)[0], 403)
        self.assertEqual(self.send("POST", "/api/v1/auth/smtp", self.smtp_config(), bob)[0], 403)

        # Invalid schemas -> 422.
        for bad in ({"smtp_host": "127.0.0.1"},  # missing required fields
                    self.smtp_config(smtp_port="25"),
                    self.smtp_config(smtp_port=True),
                    self.smtp_config(smtp_security="tls"),
                    self.smtp_config(smtp_auth_enabled="yes")):
            self.assertEqual(self.send("POST", "/api/v1/auth/smtp", bad, self.token)[0], 422, bad)

        saved = self.smtp_config(smtp_password="s3cret", smtp_auth_enabled=True)
        status, body, _ = self.send("POST", "/api/v1/auth/smtp", saved, self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body, {"message": "SMTP settings saved successfully"})

        status, body, _ = self.send("GET", "/api/v1/auth/smtp", token=self.token)
        self.assertEqual(status, 200)
        self.assertEqual(body["smtp_host"], "127.0.0.1")
        self.assertEqual(body["smtp_port"], self.smtp_port)
        self.assertEqual(body["smtp_security"], "none")
        self.assertTrue(body["smtp_auth_enabled"])
        self.assertIsNone(body["smtp_password"])
        self.assertEqual(body["smtp_from_name"], "BambuTagger Test")
        self.assertIsNone(body["smtp_use_tls"])

        # Destination change without password -> 400; password kept otherwise.
        status, body, _ = self.send("POST", "/api/v1/auth/smtp",
                                    self.smtp_config(smtp_port=self.smtp_port + 1, smtp_auth_enabled=True),
                                    self.token)
        self.assertEqual(status, 400)
        self.assertIn("smtp_port changed", body["detail"])
        status, body, _ = self.send("POST", "/api/v1/auth/smtp",
                                    saved | {"smtp_from_name": "Renamed"}, self.token)
        self.assertEqual(status, 200, body)

        # With auth disabled a destination change drops the stored password.
        status, body, _ = self.send("POST", "/api/v1/auth/smtp",
                                    self.smtp_config(smtp_port=self.smtp_port + 1), self.token)
        self.assertEqual(status, 200, body)
        con = sim.db_connect()
        try:
            self.assertEqual(sim._setting_get(con, "smtp_password"), "")
        finally:
            con.close()

    def test_smtp_connection_test_success_and_failure(self) -> None:
        status, body, _ = self.send("POST", "/api/v1/auth/smtp/test",
                                    {"test_recipient": "dest@example.test", "smtp": self.smtp_config()},
                                    self.token)
        self.assertEqual((status, body), (200, {"success": True, "message": "Test email sent successfully"}))
        msg = self.last_message()
        self.assertEqual(msg["To"], "dest@example.test")
        self.assertIn("test email", self.plain_text(msg).lower())

        # Saved settings are used when the form omits smtp.
        self.save_smtp()
        before = len(self.smtp.messages)
        status, body, _ = self.send("POST", "/api/v1/auth/smtp/test",
                                    {"test_recipient": "second@example.test"}, self.token)
        self.assertEqual(status, 200)
        self.assertTrue(body["success"])
        self.assertEqual(len(self.smtp.messages), before + 1)

        # No stored settings and no override -> success=false.
        con = sim.db_connect()
        try:
            con.execute("DELETE FROM settings WHERE key LIKE 'smtp_%'")
            con.commit()
        finally:
            con.close()
        status, body, _ = self.send("POST", "/api/v1/auth/smtp/test",
                                    {"test_recipient": "x@example.test"}, self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["success"])
        self.assertIn("not configured", body["message"])

        # Unreachable server -> success=false with the generic message.
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        closed_port = sock.getsockname()[1]
        sock.close()
        status, body, _ = self.send("POST", "/api/v1/auth/smtp/test",
                                    {"test_recipient": "x@example.test",
                                     "smtp": self.smtp_config(smtp_port=closed_port)},
                                    self.token)
        self.assertEqual((status, body), (200, {"success": False, "message": "Failed to send test email"}))

    # -- advanced auth ---------------------------------------------------------
    def test_advanced_auth_enable_disable_and_admin_gate(self) -> None:
        status, body, _ = self.send("GET", "/api/v1/auth/advanced-auth/status")
        self.assertEqual(status, 200)
        self.assertFalse(body["advanced_auth_enabled"])
        self.assertFalse(body["smtp_configured"])

        status, body, _ = self.send("POST", "/api/v1/auth/advanced-auth/enable", None, self.token)
        self.assertEqual(status, 400)
        self.assertIn("SMTP settings must be configured", body["detail"])

        self.save_smtp()
        status, body, _ = self.send("GET", "/api/v1/auth/advanced-auth/status")
        self.assertTrue(body["smtp_configured"])

        self.create_user("bob", "Bobpass123!")
        bob = self.login("bob", "Bobpass123!")
        status, body, _ = self.send("POST", "/api/v1/auth/advanced-auth/enable", None, bob)
        self.assertEqual(status, 403)
        self.assertEqual(body["detail"], "Only admins can enable advanced authentication")

        status, body, _ = self.send("POST", "/api/v1/auth/advanced-auth/enable", None, self.token)
        self.assertEqual(status, 200)
        self.assertEqual(body, {"message": "Advanced authentication enabled successfully",
                                "advanced_auth_enabled": True})
        status, body, _ = self.send("POST", "/api/v1/auth/advanced-auth/disable", None, self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["advanced_auth_enabled"])
        status, body, _ = self.send("GET", "/api/v1/auth/advanced-auth/status")
        self.assertFalse(body["advanced_auth_enabled"])

    # -- password reset --------------------------------------------------------
    def test_forgot_password_link_flow_and_limits(self) -> None:
        # Advanced auth disabled -> 400.
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password",
                                    {"email": "admin@example.test"})
        self.assertEqual((status, body), (400, {"detail": "Advanced authentication is not enabled"}))

        self.enable_advanced()
        before = len(self.smtp.messages)
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password",
                                    {"email": "ADMIN@example.test"})
        self.assertEqual(status, 200)
        self.assertEqual(body["message"], "If the email address is associated with an account, "
                                          "a password reset email has been sent.")
        self.assertEqual(len(self.smtp.messages), before + 1)
        msg = self.last_message()
        self.assertIn("Password Reset", msg["Subject"])
        token_match = re.search(r"#reset_token=([A-Za-z0-9_\-]+)", self.plain_text(msg))
        self.assertIsNotNone(token_match, self.plain_text(msg))
        token = token_match.group(1)

        # Unknown address returns the same generic response without sending mail.
        before = len(self.smtp.messages)
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password",
                                    {"email": "nobody@example.test"})
        self.assertEqual(status, 200)
        self.assertEqual(len(self.smtp.messages), before)

        # Weak / invalid new password -> 422 and token is not consumed by validation.
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password/confirm",
                                    {"token": token, "new_password": "weak"})
        self.assertEqual(status, 422)
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password/confirm",
                                    {"token": token, "new_password": "AdminNew123!"})
        self.assertEqual((status, body), (200, {"message": "Password has been reset successfully."}))
        # Old password no longer works; new one does.
        self.assertEqual(sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "10.0.0.1")[0], 401)
        new_token = self.login("admin", "AdminNew123!")
        self.assertTrue(new_token)
        # Token is single-use.
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password/confirm",
                                    {"token": token, "new_password": "Another123!"})
        self.assertEqual((status, body), (400, {"detail": "Invalid or expired password reset token"}))

        # Unknown token also returns the same 400.
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password/confirm",
                                    {"token": "nope", "new_password": "Another123!"})
        self.assertEqual(status, 400)

        # Per-identifier rate limit: already 1 send for admin@example.test -> 2 more allowed, 4th 429.
        for _ in range(2):
            status, body, _ = self.send("POST", "/api/v1/auth/forgot-password",
                                        {"email": "admin@example.test"})
            self.assertEqual(status, 200, body)
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password",
                                    {"email": "admin@example.test"})
        self.assertEqual(status, 429)
        self.assertIn("Too many password reset requests", body["detail"])

    def test_forgot_password_expired_and_ldap_users(self) -> None:
        self.enable_advanced()
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password",
                                    {"email": "admin@example.test"})
        self.assertEqual(status, 200)
        msg = self.last_message()
        token = re.search(r"#reset_token=([A-Za-z0-9_\-]+)", self.plain_text(msg)).group(1)
        con = sim.db_connect()
        try:
            con.execute("UPDATE auth_ephemeral_tokens SET expires_at = '2000-01-01 00:00:00' "
                        "WHERE token = ?", (token,))
            con.commit()
        finally:
            con.close()
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password/confirm",
                                    {"token": token, "new_password": "AdminNew123!"})
        self.assertEqual((status, body), (400, {"detail": "Invalid or expired password reset token"}))

        # LDAP/OIDC accounts never receive a reset email.
        self.set_email("admin", "ldap@example.test")
        con = sim.db_connect()
        try:
            con.execute("UPDATE users SET auth_source = 'ldap' WHERE username = 'admin'")
            con.commit()
        finally:
            con.close()
        before = len(self.smtp.messages)
        status, _body, _ = self.send("POST", "/api/v1/auth/forgot-password", {"email": "ldap@example.test"})
        self.assertEqual(status, 200)
        self.assertEqual(len(self.smtp.messages), before)

    def test_admin_reset_password(self) -> None:
        self.enable_advanced()
        status, body, _ = self.send("POST", "/api/v1/auth/reset-password",
                                    {"user_id": self.admin_id}, self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["message"], "Password reset link sent to admin@example.test")
        token = re.search(r"#reset_token=([A-Za-z0-9_\-]+)", self.plain_text(self.last_message())).group(1)
        status, body, _ = self.send("POST", "/api/v1/auth/forgot-password/confirm",
                                    {"token": token, "new_password": "AdminNew123!"})
        self.assertEqual(status, 200, body)
        self.token = self.login("admin", "AdminNew123!")
        self.assertTrue(self.token)

        status, body, _ = self.send("POST", "/api/v1/auth/reset-password", {"user_id": 4242}, self.token)
        self.assertEqual((status, body), (404, {"detail": "User not found"}))
        no_email_id = self.create_user("carol", "Carolpass123!")
        status, body, _ = self.send("POST", "/api/v1/auth/reset-password", {"user_id": no_email_id}, self.token)
        self.assertEqual((status, body), (400, {"detail": "User does not have an email address configured"}))
        self.assertEqual(self.send("POST", "/api/v1/auth/reset-password",
                                   {"user_id": "1"}, self.token)[0], 422)
        # Non-admin cannot reset passwords.
        bob_id = self.create_user("bob", "Bobpass123!", "bob@example.test")
        bob = self.login("bob", "Bobpass123!")
        self.assertEqual(self.send("POST", "/api/v1/auth/reset-password", {"user_id": bob_id}, bob)[0], 403)

        status, body, _ = self.send("POST", "/api/v1/auth/advanced-auth/disable", None, self.token)
        self.assertEqual(status, 200)
        status, body, _ = self.send("POST", "/api/v1/auth/reset-password", {"user_id": self.admin_id}, self.token)
        self.assertEqual((status, body), (400, {"detail": "Advanced authentication is not enabled"}))

    # -- email OTP 2FA ---------------------------------------------------------
    def test_email_otp_enable_login_and_disable(self) -> None:
        self.save_smtp()
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable", None, self.token)
        self.assertEqual(status, 200, body)
        setup_token = body["setup_token"]
        code = self.extract_code(self.plain_text(self.last_message()), "setup code is:")

        # Wrong setup code does not burn the setup token.
        wrong = "000000" if code != "000000" else "111111"
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable/confirm",
                                    {"setup_token": setup_token, "code": wrong}, self.token)
        self.assertEqual((status, body), (400, {"detail": "Invalid verification code"}))
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable/confirm",
                                    {"setup_token": setup_token, "code": code}, self.token)
        self.assertEqual((status, body), (200, {"message": "Email OTP 2FA enabled"}))
        status, body, _ = self.send("GET", "/api/v1/auth/2fa/status", token=self.token)
        self.assertTrue(body["email_otp_enabled"])

        # Login now returns a pre-auth challenge with the email method.
        status, body, headers = self.send("POST", "/api/v1/auth/login",
                                          {"username": "admin", "password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        self.assertTrue(body["requires_2fa"])
        self.assertIn("email", body["two_fa_methods"])
        self.assertIn("2fa_challenge=", headers.get("set-cookie", ""))
        challenge = headers["set-cookie"].split("2fa_challenge=", 1)[1].split(";", 1)[0]
        pre_token = body["pre_auth_token"]

        # Request the login OTP email (token is rebound to the same challenge cookie).
        before = len(self.smtp.messages)
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/send",
                                    {"pre_auth_token": pre_token},
                                    headers={"Cookie": f"2fa_challenge={challenge}"})
        self.assertEqual(status, 200, body)
        self.assertEqual(len(self.smtp.messages), before + 1)
        fresh_token = body["pre_auth_token"]
        login_code = self.extract_code(self.plain_text(self.last_message()), "login code is:")

        cookie = {"Cookie": f"2fa_challenge={challenge}"}
        wrong_login = "000000" if login_code != "000000" else "111111"
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/verify",
                                    {"pre_auth_token": fresh_token, "code": wrong_login, "method": "email"},
                                    headers=cookie)
        self.assertEqual((status, body), (401, {"detail": "Invalid OTP code"}))
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/verify",
                                    {"pre_auth_token": fresh_token, "code": login_code, "method": "email"},
                                    headers=cookie)
        self.assertEqual(status, 200, body)
        self.assertTrue(body["access_token"])
        self.assertEqual(body["user"]["username"], "admin")
        # Pre-auth token is single-use after success.
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/verify",
                                    {"pre_auth_token": fresh_token, "code": login_code, "method": "email"},
                                    headers=cookie)
        self.assertEqual(status, 401)
        self.assertIn("pre-auth token", body["detail"])

        # Disable requires the account password; wrong password is 401.
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/disable",
                                    {"password": "Wrongpass1!"}, self.token)
        self.assertEqual((status, body), (401, {"detail": "Invalid password"}))
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/disable",
                                    {"password": ADMIN_PASSWORD}, self.token)
        self.assertEqual((status, body), (200, {"message": "Email OTP 2FA disabled"}))
        status, body, _ = self.send("GET", "/api/v1/auth/2fa/status", token=self.token)
        self.assertFalse(body["email_otp_enabled"])

    def test_email_otp_requires_email_smtp_and_rate_limit(self) -> None:
        # No SMTP settings yet -> 500 after email check.
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable", None, self.token)
        self.assertEqual((status, body), (500, {"detail": "Email service is not configured"}))
        self.save_smtp()
        self.set_email("admin", None)
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable", None, self.token)
        self.assertEqual((status, body), (400, {"detail": "You must have an email address configured to "
                                                         "enable email OTP 2FA"}))
        self.set_email("admin", "admin@example.test")
        con = sim.db_connect()
        try:
            for _ in range(3):
                con.execute("INSERT INTO auth_rate_limit_events (username, event_type, occurred_at) "
                            "VALUES ('admin', 'email_send', CURRENT_TIMESTAMP)")
            con.commit()
        finally:
            con.close()
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable", None, self.token)
        self.assertEqual(status, 429)
        self.assertIn("Too many OTP email requests", body["detail"])

    def test_admin_disable_2fa_also_clears_email_otp(self) -> None:
        self.save_smtp()
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/email/enable", None, self.token)
        setup_token = body["setup_token"]
        code = self.extract_code(self.plain_text(self.last_message()), "setup code is:")
        self.assertEqual(self.send("POST", "/api/v1/auth/2fa/email/enable/confirm",
                                   {"setup_token": setup_token, "code": code}, self.token)[0], 200)
        status, body, _ = self.send("DELETE", f"/api/v1/auth/2fa/admin/{self.admin_id}",
                                    {"admin_password": ADMIN_PASSWORD}, self.token)
        self.assertEqual(status, 200, body)
        self.assertTrue(body["had_2fa"])
        con = sim.db_connect()
        try:
            self.assertFalse(sim._email_2fa_enabled(con, self.admin_id))
            self.assertIsNone(con.execute("SELECT 1 FROM user_otp_codes WHERE user_id = ?",
                                          (self.admin_id,)).fetchone())
        finally:
            con.close()

    # -- TOTP secret encryption ------------------------------------------------
    def _enable_totp(self) -> tuple[dict, str]:
        status, body, _ = self.send("POST", "/api/v1/auth/2fa/totp/setup", {}, self.token)
        self.assertEqual(status, 200, body)
        code = sim.totp_code_for_counter(body["secret"], sim._now() // 30)
        status, body2, _ = self.send("POST", "/api/v1/auth/2fa/totp/enable", {"code": code}, self.token)
        self.assertEqual(status, 200, body2)
        return body, str(body["secret"])

    def test_totp_secret_encrypted_at_rest_and_status(self) -> None:
        if importlib.util.find_spec("cryptography") is None:
            self.skipTest("cryptography not installed")
        setup, secret = self._enable_totp()
        con = sim.db_connect()
        try:
            stored = con.execute("SELECT secret FROM user_totp WHERE user_id = ?",
                                 (self.admin_id,)).fetchone()["secret"]
            self.assertTrue(stored.startswith("fernet:"), stored)
            self.assertNotIn(secret, stored)
            self.assertEqual(sim._totp_row(con, self.admin_id)["secret"], secret)
        finally:
            con.close()

        status, body, _ = self.send("GET", "/api/v1/auth/encryption-status", token=self.token)
        self.assertEqual(status, 200, body)
        self.assertTrue(body["key_configured"])
        self.assertIn(body["key_source"], ("generated", "file", "env"))
        self.assertEqual(body["legacy_plaintext_rows"], {"oidc_providers": 0, "user_totp": 0})
        self.assertEqual(body["encrypted_rows"], {"oidc_providers": 0, "user_totp": 1})
        self.assertFalse(body["decryption_broken"])
        self.assertEqual(body["migration_error_count"], 0)
        self.assertEqual(self.send("GET", "/api/v1/auth/encryption-status")[0], 401)

        # Legacy plaintext row is migrated in place and still usable.
        con = sim.db_connect()
        try:
            con.execute("UPDATE user_totp SET secret = ? WHERE user_id = ?",
                        (setup["secret"], self.admin_id))
            con.commit()
            sim._mfa_migrate_legacy(con)
            stored = con.execute("SELECT secret FROM user_totp WHERE user_id = ?",
                                 (self.admin_id,)).fetchone()["secret"]
            self.assertTrue(stored.startswith("fernet:"), stored)
            self.assertEqual(sim._totp_row(con, self.admin_id)["secret"], setup["secret"])
        finally:
            con.close()

        # Key mismatch is reported as decryption_broken.
        from cryptography.fernet import Fernet
        saved = (sim.STATE.get("mfa_fernet"), sim.STATE.get("mfa_fernet_loaded"),
                 sim.STATE.get("mfa_key_source"))
        try:
            sim.STATE["mfa_fernet"] = Fernet(Fernet.generate_key())
            sim.STATE["mfa_fernet_loaded"] = True
            sim.STATE["mfa_key_source"] = "env"
            status, body, _ = self.send("GET", "/api/v1/auth/encryption-status", token=self.token)
            self.assertEqual(status, 200, body)
            self.assertTrue(body["key_configured"])
            self.assertTrue(body["decryption_broken"])
        finally:
            (sim.STATE["mfa_fernet"], sim.STATE["mfa_fernet_loaded"],
             sim.STATE["mfa_key_source"]) = saved


if __name__ == "__main__":
    unittest.main()
