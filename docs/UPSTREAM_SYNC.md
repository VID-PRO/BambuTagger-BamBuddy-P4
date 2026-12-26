# Upstream sync workflow

Upstream: <https://github.com/maziggy/bambuddy> (branch `main`, AGPL-3.0). The imported revision
is pinned in `upstream.lock.json`. The actual upstream checkout is kept in the git-ignored cache
`.upstream/bambuddy` (blobless partial clone, sparse checkout of `backend/app` for inventory).
Nothing in the firmware depends on Python at build time.

## Commands

Run from the project root with Python 3.10+ and Git installed:

```bash
# 1) Check whether upstream main has new commits since the pin
python scripts/import_upstream.py check
# exit code 2 with --fail-on-new when newer commits exist

# 2) Generate an import/porting report without changing the pin
python scripts/import_upstream.py report --ref main
# -> upstream/reports/<date>-<old7>-<new7>.md

# 3) Import: fetch ref, write report, advance upstream.lock.json, regenerate inventory
python scripts/import_upstream.py import --ref main

# 4) Regenerate inventory for the pinned commit (or a ref/SHA)
python scripts/import_upstream.py inventory
python scripts/import_upstream.py inventory --commit <ref-or-sha>
```

Requirements: `git` on `PATH`, network access to GitHub for the initial clone/fetch. The script
only uses the Python standard library.

## What gets generated

- `upstream.lock.json` — repository, branch, commit SHA/date/subject, upstream `APP_VERSION`,
  license, pin date.
- `upstream/inventory.json` — file counts by area/handling, backend Python domain stats, frontend
  page/component/locale counts, dependency counts.
- `upstream/routes.json` — extracted FastAPI endpoints: `methods`, `path`, `file`, `function`,
  `line`, `router_prefix` (parsed with `ast` from `backend/app/api/routes/*.py`).
- `docs/upstream/INVENTORY.md` — readable summary and route-file table.
- `upstream/reports/<date>-<old>-<new>.md` — commits, changed paths classified by
  `upstream/port-map.json`, local target suggestions and a porting checklist.
- `components/bam_auth/default_groups.json` — system groups/permissions embedded into the
  firmware (and read by the simulator).
- `components/bam_auth/permissions.json` — all permissions grouped into categories with UI
  labels (`GET /api/v1/groups/permissions`), plus the upstream API-key scope map
  (`_APIKEY_SCOPE_BY_PERMISSION` from `backend/app/core/auth.py`).
  Both files are generated from the pinned upstream tree with
  `python scripts/gen_default_groups.py`. Re-run it when an import changes
  `permissions.py` or `auth.py` (CI checks the files are current after `inventory`).

## Port map (`upstream/port-map.json`)

Each changed upstream file is matched against ordered regex rules and assigned:

- `area`: e.g. `api`, `models`, `services-printer`, `services-library`, `core`, `frontend`,
  `host-offload`, `tests`, `docs`, `dependencies`, `deployment`
- `handling`:
  - `port` — native C++/ESP-IDF implementation required
  - `port-with-adaptation` — port with replaced host dependencies (ffmpeg/PDFium/git/slicers)
  - `host-only-or-companion` — not practical on ESP32-P4 alone; companion service or deferral
  - `upstream-spa` — upstream React build served from SD card
  - `sd-data` — runtime data/static content copied to SD
  - `dependencies` / `reference-tests` / `reference-docs` / `deployment` — reference only
  - `review` — needs manual classification
- `target`: suggested local file/component (e.g. `components/api/routes/{name}.cpp|h`).

Update `port-map.json` whenever a new upstream area appears; new rules can use named capture
groups such as `(?P<name>...)` which are expanded into `target`.

## Porting a new upstream commit

1. Run `python scripts/import_upstream.py report --ref main`.
2. Open the generated report; work through files in `port` and `port-with-adaptation` first.
   `upstream/routes.json` shows newly added endpoints; compare with local route coverage.
3. Update local native code, tests and documentation. If `frontend/` changed, rebuild the SPA
   (`cd frontend`, `npm ci`, `npm run build`) and copy `dist/` to `/sdcard/bambuddy/static/`.
4. Run `python scripts/import_upstream.py import --ref main` (or `report --apply`) to pin the
   new commit and regenerate inventory. If `backend/app/core/permissions.py` or `core/auth.py`
   changed, also run `python scripts/gen_default_groups.py` and rebuild so the embedded
   permission groups, catalog and API-key scope map are current.
5. Build firmware (`idf.py build`), run host tests, then flash/verify hardware.
6. No automatic commits are made by the tooling; review `git status`/diff and commit as usual.

## CI suggestions

- **Firmware job**: ESP-IDF v5.5 container (`espressif/idf:v5.5`), `idf.py set-target esp32p4`, build.
- **Upstream job** (non-blocking/informative): `python scripts/import_upstream.py check --ref main`
  and upload a report artifact when newer commits exist.
- **Tooling tests**: `python -m pytest tests` (standard-library unit tests for classification and
  inventory helpers).
