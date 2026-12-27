# Phase 2c - Finance (cost centers & wallets)

Subset of upstream `models/finance.py`, `schemas/finance.py`,
`api/routes/finance.py` and the finance helpers in `services/finance_balance.py`
/ `finance_budget.py`, backed by schema **v24** (`cost_centers`,
`cost_center_members`, `user_wallets`, `wallet_transactions`,
`budget_reservations`; 42 tables total, `docs/STORAGE.md`). Firmware logic lives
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

## Deferred (next finance slice)

Wallet transaction listing/adjustment endpoints (`/finance/me/transactions`,
`/finance/transactions*`, `/finance/users/{id}/transactions|deposit|withdraw`,
`/finance/transactions/manual`, `/finance/rebuild-balance-ledger`), the full
`repair_wallet_ledger_internal` rebuild, and automatic print charging at
dispatch/completion (hardware/live print runtime) are the next slice; the
tables and schema columns (`wallet_transactions`, `budget_reservations`) are
already live and used for balances/budget usage.
