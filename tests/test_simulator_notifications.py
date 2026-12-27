"""Notification providers, logs, templates, app messages and user email prefs."""
from __future__ import annotations

import json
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
from test_simulator_auth_email import _SmtpHandler, _SmtpServer  # noqa: E402

ADMIN_PASSWORD = "Admin123!"


class NotificationsTestCase(unittest.TestCase):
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
        self.set_email("admin", "admin@example.test")
        self.smtp = _SmtpServer(("127.0.0.1", 0), _SmtpHandler)
        self.smtp_port = self.smtp.server_address[1]
        self.smtp_thread = threading.Thread(target=self.smtp.serve_forever, daemon=True)
        self.smtp_thread.start()
        status, body, _ = self.send("POST", "/api/v1/printers", {
            "name": "P1", "serial_number": "01P00A000000777", "ip_address": "192.168.88.101",
            "access_code": "12345678", "model": "X1 Carbon",
        }, self.token)
        self.assertEqual(status, 200, body)
        self.printer_id = int(body["id"])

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

    def create_user(self, username: str, password: str, email_addr: str | None = None) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(
                "INSERT INTO users (username, email, password_hash, role, auth_source, is_active, created_at, "
                "updated_at, password_changed_at) VALUES (?, ?, ?, 'user', 'local', 1, CURRENT_TIMESTAMP, "
                "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)",
                (username, email_addr, sim.password_hash_create(password)))
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def email_config(self, **overrides: object) -> dict:
        config = {
            "smtp_server": "127.0.0.1",
            "smtp_port": self.smtp_port,
            "security": "none",
            "auth_enabled": "false",
            "from_email": "bambuddy@example.test",
            "to_email": "dest@example.test",
            "password": "s3cret",
        }
        config.update(overrides)
        return config

    def create_provider(self, payload: dict) -> dict:
        status, body, _ = self.send("POST", "/api/v1/notifications", payload, self.token)
        self.assertEqual(status, 200, body)
        return body

    # -- templates -------------------------------------------------------------
    def test_notification_templates_defaults_crud_and_preview(self) -> None:
        status, templates, _ = self.send("GET", "/api/v1/notification-templates", token=self.token)
        self.assertEqual(status, 200)
        self.assertEqual(len(templates), 44)
        complete = next(t for t in templates if t["event_type"] == "print_complete")
        self.assertEqual(complete["name"], "Print Completed")
        self.assertTrue(complete["is_default"])
        tid = complete["id"]

        status, variables, _ = self.send("GET", "/api/v1/notification-templates/variables", token=self.token)
        self.assertEqual(status, 200)
        self.assertEqual(len(variables), 44)
        var_entry = next(v for v in variables if v["event_type"] == "print_complete")
        self.assertIn("printer", var_entry["variables"])
        self.assertTrue(var_entry["supports_photo"])
        self.assertIn("variables", next(v for v in variables if v["event_type"] == "test"))

        status, detail, _ = self.send("GET", f"/api/v1/notification-templates/{tid}", token=self.token)
        self.assertEqual((status, detail["id"]), (200, tid))
        self.assertEqual(self.send("GET", "/api/v1/notification-templates/99999", token=self.token)[0], 404)

        status, updated, _ = self.send("PUT", f"/api/v1/notification-templates/{tid}",
                                       {"title_template": "Custom {printer}", "body_template": "Done {filename}"},
                                       self.token)
        self.assertEqual(status, 200, updated)
        self.assertEqual(updated["title_template"], "Custom {printer}")
        for bad in ({"title_template": ""}, {"title_template": "x" * 201}, {"body_template": "x" * 2001}):
            self.assertEqual(self.send("PUT", f"/api/v1/notification-templates/{tid}", bad, self.token)[0], 422)

        status, preview, _ = self.send("POST", "/api/v1/notification-templates/preview", {
            "event_type": "print_complete", "title_template": "Hi {printer}",
            "body_template": "{filename} {does_not_exist}",
        }, self.token)
        self.assertEqual(status, 200, preview)
        self.assertTrue(preview["title"].startswith("Hi "))
        self.assertNotIn("{", preview["title"])
        self.assertNotIn("{", preview["body"])
        self.assertNotIn("does_not_exist", preview["body"])

        status, reset, _ = self.send("POST", f"/api/v1/notification-templates/{tid}/reset", None, self.token)
        self.assertEqual(status, 200, reset)
        self.assertEqual(reset["title_template"], "Print Completed")
        self.assertEqual(reset["body_template"], complete["body_template"])

        self.assertEqual(self.send("GET", "/api/v1/notification-templates")[0], 401)
        self.create_user("bob", "Bobpass123!")
        bob = self.login("bob", "Bobpass123!")
        self.assertEqual(self.send("GET", "/api/v1/notification-templates", token=bob)[0], 403)
        self.assertEqual(self.send("PUT", f"/api/v1/notification-templates/{tid}",
                                   {"title_template": "x"}, bob)[0], 403)

    # -- provider CRUD + secrets -------------------------------------------------
    def test_notification_provider_crud_secret_masking_and_validation(self) -> None:
        provider = self.create_provider({
            "name": "Email me", "provider_type": "email", "config": self.email_config(),
            "on_print_start": True, "photo_skip_events": ["print_start"],
        })
        pid = provider["id"]
        self.assertEqual(provider["name"], "Email me")
        self.assertEqual(provider["config"]["password"], "********")
        self.assertTrue(provider["on_print_start"])
        self.assertTrue(provider["on_print_complete"])
        self.assertEqual(provider["photo_skip_events"], ["print_start"])
        self.assertEqual(provider["telegram_verdict_mode"], "buttons")

        status, listing, _ = self.send("GET", "/api/v1/notifications", token=self.token)
        self.assertEqual((status, [p["id"] for p in listing]), (200, [pid]))
        status, detail, _ = self.send("GET", f"/api/v1/notifications/{pid}", token=self.token)
        self.assertEqual((status, detail["config"]["password"]), (200, "********"))
        self.assertEqual(self.send("GET", "/api/v1/notifications/9999", token=self.token)[0], 404)

        # Placeholders rejected on create.
        status, body, _ = self.send("POST", "/api/v1/notifications", {
            "name": "Bad", "provider_type": "email", "config": self.email_config(password="********"),
        }, self.token)
        self.assertEqual(status, 400)
        self.assertIn("Enter the secret values", body["detail"])

        # Validation errors.
        for bad in (
            {"name": "", "provider_type": "email", "config": {}},
            {"name": "x", "provider_type": "carrier_pigeon", "config": {}},
            {"name": "x", "provider_type": "email", "config": "nope"},
            {"name": "x", "provider_type": "email", "config": {}, "quiet_hours_start": "25:00"},
            {"name": "x", "provider_type": "email", "config": {}, "photo_skip_events": ["bogus"]},
            {"name": "x", "provider_type": "notify", "config": {"device_id": "d"}},
        ):
            self.assertEqual(self.send("POST", "/api/v1/notifications", bad, self.token)[0], 422, bad)

        # Patch name only keeps config and stored secret.
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}", {"name": "Renamed"}, self.token)
        self.assertEqual((status, body["name"]), (200, "Renamed"))
        con = sim.db_connect()
        try:
            stored = json.loads(con.execute("SELECT config FROM notification_providers WHERE id = ?",
                                            (pid,)).fetchone()[0])
            self.assertEqual(stored["password"], "s3cret")
        finally:
            con.close()

        # Placeholder merge: same destination keeps password, moved destination rejects.
        unchanged = self.email_config(password="********")
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}", {"config": unchanged}, self.token)
        self.assertEqual(status, 200, body)
        moved = self.email_config(password="********", smtp_port=self.smtp_port + 1)
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}", {"config": moved}, self.token)
        self.assertEqual(status, 400)
        self.assertIn("smtp_port changed", body["detail"])
        changed_with_password = self.email_config(password="newsecret", smtp_port=self.smtp_port + 1)
        self.assertEqual(self.send("PATCH", f"/api/v1/notifications/{pid}",
                                   {"config": changed_with_password}, self.token)[0], 200)

        # Type change needs config; placeholders cannot carry over secrets.
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}",
                                    {"provider_type": "webhook"}, self.token)
        self.assertEqual((status, body["detail"]), (400, "A new provider type needs its own configuration"))
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}", {
            "provider_type": "webhook", "config": {"webhook_url": "https://example.test/hook",
                                                   "password": "********"},
        }, self.token)
        self.assertEqual(status, 400)
        self.assertIn("new provider type", body["detail"])
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}", {
            "provider_type": "webhook",
            "config": {"webhook_url": "https://example.test/hook", "auth_header": "Bearer x"},
        }, self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["provider_type"], "webhook")
        self.assertEqual(body["config"]["webhook_url"], "********")

        # Printer binding checks.
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}",
                                    {"printer_id": 9999}, self.token)
        self.assertEqual((status, body["detail"]), (400, "Unknown printer: 9999"))
        status, body, _ = self.send("PATCH", f"/api/v1/notifications/{pid}",
                                    {"printer_id": self.printer_id}, self.token)
        self.assertEqual((status, body["printer_id"]), (200, self.printer_id))

        # Permissions.
        self.assertEqual(self.send("GET", "/api/v1/notifications")[0], 401)
        self.create_user("bob", "Bobpass123!")
        bob = self.login("bob", "Bobpass123!")
        self.assertEqual(self.send("GET", "/api/v1/notifications", token=bob)[0], 403)

        status, body, _ = self.send("DELETE", f"/api/v1/notifications/{pid}", None, self.token)
        self.assertEqual((status, body["message"]), (200, "Notification provider 'Renamed' deleted"))
        self.assertEqual(self.send("GET", f"/api/v1/notifications/{pid}", token=self.token)[0], 404)

    def test_notifications_require_known_printer_and_scope(self) -> None:
        # A restricted API key cannot manage providers (permission gate) but a
        # restricted user sees only providers bound to its printers.
        self.create_user("carol", "Carolpass123!", "carol@example.test")
        con = sim.db_connect()
        try:
            gid = con.execute(
                "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                "VALUES ('Restricted', 'r', '[\"notifications:read\",\"notifications:create\"]', 0, 1, 0, 'block', "
                "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)").lastrowid
            con.execute("INSERT INTO group_printers (group_id, printer_id) VALUES (?, ?)", (gid, self.printer_id))
            carol_id = con.execute("SELECT id FROM users WHERE username = 'carol'").fetchone()[0]
            con.execute("INSERT INTO user_groups (user_id, group_id) VALUES (?, ?)", (carol_id, gid))
            con.commit()
        finally:
            con.close()
        carol = self.login("carol", "Carolpass123!")

        # Unbound provider is hidden and cannot be created by a restricted caller.
        self.create_provider({"name": "Global", "provider_type": "email", "config": {}})
        status, body, _ = self.send("GET", "/api/v1/notifications", token=carol)
        self.assertEqual((status, body), (200, []))
        status, body, _ = self.send("POST", "/api/v1/notifications", {
            "name": "Mine", "provider_type": "email", "config": {}}, carol)
        self.assertEqual((status, body["detail"]), (400, "Choose one of your printers for this provider"))
        status, body, _ = self.send("POST", "/api/v1/notifications", {
            "name": "Mine", "provider_type": "email", "config": {}, "printer_id": 4242}, carol)
        self.assertEqual(status, 404)
        status, body, _ = self.send("POST", "/api/v1/notifications", {
            "name": "Mine", "provider_type": "email", "config": {}, "printer_id": self.printer_id}, carol)
        self.assertEqual(status, 200, body)
        status, body, _ = self.send("GET", "/api/v1/notifications", token=carol)
        self.assertEqual((status, [p["name"] for p in body]), (200, ["Mine"]))

    # -- delivery, logs, app messages, preferences ------------------------------
    def test_email_delivery_test_all_and_logs(self) -> None:
        provider = self.create_provider({"name": "Email", "provider_type": "email",
                                         "config": self.email_config()})
        pid = provider["id"]
        status, body, _ = self.send("POST", "/api/v1/notifications/test-config", {
            "provider_type": "email", "config": self.email_config(to_email="preview@example.test"),
        }, self.token)
        self.assertEqual((status, body), (200, {"success": True, "message": "Email sent successfully"}))
        self.assertEqual(len(self.smtp.messages), 1)
        msg = sim.email.message_from_bytes(self.smtp.messages[-1], policy=sim.email.policy.default)
        self.assertIn("Bambuddy Test", msg["Subject"])
        self.assertIn("test notification", msg.get_body(preferencelist=("plain",)).get_content())
        self.assertEqual(self.send("GET", "/api/v1/notifications", token=self.token)[1][0]["id"], pid)

        status, body, _ = self.send("POST", f"/api/v1/notifications/{pid}/test", None, self.token)
        self.assertEqual((status, body), (200, {"success": True, "message": "Email sent successfully"}))
        status, detail, _ = self.send("GET", f"/api/v1/notifications/{pid}", token=self.token)
        self.assertIsNotNone(detail["last_success"])

        failing = self.create_provider({"name": "Broken", "provider_type": "email", "config": {}})
        status, body, _ = self.send("POST", f"/api/v1/notifications/{failing['id']}/test", None, self.token)
        self.assertEqual((status, body), (200, {
            "success": False, "message": "SMTP server, from email, and to email are required"}))
        status, detail, _ = self.send("GET", f"/api/v1/notifications/{failing['id']}", token=self.token)
        self.assertIn("SMTP server", detail["last_error"])
        self.assertIsNotNone(detail["last_error_at"])

        status, body, _ = self.send("POST", "/api/v1/notifications/test-all", None, self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual((body["tested"], body["success"], body["failed"]), (2, 1, 1))
        self.assertEqual({r["provider_name"] for r in body["results"]}, {"Email", "Broken"})

        # Test-config placeholder handling + saved-provider merge.
        status, body, _ = self.send("POST", "/api/v1/notifications/test-config", {
            "provider_type": "email", "config": self.email_config(password="********")}, self.token)
        self.assertEqual(status, 400)
        status, body, _ = self.send("POST", "/api/v1/notifications/test-config", {
            "provider_type": "email", "config": self.email_config(password="********"),
            "provider_id": pid}, self.token)
        self.assertEqual((status, body["success"]), (200, True))
        status, body, _ = self.send("POST", "/api/v1/notifications/test-config", {
            "provider_type": "webhook", "config": {"webhook_url": "http://127.0.0.1/hook"}}, self.token)
        self.assertEqual(status, 200)
        self.assertFalse(body["success"])
        self.assertIn("local address", body["message"])

        # Logs list/stats/clear with filters and older-than cutoff.
        status, logs, _ = self.send("GET", f"/api/v1/notifications/logs?provider_id={pid}", token=self.token)
        self.assertEqual(status, 200)
        self.assertGreaterEqual(len(logs), 2)
        self.assertTrue(all(l["provider_id"] == pid and l["success"] for l in logs))
        self.assertEqual(logs[0]["provider_name"], "Email")
        status, failed_logs, _ = self.send("GET", "/api/v1/notifications/logs?success=false", token=self.token)
        self.assertEqual(status, 200)
        self.assertTrue(failed_logs)
        self.assertTrue(all(not l["success"] and l["error_message"] for l in failed_logs))
        status, stats, _ = self.send("GET", "/api/v1/notifications/logs/stats", token=self.token)
        self.assertEqual(status, 200)
        self.assertGreaterEqual(stats["total"], 4)
        self.assertEqual(stats["failure_count"], stats["total"] - stats["success_count"])
        self.assertIn("test", stats["by_event_type"])
        self.assertIn("Email", stats["by_provider"])
        for bad in ("limit=0", "limit=501", "offset=-1", "provider_id=x", "success=maybe",
                    "days=0", "days=91", "limit=x"):
            self.assertEqual(self.send("GET", f"/api/v1/notifications/logs?{bad}", token=self.token)[0], 422, bad)

        con = sim.db_connect()
        try:
            con.execute("UPDATE notification_logs SET created_at = '2000-01-01 00:00:00' WHERE id = ?",
                        (logs[0]["id"],))
            con.commit()
        finally:
            con.close()
        status, body, _ = self.send("DELETE", "/api/v1/notifications/logs?older_than_days=30", None, self.token)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["deleted"], 1)
        self.assertIn("Deleted 1 logs older than 30 days", body["message"])
        status, body, _ = self.send("DELETE", "/api/v1/notifications/logs?older_than_days=0", None, self.token)
        self.assertEqual(status, 422)

    def test_app_message_channels_rate_limit_and_user_preferences(self) -> None:
        self.assertEqual(self.send("POST", "/api/v1/notifications/app-message",
                                   {"title": "t", "message": "m"})[0], 401)
        provider = self.create_provider({
            "name": "App Channel", "provider_type": "email", "config": self.email_config(),
            "on_app_message": True,
        })
        provider_id = provider["id"]
        status, body, _ = self.send("POST", "/api/v1/notifications/app-message", {
            "title": "Order 42", "message": "Needs attention", "url": "https://example.test/order/42",
        }, self.token)
        self.assertEqual((status, body), (200, {"channels": 1}))
        msg = sim.email.message_from_bytes(self.smtp.messages[-1], policy=sim.email.policy.default)
        body_text = msg.get_body(preferencelist=("plain",)).get_content()
        self.assertIn("Order 42", body_text)
        self.assertIn("https://example.test/order/42", body_text)

        status, channels, _ = self.send("GET", "/api/v1/notifications/app-message/channels", token=self.token)
        self.assertEqual((status, channels), (200, [{"name": "App Channel", "provider_type": "email"}]))

        for bad in ({"title": "", "message": "m"}, {"title": "t", "message": ""},
                    {"title": "t", "message": "m", "url": "ftp://example.test/x"},
                    {"title": "t", "message": "m", "url": "https://example.test/a b"}):
            self.assertEqual(self.send("POST", "/api/v1/notifications/app-message", bad, self.token)[0], 422)

        # API key send permission: flag + owner permission.
        status, key, _ = self.send("POST", "/api/v1/api-keys", {
            "name": "Notify Key", "can_send_notifications": True}, self.token)
        self.assertEqual(status, 201 if status == 201 else 200, key)
        status, body, _ = self.send("POST", "/api/v1/notifications/app-message",
                                    {"title": "Key", "message": "ok"}, headers={"X-API-Key": key["key"]})
        self.assertEqual((status, body), (200, {"channels": 1}))
        status, plain_key, _ = self.send("POST", "/api/v1/api-keys", {"name": "Plain Key"}, self.token)
        self.assertEqual(status, 201 if status == 201 else 200, plain_key)
        self.assertEqual(self.send("POST", "/api/v1/notifications/app-message",
                                   {"title": "Key", "message": "no"}, headers={"X-API-Key": plain_key["key"]})[0], 403)

        # Rate limit: 20 messages per minute per sender, even when channels count is 0.
        # (The admin already sent one message earlier in this test.)
        self.send("PATCH", f"/api/v1/notifications/{provider_id}", {"enabled": False}, self.token)
        for _ in range(19):
            status, body, _ = self.send("POST", "/api/v1/notifications/app-message",
                                        {"title": "Burst", "message": "x"}, self.token)
            self.assertEqual((status, body), (200, {"channels": 0}))
        status, body, _ = self.send("POST", "/api/v1/notifications/app-message",
                                    {"title": "Burst", "message": "x"}, self.token)
        self.assertEqual(status, 429)
        self.assertIn("Too many messages", body["detail"])

        # User email preferences.
        status, prefs, _ = self.send("GET", "/api/v1/user-notifications/preferences", token=self.token)
        self.assertEqual(status, 200)
        self.assertTrue(all(prefs.values()))
        wanted = {"notify_print_start": False, "notify_print_complete": True,
                  "notify_print_failed": False, "notify_print_stopped": True}
        status, saved, _ = self.send("PUT", "/api/v1/user-notifications/preferences", wanted, self.token)
        self.assertEqual((status, saved), (200, wanted))
        status, prefs, _ = self.send("GET", "/api/v1/user-notifications/preferences", token=self.token)
        self.assertEqual((status, prefs), (200, wanted))
        self.assertEqual(self.send("PUT", "/api/v1/user-notifications/preferences",
                                   {"notify_print_start": True}, self.token)[0], 422)
        dave_id = self.create_user("dave", "Davepass123!")
        con = sim.db_connect()
        try:
            gid = con.execute(
                "INSERT INTO groups (name, description, permissions, is_system, restrict_printers, "
                "restrict_filaments, filament_rule_mode, created_at, updated_at) "
                "VALUES ('EmailPrefs', 'e', '[\"notifications:user_email\"]', 0, 0, 0, 'block', "
                "CURRENT_TIMESTAMP, CURRENT_TIMESTAMP)").lastrowid
            con.execute("INSERT INTO user_groups (user_id, group_id) VALUES (?, ?)", (dave_id, gid))
            con.commit()
        finally:
            con.close()
        dave = self.login("dave", "Davepass123!")
        status, body, _ = self.send("PUT", "/api/v1/user-notifications/preferences", wanted, dave)
        self.assertEqual((status, body), (400, {
            "detail": "User must have an email address to receive notifications"}))
        status, defaults = sim.user_notification_preferences_get(None)
        self.assertEqual(status, 200)
        self.assertTrue(all(defaults.values()))


if __name__ == "__main__":
    unittest.main()
