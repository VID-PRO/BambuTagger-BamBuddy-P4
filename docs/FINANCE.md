# Phase 2c - Finance (cost centers & wallets)

Subset of upstream `models/finance.py`, `schemas/finance.py`,
`api/routes/finance.py` and the finance helpers in `services/finance_balance.py`
/ `finance_budget.py`, backed by schema **v24** (`cost_centers`,
`cost_center_members`, `user_wallets`, `wallet_transactions`,
`budget_reservations`; 47 tables total since schema v27 adds the notification/template/preferences tables, `docs/STORAGE.md`). Firmware logic lives
in `components/bam_finance/` (`bam_finance.cpp`); simulator mirrors it in
`tools/simulate_p4.py`; tests: `tests/test_simulator_finance_cost_centers.py`.

Auth: every finance route requires an authenticated JWT user (`401
Authentication required` when auth is disabled, credentials are missing, or an
API key is used on routes that use `require_auth_if_enabled`). Permission-gated
routes use the usual `403 Missing required permissions: <perm>` detail; the
cost-center administration routes (`GET /cost-centers`, `GET
/cost-centers/{id}`) accept any of `cost_centers:read_all`,
`cost_centers:modify`, `cost_centers:create` and otherwise answer `403 Missing
required permissions for cost center administration`. API keys have no finance
scope mapping and are rejected by `RequirePermissionIfAuthEnabled` routes; `GET
/cost-centers/mine` allows an API key only with effective `queue:create` (key
`can_queue` + owner permission), else `403 API key cannot queue prints` (an
ownerless key gets `[]`).

## Defaults

Every user has a wallet row, one private cost center (name = username,
`is_private=1, is_active=1, owner_user_id=user.id`, 12-hex code), and a
self-membership (`can_print=1`). The firmware backfills this for existing users
at finance init and lazily on finance reads; creating/listing centers syncs
missing users. The private center cannot be renamed/deactivated (`400 Private
cost centers cannot be deactivated or renamed; set their budget to 0 to prevent
printing`), have memberships modified (`400 Private cost center memberships
cannot be modified`), or be deleted (`400 Private cost centers cannot be
deleted`). Budgets can be set on private centers.

Balances report the install `currency` setting (default `USD`). A wallet balance
is returned as stored; without a wallet row it falls back to the sum of personal
transactions (unassigned or assigned to the user's own private center, non-voided).

## Endpoints

| Method | Path | Permission | Contract |
| --- | --- | --- | --- |
| `GET` | `/api/v1/finance/me/balance` | `cost_centers:read_own` + authenticated JWT | `WalletBalanceResponse` `{user_id, balance, currency, updated_at}`; ensures defaults. |
| `GET` | `/api/v1/finance/users/{user_id}/balance` | `cost_centers:read_all` + authenticated JWT | `404 User not found`; same balance shape; ensures defaults for the target user. |
| `GET` | `/api/v1/finance/cost-centers/mine` | authenticated JWT (API key with effective `queue:create`) | Active cost centers where caller owns the private center or is a member; ordered private desc, name asc. `can_print`: private owner true, else membership `can_print`. |
| `GET` | `/api/v1/finance/cost-centers?include_inactive=` | admin access (any of read_all/modify/create) | Ordered private desc, name asc; inactive excluded unless `include_inactive=true` (invalid bool -> 422). |
| `POST` | `/api/v1/finance/cost-centers` | `cost_centers:create` | Body `CostCenterCreateRequest`: `name` 1..150 (stored trimmed), optional nullable `total_budget`/`monthly_budget` >= 0 (invalid -> 422), `is_active` bool default true. `monthly_budget` wins when both set. Creates shared center, random 12-hex code, returns summary. |
| `GET` | `/api/v1/finance/cost-centers/{id}` | admin access | `404 Cost center not found`; summary plus `members` array (`id, cost_center_id, user_id, can_print, created_at`) ordered id. |
| `PATCH` | `/api/v1/finance/cost-centers/{id}` | `cost_centers:modify` | Body optional `name` 1..150 / `is_active` bool; null ignored; validation 422; `404 Cost center not found`; private -> 400 message above; returns summary. |
| `PATCH` | `/api/v1/finance/cost-centers/{id}/budgets` | `cost_centers:modify` | Body optional nullable `total_budget`/`monthly_budget` >= 0 (invalid -> 422); `monthly_budget` wins if set, else `total_budget`, else both null; `404`; returns summary. |
| `POST` | `/api/v1/finance/cost-centers/{id}/members` | `cost_centers:modify` | Body `{user_id: int, can_print: bool = true}` (wrong types -> 422); `404 Cost center not found`; private 400; `404 User not found`; upserts membership; returns member response. |
| `DELETE` | `/api/v1/finance/cost-centers/{id}` | `cost_centers:modify` | `404`; private 400; non-voided wallet transaction -> `400 Cost center cannot be deleted while transactions reference it`; active budget reservation -> `400 Cost center cannot be deleted while active budget reservations reference it`; otherwise nulls voided/old transaction references, deletes reservations/members/center, returns `{"status":"success"}`. |
| `DELETE` | `/api/v1/finance/cost-centers/{id}/members/{user_id}` | `cost_centers:modify` | `404 Cost center not found`; private 400; `404 Membership not found`; deletes and returns `{"status":"success"}`. |

## Summary and budget math

`CostCenterSummaryResponse`: `id, name, is_private, owner_user_id, is_active,
total_balance, total_budget, monthly_budget, budget_mode, budget_limit,
budget_used, budget_available, can_print`.

- `total_balance` = sum of non-voided wallet transaction amounts for the center.
- `budget_mode` = `monthly` when `monthly_budget` is set, else `total` when
  `total_budget` is set, else `none`; limit is that value.
- `budget_used` = spend (absolute negative amounts) of non-voided transactions
  for the center, restricted to `created_at >=` the monthly budget window start
  (UTC) for `monthly`, all-time for `total`, null for `none`. Window uses
  `finance_budget_reset_day` (1..31, default 1; clamps to month length) and
  reset timezone (firmware computes UTC; simulator supports tz names via
  zoneinfo).
- Reserved = active `budget_reservations` amounts plus pending/printing
  `print_queue` `estimated_cost` for the center that have no active
  `print_queue` reservation covering them.
- `budget_available` = `max(0, limit - used - reserved)` when a limit exists,
  else null.

## Wallet transactions and ledger

| Method | Path | Permission | Contract |
| --- | --- | --- | --- |
| `GET` | `/api/v1/finance/me/transactions?limit=&offset=` | `cost_centers:read_own` + authenticated JWT | `limit` 1..500 default 50, `offset` >= 0 default 0 (invalid -> 422). Returns `{items, total, limit, offset}` over non-voided transactions of the caller ordered `created_at DESC, id DESC`. `balance_after` on personal transactions (unassigned or caller's own private center) is recomputed as the running personal balance up to that row; shared-center rows keep the stored cost-center running balance. |
| `GET` | `/api/v1/finance/transactions?limit=&offset=&user_id=` | `cost_centers:read_all` + authenticated JWT | Same wrapper across all users' non-voided transactions; optional `user_id` must exist (`404 User not found`) and filters rows; stored `balance_after` used. |
| `GET` | `/api/v1/finance/users/{user_id}/transactions?limit=&offset=` | `cost_centers:read_all` + authenticated JWT | `404 User not found`; plain array of the user's non-voided transactions ordered `created_at DESC, id DESC`, paged. |
| `POST` | `/api/v1/finance/transactions/manual` | `cost_centers:modify` + authenticated JWT | Body `ManualPrintRequest`: required `user_id`, `cost_center_id`, `amount > 0`, optional nullable `description`, `created_at` ISO datetime. `404 User not found` / `404 Cost center not found`. Stores a `manual_adjustment` with negative amount `-abs(amount)`, default description `Manual print charge`, `created_by_user_id` actor, provided timestamp (or now UTC), then rebuilds the ledger; returns `WalletTransactionResponse`. |
| `POST` | `/api/v1/finance/users/{user_id}/deposit` | `cost_centers:modify` + authenticated JWT | Body `WalletAdjustmentRequest`: `amount > 0`, optional nullable `description`, `cost_center_id`. `404 User not found` / `404 Cost center not found`. Positive transaction; personal target gets wallet balance validation/update; shared cost center validates/updates that center's global balance. Response `{transaction, balance}`; personal transactions return the updated wallet in `balance` (currency + updated_at), shared-center transactions return the new center balance with the transaction timestamp. |
| `POST` | `/api/v1/finance/users/{user_id}/withdraw` | `cost_centers:modify` + authenticated JWT | Same body/response as deposit with negative amount: personal wallet `400 Insufficient balance for withdrawal`; shared center `400 Insufficient cost center balance for withdrawal`; own private center checks center balance first and then personal wallet balance. |
| `PATCH` | `/api/v1/finance/transactions/{id}` | `cost_centers:modify` + authenticated JWT | `404 Transaction not found` for missing or voided rows. Optional `user_id` (non-null applied, must exist -> `404 User not found`), `cost_center_id` (present null clears; non-null must exist -> `404 Cost center not found`), `amount` (non-null applied), `description` (non-null applied, appending ` (Admin edit)` unless already ending with it). Validation 422; ledger rebuilt afterwards; returns updated transaction. |
| `DELETE` | `/api/v1/finance/transactions/{id}` | `cost_centers:modify` + authenticated JWT | `404 Transaction not found` if missing/voided; marks `is_voided=1` (kept as run-scoped tombstone), rebuilds ledger, returns `{"status": "success"}`. Voided rows are excluded from all listings, balances and budget usage. |
| `POST` | `/api/v1/finance/rebuild-balance-ledger` | `cost_centers:modify` + authenticated JWT | Recomputes `balance_after` on every non-voided transaction (running personal balances for unassigned/private-owned centers, global running balance per cost center) and syncs every wallet balance; returns `{status: "success", transactions_rebuilt: N, message: "Rebuilt N wallet ledger values"}` where N counts changed transactions + changed wallets. |

Transaction response fields (`WalletTransactionResponse`): `id, user_id,
cost_center_id, transaction_type (print_charge|deposit|withdraw|manual_adjustment),
amount, balance_after, description, created_by_user_id, print_run_id,
print_archive_id, print_queue_id, created_at`.

## Deferred

Automatic print charging at dispatch/completion (hardware/live print runtime)
and billing reservation lifecycle hooks remain follow-up work; the tables and
schema columns (`wallet_transactions`, `budget_reservations`) are already live
and used for balances/budget usage.
