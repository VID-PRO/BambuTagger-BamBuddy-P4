"""Headless-Chrome smoke test for the built Bambuddy SPA against the simulator.

Runs `scripts/spa_smoke.mjs` (Chrome DevTools Protocol via Node built-ins) over
all main SPA routes and fails on API responses >= 400, JS errors or blank pages.
Skipped when Node, Chrome/Chromium or the built SPA bundle is not available.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_archives import _Http  # noqa: E402

ADMIN_PASSWORD = "Admin123!"


def find_chrome() -> str | None:
    candidates = [
        os.environ.get("CHROME_PATH"),
        r"C:\Program Files\Google\Chrome\Application\chrome.exe",
        r"C:\Program Files (x86)\Google\Chrome\Application\chrome.exe",
        r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
        r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
        "/usr/bin/google-chrome", "/usr/bin/google-chrome-stable",
        "/usr/bin/chromium", "/usr/bin/chromium-browser",
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    ]
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return candidate
    return None


class SpaSmokeTestCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if shutil.which("node") is None:
            raise unittest.SkipTest("node not installed")
        cls.chrome = find_chrome()
        if cls.chrome is None:
            raise unittest.SkipTest("Chrome/Chromium not installed")
        if not (sim.DEFAULT_SPA_DIR / "index.html").is_file():
            raise unittest.SkipTest("built SPA not present (run scripts/build_spa.py)")

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220", spa_dir=str(sim.DEFAULT_SPA_DIR))
        sim.init_db()
        sim._load_or_create_jwt_secret()
        st, _ = sim.auth_setup({"auth_enabled": True, "admin_username": "admin",
                                "admin_password": ADMIN_PASSWORD})
        self.assertEqual(st, 200)
        st, printer = sim.printers_create({"name": "SmokePrinter", "serial_number": "00SM000001",
                                           "ip_address": "192.168.88.101", "access_code": "12345678",
                                           "model": "X1C"})
        self.assertEqual(st, 200, printer)
        self.http = _Http()

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def test_main_spa_routes_render_without_api_errors(self) -> None:
        script = ROOT / "scripts" / "spa_smoke.mjs"
        self.assertTrue(script.is_file())
        cmd = ["node", str(script), "--base", f"http://127.0.0.1:{self.http.port}",
               "--user", "admin", "--password", ADMIN_PASSWORD,
               "--settle-ms", "800", "--chrome", self.chrome]
        # Chrome's service worker / network stack occasionally reports transient
        # 503/ERR_FAILED responses during the first route after a cold start; retry
        # once with a fresh headless profile before treating it as a regression.
        output = ""
        result = None
        for attempt in range(2):
            result = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
            output = (result.stdout or "") + (result.stderr or "")
            if result.returncode == 0:
                break
            if attempt == 0:
                time.sleep(1.0)
        self.assertIsNotNone(result)
        self.assertEqual(result.returncode, 0, output)
        self.assertIn("SPA smoke: 17/17 routes OK", output, output)


if __name__ == "__main__":
    unittest.main()
