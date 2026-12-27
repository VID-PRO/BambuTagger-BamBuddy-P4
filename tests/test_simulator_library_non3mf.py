"""Tests for non-3MF library uploads: generic file_type classification, raw
storage/download, duplicate detection, gcode embedded thumbnails, image
thumbnail copy, and unchanged 3MF validation."""
from __future__ import annotations
import base64
import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import simulate_p4 as sim  # noqa: E402
from test_simulator_library import _Http, make_3mf, multipart  # noqa: E402

PNG = (b"\x89PNG\r\n\x1a\n" + (13).to_bytes(4, "big") + b"IHDR" + (16).to_bytes(4, "big") +
       (16).to_bytes(4, "big") + b"\x08\x06\x00\x00\x00" + b"\x00\x00\x00\x00" + b"IMG")


class LibraryNon3mfTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig
        self._tmp.cleanup()

    def req(self, method: str, path: str, *, raw: bytes | None = None, ctype: str | None = None):
        headers = {"Content-Type": ctype} if ctype else {}
        status, rh, data = self.http.request(method, path, raw, headers)
        if "application/json" in rh.get("content-type", "") and data:
            return status, json.loads(data.decode()), rh
        return status, data, rh

    def upload(self, name: str, content: bytes, query: str = ""):
        body, ctype = multipart(name, content)
        return self.req("POST", f"/api/v1/library/files{query}", raw=body, ctype=ctype)[:2]

    def test_non3mf_upload_classification_storage_and_thumbnails(self) -> None:
        # STL (no thumbnail renderer on the P4) is stored raw with type stl.
        stl = b"solid test\nendsolid test\n"
        st, up = self.upload("Part.STL", stl)
        self.assertEqual(st, 200, up)
        self.assertEqual((up["filename"], up["file_type"], up["file_size"], up["thumbnail_path"],
                          up["metadata"], up["duplicate_of"]), ("Part.STL", "stl", len(stl), None, None, None))
        fid = up["id"]
        st, info, _ = self.req("GET", f"/api/v1/library/files/{fid}")
        self.assertEqual((st, info["file_type"], info["file_size"], info["file_path"].rsplit(".", 1)[-1]),
                         (200, "stl", len(stl), "stl"))
        st, raw, rh = self.req("GET", f"/api/v1/library/files/{fid}/download")
        self.assertEqual((st, raw), (200, stl))
        # Duplicate detects same hash regardless of case/name.
        st, dup = self.upload("copy.stl", stl)
        self.assertEqual((st, dup["duplicate_of"], dup["file_type"]), (200, fid, "stl"))
        # STEP and PDF types; preview thumbnail route can attach to them.
        step = b"ISO-10303-21;\nSTEP DATA\nEND-ISO-10303-21;\n"
        st, step_up = self.upload("model.step", step)
        self.assertEqual((st, step_up["file_type"], step_up["thumbnail_path"]), (200, "step", None))
        pdf = b"%PDF-1.4 fake pdf bytes"
        st, pdf_up = self.upload("doc.pdf", pdf)
        self.assertEqual((st, pdf_up["file_type"], pdf_up["thumbnail_path"]), (200, "pdf", None))
        # G-code embedded base64 thumbnail is extracted and stored as PNG.
        png_bytes = b"\x89PNG\r\n\x1a\nTHUMBNAIL"
        gcode = (b"; thumbnail begin 16x16 16\n; " + base64.b64encode(png_bytes) + b"\n; thumbnail end\n"
                 b"G1 X0 Y0\n")
        st, gc = self.upload("print.gcode", gcode)
        self.assertEqual((st, gc["file_type"], gc["metadata"]), (200, "gcode", None))
        self.assertRegex(gc["thumbnail_path"], r"^library/library_[0-9a-f]{16}\.png$")
        st, thumb, rh = self.req("GET", f"/api/v1/library/files/{gc['id']}/thumbnail")
        self.assertEqual((st, thumb, rh["content-type"]), (200, png_bytes, "image/png"))
        st, raw, _ = self.req("GET", f"/api/v1/library/files/{gc['id']}/download")
        self.assertEqual((st, raw), (200, gcode))
        # Small image uploads are copied as their own thumbnail (PIL-less fallback).
        st, img = self.upload("Photo.PNG", PNG)
        self.assertEqual((st, img["file_type"]), (200, "png"))
        self.assertRegex(img["thumbnail_path"], r"^library/thumbnails/[0-9a-f]{32}\.png$")
        st, thumb, rh = self.req("GET", f"/api/v1/library/files/{img['id']}/thumbnail")
        self.assertEqual((st, thumb, rh["content-type"]), (200, PNG, "image/png"))
        st, stored, _ = self.req("GET", f"/api/v1/library/files/{img['id']}/download")
        self.assertEqual((st, stored), (200, PNG))
        # Large images (>500KB) get no copy thumbnail.
        big = PNG + b"x" * (500_001 - len(PNG))
        st, big_img = self.upload("big.png", big)
        self.assertEqual((st, big_img["file_type"], big_img["thumbnail_path"]), (200, "png", None))
        # No extension -> file_type unknown; unknown extensions keep their type.
        st, noext = self.upload("README", b"hello")
        self.assertEqual((st, noext["file_type"], noext["metadata"]), (200, "unknown", None))
        st, other = self.upload("archive.zip", b"PK\x03\x04not-a-lib")
        self.assertEqual((st, other["file_type"]), (200, "zip"))
        # List reports all types.
        listing = self.req("GET", "/api/v1/library/files")[1]
        self.assertEqual({r["file_type"] for r in listing},
                         {"stl", "step", "pdf", "gcode", "png", "unknown", "zip"})
        stats = self.req("GET", "/api/v1/library/stats")[1]
        self.assertIn("stl", stats["files_by_type"])
        # Existing 3MF validation still applies and preview route accepts step/pdf.
        st, bad = self.upload("broken.3mf", b"not zip")
        self.assertEqual(st, 400)
        self.assertIn("valid ZIP container", bad["detail"])
        st, ok3 = self.upload("ok.gcode.3mf", make_3mf("OK"))
        self.assertEqual((st, ok3["file_type"]), (200, "3mf"))


if __name__ == "__main__":
    unittest.main()
