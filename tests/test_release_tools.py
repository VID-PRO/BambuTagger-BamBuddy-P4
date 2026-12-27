"""Deployment/packaging tooling: SD bundle builder + static release checks."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_sd_bundle  # noqa: E402
import verify_release  # noqa: E402


class ReleaseToolsTestCase(unittest.TestCase):
    def test_sd_bundle_layout_manifest_and_zip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            spa = tmp_path / "spa"
            (spa / "assets").mkdir(parents=True)
            (spa / "index.html").write_text("<!doctype html><div id=root></div>", encoding="utf-8")
            (spa / "assets" / "app.js").write_text("console.log(1);", encoding="utf-8")
            out = tmp_path / "bundle"
            manifest = build_sd_bundle.build_bundle(spa, out, copy_spa=True, clean=True)
            self.assertTrue((out / "static" / "index.html").is_file())
            self.assertTrue((out / "static" / "assets" / "app.js").is_file())
            for name in build_sd_bundle.DATA_DIRS:
                self.assertTrue((out / name).is_dir(), name)
            on_disk = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["file_count"], 2)
            self.assertEqual(on_disk["spa_included"], True)
            self.assertEqual(len(on_disk["files"]), 2)
            paths = {f["path"] for f in on_disk["files"]}
            self.assertEqual(paths, {"static/index.html", "static/assets/app.js"})
            self.assertTrue(all(len(f["sha256"]) == 64 for f in on_disk["files"]))
            self.assertEqual(on_disk["static_index_sha256"],
                             build_sd_bundle.sha256_file(spa / "index.html"))
            self.assertGreater(on_disk["total_bytes"], 0)

            zip_path = tmp_path / "bundle.zip"
            build_sd_bundle.make_zip(out, zip_path)
            with zipfile.ZipFile(zip_path) as zf:
                names = set(zf.namelist())
                self.assertIn("bambuddy/static/index.html", names)
                self.assertIn("bambuddy/archives/.keep", names)
                self.assertEqual(zf.read("bambuddy/static/assets/app.js"), b"console.log(1);")

    def test_sd_bundle_missing_spa_fails_clearly(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            with self.assertRaises(SystemExit) as ctx:
                build_sd_bundle.build_bundle(tmp_path / "missing", tmp_path / "out", copy_spa=True, clean=True)
            self.assertIn("no index.html", str(ctx.exception))

    def test_sd_bundle_skip_spa(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            out = tmp_path / "out"
            manifest = build_sd_bundle.build_bundle(tmp_path / "none", out, copy_spa=False, clean=True)
            self.assertFalse((out / "static").exists())
            self.assertFalse(manifest["spa_included"])
            self.assertEqual(manifest["file_count"], 0)
            for name in build_sd_bundle.DATA_DIRS:
                self.assertTrue((out / name).is_dir())

    def test_verify_release_static_checks_pass(self) -> None:
        self.assertEqual(verify_release.main(["--skip-git"]), 0)
        self.assertEqual(verify_release.main(["--skip-git", "--json"]), 0)

    def test_verify_release_helpers_parse_and_compile(self) -> None:
        errors: list[str] = []
        self.assertGreater(verify_release.check_python(errors), 10)
        self.assertGreater(verify_release.check_json(errors), 1)
        self.assertGreater(verify_release.check_conformance(errors), 40)
        verify_release.check_schema_consistency(errors)
        verify_release.check_conformance_doc(errors)
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
