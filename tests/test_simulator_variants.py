"""Tests for Phase-2c library variant groups (#671 / #2570) in the host
simulator: 3MF `gcode.3mf` classification, group create/GET/PATCH/DELETE,
member add/remove, model validation/normalization, dissolved groups, list
projection + `with_variant_members` extras, permissions/ownership masking and
API-key scopes. Mirrors components/bam_library + api/routes/library_variants.py
(see docs/LIBRARY.md).
"""
from __future__ import annotations

import http.client
import io
import json
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from http.server import ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
USER_PASSWORD = "Userpass1!"
PNG = b"\x89PNG\r\n\x1a\n" + b"\x00\x00\x00\rIHDRfake-thumb"
_MISSING = object()
EM = "\u2014"


def make_3mf(title: str = "Variant Job", model: str | None = None, gcode: bool = True) -> bytes:
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config><plate>",
             "<metadata key=\"prediction\" value=\"600\"/>",
             "<metadata key=\"weight\" value=\"5.0\"/>",
             "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"5.0\"/></plate></config>"]
    settings: dict[str, str] = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title}
    if model is not None:
        settings["printer_model"] = model
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
        zf.writestr("Metadata/plate_1.png", PNG)
        if gcode:
            zf.writestr("Metadata/plate_1.gcode", "; test plate gcode\nG28\n")
    return buf.getvalue()


def multipart(filename: str, content: bytes, boundary: str = "----bamtestboundary") -> tuple[bytes, str]:
    body = (f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="file"; filename="{filename}"\r\n'
            "Content-Type: application/octet-stream\r\n\r\n").encode("utf-8")
    body += content + f"\r\n--{boundary}--\r\n".encode("utf-8")
    return body, f"multipart/form-data; boundary={boundary}"


class _Http:
    def __init__(self) -> None:
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)

    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=20)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, {k.lower(): v for k, v in resp.getheaders()}, data
        finally:
            conn.close()


class VariantsTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.maxDiff = None
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db", started=time.time(),
                         ip="192.168.88.220")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        self.http = _Http()
        self._seq = 0

    def tearDown(self) -> None:
        self.http.close()
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def enable_auth(self) -> str:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        return self.login("admin", ADMIN_PASSWORD)

    def login(self, username: str = "admin", password: str = ADMIN_PASSWORD, ip: str = "192.168.88.50") -> str:
        status, body, _ = sim.auth_login({"username": username, "password": password}, ip)
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def make_user(self, username: str, permissions: list[str], ip: str = "192.168.88.60") -> tuple[str, int]:
        status, group = sim.groups_create({"name": f"grp-{username}", "permissions": permissions})
        self.assertEqual(status, 201, group)
        status, body = sim.users_create({"username": username, "password": USER_PASSWORD, "role": "user",
                                         "group_ids": [group["id"]]})
        self.assertEqual(status, 201, body)
        return self.login(username, USER_PASSWORD, ip), body["id"]

    def upload(self, filename: str, *, model: str | None = None, gcode: bool = True, title: str = "Variant Job",
               query: str = "", token: str | None = None) -> tuple[int, dict]:
        body, ctype = multipart(filename, make_3mf(title=title, model=model, gcode=gcode))
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", f"/api/v1/library/files{query}", body, hdrs)
        return status, json.loads(raw.decode())

    def sliced(self, token: str | None = None, model: str = "X1C", filename: str | None = None,
               **kw) -> dict:
        self._seq += 1
        name = filename or f"slice_{self._seq}.3mf"
        status, body = self.upload(name, model=model, token=token, **kw)
        self.assertEqual(status, 200, body)
        self.assertEqual(body["file_type"], "gcode.3mf")
        return body

    def req(self, method: str, path: str, *, token: str | None = None, payload: object = _MISSING,
            raw_body: bytes | None = None):
        hdrs: dict[str, str] = {}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        body = raw_body
        if payload is not _MISSING:
            body = json.dumps(payload).encode("utf-8")
            hdrs["Content-Type"] = "application/json"
        status, rh, raw = self.http.request(method, path, body, hdrs)
        if "application/json" in rh.get("content-type", "") and raw:
            return status, json.loads(raw.decode())
        return status, raw

    def create(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/variant-groups", payload=payload, token=token)

    def group(self, gid: int, token: str | None = None):
        return self.req("GET", f"/api/v1/library/variant-groups/{gid}", token=token)

    def by_file(self, fid: int, token: str | None = None):
        return self.req("GET", f"/api/v1/library/variant-groups/by-file/{fid}", token=token)

    def patch(self, gid: int, payload: object, token: str | None = None):
        return self.req("PATCH", f"/api/v1/library/variant-groups/{gid}", payload=payload, token=token)

    def delete_group(self, gid: int, token: str | None = None):
        return self.req("DELETE", f"/api/v1/library/variant-groups/{gid}", token=token)

    def add_member(self, gid: int, payload: object, token: str | None = None):
        return self.req("POST", f"/api/v1/library/variant-groups/{gid}/members", payload=payload, token=token)

    def remove_member(self, gid: int, fid: int, token: str | None = None):
        return self.req("DELETE", f"/api/v1/library/variant-groups/{gid}/members/{fid}", token=token)

    def list_files(self, query: str = "", token: str | None = None):
        status, body = self.req("GET", f"/api/v1/library/files{query}", token=token)
        self.assertEqual(status, 200, body)
        return body

    def row(self, fid: int, query: str = "?include_root=false", token: str | None = None) -> dict:
        return next(r for r in self.list_files(query, token=token) if r["id"] == fid)

    # -- auth disabled ---------------------------------------------------------

    def test_upload_classification_and_projection(self) -> None:
        status, source = self.upload("source.3mf", model="X1C", gcode=False)
        self.assertEqual((status, source["file_type"]), (200, "3mf"))
        sliced = self.sliced(model="Bambu Lab X1 Carbon", filename="Carbon.3mf")
        self.assertEqual(sliced["metadata"]["sliced_for_model"], "Bambu Lab X1 Carbon")
        # A `.gcode.3mf` name without plate G-code is still a source project.
        status, named = self.upload("Named.gcode.3mf", model="A1 Mini", gcode=False)
        self.assertEqual((status, named["file_type"]), (200, "3mf"))
        # List fields for an ungrouped file.
        row = self.row(sliced["id"])
        self.assertEqual((row["variant_group_id"], row["variant_count"], row["variant_group_name"],
                          row["variant_position"], row["variant_group_editable"], row["variant_elsewhere"]),
                         (None, 0, None, None, None, False))
        row = self.row(sliced["id"], "?with_variant_members=true")
        self.assertEqual((row["variant_group_id"], row["variant_count"], row["variant_group_name"],
                          row["variant_position"], row["variant_group_editable"], row["variant_elsewhere"]),
                         (None, 0, None, None, None, False))

    def test_create_validations(self) -> None:
        source = self.upload("plain.3mf", model="X1C", gcode=False)[1]
        nomodel = self.sliced(model=None, filename="nomodel.3mf")
        x1c_a = self.sliced(model="Bambu Lab X1 Carbon", filename="a.3mf")
        x1c_b = self.sliced(model="BL-P001", filename="b.3mf")
        a1 = self.sliced(model="A1 Mini", filename="c.3mf")

        for bad in (_MISSING, [], {},
                    {"members": []},
                    {"members": [{"library_file_id": a1["id"]}]},
                    {"members": [{"library_file_id": "x"}, {"library_file_id": a1["id"]}]},
                    {"members": [{"library_file_id": True}, {"library_file_id": a1["id"]}]},
                    {"members": [{"library_file_id": a1["id"], "target_model": 5},
                                 {"library_file_id": x1c_a["id"]}]},
                    {"members": [{"library_file_id": a1["id"], "target_model": "x" * 51},
                                 {"library_file_id": x1c_a["id"]}]},
                    {"members": [{"library_file_id": a1["id"]}, {"library_file_id": x1c_a["id"]}],
                     "name": 5},
                    {"members": [{"library_file_id": a1["id"]}, {"library_file_id": x1c_a["id"]}],
                     "name": "x" * 256}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.create(payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/variant-groups", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        self.assertEqual(self.create({"members": [{"library_file_id": a1["id"]},
                                                  {"library_file_id": a1["id"]}]}),
                         (400, {"detail": "The same file cannot appear twice in a variant group"}))
        self.assertEqual(self.create({"members": [{"library_file_id": 9999},
                                                  {"library_file_id": a1["id"]}]}),
                         (404, {"detail": "Library file not found: 9999"}))
        self.assertEqual(self.create({"members": [{"library_file_id": a1["id"]},
                                                  {"library_file_id": source["id"]}]}),
                         (400, {"detail": f"{source['filename']} is not a sliced file {EM} only sliced output "
                                          "can be a print variant"}))
        self.assertEqual(self.create({"members": [{"library_file_id": a1["id"]},
                                                  {"library_file_id": nomodel["id"]}]}),
                         (400, {"detail": f"{nomodel['filename']} does not say which printer it was sliced for "
                                          f"{EM} set its target model explicitly"}))
        self.assertEqual(self.create({"members": [{"library_file_id": x1c_a["id"]},
                                                  {"library_file_id": x1c_b["id"]}]}),
                         (400, {"detail": f"{x1c_b['filename']} and {x1c_a['filename']} are both sliced for X1C "
                                          f"{EM} variants must target different printers"}))
        # Nothing was grouped or persisted by the failed creates.
        self.assertIsNone(self.row(nomodel["id"])["variant_group_id"])
        self.assertIsNone(self.row(x1c_a["id"])["variant_group_id"])

    def test_group_lifecycle_members_and_lists(self) -> None:
        f1 = self.sliced(model="Bambu Lab X1 Carbon", filename="x1c.3mf")
        nomodel = self.sliced(model=None, filename="nomodel.3mf")
        p1s = self.sliced(model="P1S", filename="p1s.3mf")
        other_a = self.sliced(model="A1", filename="other_a.3mf")
        other_b = self.sliced(model="H2D", filename="other_b.3mf")
        source = self.upload("plain.3mf", model="X1C", gcode=False)[1]

        # Explicit target_model persists normalized, default name = first member.
        status, g1 = self.create({"members": [
            {"library_file_id": f1["id"]},
            {"library_file_id": nomodel["id"], "target_model": "  Bambu Lab A1 Mini  "},
        ]})
        self.assertEqual(status, 201, g1)
        self.assertEqual((g1["name"], len(g1["members"])), (f1["filename"], 2))
        self.assertEqual(g1["members"][0], {"library_file_id": f1["id"], "filename": f1["filename"],
                                            "target_model": "X1C", "position": 0, "clears_plate": False})
        self.assertEqual(g1["members"][1], {"library_file_id": nomodel["id"], "filename": nomodel["filename"],
                                            "target_model": "A1 Mini", "position": 1, "clears_plate": False})
        self.assertIsNone(self.row(nomodel["id"])["sliced_for_model"])
        # Durable override stored outside metadata (metadata still says nothing).
        full = self.req("GET", f"/api/v1/library/files/{nomodel['id']}")[1]
        self.assertIsNone(full["metadata"].get("sliced_for_model"))
        self.assertEqual(self.by_file(nomodel["id"]), (200, g1))
        self.assertEqual(self.by_file(f1["id"]), (200, g1))
        self.assertEqual(self.by_file(other_a["id"]),
                         (404, {"detail": "File is not part of a variant group"}))
        self.assertEqual(self.by_file(9999), (404, {"detail": "Library file not found"}))
        self.assertEqual(self.group(9999), (404, {"detail": "Variant group not found"}))

        # Already grouped on create (first offending member wins).
        self.assertEqual(self.create({"members": [{"library_file_id": p1s["id"]},
                                                  {"library_file_id": f1["id"]}]}),
                         (409, {"detail": f"{f1['filename']} already belongs to a variant group"}))

        # Custom name is kept verbatim (only empty falls back to the default).
        status, g2 = self.create({"members": [{"library_file_id": other_b["id"]},
                                              {"library_file_id": other_a["id"]}], "name": "  Bench  "})
        self.assertEqual((status, g2["name"]), (201, "  Bench  "))
        self.assertEqual([(m["library_file_id"], m["target_model"], m["position"]) for m in g2["members"]],
                         [(other_b["id"], "H2D", 0), (other_a["id"], "A1", 1)])
        status, g3 = self.create({"members": [{"library_file_id": other_a["id"]},  # already grouped
                                              {"library_file_id": p1s["id"]}]})
        self.assertEqual(status, 409)

        # Add member: appends at position = len(existing), rejects duplicates.
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": p1s["id"]}),
                         (200, {**g1, "members": g1["members"] + [
                             {"library_file_id": p1s["id"], "filename": p1s["filename"],
                              "target_model": "P1S", "position": 2, "clears_plate": False}]}))
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": p1s["id"]}),
                         (409, {"detail": f"{p1s['filename']} is already in this group"}))
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": other_a["id"]}),
                         (409, {"detail": f"{other_a['filename']} already belongs to a variant group"}))
        extra_p1s = self.sliced(model="C12", filename="p1s2.3mf")
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": extra_p1s["id"]}),
                         (400, {"detail": f"{extra_p1s['filename']} and {p1s['filename']} are both sliced for "
                                          "P1S " + EM + " variants must target different printers"}))
        no_model2 = self.sliced(model=None, filename="nomodel2.3mf")
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": no_model2["id"]}),
                         (400, {"detail": f"{no_model2['filename']} does not say which printer it was sliced for "
                                          f"{EM} set its target model explicitly"}))
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": no_model2["id"],
                                                    "target_model": "BL-P002"}),
                         (200, self.group(g1["id"])[1]))
        self.assertEqual(self.group(g1["id"])[1]["members"][-1]["target_model"], "X1")  # BL-P002
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": source["id"]}),
                         (400, {"detail": f"{source['filename']} is not a sliced file {EM} only sliced output "
                                          "can be a print variant"}))
        self.assertEqual(self.add_member(g1["id"], {"library_file_id": 9999}),
                         (404, {"detail": "Library file not found"}))
        self.assertEqual(self.add_member(9999, {"library_file_id": p1s["id"]}),
                         (404, {"detail": "Variant group not found"}))
        for bad in (_MISSING, {}, {"library_file_id": "x"}, {"library_file_id": 1, "target_model": 5},
                    {"library_file_id": 1, "target_model": "x" * 51}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.add_member(g1["id"], payload), (422, {"detail": "Invalid request"}), bad)

        # File list projection: variant_count spans the whole group, details only with flag.
        g1_now = self.group(g1["id"])[1]
        gid_members = {m["library_file_id"] for m in g1_now["members"]}
        self.assertEqual(gid_members, {f1["id"], nomodel["id"], p1s["id"], no_model2["id"]})
        for fid in gid_members:
            plain = self.row(fid)
            self.assertEqual((plain["variant_group_id"], plain["variant_count"], plain["variant_group_name"],
                              plain["variant_position"], plain["variant_group_editable"], plain["variant_elsewhere"]),
                             (g1["id"], 4, None, None, None, False))
            full = self.row(fid, "?with_variant_members=true")
            pos = next(m["position"] for m in g1_now["members"] if m["library_file_id"] == fid)
            self.assertEqual((full["variant_group_name"], full["variant_position"], full["variant_group_editable"],
                              full["variant_elsewhere"]), (f1["filename"], pos, True, False))

        # Folder filter hides a member; with_variant_members appends it as an "elsewhere" row.
        status, folder = self.req("POST", "/api/v1/library/folders", payload={"name": "Elsewhere"})
        self.assertEqual(status, 200, folder)
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{p1s['id']}",
                                  payload={"folder_id": folder["id"]})[0], 200)
        root_ids = [r["id"] for r in self.list_files("?include_root=true")]
        self.assertNotIn(p1s["id"], root_ids)
        rows = self.list_files("?include_root=true&with_variant_members=true")
        ids = [r["id"] for r in rows]
        self.assertNotIn(p1s["id"], ids[:len(ids) - 1])
        extra = rows[-1]
        self.assertEqual(extra["id"], p1s["id"])  # lone extra appended last
        self.assertEqual((extra["variant_elsewhere"], extra["variant_position"], extra["folder_name"],
                          extra["variant_group_name"], extra["variant_count"], extra["variant_group_editable"]),
                         (True, 2, "Elsewhere", f1["filename"], 4, True))
        self.assertTrue(all(not r["variant_elsewhere"] for r in rows[:-1]))
        # Members elsewhere also show up for every group touched by the listing.
        rows = self.list_files(f"?folder_id={folder['id']}&with_variant_members=true")
        self.assertEqual(rows[0]["id"], p1s["id"])
        self.assertFalse(rows[0]["variant_elsewhere"])
        extras = {r["id"]: r for r in rows[1:]}
        self.assertEqual(set(extras), gid_members - {p1s["id"]})
        self.assertTrue(all(r["variant_elsewhere"] for r in extras.values()))
        # Mutual exclusion still wins and invalid booleans are 422.
        self.assertEqual(self.req("GET", "/api/v1/library/files?internal_only=true&external_only=true")[0], 400)
        for bad in ("maybe", "2"):
            self.assertEqual(self.req("GET", f"/api/v1/library/files?with_variant_members={bad}"),
                             (422, {"detail": "Invalid request"}))
        # tag_ids listing is cross-cutting too; extras still append.
        tag = self.req("POST", "/api/v1/library/tags", payload={"name": "t"})[1]
        self.assertEqual(sim.library_tags_bulk_assign({"file_ids": [p1s["id"]], "tag_ids": [tag["id"]]},
                                                      None)[0], 200)
        tagged = self.list_files(f"?tag_ids={tag['id']}")
        self.assertEqual([r["id"] for r in tagged], [p1s["id"]])
        tagged = self.list_files(f"?tag_ids={tag['id']}&with_variant_members=true")
        self.assertEqual(tagged[0]["id"], p1s["id"])
        self.assertEqual({r["id"] for r in tagged[1:]}, gid_members - {p1s["id"]})
        self.assertTrue(all(r["variant_elsewhere"] for r in tagged[1:]))

        # PATCH: rename, null/empty body no-ops, validation, exact member set.
        status, renamed = self.patch(g1["id"], {"name": "Office"})
        self.assertEqual((status, renamed["name"], len(renamed["members"])), (200, "Office", 4))
        self.assertEqual(self.patch(g1["id"], {"name": None})[1]["name"], "Office")
        self.assertEqual(self.patch(g1["id"], {})[1]["name"], "Office")
        self.assertEqual(self.patch(g1["id"], {"name": ""})[1]["name"], "")
        self.assertEqual(self.patch(g1["id"], {"name": "Office"})[1]["name"], "Office")
        for bad in (_MISSING, [], {"name": 5}, {"name": "x" * 256}, {"member_file_ids": "x"},
                    {"member_file_ids": [f1["id"], "x"]}, {"member_file_ids": [f1["id"], True]}):
            payload = {} if bad is _MISSING else bad
            if payload == {}:
                continue  # {} is valid (no-op)
            self.assertEqual(self.patch(g1["id"], payload), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.patch(g1["id"], {"member_file_ids": [f1["id"], nomodel["id"],
                                                                   p1s["id"]]}),
                         (400, {"detail": "member_file_ids must list exactly the group's current members"}))
        self.assertEqual(self.patch(g1["id"], {"member_file_ids": [f1["id"], nomodel["id"], p1s["id"],
                                                                   no_model2["id"], 9999]}),
                         (400, {"detail": "member_file_ids must list exactly the group's current members"}))
        self.assertEqual(self.patch(g1["id"], {"member_file_ids": [f1["id"], f1["id"], p1s["id"],
                                                                   no_model2["id"], nomodel["id"]]}),
                         (404, {"detail": "Library file not found"}))
        reordered = [no_model2["id"], p1s["id"], f1["id"], nomodel["id"]]
        status, body = self.patch(g1["id"], {"member_file_ids": reordered})
        self.assertEqual(status, 200, body)
        self.assertEqual([(m["library_file_id"], m["position"]) for m in body["members"]],
                         [(fid, pos) for pos, fid in enumerate(reordered)])
        # Member list ignores trashed members; duplicates cannot reorder.
        self.assertEqual(self.patch(9999, {"name": "x"}), (404, {"detail": "Variant group not found"}))

        # Trash keeps membership (restore brings it back), hard delete drops the row.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{nomodel['id']}")[0], 200)
        g1_trashed = self.group(g1["id"])[1]
        self.assertEqual([m["library_file_id"] for m in g1_trashed["members"]], reordered[:3])
        self.assertEqual(self.row(f1["id"])["variant_count"], 3)
        self.assertEqual(self.remove_member(g1["id"], nomodel["id"]),
                         (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{nomodel['id']}/restore")[0], 200)
        self.assertEqual([m["library_file_id"] for m in self.group(g1["id"])[1]["members"]], reordered)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{nomodel['id']}")[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{nomodel['id']}")[0], 200)
        self.assertEqual(self.group(g1["id"])[1]["members"][-1]["library_file_id"], f1["id"])
        self.assertEqual(self.row(f1["id"])["variant_count"], 3)

        # Remove member: 204, other positions unchanged; dropping to one dissolves.
        self.assertEqual(self.remove_member(g1["id"], p1s["id"]), (204, b""))
        after = self.group(g1["id"])[1]
        self.assertEqual([(m["library_file_id"], m["position"]) for m in after["members"]],
                         [(no_model2["id"], 0), (f1["id"], 2)])
        self.assertIsNone(self.row(p1s["id"])["variant_group_id"])
        self.assertEqual(self.remove_member(g1["id"], p1s["id"]),
                         (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.group(g1["id"])[1]["members"][1]["library_file_id"], f1["id"])
        self.assertEqual(self.remove_member(g1["id"], no_model2["id"]), (204, b""))
        self.assertEqual(self.group(g1["id"]), (404, {"detail": "Variant group not found"}))
        self.assertIsNone(self.row(f1["id"])["variant_group_id"])
        self.assertEqual(self.row(f1["id"], "?with_variant_members=true")["variant_position"], None)
        self.assertEqual(self.by_file(f1["id"]), (404, {"detail": "File is not part of a variant group"}))

        # Delete group ungroups its files, leaves them in place, 204 empty.
        self.assertEqual(self.delete_group(g2["id"]), (204, b""))
        self.assertEqual(self.group(g2["id"]), (404, {"detail": "Variant group not found"}))
        self.assertIsNone(self.row(other_a["id"])["variant_group_id"])
        self.assertIsNone(self.row(other_b["id"])["variant_group_id"])
        self.assertEqual(self.req("GET", f"/api/v1/library/files/{other_a['id']}")[0], 200)
        self.assertEqual(self.delete_group(g2["id"]), (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.delete_group(9999), (404, {"detail": "Variant group not found"}))

    def test_hard_delete_leaves_group_with_remaining_members(self) -> None:
        # File deletion is not member removal: a group that drops below two
        # live members is only dissolved by DELETE /members/{id}.
        a = self.sliced(model="X1C", filename="da.3mf")
        b = self.sliced(model="A1 Mini", filename="db.3mf")
        c = self.sliced(model="X1C", filename="dc.3mf")
        d = self.sliced(model="A1 Mini", filename="dd.3mf")
        g = self.create({"members": [{"library_file_id": a["id"]}, {"library_file_id": b["id"]}]})[1]
        g2 = self.create({"members": [{"library_file_id": c["id"]}, {"library_file_id": d["id"]}]})[1]
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{a['id']}")[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{a['id']}")[0], 200)
        body = self.group(g["id"])[1]
        self.assertEqual([m["library_file_id"] for m in body["members"]], [b["id"]])
        self.assertEqual(self.row(b["id"])["variant_count"], 1)
        # Folder cascade drops member rows the same way.
        status, folder = self.req("POST", "/api/v1/library/folders", payload={"name": "Gone"})
        self.assertEqual(status, 200)
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{c['id']}",
                                  payload={"folder_id": folder["id"]})[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/folders/{folder['id']}")[0], 200)
        self.assertEqual([m["library_file_id"] for m in self.group(g2["id"])[1]["members"]], [d["id"]])

    # -- auth enabled ----------------------------------------------------------

    def test_permissions_ownership_and_masking(self) -> None:
        admin = self.enable_auth()
        alice, _alice_id = self.make_user("alice", ["library:upload", "library:read_all", "library:update_all"],
                                          ip="192.168.88.61")
        bob, bob_id = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own",
                                             "library:delete_own"], ip="192.168.88.62")
        carol, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        dave, _ = self.make_user("dave", ["library:read_own", "library:update_own"], ip="192.168.88.64")

        # Anonymous requests are 401 everywhere.
        for method, path, body in (("POST", "/api/v1/library/variant-groups", b"{}"),
                                   ("GET", "/api/v1/library/variant-groups/1", None),
                                   ("GET", "/api/v1/library/variant-groups/by-file/1", None),
                                   ("PATCH", "/api/v1/library/variant-groups/1", b"{}"),
                                   ("POST", "/api/v1/library/variant-groups/1/members", b"{}"),
                                   ("DELETE", "/api/v1/library/variant-groups/1/members/1", None),
                                   ("DELETE", "/api/v1/library/variant-groups/1", None)):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})

        # Missing permissions (carol has no library permission at all).
        self.assertEqual(self.create({"members": []}, token=carol),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.group(1, token=carol),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.create({"members": [{"library_file_id": 1}, {"library_file_id": 2}]}, token=dave),
                         (404, {"detail": "Library file not found: 1"}))

        # Own uploads: bob owns b_*, alice owns a_*.
        bx = self.sliced(model="X1C", filename="b_x1c.3mf", token=bob)
        ba = self.sliced(model="A1 Mini", filename="b_a1m.3mf", token=bob)
        ax = self.sliced(model="X1C", filename="a_x1c.3mf", token=alice)
        aa = self.sliced(model="A1 Mini", filename="a_a1m.3mf", token=alice)
        # Alice can group bob's file too (update_all); bob cannot use alice's files.
        self.assertEqual(self.create({"members": [{"library_file_id": bx["id"]},
                                                  {"library_file_id": ax["id"]}]}, token=bob),
                         (404, {"detail": f"Library file not found: {ax['id']}"}))
        self.assertEqual(self.create({"members": [{"library_file_id": ax["id"]},
                                                  {"library_file_id": bx["id"]}]}, token=bob),
                         (404, {"detail": f"Library file not found: {ax['id']}"}))

        # Bob's own group: created_by = bob, default name visible to bob.
        status, gb = self.create({"members": [{"library_file_id": bx["id"]},
                                              {"library_file_id": ba["id"]}]}, token=bob)
        self.assertEqual(status, 201, gb)
        self.assertEqual(gb["name"], "b_x1c.3mf")
        self.assertEqual([(m["filename"], m["target_model"]) for m in gb["members"]],
                         [("b_x1c.3mf", "X1C"), ("b_a1m.3mf", "A1 Mini")])
        # Alice's group.
        status, ga = self.create({"members": [{"library_file_id": ax["id"]},
                                              {"library_file_id": aa["id"]}]}, token=alice)
        self.assertEqual((status, ga["name"]), (201, "a_x1c.3mf"))
        # Mixed group created by alice, name = bob's filename so bob can see it.
        ax2 = self.sliced(model="P1S", filename="a_p1s.3mf", token=alice)
        ba2 = self.sliced(model="H2D", filename="b_h2d.3mf", token=bob)
        status, gm = self.create({"members": [{"library_file_id": ax2["id"]},
                                              {"library_file_id": ba2["id"]}],
                                  "name": "Shared variants"}, token=alice)
        self.assertEqual(status, 201, gm)
        b_extra = self.sliced(model="X2D", filename="b_x2d.3mf", token=bob)
        a_extra = self.sliced(model="A2L", filename="a_a2l.3mf", token=alice)
        status, gm2 = self.create({"members": [{"library_file_id": a_extra["id"]},
                                               {"library_file_id": b_extra["id"]}],
                                   "name": "b_x2d.3mf"}, token=alice)
        self.assertEqual(status, 201, gm2)

        # GET group: read_own only sees own members, counts only own members.
        self.assertEqual(self.group(ga["id"], token=bob), (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.by_file(ax["id"], token=bob), (404, {"detail": "Library file not found"}))
        status, gb_bob = self.group(gb["id"], token=bob)
        self.assertEqual(status, 200)
        self.assertEqual((gb_bob["name"], len(gb_bob["members"])), ("b_x1c.3mf", 2))
        # Bob sees only himself in the mixed group; stored name "Shared variants"
        # is withheld (not created by bob, not one of his visible filenames) ->
        # GET falls back to his visible member's filename.
        status, gm_bob = self.group(gm["id"], token=bob)
        self.assertEqual((status, gm_bob["name"], [m["filename"] for m in gm_bob["members"]]),
                         (200, "b_h2d.3mf", ["b_h2d.3mf"]))
        # Name equal to bob's visible filename stays visible.
        status, gm2_bob = self.group(gm2["id"], token=bob)
        self.assertEqual((status, gm2_bob["name"], gm2_bob["members"][0]["filename"]),
                         (200, "b_x2d.3mf", "b_x2d.3mf"))
        # Alice (read_all) sees every member and the stored names.
        self.assertEqual(self.group(gm["id"], token=alice)[1]["name"], "Shared variants")
        self.assertEqual(len(self.group(gm["id"], token=alice)[1]["members"]), 2)
        self.assertEqual(self.by_file(ax["id"], token=alice)[1]["id"], ga["id"])
        self.assertEqual(self.by_file(ax["id"], token=alice)[1]["name"], "a_x1c.3mf")

        # List projection for read_own: counts only visible members; extras are
        # only own files from groups represented in the listing.
        rows_bob = {r["id"]: r for r in self.list_files("?include_root=false&with_variant_members=true", token=bob)}
        self.assertEqual(set(rows_bob), {bx["id"], ba["id"], ba2["id"], b_extra["id"]})
        self.assertEqual((rows_bob[bx["id"]]["variant_group_id"], rows_bob[bx["id"]]["variant_count"],
                          rows_bob[bx["id"]]["variant_group_name"], rows_bob[bx["id"]]["variant_position"],
                          rows_bob[bx["id"]]["variant_group_editable"]),
                         (gb["id"], 2, "b_x1c.3mf", 0, True))
        # Mixed groups: own-visible count = 1; names masked/visible as above;
        # not editable for bob because a live member belongs to alice.
        self.assertEqual((rows_bob[ba2["id"]]["variant_count"], rows_bob[ba2["id"]]["variant_group_name"],
                          rows_bob[ba2["id"]]["variant_group_editable"], rows_bob[ba2["id"]]["variant_elsewhere"]),
                         (1, None, False, False))
        self.assertEqual((rows_bob[b_extra["id"]]["variant_count"], rows_bob[b_extra["id"]]["variant_group_name"],
                          rows_bob[b_extra["id"]]["variant_group_editable"]),
                         (1, "b_x2d.3mf", False))
        # Listing with include_root=true still shows own main rows only; extras
        # are own files (never alice's) appended with variant_elsewhere.
        # Move bx into a folder so the root listing leaves it out.
        status, folder = self.req("POST", "/api/v1/library/folders", payload={"name": "B Folder"}, token=bob)
        self.assertEqual(status, 200, folder)
        self.assertEqual(self.req("PUT", f"/api/v1/library/files/{bx['id']}",
                                  payload={"folder_id": folder["id"]}, token=bob)[0], 200)
        rows = self.list_files("?include_root=true&with_variant_members=true", token=bob)
        by_id = {r["id"]: r for r in rows}
        self.assertIn(bx["id"], by_id)  # appended as own extra
        self.assertEqual((by_id[bx["id"]]["variant_elsewhere"], by_id[bx["id"]]["folder_name"],
                          by_id[bx["id"]]["variant_group_name"], by_id[bx["id"]]["variant_count"]),
                         (True, "B Folder", "b_x1c.3mf", 2))
        self.assertEqual(rows[-1]["id"], bx["id"])
        self.assertNotIn(ax["id"], by_id)
        self.assertNotIn(aa["id"], by_id)
        # read_all listing (alice) sees both members of every group + counts 2.
        rows_alice = {r["id"]: r for r in self.list_files("?include_root=false&with_variant_members=true",
                                                          token=alice)}
        self.assertEqual(rows_alice[ax["id"]]["variant_count"], 2)
        self.assertEqual(rows_alice[ba2["id"]]["variant_group_name"], "Shared variants")
        self.assertTrue(rows_alice[ba2["id"]]["variant_group_editable"])

        # Mutations by bob: foreign groups are hidden (404) or refused (403).
        self.assertEqual(self.patch(ga["id"], {"name": "hack"}, token=bob),
                         (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.patch(gm["id"], {"name": "hack"}, token=bob),
                         (403, {"detail": "You may not change this variant group"}))
        self.assertEqual(self.delete_group(gm["id"], token=bob),
                         (403, {"detail": "You may not change this variant group"}))
        self.assertEqual(self.remove_member(gm["id"], ba2["id"], token=bob),
                         (403, {"detail": "You may not change this variant group"}))
        self.assertEqual(self.add_member(ga["id"], {"library_file_id": bx["id"]}, token=bob),
                         (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.add_member(gb["id"], {"library_file_id": ax["id"]}, token=bob),
                         (404, {"detail": "Library file not found"}))
        # Bob changed his own group; hidden frames are masked when a foreign
        # file cannot be loaded through an own group (e.g. admin adds bob's
        # file to alice's group and bob's own file is in no visible group?).
        self.assertEqual(self.patch(gb["id"], {"name": "Bob's"}, token=bob)[1]["name"], "Bob's")
        self.assertEqual(self.patch(gb["id"], {"member_file_ids": [ba["id"], bx["id"]]}, token=bob)[0], 200)
        self.assertEqual([m["library_file_id"] for m in self.group(gb["id"], token=bob)[1]["members"]],
                         [ba["id"], bx["id"]])
        # Own group member removal works and dissolves when < 2 live members.
        self.assertEqual(self.remove_member(gb["id"], ba["id"], token=bob), (204, b""))
        self.assertEqual(self.group(gb["id"], token=bob), (404, {"detail": "Variant group not found"}))
        self.assertIsNone(self.row(bx["id"], token=bob)["variant_group_id"])
        # Guaranteed own file group removal path.
        b_new1 = self.sliced(model="X1E", filename="b_x1e.3mf", token=bob)
        b_new2 = self.sliced(model="A1", filename="b_a1.3mf", token=bob)
        g_b2 = self.create({"members": [{"library_file_id": b_new1["id"]},
                                        {"library_file_id": b_new2["id"]}]}, token=bob)[1]
        self.assertEqual(self.delete_group(g_b2["id"], token=bob), (204, b""))
        self.assertIsNone(self.row(b_new1["id"], token=bob)["variant_group_id"])
        # Admin (update_all) can modify alice's group and any member.
        self.assertEqual(self.patch(gm["id"], {"name": "Mixed"}, token=admin)[1]["name"], "Mixed")
        self.assertEqual(self.add_member(gm["id"], {"library_file_id": b_new1["id"]}, token=admin)[0], 200)
        self.assertEqual(self.group(gm["id"], token=alice)[1]["name"], "Mixed")

        # The unreadable-file message stand-in ("another file"): bob (read_own,
        # update_own) cannot normally reach a foreign member because authorize
        # refuses the group first. Verify the rule via role update_all but no
        # read_all: user eve with update_all only.
        eve, _ = self.make_user("eve", ["library:upload", "library:read_own", "library:update_all"],
                                ip="192.168.88.65")
        ax3 = self.sliced(model="H2C", filename="a_h2c.3mf", token=alice)
        bx3 = self.sliced(model="H2S", filename="b_h2s.3mf", token=bob)
        self.assertEqual(self.create({"members": [{"library_file_id": ax3["id"]},
                                                  {"library_file_id": bx3["id"]}]}, token=eve)[0], 201)
        # eve lacks read_all: in messages alice's file is "another file".
        ax4 = self.sliced(model="H2C", filename="a_h2c2.3mf", token=alice)
        bx4 = self.sliced(model="H2S", filename="b_h2s2.3mf", token=bob)
        status, ge = self.create({"members": [{"library_file_id": ax4["id"]},
                                              {"library_file_id": bx4["id"]},
                                              {"library_file_id": bx3["id"]}]}, token=eve)
        self.assertEqual(status, 409)
        # eve creates with explicit duplicate models; second name masked.
        ax5 = self.sliced(model="H2C", filename="a_h2c3.3mf", token=alice)
        bx5 = self.sliced(model="H2S", filename="b_h2s3.3mf", token=bob)
        status, ge2 = self.create({"members": [{"library_file_id": ax5["id"]},
                                               {"library_file_id": bx5["id"]},
                                               {"library_file_id": bx4["id"], "target_model": "H2C"}]},
                                  token=eve)
        self.assertEqual(status, 400)
        self.assertTrue(ge2["detail"].startswith("another file and "))
        self.assertIn("are both sliced for H2C", ge2["detail"])

        # API keys: reads need can_read_status, mutations can_manage_library.
        admin_caller = sim.authorize(f"Bearer {admin}", None)["caller"]
        status, key_rw = sim.api_keys_create(admin_caller, {
            "name": "variants-rw", "can_read_status": True, "can_manage_library": True})
        self.assertEqual(status, 201, key_rw)
        status, key_ro = sim.api_keys_create(admin_caller, {
            "name": "variants-ro", "can_read_status": True, "can_manage_library": False})
        self.assertEqual(status, 201, key_ro)
        status, key_u = sim.api_keys_create(admin_caller, {
            "name": "variants-up", "can_read_status": False, "can_manage_library": True})
        self.assertEqual(status, 201, key_u)
        ax6 = self.sliced(model="P2S", filename="a_p2s.3mf", token=alice)
        bx6 = self.sliced(model="X2D", filename="b_x2d2.3mf", token=bob)
        status, gk = self.create({"members": [{"library_file_id": ax6["id"]},
                                              {"library_file_id": bx6["id"]}]}, token=key_rw["key"])
        self.assertEqual(status, 201, gk)
        self.assertEqual(self.group(gk["id"], token=key_rw["key"])[0], 200)
        self.assertEqual(self.group(gk["id"], token=key_ro["key"])[0], 200)
        self.assertEqual(self.create({"members": [{"library_file_id": ax6["id"]},
                                                  {"library_file_id": bx6["id"]}]}, token=key_ro["key"]),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.patch(gk["id"], {"name": "x"}, token=key_ro["key"]),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))
        self.assertEqual(self.patch(gk["id"], {"name": "ByKey"}, token=key_rw["key"])[1]["name"], "ByKey")
        self.assertEqual(self.group(gk["id"], token=key_u["key"]),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        self.assertEqual(self.create({"members": [{"library_file_id": ax6["id"]},
                                                  {"library_file_id": bx6["id"]}]}, token=key_u["key"])[0],
                         409)  # already grouped; write scope works
        self.assertEqual(self.delete_group(9999, token=key_u["key"]),
                         (404, {"detail": "Variant group not found"}))
        self.assertEqual(self.delete_group(gk["id"], token=key_rw["key"]), (204, b""))

        # Auth disabled re-opens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin}")[0], 200)
        self.assertEqual(self.group(ga["id"])[0], 200)
        self.assertEqual(self.delete_group(ga["id"])[0], 204)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.create({"members": []}), not_ready)
        self.assertEqual(self.group(1), not_ready)
        self.assertEqual(self.by_file(1), not_ready)
        self.assertEqual(self.patch(1, {}), not_ready)
        self.assertEqual(self.add_member(1, {}), not_ready)
        self.assertEqual(self.remove_member(1, 1), not_ready)
        self.assertEqual(self.delete_group(1), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/files?with_variant_members=true"), not_ready)


if __name__ == "__main__":
    unittest.main()
