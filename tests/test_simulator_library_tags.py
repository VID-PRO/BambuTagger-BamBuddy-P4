"""Tests for Phase-2c library tags (#1268) in the host simulator: tag catalog
CRUD, bulk assign/remove/replace, file `tags` projection, cross-cutting
`tag_ids` listing filter and permission/ownership rules. Mirrors
components/bam_library + api/routes/library_tags.py (see docs/LIBRARY.md).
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


def make_3mf(title: str = "Tag Job") -> bytes:
    parts = ["<?xml version=\"1.0\" encoding=\"UTF-8\"?><config><plate>",
             "<metadata key=\"prediction\" value=\"600\"/>",
             "<metadata key=\"weight\" value=\"5.0\"/>",
             "<filament type=\"PLA\" color=\"#FF0000\" used_g=\"5.0\"/></plate></config>"]
    settings = {"layer_height": "0.2", "nozzle_diameter": "0.4", "title": title, "printer_model": "X1C"}
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Metadata/slice_info.config", "".join(parts))
        zf.writestr("Metadata/project_settings.config", json.dumps(settings))
        zf.writestr("Metadata/plate_1.png", PNG)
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


class TagsTestCase(unittest.TestCase):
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

    def upload(self, filename: str = "Lib.3mf", query: str = "", token: str | None = None) -> tuple[int, dict]:
        body, ctype = multipart(filename, make_3mf())
        hdrs = {"Content-Type": ctype, "Content-Length": str(len(body))}
        if token:
            hdrs["Authorization"] = f"Bearer {token}"
        status, _, raw = self.http.request("POST", f"/api/v1/library/files{query}", body, hdrs)
        return status, json.loads(raw.decode())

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

    def mk(self, name: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/tags", payload={"name": name}, token=token)

    def bulk(self, payload: object, token: str | None = None):
        return self.req("POST", "/api/v1/library/tags/bulk-assign", payload=payload, token=token)

    def tags_of(self, file_id: int, token: str | None = None) -> list:
        rows = self.req("GET", "/api/v1/library/files?include_root=false", token=token)[1]
        return next(r["tags"] for r in rows if r["id"] == file_id)

    # -- auth disabled ---------------------------------------------------------

    def test_catalog_bulk_assign_and_tag_filter(self) -> None:
        self.assertEqual(self.req("GET", "/api/v1/library/tags"), (200, []))
        status, toys = self.mk(" Toys ")
        self.assertEqual(status, 201, toys)
        self.assertEqual((toys["name"], toys["file_count"]), ("Toys", 0))
        self.assertRegex(toys["created_at"], r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}$")
        self.assertIn("T", toys["updated_at"])
        self.assertEqual(self.mk("toys"), (409, {"detail": "Tag with this name already exists"}))
        self.assertEqual(self.mk("  TOYS  "), (409, {"detail": "Tag with this name already exists"}))
        kid = self.mk("Kid-safe")[1]
        petg = self.mk("petg-only")[1]
        self.assertEqual([t["name"] for t in self.req("GET", "/api/v1/library/tags")[1]],
                         ["Kid-safe", "petg-only", "Toys"])
        for bad in (_MISSING, {}, {"name": ""}, {"name": 5}, {"name": "x" * 65}, {"name": "   "}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.req("POST", "/api/v1/library/tags", payload=payload),
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/tags", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        status, folder = self.req("POST", "/api/v1/library/folders", payload={"name": "Folder"})
        self.assertEqual(status, 200)
        f1 = self.upload("f1.3mf")[1]
        f2 = self.upload("f2.3mf")[1]
        f3 = self.upload("f3.3mf", f"?folder_id={folder['id']}")[1]
        self.assertEqual(self.tags_of(f1["id"]), [])

        # add: idempotent on duplicates; unknown tag/file ids silently dropped.
        self.assertEqual(self.bulk({"file_ids": [f1["id"], f2["id"]], "tag_ids": [toys["id"], kid["id"]],
                                    "action": "add"}),
                         (200, {"files_updated": 2, "associations_added": 4, "associations_removed": 0}))
        self.assertEqual(self.bulk({"file_ids": [f1["id"], f2["id"]], "tag_ids": [toys["id"]],
                                    "action": "add"}),
                         (200, {"files_updated": 2, "associations_added": 0, "associations_removed": 0}))
        self.assertEqual(self.bulk({"file_ids": [f1["id"], 9999], "tag_ids": [toys["id"], 9999]}),
                         (200, {"files_updated": 1, "associations_added": 0, "associations_removed": 0}))
        self.assertEqual(self.bulk({"file_ids": [f1["id"]], "tag_ids": [9999]}),
                         (200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}))
        self.assertEqual(self.bulk({"file_ids": [f1["id"]], "tag_ids": []}),
                         (200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}))
        self.assertEqual(self.bulk({"file_ids": [9999], "tag_ids": [toys["id"]]}),
                         (200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}))
        self.assertEqual(self.tags_of(f1["id"]), [{"id": toys["id"], "name": "Toys"},
                                                  {"id": kid["id"], "name": "Kid-safe"}])
        self.assertEqual(self.tags_of(f2["id"]), [{"id": toys["id"], "name": "Toys"},
                                                  {"id": kid["id"], "name": "Kid-safe"}])
        self.assertEqual(self.tags_of(f3["id"]), [])
        # Full file response has no `tags` field (list-only projection, as upstream).
        full = self.req("GET", f"/api/v1/library/files/{f1['id']}")[1]
        self.assertNotIn("tags", full)

        # Tag list file_count reflects active distinct files per tag.
        counts = {t["name"]: t["file_count"] for t in self.req("GET", "/api/v1/library/tags")[1]}
        self.assertEqual(counts, {"Toys": 2, "Kid-safe": 2, "petg-only": 0})

        # tag_ids filter: AND semantics, bypasses folder/root scoping, own active files only.
        def ids(query: str) -> list[int]:
            status, rows = self.req("GET", f"/api/v1/library/files{query}")
            self.assertEqual(status, 200, rows)
            return [r["id"] for r in rows]

        self.assertEqual(ids(f"?tag_ids={toys['id']}"), [f2["id"], f1["id"]])
        self.assertEqual(ids(f"?tag_ids={toys['id']}&tag_ids={kid['id']}"), [f2["id"], f1["id"]])
        self.assertEqual(ids(f"?tag_ids={toys['id']}&tag_ids={petg['id']}"), [])
        self.assertEqual(ids(f"?tag_ids={toys['id']}&folder_id={folder['id']}"), [f2["id"], f1["id"]])
        self.assertEqual(ids("?tag_ids=999"), [])
        for query in ("?tag_ids=abc", "?tag_ids=0", "?tag_ids=-1"):
            self.assertEqual(self.req("GET", f"/api/v1/library/files{query}"),
                             (422, {"detail": "Invalid request"}), query)

        # replace: exact set (omitting tag_ids clears everything).
        self.assertEqual(self.bulk({"file_ids": [f1["id"]], "tag_ids": [petg["id"]], "action": "replace"}),
                         (200, {"files_updated": 1, "associations_added": 1, "associations_removed": 2}))
        self.assertEqual(self.tags_of(f1["id"]), [{"id": petg["id"], "name": "petg-only"}])
        self.assertEqual(self.bulk({"file_ids": [f1["id"]], "action": "replace"}),
                         (200, {"files_updated": 1, "associations_added": 0, "associations_removed": 1}))
        self.assertEqual(self.tags_of(f1["id"]), [])
        self.assertEqual(self.bulk({"file_ids": [f1["id"], f2["id"]], "tag_ids": [toys["id"], kid["id"]],
                                    "action": "add"}),
                         (200, {"files_updated": 2, "associations_added": 2, "associations_removed": 0}))

        # remove.
        self.assertEqual(self.bulk({"file_ids": [f1["id"]], "tag_ids": [toys["id"]], "action": "remove"}),
                         (200, {"files_updated": 1, "associations_added": 0, "associations_removed": 1}))
        self.assertEqual(self.tags_of(f1["id"]), [{"id": kid["id"], "name": "Kid-safe"}])
        self.assertEqual(self.bulk({"file_ids": [f1["id"]], "tag_ids": [9999], "action": "remove"}),
                         (200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}))
        for bad in (None, {}, {"file_ids": []}, {"file_ids": "x"}, {"file_ids": ["x"]}, {"file_ids": [1], "tag_ids": "x"},
                    {"file_ids": [1], "tag_ids": [1], "action": "toggle"}, {"file_ids": [1], "action": 5}, []):
            self.assertEqual(self.bulk(bad), (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("POST", "/api/v1/library/tags/bulk-assign", raw_body=b"{bad")[:2],
                         (400, {"detail": "Invalid JSON body"}))

        # Trashed files leave counts and bulk scope; restore brings their tags back.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{f2['id']}")[0], 200)
        counts = {t["name"]: t["file_count"] for t in self.req("GET", "/api/v1/library/tags")[1]}
        self.assertEqual(counts, {"Toys": 0, "Kid-safe": 1, "petg-only": 0})
        self.assertEqual(ids(f"?tag_ids={toys['id']}"), [])
        self.assertEqual(ids(f"?tag_ids={kid['id']}"), [f1["id"]])
        self.assertEqual(self.bulk({"file_ids": [f2["id"]], "tag_ids": [petg["id"]], "action": "add"}),
                         (200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}))
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{f2['id']}/restore")[0], 200)
        self.assertEqual(self.tags_of(f2["id"]), [{"id": toys["id"], "name": "Toys"},
                                                  {"id": kid["id"], "name": "Kid-safe"}])
        # PATCH projection counts every association row (trashed files included).
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{f2['id']}")[0], 200)
        status, renamed = self.req("PATCH", f"/api/v1/library/tags/{kid['id']}", payload={"name": "  kid-SAFE "})
        self.assertEqual((status, renamed["name"], renamed["file_count"]), (200, "kid-SAFE", 2))
        self.assertEqual(self.req("GET", "/api/v1/library/tags")[1][0]["name"], "kid-SAFE")
        self.assertEqual(self.req("POST", f"/api/v1/library/trash/{f2['id']}/restore")[0], 200)

        # PATCH validation / duplicates / not found.
        self.assertEqual(self.req("PATCH", f"/api/v1/library/tags/{toys['id']}", payload={"name": "kid-safe"}),
                         (409, {"detail": "Tag with this name already exists"}))
        self.assertEqual(self.req("PATCH", f"/api/v1/library/tags/{toys['id']}", payload={"name": "TOYS"})[1]["name"],
                         "TOYS")
        for bad in (_MISSING, {}, {"name": ""}, {"name": 5}, {"name": "x" * 65}, {"name": "  "}):
            payload = {} if bad is _MISSING else bad
            self.assertEqual(self.req("PATCH", f"/api/v1/library/tags/{toys['id']}", payload=payload),
                             (422, {"detail": "Invalid request"}), bad)
        self.assertEqual(self.req("PATCH", "/api/v1/library/tags/999", payload={"name": "x"}),
                         (404, {"detail": "Tag not found"}))

        # DELETE tag: 204 empty body, associations gone, files survive.
        self.assertEqual(self.req("DELETE", f"/api/v1/library/tags/{kid['id']}"), (204, b""))
        self.assertEqual(self.tags_of(f1["id"]), [])
        self.assertEqual(self.tags_of(f2["id"]), [{"id": toys["id"], "name": "TOYS"}])
        self.assertEqual(self.req("DELETE", f"/api/v1/library/tags/{kid['id']}"),
                         (404, {"detail": "Tag not found"}))
        self.assertEqual([t["name"] for t in self.req("GET", "/api/v1/library/tags")[1]], ["petg-only", "TOYS"])

        # Hard-deleting a file removes its associations (observable via PATCH count).
        self.assertEqual(self.req("DELETE", f"/api/v1/library/files/{f2['id']}")[0], 200)
        self.assertEqual(self.req("DELETE", f"/api/v1/library/trash/{f2['id']}")[0], 200)
        self.assertEqual(self.req("PATCH", f"/api/v1/library/tags/{toys['id']}", payload={"name": "TOYS"})[1]
                         ["file_count"], 0)

    # -- auth enabled ----------------------------------------------------------

    def test_tag_permissions_and_scopes(self) -> None:
        admin_jwt = self.enable_auth()
        bob_jwt, bob_id = self.make_user("bob", ["library:upload", "library:read_own", "library:update_own",
                                                 "library:delete_own"], ip="192.168.88.61")
        alice_jwt, _ = self.make_user("alice", ["library:upload", "library:read_all", "library:update_all"],
                                      ip="192.168.88.62")
        carol_jwt, _ = self.make_user("carol", ["printers:read"], ip="192.168.88.63")
        dave_jwt, _ = self.make_user("dave", ["library:read_own"], ip="192.168.88.64")

        for method, path, body in (("GET", "/api/v1/library/tags", None),
                                   ("POST", "/api/v1/library/tags", b"{}"),
                                   ("PATCH", "/api/v1/library/tags/1", b"{}"),
                                   ("DELETE", "/api/v1/library/tags/1", None),
                                   ("POST", "/api/v1/library/tags/bulk-assign", b"{}")):
            status, _, raw = self.http.request(method, path, body,
                                               {"Content-Type": "application/json"} if body else None)
            self.assertEqual(status, 401, (method, path))
            self.assertEqual(json.loads(raw.decode()), {"detail": "Authentication required"})

        self.assertEqual(self.req("GET", "/api/v1/library/tags", token=carol_jwt),
                         (403, {"detail": "Missing permission: library:read_own or library:read_all"}))
        for method, path, payload in (("POST", "/api/v1/library/tags", {"name": "x"}),
                                      ("PATCH", "/api/v1/library/tags/1", {"name": "x"}),
                                      ("DELETE", "/api/v1/library/tags/1", _MISSING)):
            self.assertEqual(self.req(method, path, token=bob_jwt, payload=payload),
                             (403, {"detail": "Missing required permissions: library:update_all"}), (method, path))
            self.assertEqual(self.req(method, path, token=carol_jwt, payload=payload)[0], 403)

        # Catalog: admin and alice (update_all) can manage; read_own callers see the catalog.
        status, admin_tag = self.mk("AdminTag", admin_jwt)
        self.assertEqual(status, 201, admin_tag)
        status, alice_tag = self.mk("AliceTag", alice_jwt)
        self.assertEqual(status, 201, alice_tag)
        self.assertEqual([t["name"] for t in self.req("GET", "/api/v1/library/tags", token=bob_jwt)[1]],
                         ["AdminTag", "AliceTag"])
        self.assertEqual(self.req("PATCH", f"/api/v1/library/tags/{alice_tag['id']}", token=alice_jwt,
                                  payload={"name": "AliceTag2"})[1]["name"], "AliceTag2")

        # Files: bob owns B1/B2, alice owns A1.
        b1 = self.upload("b1.3mf", token=bob_jwt)[1]
        b2 = self.upload("b2.3mf", token=bob_jwt)[1]
        a1 = self.upload("a1.3mf", token=alice_jwt)[1]
        # Admin tags alice's + bob's file; alice tags her own with her tag.
        self.assertEqual(self.bulk({"file_ids": [a1["id"], b1["id"]], "tag_ids": [admin_tag["id"]]},
                                   token=admin_jwt),
                         (200, {"files_updated": 2, "associations_added": 2, "associations_removed": 0}))
        self.assertEqual(self.bulk({"file_ids": [a1["id"]], "tag_ids": [alice_tag["id"]]}, token=alice_jwt),
                         (200, {"files_updated": 1, "associations_added": 1, "associations_removed": 0}))
        # read_own file_count counts only own files (bob: AdminTag 1, AliceTag 0).
        bob_tags = {t["name"]: t["file_count"] for t in self.req("GET", "/api/v1/library/tags", token=bob_jwt)[1]}
        self.assertEqual(bob_tags, {"AdminTag": 1, "AliceTag2": 0})
        self.assertEqual({t["name"]: t["file_count"]
                          for t in self.req("GET", "/api/v1/library/tags", token=alice_jwt)[1]},
                         {"AdminTag": 2, "AliceTag2": 1})
        # bob's tag_ids listing only shows his own tagged file.
        ids = [r["id"] for r in self.req("GET", f"/api/v1/library/files?tag_ids={admin_tag['id']}",
                                         token=bob_jwt)[1]]
        self.assertEqual(ids, [b1["id"]])

        # Own-only bulk assign: silently skips alice's file; cannot modify it.
        self.assertEqual(self.bulk({"file_ids": [b1["id"], a1["id"]], "tag_ids": [alice_tag["id"]],
                                    "action": "add"}, token=bob_jwt),
                         (200, {"files_updated": 1, "associations_added": 1, "associations_removed": 0}))
        self.assertEqual(self.tags_of(a1["id"], token=alice_jwt),
                         [{"id": admin_tag["id"], "name": "AdminTag"},
                          {"id": alice_tag["id"], "name": "AliceTag2"}])
        self.assertEqual(self.bulk({"file_ids": [a1["id"]], "tag_ids": [admin_tag["id"]], "action": "remove"},
                                   token=bob_jwt),
                         (200, {"files_updated": 0, "associations_added": 0, "associations_removed": 0}))
        # Alice (update_all) removes tags on any file; replace clears.
        self.assertEqual(self.bulk({"file_ids": [a1["id"], b1["id"]], "tag_ids": [admin_tag["id"]],
                                    "action": "remove"}, token=alice_jwt),
                         (200, {"files_updated": 2, "associations_added": 0, "associations_removed": 2}))
        self.assertEqual(self.tags_of(a1["id"], token=alice_jwt),
                         [{"id": alice_tag["id"], "name": "AliceTag2"}])
        self.assertEqual(self.tags_of(b1["id"], token=bob_jwt),
                         [{"id": alice_tag["id"], "name": "AliceTag2"}])
        self.assertEqual(self.bulk({"file_ids": [b1["id"]], "tag_ids": [admin_tag["id"]], "action": "replace"},
                                   token=alice_jwt),
                         (200, {"files_updated": 1, "associations_added": 1, "associations_removed": 1}))
        # dave (read_own only) cannot bulk-assign.
        self.assertEqual(self.bulk({"file_ids": [b1["id"]], "tag_ids": [admin_tag["id"]]}, token=dave_jwt),
                         (403, {"detail": "Missing permission: library:update_own or library:update_all"}))

        # API keys: can_manage_library (mapped by library:update_all) can manage the catalog.
        admin_caller = sim.authorize(f"Bearer {admin_jwt}", None)["caller"]
        status, key_all = sim.api_keys_create(admin_caller, {"name": "tag-key", "can_read_status": True,
                                                             "can_manage_library": True})
        self.assertEqual(status, 201, key_all)
        status, key_tag = self.req("POST", "/api/v1/library/tags", token=key_all["key"], payload={"name": "KeyTag"})
        self.assertEqual((status, key_tag["name"]), (201, "KeyTag"))
        self.assertEqual(self.req("PATCH", f"/api/v1/library/tags/{key_tag['id']}", token=key_all["key"],
                                  payload={"name": "KeyTag2"})[1]["name"], "KeyTag2")
        self.assertEqual(self.req("DELETE", f"/api/v1/library/tags/{key_tag['id']}", token=key_all["key"])[0], 204)
        status, key_ro = sim.api_keys_create(admin_caller, {"name": "tag-ro", "can_read_status": True,
                                                            "can_manage_library": False})
        self.assertEqual(status, 201, key_ro)
        self.assertEqual(self.req("GET", "/api/v1/library/tags", token=key_ro["key"])[0], 200)
        self.assertEqual(self.req("POST", "/api/v1/library/tags", token=key_ro["key"], payload={"name": "Nope"}),
                         (403, {"detail": "API key does not have 'can_manage_library' permission"}))

        # Disabling auth re-opens anonymous access.
        self.assertEqual(sim.auth_disable(f"Bearer {admin_jwt}")[0], 200)
        self.assertEqual(self.req("GET", "/api/v1/library/tags")[0], 200)

    def test_sd_missing(self) -> None:
        sim.STATE["sd_mounted"] = False
        not_ready = (503, {"detail": sim.STORAGE_NOT_READY})
        self.assertEqual(self.req("GET", "/api/v1/library/tags"), not_ready)
        self.assertEqual(self.req("POST", "/api/v1/library/tags", payload={"name": "x"}), not_ready)
        self.assertEqual(self.req("PATCH", "/api/v1/library/tags/1", payload={"name": "x"}), not_ready)
        self.assertEqual(self.req("DELETE", "/api/v1/library/tags/1"), not_ready)
        self.assertEqual(self.bulk({"file_ids": [1], "tag_ids": [1]}), not_ready)
        self.assertEqual(self.req("GET", "/api/v1/library/files?tag_ids=1"), not_ready)


if __name__ == "__main__":
    unittest.main()
