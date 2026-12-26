"""Host-side unit tests for scripts/import_upstream.py (stdlib unittest)."""
from __future__ import annotations

import importlib.util
import json
import re
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "import_upstream.py"

spec = importlib.util.spec_from_file_location("import_upstream", SCRIPT)
assert spec and spec.loader
iu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(iu)


class PortMapTests(unittest.TestCase):
    def setUp(self) -> None:
        self.port_map = json.loads((ROOT / "upstream" / "port-map.json").read_text(encoding="utf-8"))

    def test_rules_regex_compile(self) -> None:
        for rule in self.port_map["rules"]:
            self.assertIsNotNone(re.compile(rule["match"]), rule.get("id"))

    def test_route_file_mapping(self) -> None:
        info = iu.classify("backend/app/api/routes/archives.py", self.port_map)
        self.assertEqual(info["area"], "api")
        self.assertEqual(info["handling"], "port")
        self.assertEqual(info["target"], "components/api/routes/archives.cpp|h")

    def test_tests_and_frontend_mapping(self) -> None:
        self.assertEqual(
            iu.classify("backend/tests/unit/test_archive.py", self.port_map)["handling"],
            "reference-tests",
        )
        front = iu.classify("frontend/src/pages/PrintersPage.tsx", self.port_map)
        self.assertEqual(front["area"], "frontend")
        self.assertEqual(front["handling"], "upstream-spa")

    def test_host_only_mapping(self) -> None:
        self.assertEqual(
            iu.classify("backend/app/mcp_server/tools.py", self.port_map)["handling"],
            "host-only-or-companion",
        )

    def test_unknown_path_is_review(self) -> None:
        info = iu.classify("some/new/tool.txt", self.port_map)
        self.assertEqual(info["handling"], "review")


class RouteExtractionTests(unittest.TestCase):
    SAMPLE = '''
from fastapi import APIRouter

router = APIRouter(prefix="/demo", tags=["demo"])
other = APIRouter(prefix="/other")


@router.get("/items")
async def list_items():
    pass


@router.post("/items/{item_id}")
async def update_item(item_id: int):
    pass


@router.api_route("/multi", methods=["PUT", "PATCH"])
async def multi():
    pass
'''

    def test_extract_routes_uses_api_prefix(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "demo.py"
            path.write_text(self.SAMPLE, encoding="utf-8")
            routes = iu.extract_routes(path, "/api/v1")
        by_fn = {r["function"]: r for r in routes}
        self.assertEqual(by_fn["list_items"]["path"], "/api/v1/demo/items")
        self.assertEqual(by_fn["list_items"]["methods"], ["GET"])
        self.assertEqual(by_fn["update_item"]["path"], "/api/v1/demo/items/{item_id}")
        self.assertEqual(by_fn["update_item"]["methods"], ["POST"])
        self.assertEqual(by_fn["multi"]["path"], "/api/v1/demo/multi")
        self.assertEqual(by_fn["multi"]["methods"], ["PUT", "PATCH"])


if __name__ == "__main__":
    unittest.main()
