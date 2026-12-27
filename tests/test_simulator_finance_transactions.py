"""Tests for Phase-2c finance wallet transactions, ledger repair, deposits,
withdrawals and manual charges."""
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


class FinanceTransactionsTestCase(unittest.TestCase):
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

    def hdr(self, token: str) -> dict[str, str]:
        return {"Authorization": f"Bearer {token}"}

    def make_center(self, admin: str, name: str = "Shared", **extra) -> dict:
        st, body, _ = self.req("POST", "/api/v1/finance/cost-centers",
                               payload={"name": name, **extra}, headers=self.hdr(admin))
        self.assertEqual(st, 200, body)
        return body

    def test_adjustments_listings_and_validation(self) -> None:
        admin, admin_id = self.enable_auth()
        bob, bob_id = self.make_user("bob", ["cost_centers:read_own"], "192.168.88.61")
        carol, carol_id = self.make_user("carol", ["cost_centers:read_own"], "192.168.88.62")
        ah = self.hdr(admin)
        shared = self.make_center(admin, "Shared")
        cid = shared["id"]
        st, minel, _ = self.req("GET", "/api/v1/finance/cost-centers/mine", headers=self.hdr(bob))
        self.assertEqual(st, 200)
        bob_private = next(c["id"] for c in minel if c["is_private"])
        # Sync defaults for carol too.
        self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(carol))

        # Deposit to personal wallet.
        st, dep, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                              payload={"amount": 50, "description": "Gift"}, headers=ah)
        self.assertEqual(st, 200, dep)
        tx1 = dep["transaction"]
        self.assertEqual((tx1["user_id"], tx1["cost_center_id"], tx1["transaction_type"], tx1["amount"],
                          tx1["balance_after"], tx1["description"], tx1["created_by_user_id"],
                          tx1["print_run_id"], tx1["print_archive_id"], tx1["print_queue_id"]),
                         (bob_id, None, "deposit", 50.0, 50.0, "Gift", admin_id, None, None, None))
        self.assertEqual((dep["balance"]["user_id"], dep["balance"]["balance"], dep["balance"]["currency"]),
                         (bob_id, 50.0, "USD"))
        self.assertIsInstance(dep["balance"]["updated_at"], str)
        # Deposit to bob's private center affects personal wallet too.
        st, dep_priv, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                                   payload={"amount": 5, "cost_center_id": bob_private}, headers=ah)
        self.assertEqual((st, dep_priv["transaction"]["balance_after"], dep_priv["balance"]["balance"]),
                         (200, 5.0, 55.0))
        # Deposit to a shared cost center only changes the center balance.
        st, dep_cc, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                                 payload={"amount": 20, "description": "Center", "cost_center_id": cid},
                                 headers=ah)
        self.assertEqual(st, 200, dep_cc)
        self.assertEqual((dep_cc["transaction"]["balance_after"], dep_cc["balance"]["balance"],
                          dep_cc["balance"]["user_id"]), (20.0, 20.0, bob_id))
        self.assertEqual(dep_cc["balance"]["updated_at"], dep_cc["transaction"]["created_at"])
        st, bal_bob, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(bob))
        self.assertEqual((st, bal_bob["balance"]), (200, 55.0))
        # Withdraw personal.
        st, wd, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                             payload={"amount": 10}, headers=ah)
        self.assertEqual(st, 200, wd)
        self.assertEqual((wd["transaction"]["transaction_type"], wd["transaction"]["amount"],
                          wd["transaction"]["balance_after"], wd["balance"]["balance"]),
                         ("withdraw", -10.0, 45.0, 45.0))
        # Withdraw shared center.
        st, wd_cc, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                                payload={"amount": 5, "cost_center_id": cid, "description": "Use"},
                                headers=ah)
        self.assertEqual((st, wd_cc["transaction"]["amount"], wd_cc["transaction"]["balance_after"],
                          wd_cc["balance"]["balance"], wd_cc["balance"]["updated_at"]),
                         (200, -5.0, 15.0, 15.0, wd_cc["transaction"]["created_at"]))
        st, bal_bob, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(bob))
        self.assertEqual(bal_bob["balance"], 45.0)
        # Insufficient withdrawals do not create transactions.
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                                  payload={"amount": 100}, headers=ah)[:2],
                         (400, {"detail": "Insufficient balance for withdrawal"}))
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                                  payload={"amount": 100, "cost_center_id": cid}, headers=ah)[:2],
                         (400, {"detail": "Insufficient cost center balance for withdrawal"}))
        # Withdrawing own private balance below zero fails on cost-center check.
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                                  payload={"amount": 10, "cost_center_id": bob_private}, headers=ah)[:2],
                         (400, {"detail": "Insufficient cost center balance for withdrawal"}))
        # Validation and missing targets.
        for bad in ({}, {"amount": 0}, {"amount": -5}, {"amount": "5"}, {"amount": True},
                    {"amount": 5, "description": 5}, {"amount": 5, "cost_center_id": "1"}):
            self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                                      payload=bad, headers=ah)[:2], (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/finance/users/9999/deposit",
                                  payload={"amount": 5}, headers=ah)[:2],
                         (404, {"detail": "User not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                                  payload={"amount": 5, "cost_center_id": 9999}, headers=ah)[:2],
                         (404, {"detail": "Cost center not found"}))

        # Lists.
        st, mine, _ = self.req("GET", "/api/v1/finance/me/transactions", headers=self.hdr(bob))
        self.assertEqual(st, 200, mine)
        self.assertEqual((mine["total"], mine["limit"], mine["offset"], len(mine["items"])), (5, 50, 0, 5))
        self.assertEqual([i["id"] for i in mine["items"]],
                         sorted([i["id"] for i in mine["items"]], reverse=True))
        by_id = {i["id"]: i for i in mine["items"]}
        # Personal tx balance_after is the running personal balance; shared center tx keeps its stored value.
        self.assertEqual((by_id[tx1["id"]]["balance_after"], by_id[dep_priv["transaction"]["id"]]["balance_after"],
                          by_id[dep_cc["transaction"]["id"]]["balance_after"]), (50.0, 55.0, 20.0))
        tx_withdraw = next(i for i in mine["items"] if i["transaction_type"] == "withdraw"
                           and i["cost_center_id"] is None)
        self.assertEqual((tx_withdraw["amount"], tx_withdraw["balance_after"]), (-10.0, 45.0))
        st, page, _ = self.req("GET", "/api/v1/finance/me/transactions?limit=2&offset=1", headers=self.hdr(bob))
        self.assertEqual((st, page["total"], page["limit"], page["offset"], len(page["items"])),
                         (200, 5, 2, 1, 2))
        for q in ("?limit=0", "?limit=501", "?offset=-1", "?limit=x", "?offset=y"):
            self.assertEqual(self.req("GET", f"/api/v1/finance/me/transactions{q}",
                                      headers=self.hdr(bob))[:2], (422, {"detail": "Invalid request"}), q)

        # All transactions (admin) + user filter/paging.
        st, all_tx, _ = self.req("GET", "/api/v1/finance/transactions", headers=ah)
        self.assertEqual((st, all_tx["total"], len(all_tx["items"])), (200, 5, 5))
        st, all_carol, _ = self.req("GET", f"/api/v1/finance/transactions?user_id={carol_id}", headers=ah)
        self.assertEqual((st, all_carol["total"], all_carol["items"]), (200, 0, []))
        self.assertEqual(self.req("GET", "/api/v1/finance/transactions?user_id=9999", headers=ah)[:2],
                         (404, {"detail": "User not found"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/transactions?user_id=x", headers=ah)[:2],
                         (422, {"detail": "Invalid request"}))
        st, bob_list, _ = self.req("GET", f"/api/v1/finance/users/{bob_id}/transactions?limit=2", headers=ah)
        self.assertEqual((st, len(bob_list)), (200, 2))
        self.assertEqual(self.req("GET", "/api/v1/finance/users/9999/transactions", headers=ah)[:2],
                         (404, {"detail": "User not found"}))

        # Permission gates.
        plain, _ = self.make_user("plain", [], "192.168.88.63")
        ro, _ = self.make_user("ro", ["cost_centers:read_own"], "192.168.88.64")
        ra, _ = self.make_user("ra", ["cost_centers:read_all"], "192.168.88.65")
        mod, _ = self.make_user("mod", ["cost_centers:modify"], "192.168.88.66")
        self.assertEqual(self.req("GET", "/api/v1/finance/me/transactions",
                                  headers=self.hdr(plain))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:read_own"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/me/transactions", headers=self.hdr(ro))[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/finance/transactions", headers=self.hdr(ro))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:read_all"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/transactions", headers=self.hdr(ra))[0], 200)
        self.assertEqual(self.req("GET", f"/api/v1/finance/users/{bob_id}/transactions",
                                  headers=self.hdr(ro))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:read_all"}))
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                                  payload={"amount": 1}, headers=self.hdr(ro))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                                  payload={"amount": 1}, headers=self.hdr(ra))[:2],
                         (403, {"detail": "Missing required permissions: cost_centers:modify"}))
        st, adj, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit",
                              payload={"amount": 1}, headers=self.hdr(mod))
        self.assertEqual(st, 200, adj)
        self.assertEqual(self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                                  payload={"amount": 1}, headers=self.hdr(ra))[0], 403)
        self.assertEqual(self.req("PATCH", f"/api/v1/finance/transactions/{tx1['id']}",
                                  payload={"description": "x"}, headers=self.hdr(ra))[0], 403)
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/transactions/{tx1['id']}",
                                  headers=self.hdr(ra))[0], 403)
        self.assertEqual(self.req("POST", "/api/v1/finance/transactions/manual",
                                  payload={"user_id": bob_id, "cost_center_id": cid, "amount": 1},
                                  headers=self.hdr(ra))[0], 403)
        self.assertEqual(self.req("POST", "/api/v1/finance/rebuild-balance-ledger",
                                  headers=self.hdr(ra))[0], 403)
        # Auth-off routes require authentication (401).
        sim.STATE["sd_mounted"] = True

    def test_manual_edit_delete_rebuild_ledger(self) -> None:
        admin, admin_id = self.enable_auth()
        bob, bob_id = self.make_user("bob", ["cost_centers:read_own"], "192.168.88.61")
        carol, carol_id = self.make_user("carol", ["cost_centers:read_own"], "192.168.88.62")
        ah = self.hdr(admin)
        shared = self.make_center(admin, "Shared")
        cid = shared["id"]
        self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(bob))
        self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(carol))

        # Manual print charge.
        st, manual, _ = self.req("POST", "/api/v1/finance/transactions/manual", headers=ah, payload={
            "user_id": bob_id, "cost_center_id": cid, "amount": 12.5,
            "created_at": "2026-01-02T03:04:05"})
        self.assertEqual(st, 200, manual)
        self.assertEqual((manual["user_id"], manual["cost_center_id"], manual["transaction_type"],
                          manual["amount"], manual["balance_after"], manual["description"],
                          manual["created_by_user_id"], manual["created_at"]),
                         (bob_id, cid, "manual_adjustment", -12.5, -12.5, "Manual print charge",
                          admin_id, "2026-01-02T03:04:05"))
        st, manual2, _ = self.req("POST", "/api/v1/finance/transactions/manual", headers=ah, payload={
            "user_id": bob_id, "cost_center_id": cid, "amount": 5, "description": "Custom"})
        self.assertEqual((st, manual2["amount"], manual2["balance_after"], manual2["description"]),
                         (200, -5.0, -17.5, "Custom"))
        for bad in ({"user_id": bob_id, "cost_center_id": cid},
                    {"user_id": bob_id, "cost_center_id": cid, "amount": 0},
                    {"user_id": bob_id, "cost_center_id": cid, "amount": -1},
                    {"user_id": bob_id, "cost_center_id": cid, "amount": 1, "description": 5},
                    {"user_id": bob_id, "cost_center_id": cid, "amount": 1, "created_at": "bad"},
                    {"user_id": "1", "cost_center_id": cid, "amount": 1}):
            self.assertEqual(self.req("POST", "/api/v1/finance/transactions/manual", headers=ah,
                                      payload=bad)[:2], (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/finance/transactions/manual", headers=ah,
                                  payload={"user_id": 9999, "cost_center_id": cid, "amount": 1})[:2],
                         (404, {"detail": "User not found"}))
        self.assertEqual(self.req("POST", "/api/v1/finance/transactions/manual", headers=ah,
                                  payload={"user_id": bob_id, "cost_center_id": 9999, "amount": 1})[:2],
                         (404, {"detail": "Cost center not found"}))

        # Deposit + withdrawals cascade through manual entries and then edit/delete.
        self.req("POST", f"/api/v1/finance/users/{bob_id}/deposit", payload={"amount": 100}, headers=ah)
        st, wd, _ = self.req("POST", f"/api/v1/finance/users/{bob_id}/withdraw",
                             payload={"amount": 30}, headers=ah)
        # Edit manual2: change amount to -2 -> cc running balances rebuilt (-12.5 -2 = -14.5).
        st, edited, _ = self.req("PATCH", f"/api/v1/finance/transactions/{manual2['id']}",
                                 payload={"amount": -2, "description": "Changed"}, headers=ah)
        self.assertEqual(st, 200, edited)
        self.assertEqual((edited["amount"], edited["description"], edited["balance_after"]),
                         (-2.0, "Changed (Admin edit)", -14.5))
        # Description already ending marker is not doubled; user_id move to carol; cc clears with null.
        st, edited2, _ = self.req("PATCH", f"/api/v1/finance/transactions/{manual['id']}",
                                  payload={"description": "Done (Admin edit)", "user_id": carol_id,
                                           "cost_center_id": None}, headers=ah)
        self.assertEqual((st, edited2["description"], edited2["user_id"], edited2["cost_center_id"],
                          edited2["balance_after"]),
                         (200, "Done (Admin edit)", carol_id, None, -12.5))
        self.assertEqual(self.req("PATCH", f"/api/v1/finance/transactions/{manual['id']}",
                                  payload={"user_id": 9999}, headers=ah)[:2],
                         (404, {"detail": "User not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/finance/transactions/{manual['id']}",
                                  payload={"cost_center_id": 9999}, headers=ah)[:2],
                         (404, {"detail": "Cost center not found"}))
        self.assertEqual(self.req("PATCH", "/api/v1/finance/transactions/9999",
                                  payload={"amount": 1}, headers=ah)[:2],
                         (404, {"detail": "Transaction not found"}))
        for bad in ({"user_id": "1"}, {"cost_center_id": "1"}, {"amount": "1"}, {"amount": True},
                    {"description": 5}):
            self.assertEqual(self.req("PATCH", f"/api/v1/finance/transactions/{manual2['id']}",
                                      payload=bad, headers=ah)[:2], (422, {"detail": "Invalid request"}), bad)
        # Transaction edit ignores explicit null on user_id/amount/description (description null ignored).
        st, same, _ = self.req("PATCH", f"/api/v1/finance/transactions/{manual2['id']}",
                               payload={"user_id": None, "amount": None, "description": None}, headers=ah)
        self.assertEqual((st, same["user_id"], same["amount"], same["description"]),
                         (200, bob_id, -2.0, "Changed (Admin edit)"))

        # Corrupt ledgers, then rebuild endpoint repairs balance_after and wallet balances.
        self.sql("UPDATE wallet_transactions SET balance_after = 999 WHERE is_voided = 0")
        self.sql("UPDATE user_wallets SET balance = 12345")
        st, rebuild, _ = self.req("POST", "/api/v1/finance/rebuild-balance-ledger", headers=ah)
        self.assertEqual(st, 200, rebuild)
        self.assertEqual(rebuild["status"], "success")
        self.assertGreater(rebuild["transactions_rebuilt"], 0)
        self.assertEqual(rebuild["message"], f"Rebuilt {rebuild['transactions_rebuilt']} wallet ledger values")
        st, bal_bob, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(bob))
        self.assertEqual((st, bal_bob["balance"]), (200, 70.0))
        st, bal_carol, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(carol))
        self.assertEqual((st, bal_carol["balance"]), (200, -12.5))
        con = sim.db_connect()
        try:
            self.assertEqual(con.execute("SELECT COUNT(*) FROM wallet_transactions WHERE is_voided = 0 "
                                         "AND balance_after = 999").fetchone()[0], 0)
            self.assertEqual(con.execute("SELECT balance_after FROM wallet_transactions WHERE id = ?",
                                         (manual2["id"],)).fetchone()[0], -2.0)
        finally:
            con.close()
        st, rebuild2, _ = self.req("POST", "/api/v1/finance/rebuild-balance-ledger", headers=ah)
        self.assertEqual((st, rebuild2["transactions_rebuilt"]), (200, 0))

        # Delete transaction: voided tombstone, balance rebuilt.
        st, resp, _ = self.req("DELETE", f"/api/v1/finance/transactions/{manual2['id']}", headers=ah)
        self.assertEqual((st, resp), (200, {"status": "success"}))
        self.assertEqual(self.req("DELETE", f"/api/v1/finance/transactions/{manual2['id']}", headers=ah)[:2],
                         (404, {"detail": "Transaction not found"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/finance/transactions/{manual2['id']}",
                                  payload={"amount": 1}, headers=ah)[:2],
                         (404, {"detail": "Transaction not found"}))
        con = sim.db_connect()
        try:
            row = con.execute("SELECT is_voided FROM wallet_transactions WHERE id = ?",
                              (manual2["id"],)).fetchone()
            self.assertEqual(row["is_voided"], 1)
        finally:
            con.close()
        # Bob had 100 deposit, 30 withdraw; manual2 voided; shared cc manual (-12.5) moved to carol's
        # personal wallet because cc was cleared, so bob's wallet stays 70.
        st, bal_bob, _ = self.req("GET", "/api/v1/finance/me/balance", headers=self.hdr(bob))
        self.assertEqual((st, bal_bob["balance"]), (200, 70.0))
        st, mine, _ = self.req("GET", "/api/v1/finance/me/transactions", headers=self.hdr(bob))
        self.assertNotIn(manual2["id"], [i["id"] for i in mine["items"]])
        self.assertEqual(mine["total"], 2)  # deposit + withdraw
        st, all_tx, _ = self.req("GET", "/api/v1/finance/transactions", headers=ah)
        self.assertNotIn(manual2["id"], [i["id"] for i in all_tx["items"]])

    def test_auth_off_and_api_key_denied(self) -> None:
        # Finance transaction routes also require auth when auth is disabled.
        self.assertEqual(self.req("GET", "/api/v1/finance/me/transactions")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("GET", "/api/v1/finance/transactions")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", "/api/v1/finance/users/1/deposit",
                                  raw=b"", ctype="application/json")[:2],
                         (401, {"detail": "Authentication required"}))
        self.assertEqual(self.req("POST", "/api/v1/finance/transactions/manual",
                                  raw=b"", ctype="application/json")[:2],
                         (401, {"detail": "Authentication required"}))
        admin, admin_id = self.enable_auth()
        caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        st, key = sim.api_keys_create(caller, {"name": "fin-tx", "can_read_status": True})
        self.assertEqual(st, 201)
        self.assertEqual(self.req("GET", "/api/v1/finance/me/transactions",
                                  headers={"X-API-Key": key["key"]})[0], 403)
        self.assertEqual(self.req("GET", "/api/v1/finance/transactions",
                                  headers={"X-API-Key": key["key"]})[0], 403)


if __name__ == "__main__":
    unittest.main()
