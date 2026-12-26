#!/usr/bin/env python3
"""Import and analyse upstream Bambuddy revisions for the ESP32-P4 port.

The upstream repository (maziggy/bambuddy) is a Python/FastAPI server and is
kept out of the firmware tree. This tool maintains a blobless git cache under
``.upstream/bambuddy`` (git-ignored), pins the imported revision in
``upstream.lock.json``, extracts an API/file inventory from the pinned commit
and produces porting reports for newer upstream commits.

Typical workflow::

    python scripts/import_upstream.py check
    python scripts/import_upstream.py report --ref main
    python scripts/import_upstream.py import --ref main

Only ``import`` (or ``report --apply``) changes ``upstream.lock.json`` and the
generated inventory. Nothing is committed automatically.
"""
from __future__ import annotations

import argparse
import ast
import datetime as dt
import json
import re
import subprocess
import sys
from pathlib import Path
from typing import Any, Iterable

ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / ".upstream" / "bambuddy"
LOCK_PATH = ROOT / "upstream.lock.json"
MAP_PATH = ROOT / "upstream" / "port-map.json"
INVENTORY_PATH = ROOT / "upstream" / "inventory.json"
ROUTES_PATH = ROOT / "upstream" / "routes.json"
REPORTS_DIR = ROOT / "upstream" / "reports"
DOCS_UPSTREAM = ROOT / "docs" / "upstream"

HTTP_METHODS = {"get", "post", "put", "delete", "patch", "head", "options", "trace", "api_route", "websocket"}


def load_json(path: Path) -> Any:
    with path.open("r", encoding="utf-8") as fh:
        return json.load(fh)


def write_json(path: Path, data: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="\n") as fh:
        json.dump(data, fh, indent=2, ensure_ascii=False)
        fh.write("\n")


def run(cmd: list[str], cwd: Path = ROOT, check: bool = True) -> subprocess.CompletedProcess[str]:
    try:
        proc = subprocess.run(cmd, cwd=str(cwd), text=True, encoding="utf-8", errors="replace",
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except FileNotFoundError as exc:
        raise SystemExit(f"Command not found: {cmd[0]} ({exc})") from exc
    if check and proc.returncode != 0:
        raise SystemExit(f"Command failed ({proc.returncode}): {' '.join(cmd)}\n{proc.stderr.strip()}")
    return proc


def git(args: Iterable[str], check: bool = True) -> subprocess.CompletedProcess[str]:
    return run(["git", "-C", str(CACHE), *args], check=check)


def load_lock() -> dict[str, Any]:
    if not LOCK_PATH.exists():
        raise SystemExit(f"Missing {LOCK_PATH}")
    return load_json(LOCK_PATH)


def load_map() -> dict[str, Any]:
    if not MAP_PATH.exists():
        raise SystemExit(f"Missing {MAP_PATH}")
    return load_json(MAP_PATH)


# ---------------------------------------------------------------------------
# Upstream cache / git helpers
# ---------------------------------------------------------------------------

def ensure_cache(lock: dict[str, Any]) -> None:
    if not (CACHE / ".git").exists():
        CACHE.parent.mkdir(parents=True, exist_ok=True)
        print(f"Cloning {lock['repository']} (blobless) -> {CACHE.relative_to(ROOT)} ...")
        run(["git", "clone", "--filter=blob:none", "--no-checkout", "--single-branch",
             "--branch", lock.get("branch", "main"), lock["repository"], str(CACHE)])
    else:
        git(["remote", "set-url", "origin", lock["repository"]], check=False)
    # Only Python sources of the backend app are needed for API/schema inventory.
    # Keep the binary/catalog data directory out of the cache checkout.
    git(["sparse-checkout", "init", "--no-cone"], check=False)
    git(["sparse-checkout", "set", "/backend/app/", "!/backend/app/data/"], check=False)


def has_commit(sha: str) -> bool:
    return git(["cat-file", "-e", f"{sha}^{{commit}}"], check=False).returncode == 0


def fetch_ref(ref: str) -> str:
    proc = git(["fetch", "--filter=blob:none", "origin", ref], check=False)
    if proc.returncode != 0:
        proc = git(["fetch", "--filter=blob:none", "origin", ref], check=False)
    if proc.returncode != 0:
        raise SystemExit(f"Could not fetch upstream ref '{ref}': {proc.stderr.strip()}")
    rev = git(["rev-parse", "FETCH_HEAD"]).stdout.strip()
    if not rev:
        raise SystemExit(f"Could not resolve upstream ref '{ref}'")
    return rev


def resolve_commit(lock: dict[str, Any], ref_or_sha: str | None) -> str:
    if not ref_or_sha:
        sha = lock["commit"]
        if has_commit(sha):
            return sha
        return fetch_ref(lock.get("branch", "main"))
    if re.fullmatch(r"[0-9a-fA-F]{7,40}", ref_or_sha) and has_commit(ref_or_sha):
        return git(["rev-parse", ref_or_sha]).stdout.strip()
    return fetch_ref(ref_or_sha)


def checkout_for_inventory(sha: str) -> None:
    git(["checkout", "-q", "--detach", sha])


def commit_info(sha: str) -> tuple[str, str]:
    out = git(["show", "-s", "--format=%cI%n%s", sha]).stdout.splitlines()
    if len(out) >= 2:
        return out[0].strip(), out[1].strip()
    return "", out[0].strip() if out else ""


def show_file(sha: str, path: str) -> str:
    proc = git(["show", f"{sha}:{path}"], check=False)
    return proc.stdout if proc.returncode == 0 else ""


def tree_paths(sha: str) -> list[str]:
    out = git(["ls-tree", "-r", "--name-only", sha]).stdout
    return [line for line in out.splitlines() if line]


# ---------------------------------------------------------------------------
# Port map classification
# ---------------------------------------------------------------------------

def classify(path: str, port_map: dict[str, Any]) -> dict[str, str]:
    for rule in port_map.get("rules", []):
        match = re.search(rule["match"], path)
        if not match:
            continue
        groups = {k: v for k, v in match.groupdict().items() if v is not None}
        if "name" not in groups:
            groups["name"] = Path(path).stem
        target = rule.get("target", "")
        if target:
            try:
                target = target.format(**groups)
            except (KeyError, IndexError):
                pass
        return {
            "rule": rule.get("id", "rule"),
            "area": rule.get("area", "other"),
            "handling": rule.get("handling", "review"),
            "target": target,
        }
    default = port_map.get("default", {})
    return {
        "rule": "default",
        "area": default.get("area", "other"),
        "handling": default.get("handling", "review"),
        "target": default.get("target", ""),
    }


# ---------------------------------------------------------------------------
# Inventory extraction
# ---------------------------------------------------------------------------

def _const_str(node: ast.AST | None) -> str | None:
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        return node.value
    return None


def _router_prefix(node: ast.Call) -> str:
    for kw in node.keywords:
        if kw.arg == "prefix":
            val = _const_str(kw.value)
            if val is not None:
                return val
    return ""


def _join_route(prefix: str, path: str) -> str:
    if not prefix:
        result = path or "/"
    elif not path:
        result = prefix
    else:
        result = prefix.rstrip("/") + "/" + path.lstrip("/")
    if not result.startswith("/"):
        result = "/" + result
    if len(result) > 1:
        result = result.rstrip("/")
    return result


def extract_routes(py_path: Path, api_prefix: str = "/api/v1") -> list[dict[str, Any]]:
    rel = py_path.relative_to(ROOT).as_posix() if py_path.is_relative_to(ROOT) else py_path.as_posix()
    try:
        tree = ast.parse(py_path.read_text(encoding="utf-8", errors="replace"))
    except SyntaxError:
        return []
    prefixes: dict[str, str] = {}
    for node in ast.walk(tree):
        value: ast.AST | None = None
        targets: list[ast.AST] = []
        if isinstance(node, ast.Assign):
            value = node.value
            targets = list(node.targets)
        elif isinstance(node, ast.AnnAssign) and node.value is not None:
            value = node.value
            targets = [node.target]
        if not isinstance(value, ast.Call):
            continue
        func = value.func
        fname = func.attr if isinstance(func, ast.Attribute) else (func.id if isinstance(func, ast.Name) else "")
        if fname != "APIRouter":
            continue
        prefix = _router_prefix(value)
        for target in targets:
            if isinstance(target, ast.Name):
                prefixes[target.id] = prefix
    found: list[dict[str, Any]] = []
    for node in ast.walk(tree):
        if not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            continue
        for dec in node.decorator_list:
            if not isinstance(dec, ast.Call) or not isinstance(dec.func, ast.Attribute):
                continue
            attr = dec.func.attr
            if attr not in HTTP_METHODS:
                continue
            obj = dec.func.value
            obj_name = obj.id if isinstance(obj, ast.Name) else ""
            if obj_name not in prefixes and obj_name != "router" and not isinstance(obj, ast.Attribute):
                continue
            raw_path = _const_str(dec.args[0]) if dec.args else None
            if raw_path is None:
                for kw in dec.keywords:
                    if kw.arg == "path":
                        raw_path = _const_str(kw.value)
                        break
            if raw_path is None:
                continue
            prefix = prefixes.get(obj_name, "")
            methods: list[str]
            if attr in {"api_route", "websocket"}:
                methods = []
                for kw in dec.keywords:
                    if kw.arg == "methods" and isinstance(kw.value, (ast.List, ast.Tuple, ast.Set)):
                        for elt in kw.value.elts:
                            val = _const_str(elt)
                            if val:
                                methods.append(val.upper())
                if attr == "websocket":
                    methods = ["WEBSOCKET"]
                if not methods:
                    methods = ["GET", "POST", "PUT", "DELETE", "PATCH", "HEAD", "OPTIONS"]
            else:
                methods = [attr.upper()]
            found.append({
                "methods": methods,
                # main.py mounts every route module with app_settings.api_prefix
                # (default /api/v1); router-local prefixes come from APIRouter(...).
                "path": _join_route(api_prefix, _join_route(prefix, raw_path)),
                "file": rel,
                "function": node.name,
                "line": dec.lineno,
                "router_prefix": _join_route(api_prefix, prefix),
            })
    found.sort(key=lambda item: (item["file"], item["line"], item["path"]))
    return found


def build_inventory(sha: str, lock: dict[str, Any]) -> tuple[dict[str, Any], dict[str, Any]]:
    port_map = load_map()
    paths = tree_paths(sha)
    commit_date, subject = commit_info(sha)

    area_counts: dict[str, int] = {}
    handling_counts: dict[str, int] = {}
    for path in paths:
        info = classify(path, port_map)
        area_counts[info["area"]] = area_counts.get(info["area"], 0) + 1
        handling_counts[info["handling"]] = handling_counts.get(info["handling"], 0) + 1

    backend_app_py = [p for p in paths if p.startswith("backend/app/") and p.endswith(".py")]
    domain_stats: dict[str, dict[str, int]] = {}
    lines_by_domain: dict[str, int] = {}
    routes: list[dict[str, Any]] = []

    def domain_for(path: str) -> str:
        if path == "backend/app/main.py":
            return "main"
        parts = Path(path).parts
        if len(parts) >= 4 and parts[0] == "backend" and parts[1] == "app":
            if parts[2] == "api" and len(parts) >= 5 and parts[3] == "routes":
                return "routes"
            return parts[2]
        return "other"

    config_text = show_file(sha, "backend/app/core/config.py")
    version_match = re.search(r'APP_VERSION\s*=\s*["\']([^"\']+)["\']', config_text)
    app_version = version_match.group(1) if version_match else lock.get("app_version", "")
    prefix_match = re.search(r'api_prefix\s*:\s*str\s*=\s*["\']([^"\']+)["\']', config_text)
    api_prefix = prefix_match.group(1) if prefix_match else "/api/v1"

    for rel in backend_app_py:
        file_path = CACHE / rel
        text = file_path.read_text(encoding="utf-8", errors="replace") if file_path.exists() else show_file(sha, rel)
        lines = len(text.splitlines())
        domain = domain_for(rel)
        bucket = domain_stats.setdefault(domain, {"files": 0, "lines": 0, "bytes": 0})
        bucket["files"] += 1
        bucket["lines"] += lines
        bucket["bytes"] += len(text.encode("utf-8", errors="replace"))
        lines_by_domain[domain] = lines_by_domain.get(domain, 0) + lines
        if domain == "routes":
            for endpoint in extract_routes(file_path, api_prefix):
                endpoint["file"] = rel
                routes.append(endpoint)

    frontend_src = [p for p in paths if p.startswith("frontend/src/")]
    frontend_pages = [p for p in paths if p.startswith("frontend/src/pages/")]
    frontend_locales = [p for p in paths if p.startswith("frontend/src/i18n/locales/")]
    frontend_components = [p for p in paths if p.startswith("frontend/src/components/")]
    package_json = show_file(sha, "frontend/package.json")
    try:
        package = json.loads(package_json) if package_json else {}
    except json.JSONDecodeError:
        package = {}
    dependencies = package.get("dependencies", {}) if isinstance(package, dict) else {}

    def req_lines(path: str) -> int:
        text = show_file(sha, path)
        return sum(1 for line in text.splitlines() if line.strip() and not line.lstrip().startswith("#"))

    legacy_route_files = [p for p in paths if p.startswith("backend/app/api/routes/") and p.endswith(".py")]

    inventory: dict[str, Any] = {
        "schema": 1,
        "generated_by": "scripts/import_upstream.py",
        "repository": lock["repository"],
        "commit": sha,
        "commit_date": commit_date,
        "commit_subject": subject,
        "app_version": app_version,
        "api_prefix": api_prefix,
        "license": lock.get("license", ""),
        "summary": {
            "all_files": len(paths),
            "backend_app_py_files": len(backend_app_py),
            "backend_app_py_lines": sum(lines_by_domain.values()),
            "route_files": len(legacy_route_files),
            "routes": len(routes),
            "frontend_src_files": len(frontend_src),
            "frontend_pages": len(frontend_pages),
            "frontend_components": len(frontend_components),
            "frontend_locales": len(frontend_locales),
            "frontend_dependencies": len(dependencies),
            "requirements_txt_entries": req_lines("requirements.txt"),
            "requirements_lock_entries": req_lines("requirements.lock"),
        },
        "areas": dict(sorted(area_counts.items())),
        "handling": dict(sorted(handling_counts.items())),
        "backend_app_domains": dict(sorted(domain_stats.items())),
        "frontend": {
            "pages": sorted(frontend_pages),
            "locale_count": len(frontend_locales),
            "components_count": len(frontend_components),
        },
    }
    routes_doc = {
        "schema": 1,
        "commit": sha,
        "api_prefix": api_prefix,
        "endpoint_count": len(routes),
        "route_files": sorted(legacy_route_files),
        "endpoints": routes,
    }
    return inventory, routes_doc


def write_inventory_docs(inventory: dict[str, Any], routes_doc: dict[str, Any]) -> None:
    DOCS_UPSTREAM.mkdir(parents=True, exist_ok=True)
    summary = inventory["summary"]
    lines: list[str] = []
    lines.append("# Upstream inventory (auto-generated)\n")
    lines.append("Generated by `scripts/import_upstream.py inventory`. Do not edit by hand.\n")
    lines.append(f"- Repository: `{inventory['repository']}`")
    lines.append(f"- Pinned commit: `{inventory['commit']}`")
    lines.append(f"- Commit date: `{inventory['commit_date']}`")
    lines.append(f"- Commit subject: {inventory['commit_subject']}")
    lines.append(f"- Upstream app version: `{inventory['app_version']}`")
    lines.append(f"- API prefix: `{inventory.get('api_prefix', '/api/v1')}`")
    lines.append(f"- License: `{inventory['license']}`\n")
    lines.append("## Summary\n")
    lines.append("| Metric | Value |")
    lines.append("| --- | ---: |")
    for key, value in summary.items():
        lines.append(f"| `{key}` | {value} |")
    lines.append("\n## Files by area\n")
    lines.append("| Area | Files |")
    lines.append("| --- | ---: |")
    for key, value in inventory["areas"].items():
        lines.append(f"| `{key}` | {value} |")
    lines.append("\n## Files by port handling\n")
    lines.append("| Handling | Files |")
    lines.append("| --- | ---: |")
    for key, value in inventory["handling"].items():
        lines.append(f"| `{key}` | {value} |")
    lines.append("\n## Backend app domains\n")
    lines.append("| Domain | Python files | Lines | Bytes |")
    lines.append("| --- | ---: | ---: | ---: |")
    for key, value in inventory["backend_app_domains"].items():
        lines.append(f"| `{key}` | {value['files']} | {value['lines']} | {value['bytes']} |")
    lines.append("\n## Route files (endpoint counts)\n")
    counts: dict[str, int] = {}
    for endpoint in routes_doc["endpoints"]:
        counts[endpoint["file"]] = counts.get(endpoint["file"], 0) + 1
    lines.append("| Route file | Endpoints |")
    lines.append("| --- | ---: |")
    for route_file in routes_doc["route_files"]:
        lines.append(f"| `{route_file}` | {counts.get(route_file, 0)} |")
    lines.append(f"\nTotal extracted endpoints: **{routes_doc['endpoint_count']}** "
                 f"from **{len(routes_doc['route_files'])}** route files.\n")
    lines.append("Full endpoint list: `upstream/routes.json`. Machine-readable inventory: `upstream/inventory.json`.\n")
    (DOCS_UPSTREAM / "INVENTORY.md").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def generate_inventory(sha: str, lock: dict[str, Any]) -> dict[str, Any]:
    ensure_cache(lock)
    checkout_for_inventory(sha)
    inventory, routes_doc = build_inventory(sha, lock)
    write_json(INVENTORY_PATH, inventory)
    write_json(ROUTES_PATH, routes_doc)
    write_inventory_docs(inventory, routes_doc)
    print(f"Inventory written for {sha[:12]}: {inventory['summary']['all_files']} files, "
          f"{inventory['summary']['routes']} endpoints, "
          f"{inventory['summary']['backend_app_py_lines']} backend Python lines.")
    return inventory


# ---------------------------------------------------------------------------
# Diff report / import
# ---------------------------------------------------------------------------

def _parse_name_status(output: str) -> list[tuple[str, str]]:
    changes: list[tuple[str, str]] = []
    for line in output.splitlines():
        if not line.strip():
            continue
        parts = line.split("\t")
        status = parts[0]
        if status.startswith(("R", "C")) and len(parts) >= 3:
            # report both the old and new path for renames/copies
            changes.append((status, parts[1]))
            changes.append(("A" if status.startswith("C") else "D", parts[2]))
        elif len(parts) >= 2:
            changes.append((status, parts[1]))
    return changes


def build_report(old_sha: str, new_sha: str, lock: dict[str, Any]) -> tuple[str, dict[str, Any]]:
    port_map = load_map()
    old_date, old_subject = commit_info(old_sha) if has_commit(old_sha) else ("", "")
    new_date, new_subject = commit_info(new_sha)
    log = git(["log", "--reverse", "--no-merges", "--format=%h%x09%cI%x09%s", f"{old_sha}..{new_sha}"], check=False)
    commits = [line.split("\t", 2) for line in log.stdout.splitlines() if line.strip()]
    diff = git(["diff", "--name-status", old_sha, new_sha], check=False)
    changes = _parse_name_status(diff.stdout)

    by_handling: dict[str, list[dict[str, str]]] = {}
    handling_counts: dict[str, int] = {}
    area_counts: dict[str, int] = {}
    for status, path in changes:
        info = classify(path, port_map)
        item = {"status": status, "path": path, **info}
        by_handling.setdefault(info["handling"], []).append(item)
        handling_counts[info["handling"]] = handling_counts.get(info["handling"], 0) + 1
        area_counts[info["area"]] = area_counts.get(info["area"], 0) + 1

    labels = port_map.get("handling_labels", {})
    lines: list[str] = []
    lines.append(f"# Upstream import report: `{old_sha[:12]}` → `{new_sha[:12]}`\n")
    lines.append(f"- Repository: `{lock['repository']}`")
    lines.append(f"- Previous pin: `{old_sha}` ({old_date}) {old_subject}")
    lines.append(f"- New revision: `{new_sha}` ({new_date}) {new_subject}")
    lines.append(f"- Compare: {lock['repository'].removesuffix('.git')}/compare/{old_sha}...{new_sha}")
    lines.append(f"- Commits: {len(commits)} · changed paths: {len(changes)}\n")
    if old_sha == new_sha:
        lines.append("No upstream changes relative to the current pin.\n")
        return "\n".join(lines) + "\n", {
            "old": old_sha, "new": new_sha, "commits": 0, "changed": 0,
            "handling": {}, "areas": {},
        }

    lines.append("## Commits\n")
    if commits:
        for sha, date, subject in commits[:300]:
            lines.append(f"- `{sha}` {date} — {subject}")
        if len(commits) > 300:
            lines.append(f"- … {len(commits) - 300} more commits (see upstream compare)")
    else:
        lines.append("- (no commit metadata available)")
    lines.append("\n## Impact summary\n")
    lines.append("| Handling | Files | Meaning |")
    lines.append("| --- | ---: | --- |")
    for key, value in sorted(handling_counts.items()):
        lines.append(f"| `{key}` | {value} | {labels.get(key, '')} |")
    lines.append("")
    lines.append("| Area | Files |")
    lines.append("| --- | ---: |")
    for key, value in sorted(area_counts.items()):
        lines.append(f"| `{key}` | {value} |")
    lines.append("\n## Changed paths and P4 port targets\n")
    order = ["port", "port-with-adaptation", "host-only-or-companion", "upstream-spa", "sd-data",
             "dependencies", "reference-tests", "reference-docs", "deployment", "review"]
    remaining = sorted(set(by_handling) - set(order))
    for handling in order + remaining:
        items = by_handling.get(handling)
        if not items:
            continue
        lines.append(f"### `{handling}` ({len(items)}) — {labels.get(handling, '')}\n")
        for item in sorted(items, key=lambda x: x["path"]):
            target = f" → `{item['target']}`" if item["target"] else ""
            if handling in {"port", "port-with-adaptation", "host-only-or-companion", "review"}:
                lines.append(f"- [ ] `{item['path']}`{target}  _(rule: {item['rule']})_")
            else:
                lines.append(f"- `{item['path']}`{target}  _(rule: {item['rule']})_")
        lines.append("")
    lines.append("## Import checklist\n")
    lines.append("- [ ] Review backend/API changes and map them to local components using the targets above.")
    lines.append("- [ ] Port or adapt native C++/ESP-IDF implementation and add host tests where possible.")
    lines.append("- [ ] Rebuild the upstream frontend (`npm ci && npm run build`) and copy `dist/` to the SD card layout if frontend files changed.")
    lines.append("- [ ] Update `upstream.lock.json` and regenerate `upstream/inventory.json` (`import` does both).")
    lines.append("- [ ] Build the ESP32-P4 firmware and run API/parity checks before flashing.\n")
    summary = {
        "old": old_sha,
        "new": new_sha,
        "commits": len(commits),
        "changed": len(changes),
        "handling": handling_counts,
        "areas": area_counts,
    }
    return "\n".join(lines) + "\n", summary


def report_command(ref: str, out: str | None, apply: bool) -> int:
    lock = load_lock()
    ensure_cache(lock)
    old_sha = lock["commit"]
    if not has_commit(old_sha):
        # The lock may point to a commit that is not in the current clone yet.
        fetch_ref(old_sha)
    new_sha = fetch_ref(ref)
    report, summary = build_report(old_sha, new_sha, lock)
    REPORTS_DIR.mkdir(parents=True, exist_ok=True)
    if out:
        out_path = Path(out)
        if not out_path.is_absolute():
            out_path = ROOT / out_path
    else:
        stamp = dt.date.today().isoformat()
        out_path = REPORTS_DIR / f"{stamp}-{old_sha[:7]}-{new_sha[:7]}.md"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(report, encoding="utf-8", newline="\n")
    print(f"Report: {out_path.relative_to(ROOT) if out_path.is_relative_to(ROOT) else out_path}")
    print(f"Commits: {summary['commits']}  Changed paths: {summary['changed']}")
    if summary["handling"]:
        for key, value in sorted(summary["handling"].items()):
            print(f"  {key}: {value}")
    if apply and old_sha != new_sha:
        new_date, new_subject = commit_info(new_sha)
        cfg = show_file(new_sha, "backend/app/core/config.py")
        version_match = re.search(r'APP_VERSION\s*=\s*["\']([^"\']+)["\']', cfg)
        lock["commit"] = new_sha
        lock["commit_date"] = new_date
        lock["commit_subject"] = new_subject
        lock["pinned_at"] = dt.date.today().isoformat()
        if version_match:
            lock["app_version"] = version_match.group(1)
        write_json(LOCK_PATH, lock)
        print(f"Updated {LOCK_PATH.relative_to(ROOT)} -> {new_sha[:12]}")
        generate_inventory(new_sha, lock)
    elif apply:
        print("Already up to date; nothing imported.")
    else:
        print("Lock unchanged. Run `import` (or `report --apply`) to pin this revision.")
    return 0


def check_command(ref: str, fail_on_new: bool) -> int:
    lock = load_lock()
    ensure_cache(lock)
    new_sha = fetch_ref(ref)
    old_sha = lock["commit"]
    if new_sha == old_sha:
        print(f"Up to date: {old_sha[:12]} ({lock.get('app_version', '?')})")
        return 0
    count_proc = git(["rev-list", "--count", f"{old_sha}..{new_sha}"], check=False)
    count = count_proc.stdout.strip() if count_proc.returncode == 0 else "?"
    print(f"Upstream has new commits: {old_sha[:12]} -> {new_sha[:12]} ({count} commits)")
    print("Run: python scripts/import_upstream.py report --ref " + ref)
    return 2 if fail_on_new else 0


def inventory_command(commit: str | None) -> int:
    lock = load_lock()
    ensure_cache(lock)
    sha = resolve_commit(lock, commit)
    generate_inventory(sha, lock)
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Import/analyse upstream Bambuddy revisions for the ESP32-P4 port")
    sub = parser.add_subparsers(dest="command", required=True)

    p_inv = sub.add_parser("inventory", help="Generate upstream file/API inventory for the pinned (or given) commit")
    p_inv.add_argument("--commit", help="Upstream ref/SHA (default: commit pinned in upstream.lock.json)")

    p_check = sub.add_parser("check", help="Check whether upstream has newer commits than the lock file")
    p_check.add_argument("--ref", default="main", help="Upstream ref to check (default: main)")
    p_check.add_argument("--fail-on-new", action="store_true", help="Exit with code 2 when newer commits exist")

    p_report = sub.add_parser("report", help="Write a porting report for commits since the pinned revision")
    p_report.add_argument("--ref", default="main", help="Upstream ref to compare against (default: main)")
    p_report.add_argument("--out", help="Output markdown path (default: upstream/reports/<date>-<old>-<new>.md)")
    p_report.add_argument("--apply", action="store_true", help="Also update upstream.lock.json and regenerate inventory")

    p_import = sub.add_parser("import", help="Import newer upstream commits: report, update lock, regenerate inventory")
    p_import.add_argument("--ref", default="main", help="Upstream ref to import (default: main)")
    p_import.add_argument("--out", help="Output markdown path")

    args = parser.parse_args(argv)
    if args.command == "inventory":
        return inventory_command(args.commit)
    if args.command == "check":
        return check_command(args.ref, args.fail_on_new)
    if args.command == "report":
        return report_command(args.ref, args.out, apply=args.apply)
    if args.command == "import":
        return report_command(args.ref, args.out, apply=True)
    parser.print_help()
    return 1


if __name__ == "__main__":
    sys.exit(main())
