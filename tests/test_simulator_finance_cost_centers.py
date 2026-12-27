"""Tests for Phase-2c finance cost centers, wallets and finance defaults
(schema v24)."""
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

ADMIN_PASSWORD, USER_PASSWORD = "Admin123!", "Userpass1!"
PRIVATE_MSG = ("Private cost centers cannot be deactivated or renamed; set their budget to 0 to "
               "prevent printing")

class FinanceCostCentersTestCase(unittest.TestCase):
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

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, payload: object | None = None, raw: bytes | None = None,
            headers: dict[str, str] | None = None, ctype: str = "application/json"):
        hdrs = dict(headers or {})
        if payload is not None and raw is None:
            raw = json.dumps(payload).encode("utf-8")
        if raw is not None:
            hdrs.setdefault("Content-Type", ctype)
        status, rh, data = self.http.request(method, path, raw, hdrs)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def sql(self, statement: str, params: tuple = ()) -> int:
        con = sim.db_connect()
        try:
            cur = con.execute(statement, params)
            con.commit()
            return int(cur.lastrowid)
        finally:
            con.close()

    def login(self, username: str, password: str, ip: str = "192.168.88.50") -> str:
        st, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(st, 200, body)
        return body["access_token"]

    def enable_auth(self) -> tuple[str, int]:
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        token = self.login("admin", ADMIN_PASSWORD)
        admin_id = int(next(u["id"] for u in sim.users_list()[1] if u["username"] == "admin"))
        return token, admin_id

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        st, group = sim.groups_create({"name": f"g-{username}", "permissions": permissions})
        self.assertEqual(st, 201, group)
        st, user = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                     "group_ids": [group["id"]]})
        self.assertEqual(st, 201, user)
        return self.login(username, USER_PASSWORD, ip), user["id"]

    def auth_header(self, token: str) -> dict[str, str]:
        return {"Authorization": f"Bearer {token}"}

    # -- tests -----------------------------------------------------------------

    def test_auth_off_and_permission_gates(self) -> None:
        # Auth disabled: every finance route requires an authenticated user.
        self.assertEqual(self.req("GET", "/api/v1/finance/me/balance")[:2], (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers/mine")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", "/api/v1/finance/cost-centers", payload={"name": "X"})[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/users/1/balance")[:2],
                         (401, {"detail": "Authentication required"}))

    def test_defaults_balances_and_permissions(self) -> None:
        admin, admin_id = self.enable_auth()
        # Every finance endpoint authenticates a real JWT user.
        self.assertEqual(self.req("GET", "/api/v1/finance/me/balance")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/me/balance",
                                  headers=self.auth_header("bogus"))[0], 401)

        # Admin balance creates defaults (wallet + private center + membership) lazily.
        st, bal, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.auth_header(admin))
        self.assertEqual(st, 200, bal)
        self.assertEqual((bal["user_id"], bal["balance"], bal["currency"]), (admin_id, 0.0, "USD"))
        self.assertIsInstance(bal["updated_at"], str)
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT balance FROM user_wallets WHERE user_id = ?",
                                         (admin_id,)).fetchone()[0], 0)
            pc = con.execute("SELECT * FROM cost_centers WHERE is_private = 1 AND owner_user_id = ?",
                             (admin_id,)).fetchall()
            self.assertEqual(len(pc), 1)
            self.assertEqual((pc[0]["name"], pc[0]["is_active"], pc[0]["code"]),
                             ("admin", 1, pc[0]["code"]))
            self.assertRegex(pc[0]["code"], r"^[0-9a-f]{12}$")
            self.assertEqual(con.execute(
                "SELECT can_print FROM cost_center_members WHERE cost_center_id = ? AND user_id = ?",
                (pc[0]["id"], admin_id)).fetchone()[0], 1)
        finally:
            con.close()
        # Repeated balance call is idempotent (one private center/membership/wallet).
        self.req("GET", "/api/v1/finance/me/balance", headers=self.auth_header(admin))
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT COUNT(*) FROM cost_centers WHERE is_private = 1 "
                                         "AND owner_user_id = ?", (admin_id,)).fetchone()[0], 1)
        finally:
            con.close()
        # Currency follows the app currency setting.
        self.sql("INSERT INTO settings (key, value) VALUES ('currency', 'EUR') "
                 "ON CONFLICT(key) DO UPDATE SET value = 'EUR'")
        st, bal_eur, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.auth_header(admin))
        self.assertEqual((st, bal_eur["currency"]), (200, "EUR"))
        # Existing wallet balance is returned as stored.
        self.sql("UPDATE user_wallets SET balance = 12.34 WHERE user_id = ?", (admin_id,))
        st, bal2, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.auth_header(admin))
        self.assertEqual((st, bal2["balance"]), (200, 12.34))

        # Permission gates for JWT users.
        plain, plain_id = self.make_user("plain", [], "192.168.88.61")
        own, own_id = self.make_user("own", ["cost_centers:read_own"], "192.168.88.62")
        reader, _ = self.make_user("reader", ["cost_centers:read_all"], "192.168.88.63")
        creator, _ = self.make_user("creator", ["cost_centers:create"], "192.168.88.64")
        modifier, _ = self.make_user("modifier", ["cost_centers:modify"], "192.168.88.65")
        self.assertEqual(self.req("GET", "/api/v1/finance/me/balance", headers=self.auth_header(plain))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:read_own"}))
        st, own_bal, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.auth_header(own))
        self.assertEqual((st, own_bal["user_id"]), (200, own_id))
        # Defaults for newly created users sync when finance is accessed; list all by admin.
        st, all_cc, _ = self.req("GET", "/api/v1/finance/cost-centers", headers=self.auth_header(admin))
        self.assertEqual(st, 200)
        privates = [c for c in all_cc if c["is_private"]]
        self.assertEqual(sorted(c["name"] for c in privates),
                         sorted(["admin", "plain", "own", "reader", "creator", "modifier"]))
        # /mine: authenticated only; own private center, then shared memberships.
        st, mine, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.auth_header(own))
        self.assertEqual(st, 200)
        self.assertEqual([(c["name"], c["is_private"], c["owner_user_id"], c["can_print"]) for c in mine],
                         [("own", True, own_id, True)])
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers/mine",
                                  headers=self.auth_header(plain))[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers/mine")[0], 401)

        # User balance endpoint requires read_all, target must exist.
        self.assertEqual(self.req("GET", f"/api/v1/finance/users/{own_id}/balance",
                                  headers=self.auth_header(admin))[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/finance/users/{own_id}/balance",
                                  headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:read_all"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/users/9999/balance",
                                  headers=self.auth_header(admin))[:2],
                         (404, {"detail": "User not found"}))

        # Admin-level list/detail access accepts any of read_all/modify/create.
        for tok in (admin, reader, creator, modifier):
            self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers",
                                      headers=self.auth_header(tok))[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers",
                                  headers=self.auth_header(plain))[:2],
                         (403, {"detail": "Missing required permissions for cost center administration"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers",
                                  headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions for cost center administration"}))

        # Mutation gates.
        self.assertEqual(self.req("POST", "/api/v1/finance/cost-centers", payload={"name": "X"},
                                  headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:create"}))
        self.assertEqual(self.req("PATCH", "/api/v1/finance/cost-centers/1", payload={"name": "X"},
                                  headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))
        self.assertEqual(self.req("PATCH", "/api/v1/finance/cost-centers/1/budgets",
                                  payload={"total_budget": 1}, headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))
        self.assertEqual(self.req("POST", "/api/v1/finance/cost-centers/1/members",
                                  payload={"user_id": 1}, headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))
        self.assertEqual(self.req("DELETE", "/api/v1/finance/cost-centers/1",
                                  headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/cost-centers/1/members/{own_id}",
                                  headers=self.auth_header(own))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))

        # API keys: admin-level routes reject API keys (require a real user); /mine needs queue scope.
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key = sim.api_keys_create(caller, {"name": "fin-key", "can_read_status": True,
                                               "can_queue": False})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers",
                                  headers={"X-API-Key": key["key"]})[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers/mine",
                                  headers={"X-API-Key": key["key"]})[:2],
                         (403, {"detail": "API key cannot queue prints"}))
        st, key_q = sim.api_keys_create(caller, {"name": "fin-q", "can_queue": True})
        self.assertEqual(st, 201)
        st, mine_key, _ = self.req("GET", "/api/v1/finance/cost-centers/mine",
                                   headers={"X-API-Key": key_q["key"]})
        self.assertEqual(st, 200)
        self.assertEqual([(c["name"], c["is_private"]) for c in mine_key], [("admin", True)])

    def test_cost_center_crud_members_and_budgets(self) -> None:
        admin, admin_id = self.enable_auth()
        hdr = self.auth_header(admin)
        bob, bob_id = self.make_user("bob", ["cost_centers:read_own"], "192.168.88.61")
        carol, carol_id = self.make_user("carol", [], "192.168.88.62")

        # Create validation.
        for bad in ({}, {"name": ""}, {"name": "x" * 151}, {"name": 5}, {"name": "X", "total_budget": -1},
                    {"name": "X", "monthly_budget": "5"}, {"name": "X", "is_active": 1},
                    {"name": "X", "total_budget": True}):
            self.assertEqual(self.req("POST", "/api/v1/finance/cost-centers", payload=bad, headers=hdr)[:2],
                             (422, {"detail": "Invalid request"}), bad)
        st, total_cc, _ = self.req("POST", "/api/v1/finance/cost-centers", payload={
            "name": "  Workshop  ", "total_budget": 100, "monthly_budget": None}, headers=hdr)
        self.assertEqual(st, 200, total_cc)
        self.assertEqual((total_cc["name"], total_cc["is_private"], total_cc["owner_user_id"],
                          total_cc["is_active"], total_cc["total_balance"], total_cc["total_budget"],
                          total_cc["monthly_budget"], total_cc["budget_mode"], total_cc["budget_limit"],
                          total_cc["budget_used"], total_cc["budget_available"], total_cc["can_print"]),
                         ("Workshop", False, None, True, 0.0, 100.0, None, "total", 100.0, 0.0, 100.0, True))
        st, monthly_cc, _ = self.req("POST", "/api/v1/finance/cost-centers", payload={
            "name": "Monthly", "total_budget": 100, "monthly_budget": 50, "is_active": True}, headers=hdr)
        self.assertEqual((st, monthly_cc["total_budget"], monthly_cc["monthly_budget"],
                          monthly_cc["budget_mode"], monthly_cc["budget_limit"]),
                         (200, None, 50.0, "monthly", 50.0))
        st, inactive_cc, _ = self.req("POST", "/api/v1/finance/cost-centers", payload={
            "name": "Dormant", "is_active": False}, headers=hdr)
        self.assertEqual((st, inactive_cc["is_active"], inactive_cc["budget_mode"]),
                         (200, False, "none"))
        # List filters inactive; ordered private desc, name asc.
        st, active_list, _ = self.req("GET", "/api/v1/finance/cost-centers", headers=hdr)
        names = [c["name"] for c in active_list]
        self.assertNotIn("Dormant", names)
        shared = [c["name"] for c in active_list if not c["is_private"]]
        self.assertEqual(shared, ["Monthly", "Workshop"])
        self.assertTrue(active_list[0]["is_private"])
        st, all_list, _ = self.req("GET", "/api/v1/finance/cost-centers?include_inactive=true", headers=hdr)
        self.assertIn("Dormant", [c["name"] for c in all_list])
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers?include_inactive=maybe", headers=hdr)[:2],
                         (422, {"detail": "Invalid request"}))

        # Get detail with members.
        st, detail, _ = self.req("GET", f"/api/v1/finance/cost-centers/{total_cc['id']}", headers=hdr)
        self.assertEqual((st, detail["members"]), (200, []))
        self.assertEqual(self.req("GET", "/api/v1/finance/cost-centers/9999", headers=hdr)[:2],
                         (404, {"detail": "Cost center not found"}))

        # Memberships.
        st, m1, _ = self.req("POST", f"/api/v1/finance/cost-centers/{total_cc['id']}/members",
                             payload={"user_id": bob_id}, headers=hdr)
        self.assertEqual(st, 200, m1)
        self.assertEqual((m1["cost_center_id"], m1["user_id"], m1["can_print"]),
                         (total_cc["id"], bob_id, True))
        st, m1b, _ = self.req("POST", f"/api/v1/finance/cost-centers/{total_cc['id']}/members",
                              payload={"user_id": bob_id, "can_print": False}, headers=hdr)
        self.assertEqual((st, m1b["id"], m1b["can_print"]), (200, m1["id"], False))
        st, mine_bob, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.auth_header(bob))
        self.assertEqual([(c["name"], c["can_print"]) for c in mine_bob],
                         [("bob", True), ("Workshop", False)])
        self.req("POST", f"/api/v1/finance/cost-centers/{total_cc['id']}/members",
                 payload={"user_id": bob_id, "can_print": True}, headers=hdr)
        st, mine_bob, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.auth_header(bob))
        self.assertEqual(next(c for c in mine_bob if c["name"] == "Workshop")["can_print"], True)
        # Disabled member cannot print.
        self.req("POST", f"/api/v1/finance/cost-centers/{total_cc['id']}/members",
                 payload={"user_id": bob_id, "can_print": False}, headers=hdr)
        st, mine_bob, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.auth_header(bob))
        self.assertEqual(next(c for c in mine_bob if c["name"] == "Workshop")["can_print"], False)
        for bad in ({}, {"user_id": "1"}, {"user_id": 1, "can_print": 1}):
            self.assertEqual(self.req("POST", f"/api/v1/finance/cost-centers/{total_cc['id']}/members",
                                      payload=bad, headers=hdr)[:2], (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("POST", f"/api/v1/finance/cost-centers/{total_cc['id']}/members",
                                  payload={"user_id": 9999}, headers=hdr)[:2],
                         (404, {"detail": "User not found"}))
        self.assertEqual(self.req("POST", "/api/v1/finance/cost-centers/9999/members",
                                  payload={"user_id": bob_id}, headers=hdr)[:2],
                         (404, {"detail": "Cost center not found"}))
        # Members on private centers rejected.
        st, mine_admin, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=hdr)
        private_id = next(c["id"] for c in mine_admin if c["is_private"])
        self.assertEqual(self.req("POST", f"/api/v1/finance/cost-centers/{private_id}/members",
                                  payload={"user_id": bob_id}, headers=hdr)[:2],
                         (400, {"detail": "Private cost center memberships cannot be modified"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/cost-centers/{private_id}/members/{admin_id}",
                                  headers=hdr)[:2],
                         (400, {"detail": "Private cost center memberships cannot be modified"}))
        # Member removal.
        st, detail, _ = self.req("GET", f"/api/v1/finance/cost-centers/{total_cc['id']}", headers=hdr)
        self.assertEqual(len(detail["members"]), 1)
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/cost-centers/{total_cc['id']}/members/9999",
                                  headers=hdr)[:2], (404, {"detail": "Membership not found"}))
        st, resp, _ = self.req("DELETE", f"/api/v1/finance/cost-centers/{total_cc['id']}/members/{bob_id}",
                               headers=hdr)
        self.assertEqual((st, resp), (200, {"status": "success"}))
        st, mine_bob, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.auth_header(bob))
        self.assertEqual([c["name"] for c in mine_bob], ["bob"])

        # Update center.
        st, upd, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}",
                              payload={"name": "Renamed", "is_active": False}, headers=hdr)
        self.assertEqual((st, upd["name"], upd["is_active"]), (200, "Renamed", False))
        st, upd, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}",
                              payload={"name": None, "is_active": None}, headers=hdr)
        self.assertEqual((st, upd["name"], upd["is_active"]), (200, "Renamed", False))
        self.assertEqual(self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}",
                                  payload={"name": ""}, headers=hdr)[:2],
                         (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("PATCH", "/api/v1/finance/cost-centers/9999",
                                  payload={"name": "x"}, headers=hdr)[:2],
                         (404, {"detail": "Cost center not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/finance/cost-centers/{private_id}",
                                  payload={"name": "nope"}, headers=hdr)[:2],
                         (400, {"detail": PRIVATE_MSG}))

        # Budgets.
        st, b, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}/budgets",
                            payload={"total_budget": 25}, headers=hdr)
        self.assertEqual((st, b["total_budget"], b["monthly_budget"], b["budget_mode"], b["budget_limit"]),
                         (200, 25.0, None, "total", 25.0))
        st, b, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}/budgets",
                            payload={"total_budget": 25, "monthly_budget": 10}, headers=hdr)
        self.assertEqual((st, b["total_budget"], b["monthly_budget"], b["budget_mode"]),
                         (200, None, 10.0, "monthly"))
        st, b, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}/budgets",
                            payload={}, headers=hdr)
        self.assertEqual((st, b["total_budget"], b["monthly_budget"], b["budget_mode"],
                          b["budget_limit"], b["budget_used"], b["budget_available"]),
                         (200, None, None, "none", None, None, None))
        for bad in ({"total_budget": -1}, {"monthly_budget": "x"}, {"total_budget": True}):
            self.assertEqual(self.req("PATCH", f"/api/v1/finance/cost-centers/{total_cc['id']}/budgets",
                                      payload=bad, headers=hdr)[:2], (422, {"detail": "Invalid request"}))
        self.assertEqual(self.req("PATCH", "/api/v1/finance/cost-centers/9999/budgets",
                                  payload={"total_budget": 1}, headers=hdr)[:2],
                         (404, {"detail": "Cost center not found"}))
        # Private centers can get budgets.
        st, b, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{private_id}/budgets",
                            payload={"total_budget": 0}, headers=hdr)
        self.assertEqual((st, b["total_budget"], b["budget_mode"], b["budget_limit"]),
                         (200, 0.0, "total", 0.0))

        # Delete guards.
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/cost-centers/{private_id}", headers=hdr)[:2],
                         (400, {"detail": "Private cost centers cannot be deleted"}))
        self.assertEqual(self.req("DELETE", "/api/v1/finance/cost-centers/9999", headers=hdr)[:2],
                         (404, {"detail": "Cost center not found"}))
        tx_id = self.sql(
            "INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount) "
            "VALUES (?, ?, 'print_charge', -5)", (bob_id, total_cc["id"]))
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/cost-centers/{total_cc['id']}", headers=hdr)[:2],
                         (400, {"detail": "Cost center cannot be deleted while transactions reference it"}))
        self.sql("UPDATE wallet_transactions SET is_voided = 1 WHERE id = ?", (tx_id,))
        res_id = self.sql(
            "INSERT INTO budget_reservations (cost_center_id, amount, status, source_type, source_id) "
            "VALUES (?, 3, 'active', 'print_queue', 99)", (total_cc["id"],))
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/cost-centers/{total_cc['id']}", headers=hdr)[:2],
                         (400, {"detail": "Cost center cannot be deleted while active budget reservations "
                                          "reference it"}))
        self.sql("UPDATE budget_reservations SET status = 'released' WHERE id = ?", (res_id,))
        st, resp, _ = self.req("DELETE", f"/api/v1/finance/cost-centers/{total_cc['id']}", headers=hdr)
        self.assertEqual((st, resp), (200, {"status": "success"}))
        con = sim.db_connect()
        try:
            self.assertIsNone(con.execute("SELECT cost_center_id FROM wallet_transactions WHERE id = ?",
                                          (tx_id,)).fetchone()[0])
            self.assertEqual(con.execute("SELECT COUNT(*) FROM budget_reservations WHERE cost_center_id = ?",
                                         (total_cc["id"],)).fetchone()[0], 0)
            self.assertEqual(con.execute("SELECT COUNT(*) FROM cost_center_members WHERE cost_center_id = ?",
                                         (total_cc["id"],)).fetchone()[0], 0)
        finally:
            con.close()

    def test_budget_usage_reserved_and_window(self) -> None:
        admin, admin_id = self.enable_auth()
        hdr = self.auth_header(admin)
        bob, bob_id = self.make_user("bob", [], "192.168.88.61")
        st, cc, _ = self.req("POST", "/api/v1/finance/cost-centers",
                             payload={"name": "Budgeted", "monthly_budget": 30}, headers=hdr)
        self.assertEqual(st, 200, cc)
        cid = cc["id"]
        # Transactions: old charge -4 (total only), current charge -10, current deposit +6,
        # voided charge -100 (ignored).
        now = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime())
        self.sql("INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount, created_at) "
                 "VALUES (?, ?, 'print_charge', -4, '2000-01-01 00:00:00')", (bob_id, cid))
        self.sql("INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount, created_at) "
                 "VALUES (?, ?, 'print_charge', -10, ?)", (bob_id, cid, now))
        self.sql("INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount, created_at) "
                 "VALUES (?, ?, 'deposit', 6, ?)", (bob_id, cid, now))
        self.sql("INSERT INTO wallet_transactions (user_id, cost_center_id, transaction_type, amount, created_at, "
                 "is_voided) VALUES (?, ?, 'print_charge', -100, ?, 1)", (bob_id, cid, now))
        # Reservations: active 3.5; queue estimate 2 (counts); queue with active reservation 5 (not double);
        # completed queue 99 (ignored).
        self.sql("INSERT INTO budget_reservations (cost_center_id, amount, status, source_type, source_id) "
                 "VALUES (?, 3.5, 'active', 'manual', 1)", (cid,))
        q1 = self.sql("INSERT INTO print_queue (cost_center_id, estimated_cost, status, position) "
                      "VALUES (?, 2.0, 'pending', 1)", (cid,))
        q2 = self.sql("INSERT INTO print_queue (cost_center_id, estimated_cost, status, position) "
                      "VALUES (?, 5.0, 'printing', 2)", (cid,))
        self.sql("INSERT INTO budget_reservations (cost_center_id, amount, status, source_type, source_id) "
                 "VALUES (?, 5.0, 'active', 'print_queue', ?)", (cid, q2))
        self.sql("INSERT INTO print_queue (cost_center_id, estimated_cost, status, position) "
                 "VALUES (?, 99.0, 'completed', 3)", (cid,))
        # Older release or inactive reservation ignored.
        self.sql("INSERT INTO budget_reservations (cost_center_id, amount, status, source_type, source_id) "
                 "VALUES (?, 50, 'released', 'manual', 2)", (cid,))
        st, detail, _ = self.req("GET", f"/api/v1/finance/cost-centers/{cid}", headers=hdr)
        self.assertEqual(st, 200, detail)
        self.assertEqual((detail["total_balance"], detail["total_budget"], detail["monthly_budget"],
                          detail["budget_mode"], detail["budget_limit"], detail["budget_used"],
                          detail["budget_available"]),
                         (-8.0, None, 30.0, "monthly", 30.0, 10.0, 9.5))
        # Total budget switches used to total usage.
        st, detail, _ = self.req("PATCH", f"/api/v1/finance/cost-centers/{cid}/budgets",
                                 payload={"total_budget": 20}, headers=hdr)
        self.assertEqual((detail["budget_mode"], detail["budget_limit"], detail["budget_used"],
                          detail["budget_available"]), ("total", 20.0, 14.0, 0.0))
        # Mine shows the same summary data for a member (can_print reflected).
        self.req("POST", f"/api/v1/finance/cost-centers/{cid}/members", payload={"user_id": bob_id}, headers=hdr)
        st, mine, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.auth_header(bob))
        row = next(c for c in mine if c["id"] == cid)
        self.assertEqual((row["total_balance"], row["budget_mode"], row["budget_used"],
                          row["budget_available"], row["can_print"]), (-8.0, "total", 14.0, 0.0, True))
        # Reset day setting changes monthly window: setting day 31 with today < 31 moves start to
        # previous month; a transaction placed 40 days ago stays excluded while old 2000 stays excluded.
        self.sql("INSERT INTO settings (key, value) VALUES ('finance_budget_reset_day', '31') "
                 "ON CONFLICT(key) DO UPDATE SET value = '31'")
        self.req("PATCH", f"/api/v1/finance/cost-centers/{cid}/budgets",
                 payload={"monthly_budget": 30}, headers=hdr)
        st, detail, _ = self.req("GET", f"/api/v1/finance/cost-centers/{cid}", headers=hdr)
        self.assertEqual((st, detail["budget_used"]), (200, 10.0))


if __name__ == "__main__":
    unittest.main()
