"""Tests for serving the built upstream Bambuddy React SPA from the host simulator
(static assets, SPA history fallback, traversal protection, preview fallback)."""
from __future__ import annotations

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


class SimSpaTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.spa = self.tmp / "spa"
        (self.spa / "assets").mkdir(parents=True)
        (self.spa / "img").mkdir()
        (self.spa / "index.html").write_text(
            "<!doctype html><title>Bambuddy SPA</title><div id=root></div>", encoding="utf-8")
        (self.spa / "assets" / "app.js").write_text("console.log('spa');", encoding="utf-8")
        (self.spa / "assets" / "app.css").write_text("body{color:#fff}", encoding="utf-8")
        (self.spa / "img" / "logo.png").write_bytes(b"\x89PNG\r\n\x1a\nlogo")
        (self.spa / "manifest.json").write_text("{}", encoding="utf-8")
        (self.spa / "sw.js").write_text("self.addEventListener('fetch', () => {});", encoding="utf-8")
        (self.tmp / "secret.txt").write_text("TOP_SECRET_OUTSIDE_SPA", encoding="utf-8")
        self._orig = sim.STATE.copy()
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=False, ip="127.0.0.1", started=time.time(), db_path=self.tmp / "db",
                         spa_dir=str(self.spa))
        self.http = _Http()

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.STATE.update(self._orig)
        self._tmp.cleanup()

    def test_spa_static_history_fallback_and_preview(self) -> None:
        # Index at / and /index.html.
        for path in ("/", "/index.html"):
            st, h, data = self.http.request("GET", path)
            self.assertEqual(st, 200, path)
            self.assertIn("text/html", h["content-type"])
            self.assertEqual(h["cache-control"], "no-store")
            self.assertIn(b"Bambuddy SPA", data)
        # Static assets with MIME types and caching.
        st, h, data = self.http.request("GET", "/assets/app.js")
        self.assertEqual((st, h["content-type"], data), (200, "text/javascript; charset=utf-8",
                                                         b"console.log('spa');"))
        self.assertEqual(h["cache-control"], "public, max-age=300")
        st, h, data = self.http.request("GET", "/assets/app.css")
        self.assertEqual((st, h["content-type"], data), (200, "text/css; charset=utf-8",
                                                         b"body{color:#fff}"))
        st, h, data = self.http.request("GET", "/img/logo.png")
        self.assertEqual((st, h["content-type"], data), (200, "image/png",
                                                         b"\x89PNG\r\n\x1a\nlogo"))
        st, h, data = self.http.request("GET", "/manifest.json")
        self.assertEqual((st, h["content-type"]), (200, "application/json; charset=utf-8"))
        st, h, data = self.http.request("GET", "/sw.js")
        self.assertEqual(st, 200)
        self.assertEqual(h["cache-control"], "no-store")
        # SPA history fallback for extensionless routes (incl. nested ones).
        for path in ("/printers", "/queue", "/projects/12", "/spoolbuddy/ams"):
            st, h, data = self.http.request("GET", path)
            self.assertEqual((st, h["content-type"]), (200, "text/html; charset=utf-8"), path)
            self.assertIn(b"Bambuddy SPA", data)
        # HEAD works too.
        st, h, data = self.http.request("HEAD", "/assets/app.js")
        self.assertEqual((st, h["content-length"], data),
                         (200, str(len("console.log('spa');")), b""))
        # Missing assets/static files and traversal do not fall back or leak.
        for path in ("/assets/missing.js", "/assets/missing", "/img/nope", "/missing.json"):
            st, h, data = self.http.request("GET", path)
            self.assertEqual(st, 404, path)
        for path in ("/%2e%2e/secret.txt", "/assets/%2e%2e/%2e%2e/secret.txt", "/%2e%2e/secret"):
            st, h, data = self.http.request("GET", path)
            self.assertNotIn(b"TOP_SECRET_OUTSIDE_SPA", data, path)
            if path.endswith("/secret"):
                self.assertEqual(st, 200)
                self.assertIn(b"Bambuddy SPA", data)
            else:
                self.assertEqual(st, 404, path)
        # Built-in preview always reachable and used when SPA is disabled.
        st, h, data = self.http.request("GET", "/__preview__")
        self.assertEqual(st, 200)
        self.assertIn(b"BambuTagger", data)
        sim.STATE["spa_dir"] = None
        st, h, data = self.http.request("GET", "/")
        self.assertEqual(st, 200)
        self.assertIn(b"BambuTagger", data)
        st, h, data = self.http.request("GET", "/printers")
        self.assertEqual(st, 404)


if __name__ == "__main__":
    unittest.main()
