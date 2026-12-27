#!/usr/bin/env python3
"""Static checks for CI / release preparation (stdlib only, fast).

Checks:
  * every Python file under tools/, scripts/, tests/ compiles
  * all tracked project JSON files parse (upstream inventory/routes, fixtures, embedded data)
  * conformance fixtures validate against upstream/routes.json (no problems)
  * schema version/table-count expectations agree between simulator/tests/docs
  * optional `git diff --check` for whitespace errors

Exit code 0 = all checks passed.
"""
from __future__ import annotations

import argparse
import json
import py_compile
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def check_python(errors: list[str]) -> int:
    files = []
    for sub in ("tools", "scripts", "tests"):
        files.extend(sorted((ROOT / sub).rglob("*.py")))
    count = 0
    for path in files:
        try:
            py_compile.compile(str(path), doraise=True)
            count += 1
        except py_compile.PyCompileError as exc:
            errors.append(f"python compile failed: {path.relative_to(ROOT)}: {exc.msg}")
    return count


def check_json(errors: list[str]) -> int:
    candidates: list[Path] = []
    for pattern in ("upstream/*.json", "tests/fixtures/**/*.json", "components/**/*.json",
                    "upstream.lock.json"):
        candidates.extend(ROOT.glob(pattern))
    count = 0
    for path in sorted(set(candidates)):
        if not path.is_file():
            continue
        try:
            json.loads(path.read_text(encoding="utf-8"))
            count += 1
        except (OSError, json.JSONDecodeError) as exc:
            errors.append(f"invalid JSON: {path.relative_to(ROOT)}: {exc}")
    return count


def check_conformance(errors: list[str]) -> int:
    sys.path.insert(0, str(ROOT / "scripts"))
    try:
        import conformance_report
        report = conformance_report.build_report()
    except Exception as exc:  # noqa: BLE001
        errors.append(f"conformance report failed: {exc}")
        return 0
    for problem in report.get("problems", []):
        errors.append(f"conformance: {problem}")
    return report.get("covered_routes", 0)


def check_schema_consistency(errors: list[str]) -> None:
    auth_test = (ROOT / "tests" / "test_simulator_auth.py").read_text(encoding="utf-8")
    m = re.search(r'self\.assertEqual\(version, "(\d+)"\)\s*\n\s*self\.assertEqual\(tables, (\d+)\)', auth_test)
    if not m:
        errors.append("schema expectations not found in tests/test_simulator_auth.py")
        return
    version, tables = m.group(1), m.group(2)
    sim = (ROOT / "tools" / "simulate_p4.py").read_text(encoding="utf-8")
    # The highest schema_version marker in the simulator schema must match the test.
    versions = re.findall(r"INSERT INTO bam_meta \(key, value\) VALUES \('schema_version', '(\d+)'\)", sim)
    if not versions or max(int(v) for v in versions) != int(version):
        errors.append(f"simulator schema marker {versions[-1] if versions else '?'} != test schema v{version}")
    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    if f"schema v{version} / {tables}" not in readme and f"schema v{version}" not in readme:
        errors.append(f"README does not mention schema v{version}")
    storage = (ROOT / "docs" / "STORAGE.md").read_text(encoding="utf-8")
    if f"schema v{version}, {tables} tables" not in storage:
        errors.append(f"docs/STORAGE.md does not mention schema v{version}, {tables} tables")


def check_conformance_doc(errors: list[str]) -> None:
    doc = ROOT / "docs" / "upstream" / "CONFORMANCE.md"
    if not doc.is_file():
        errors.append("docs/upstream/CONFORMANCE.md missing (run scripts/conformance_report.py)")
    elif "API conformance fixtures" not in doc.read_text(encoding="utf-8"):
        errors.append("docs/upstream/CONFORMANCE.md is not the generated report")


def check_git_whitespace(errors: list[str]) -> bool:
    try:
        proc = subprocess.run(["git", "diff", "--check"], cwd=ROOT, capture_output=True, text=True)
    except OSError:
        return False
    if proc.returncode != 0:
        errors.append("git diff --check failed:\n" + (proc.stdout + proc.stderr).strip())
        return False
    return True


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Fast static checks for CI")
    parser.add_argument("--skip-git", action="store_true", help="skip git diff --check")
    parser.add_argument("--json", action="store_true", help="print a JSON summary")
    args = parser.parse_args(argv)

    errors: list[str] = []
    py_count = check_python(errors)
    json_count = check_json(errors)
    covered = check_conformance(errors)
    check_schema_consistency(errors)
    check_conformance_doc(errors)
    git_checked = False if args.skip_git else check_git_whitespace(errors)

    summary = {
        "ok": not errors,
        "python_files": py_count,
        "json_files": json_count,
        "conformance_covered_routes": covered,
        "git_diff_check": git_checked,
        "errors": errors,
    }
    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        print(f"verify_release: python={py_count} json={json_count} conformance_routes={covered} "
              f"git={'checked' if git_checked else 'skipped'} -> {'OK' if not errors else 'FAILED'}")
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
