"""Fixture-driven API conformance harness.

Replays `tests/fixtures/conformance/api_fixtures.json` against a fresh simulator
instance, validating status codes, required keys, values and captured variables,
and checking every upstream_route mapping against `upstream/routes.json` via
`scripts/conformance_report.py`.
"""
from __future__ import annotations

import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
import conformance_report  # noqa: E402
from test_simulator_archives import _Http  # noqa: E402

FIXTURES_PATH = ROOT / "tests" / "fixtures" / "conformance" / "api_fixtures.json"
ADMIN_PASSWORD = "Admin123!"


def resolve(value, context):
    if isinstance(value, str):
        if value.startswith("{") and value.endswith("}") and value[1:-1] in context:
            return context[value[1:-1]]
        out = value
        for key, item in context.items():
            out = out.replace("{" + key + "}", str(item))
        return out
    if isinstance(value, list):
        return [resolve(v, context) for v in value]
    if isinstance(value, dict):
        return {k: resolve(v, context) for k, v in value.items()}
    return value


def get_path(obj, dotted: str):
    cur = obj
    for part in dotted.split("."):
        if not isinstance(cur, dict) or part not in cur:
            raise KeyError(dotted)
        cur = cur[part]
    return cur


class ConformanceHarnessTestCase(unittest.TestCase):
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
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        self.http = _Http()

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def test_fixture_mapping_matches_upstream_routes(self) -> None:
        report = conformance_report.build_report()
        self.assertEqual(report["problems"], [])
        self.assertGreaterEqual(report["fixtures"], 30)
        self.assertGreaterEqual(report["covered_routes"], 30)
        # One representative route from each major route file must be mapped.
        files = {item["file"] for item in report["covered"]}
        for expected in ("backend/app/api/routes/auth.py",
                         "backend/app/api/routes/printers.py",
                         "backend/app/api/routes/archives.py",
                         "backend/app/api/routes/print_queue.py",
                         "backend/app/api/routes/library.py",
                         "backend/app/api/routes/projects.py"):
            self.assertIn(expected, files)

    def test_api_fixture_cases(self) -> None:
        routes = conformance_report.load_upstream_routes()
        fixtures = conformance_report.load_fixtures(FIXTURES_PATH)
        _, problems = conformance_report.validate_fixtures(fixtures, routes)
        self.assertEqual(problems, [])
        context: dict[str, object] = {}
        for fixture in fixtures:
            name = fixture["name"]
            method = fixture["method"]
            path = resolve(fixture["path"], context)
            payload = resolve(fixture.get("payload"), context) if "payload" in fixture else None
            body = json.dumps(payload).encode("utf-8") if payload is not None else None
            headers: dict[str, str] = {}
            if body is not None:
                headers["Content-Type"] = "application/json"
            auth = fixture.get("auth", "none")
            if auth == "bearer":
                self.assertIn("token", context, f"{name}: no token captured yet")
                headers["Authorization"] = f"Bearer {context['token']}"
            status, resp_headers, raw = self.http.request(method, path, body, headers)
            self.assertEqual(status, fixture["expect_status"], f"{name}: {raw!r}")
            body_json = None
            if "application/json" in resp_headers.get("content-type", "") and raw:
                body_json = json.loads(raw.decode("utf-8"))
            if fixture.get("expect_type") == "array":
                self.assertIsInstance(body_json, list, name)
            elif fixture.get("expect_type") == "object":
                self.assertIsInstance(body_json, dict, name)
            elif fixture.get("expect_type") == "null":
                self.assertIsNone(body_json, name)
            if "expect_array_length" in fixture:
                self.assertIsInstance(body_json, list, name)
                self.assertEqual(len(body_json), fixture["expect_array_length"], name)
            if "expect_object_length" in fixture:
                self.assertIsInstance(body_json, dict, name)
                self.assertEqual(len(body_json), fixture["expect_object_length"], name)
            for key in fixture.get("expect_keys", []):
                try:
                    get_path(body_json, key)
                except KeyError:
                    self.fail(f"{name}: missing key {key!r} in {body_json!r}")
            for key, expected in fixture.get("expect_values", {}).items():
                expected = resolve(expected, context)
                try:
                    actual = get_path(body_json, key)
                except KeyError:
                    self.fail(f"{name}: missing expected path {key!r} in {body_json!r}")
                self.assertEqual(actual, expected, f"{name}: {key}")
            for var, dotted in fixture.get("save", {}).items():
                context[var] = get_path(body_json, dotted)


if __name__ == "__main__":
    unittest.main()
