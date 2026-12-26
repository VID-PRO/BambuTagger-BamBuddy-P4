"""Tests for the Phase-2c realtime WebSocket endpoint (/api/v1/ws) in the simulator.

Covers the contract shared with main/ws_hub.cpp + components/bam_domain event
hooks: handshake/token gate (ws-token only, permission re-checks), ping/pong,
domain broadcast payloads (inventory_changed, spool_assignment_changed,
printer_locations_changed, printer_plates_changed), auth-toggle socket closure.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import simulate_p4 as sim  # noqa: E402

ADMIN_PASSWORD = "Admin123!"
WS_MAGIC = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class WSClosed(Exception):
    def __init__(self, code: int | None) -> None:
        super().__init__(str(code))
        self.code = code


class WSClient:
    """Minimal RFC 6455 client (stdlib only) for the simulator's /api/v1/ws."""

    def __init__(self, port: int, path: str) -> None:
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        request = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(request.encode("ascii"))
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("connection closed during handshake")
            self.buf += chunk
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        lines = head.decode("latin1").split("\r\n")
        self.status = int(lines[0].split()[1])
        self.headers = {}
        for line in lines[1:]:
            if ":" in line:
                name, value = line.split(":", 1)
                self.headers[name.strip().lower()] = value.strip()
        if self.status == 101:
            expected = base64.b64encode(hashlib.sha1((key + WS_MAGIC).encode("ascii")).digest()).decode("ascii")
            assert self.headers.get("sec-websocket-accept") == expected, self.headers
        else:
            self.sock.close()

    def send_frame(self, opcode: int, payload: bytes) -> None:
        mask = os.urandom(4)
        header = bytearray([0x80 | opcode])
        n = len(payload)
        if n <= 125:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header += struct.pack(">H", n)
        else:
            header.append(0x80 | 127)
            header += struct.pack(">Q", n)
        header += mask
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def send_json(self, obj: object) -> None:
        self.send_frame(0x1, json.dumps(obj).encode("utf-8"))

    def _read_exact(self, n: int, timeout: float) -> bytes:
        data = b""
        self.sock.settimeout(timeout)
        while len(data) < n:
            if self.buf:
                take = self.buf[:n - len(data)]
                self.buf = self.buf[len(take):]
                data += take
                continue
            chunk = self.sock.recv(n - len(data))
            if not chunk:
                raise EOFError
            data += chunk
        return data

    def recv_frame(self, timeout: float = 3.0) -> tuple[int, bytes]:
        header = self._read_exact(2, timeout)
        opcode = header[0] & 0x0F
        assert (header[1] & 0x80) == 0, "server frames must not be masked"
        length = header[1] & 0x7F
        if length == 126:
            length = struct.unpack(">H", self._read_exact(2, timeout))[0]
        elif length == 127:
            length = struct.unpack(">Q", self._read_exact(8, timeout))[0]
        payload = self._read_exact(length, timeout) if length else b""
        return opcode, payload

    def recv_json(self, timeout: float = 3.0) -> dict:
        opcode, payload = self.recv_frame(timeout)
        while opcode == 0xA:  # pong control frames are transparently skipped
            opcode, payload = self.recv_frame(timeout)
        if opcode == 0x8:
            code = struct.unpack(">H", payload[:2])[0] if len(payload) >= 2 else None
            raise WSClosed(code)
        assert opcode == 0x1, (opcode, payload)
        return json.loads(payload.decode("utf-8"))

    def expect_closed(self, timeout: float = 3.0) -> int | None:
        """Returns the Close frame status code (or None when the peer just dropped)."""
        try:
            while True:
                opcode, payload = self.recv_frame(timeout)
                if opcode == 0x8:
                    return struct.unpack(">H", payload[:2])[0] if len(payload) >= 2 else None
        except (EOFError, OSError, ConnectionError):
            return None

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


class WebSocketTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self._orig_data = sim.SIM_DATA
        self._orig_now = sim._now
        sim.SIM_DATA = self.tmp
        sim.STATE.clear()
        sim.STATE.update(sd_mounted=True, db_path=self.tmp / "bambuddy.db")
        sim.init_db()
        sim._load_or_create_jwt_secret()
        # Drop any leftover hub clients from a previous test.
        with sim.ws_hub._lock:
            leftover = list(sim.ws_hub._clients)
        for client in leftover:
            sim.ws_hub.drop(client, None)
        self.server = sim.ThreadingHTTPServer(("127.0.0.1", 0), sim.Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self._clients: list[WSClient] = []

    def tearDown(self) -> None:
        for client in self._clients:
            client.close()
        with sim.ws_hub._lock:
            leftover = list(sim.ws_hub._clients)
        for client in leftover:
            sim.ws_hub.drop(client, None)
        self.server.shutdown()
        self.server.server_close()
        sim._now = self._orig_now
        sim.STATE.clear()
        sim.SIM_DATA = self._orig_data
        self._tmp.cleanup()

    # -- helpers ---------------------------------------------------------------

    def ws(self, path: str = "/api/v1/ws") -> WSClient:
        client = WSClient(self.port, path)
        self._clients.append(client)
        return client

    def http(self, method: str, path: str, payload=None, token: str | None = None):
        data = None if payload is None else json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, method=method)
        if payload is not None:
            req.add_header("Content-Type", "application/json")
        if token:
            req.add_header("Authorization", "Bearer " + token)
        try:
            with urllib.request.urlopen(req, timeout=10) as resp:
                raw = resp.read().decode("utf-8")
                return resp.status, (json.loads(raw) if raw else None)
        except urllib.error.HTTPError as exc:
            try:
                raw = exc.read().decode("utf-8")
                return exc.code, (json.loads(raw) if raw else None)
            finally:
                exc.close()

    def login(self) -> str:
        status, body, _ = sim.auth_login({"username": "admin", "password": ADMIN_PASSWORD}, "192.168.88.50")
        self.assertEqual(status, 200, body)
        return body["access_token"]

    def expect_pong(self, client: WSClient) -> None:
        client.send_json({"type": "ping"})
        self.assertEqual(client.recv_json(), {"type": "pong"})

    # -- tests -----------------------------------------------------------------

    def test_auth_disabled_realtime_events_and_fanout(self) -> None:
        c1 = self.ws()
        self.assertEqual(c1.status, 101)
        c2 = self.ws()
        self.assertEqual(c2.status, 101)
        self.expect_pong(c1)

        # get_status is accepted but gets no reply until MQTT telemetry exists.
        c1.send_json({"type": "get_status", "printer_id": 1})
        c1.send_json({"type": "unknown-message"})
        self.expect_pong(c1)

        # Locations -> inventory_changed (fan-out to both clients).
        status, loc = self.http("POST", "/api/v1/inventory/locations", {"name": "Shelf 1"})
        self.assertEqual(status, 201, loc)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(c2.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(self.http("PATCH", f"/api/v1/inventory/locations/{loc['id']}",
                                   {"identifier": "Regal 1"})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})

        # Printer create sends nothing; PATCH of plate fields sends printer_plates_changed.
        status, printer = self.http("POST", "/api/v1/printers", {
            "name": "X1C", "serial_number": "SER0001", "ip_address": "192.168.88.101", "access_code": "123"})
        self.assertEqual(status, 200, printer)
        self.expect_pong(c1)  # no event queued before the pong
        self.assertEqual(self.http("PATCH", f"/api/v1/printers/{printer['id']}", {"plate_capacity": 4})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "printer_plates_changed", "printer_id": printer["id"],
                                          "data": {"plates_remaining": 4, "plate_capacity": 4}})
        self.assertEqual(self.http("PATCH", f"/api/v1/printers/{printer['id']}", {"plates_remaining": 3})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "printer_plates_changed", "printer_id": printer["id"],
                                          "data": {"plates_remaining": 3, "plate_capacity": 4}})
        self.assertEqual(self.http("PATCH", f"/api/v1/printers/{printer['id']}", {"name": "X1C 2"})[0], 200)
        self.expect_pong(c1)  # non-plate printer patches stay silent

        # Printer locations -> printer_locations_changed on every write.
        status, _ = self.http("POST", "/api/v1/printer-locations", {"name": "Werkstatt"})
        self.assertEqual(status, 201)
        self.assertEqual(c1.recv_json(), {"type": "printer_locations_changed"})
        self.assertEqual(self.http("PATCH", "/api/v1/printer-locations",
                                   {"name": "Werkstatt", "icon": "home"})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "printer_locations_changed"})
        self.assertEqual(self.http("POST", "/api/v1/printer-locations/assign",
                                   {"printer_ids": [printer["id"]], "location": "Werkstatt"})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "printer_locations_changed"})
        self.assertEqual(self.http("POST", "/api/v1/printer-locations/delete", {"names": ["Werkstatt"]})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "printer_locations_changed"})

        # Spools -> inventory_changed; assignments -> spool_assignment_changed.
        status, spool = self.http("POST", "/api/v1/inventory/spools", {
            "material": "PLA", "color_name": "White", "location_id": loc["id"]})
        self.assertEqual(status, 200, spool)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(self.http("PATCH", f"/api/v1/inventory/spools/{spool['id']}", {"weight_used": 12})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})

        slot_path = f"/api/v1/inventory/assignments/{printer['id']}/0"
        self.assertEqual(self.http("POST", "/api/v1/inventory/assignments", {
            "spool_id": spool["id"], "printer_id": printer["id"], "ams_id": 0, "tray_id": 0})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 0})
        # move=true frees the old slot first, then announces the new slot.
        self.assertEqual(self.http("POST", "/api/v1/inventory/assignments", {
            "spool_id": spool["id"], "printer_id": printer["id"], "ams_id": 0, "tray_id": 1, "move": True})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 0})
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 1})
        # Assigning another spool over the same slot keeps the slot event single.
        status, spool2 = self.http("POST", "/api/v1/inventory/spools", {"material": "PETG"})
        self.assertEqual(status, 200, spool2)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(self.http("POST", "/api/v1/inventory/assignments", {
            "spool_id": spool2["id"], "printer_id": printer["id"], "ams_id": 0, "tray_id": 1})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 1})

        # DELETE assignment -> slot event only.
        self.assertEqual(self.http("DELETE", f"{slot_path}/1")[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 1})

        # Archive with an assignment: inventory_changed then the freed slot.
        self.assertEqual(self.http("POST", "/api/v1/inventory/assignments", {
            "spool_id": spool["id"], "printer_id": printer["id"], "ams_id": 0, "tray_id": 2})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 2})
        self.assertEqual(self.http("POST", f"/api/v1/inventory/spools/{spool['id']}/archive", {})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 2})
        # restore / reset-consumed-counter -> inventory_changed.
        self.assertEqual(self.http("POST", f"/api/v1/inventory/spools/{spool['id']}/restore", {})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(self.http("POST", f"/api/v1/inventory/spools/{spool['id']}/reset-consumed-counter", {})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        # Hard delete with an assignment: inventory_changed then the freed slot.
        self.assertEqual(self.http("POST", "/api/v1/inventory/assignments", {
            "spool_id": spool["id"], "printer_id": printer["id"], "ams_id": 0, "tray_id": 3})[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 3})
        self.assertEqual(self.http("DELETE", f"/api/v1/inventory/spools/{spool['id']}")[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(c1.recv_json(), {"type": "spool_assignment_changed",
                                          "printer_id": printer["id"], "ams_id": 0, "tray_id": 3})
        # Filament catalog has no realtime events upstream either: silent.
        self.assertEqual(self.http("POST", "/api/v1/filament-catalog", {"name": "PLA X", "type": "PLA"})[0], 200)
        self.expect_pong(c1)
        # Deleting the (now empty) location announces inventory_changed.
        self.assertEqual(self.http("DELETE", f"/api/v1/inventory/locations/{loc['id']}")[0], 200)
        self.assertEqual(c1.recv_json(), {"type": "inventory_changed"})

        # Invalid JSON closes the socket with 1003.
        bad = self.ws()
        self.assertEqual(bad.status, 101)
        bad.send_frame(0x1, b"{not json")
        self.assertEqual(bad.expect_closed(), 1003)
        # Protocol-level ping gets a pong control frame and the connection stays usable.
        c1.send_frame(0x9, b"hi")
        opcode, payload = c1.recv_frame()
        self.assertEqual((opcode, payload), (0xA, b"hi"))
        self.expect_pong(c1)

    def test_auth_requires_ws_token_and_revalidates_clients(self) -> None:
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        jwt_token = self.login()
        ws_token = sim.auth_ws_token(f"Bearer {jwt_token}")[1]["token"]
        media_token = sim.auth_media_token(f"Bearer {jwt_token}")[1]["token"]

        # Handshake refused (HTTP 403, like Starlette closing before accept).
        self.assertEqual(self.ws("/api/v1/ws").status, 403)
        self.assertEqual(self.ws("/api/v1/ws?token=garbage").status, 403)
        self.assertEqual(self.ws(f"/api/v1/ws?token={media_token}").status, 403)  # media token is not a ws token

        client = self.ws(f"/api/v1/ws?token={ws_token}")
        self.assertEqual(client.status, 101)
        self.expect_pong(client)

        # API-key ws token (can_read_status -> websocket:connect).
        caller = sim.authorize(f"Bearer {jwt_token}", None, ("api_keys:create",))["caller"]
        status, key = sim.api_keys_create(caller, {"name": "ws-key", "can_read_status": True})
        self.assertEqual(status, 201, key)
        key_token = sim.auth_ws_token(None, key["key"])[1]["token"]
        key_client = self.ws(f"/api/v1/ws?token={key_token}")
        self.assertEqual(key_client.status, 101)
        self.expect_pong(key_client)

        # Unauthenticated mutations are rejected and broadcast nothing.
        self.assertEqual(self.http("POST", "/api/v1/inventory/locations", {"name": "Nope"})[0], 401)
        self.expect_pong(client)

        # Authenticated mutation reaches both sockets.
        self.assertEqual(self.http("POST", "/api/v1/inventory/locations", {"name": "Shelf 1"}, token=jwt_token)[0], 201)
        self.assertEqual(client.recv_json(), {"type": "inventory_changed"})
        self.assertEqual(key_client.recv_json(), {"type": "inventory_changed"})

        # A deleted ws-token row drops the socket with 4401 on the next broadcast.
        con = sim.db_connect()
        try:
            con.execute("DELETE FROM auth_ephemeral_tokens WHERE token = ?", (ws_token,))
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.http("POST", "/api/v1/inventory/locations", {"name": "Shelf 2"}, token=jwt_token)[0], 201)
        self.assertEqual(client.expect_closed(), 4401)
        self.assertEqual(key_client.recv_json(), {"type": "inventory_changed"})

        # Disabling the API key kills its token via the prefix binding (4401).
        con = sim.db_connect()
        try:
            con.execute("UPDATE api_keys SET enabled = 0 WHERE id = ?", (key["id"],))
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.http("POST", "/api/v1/inventory/locations", {"name": "Shelf 3"}, token=jwt_token)[0], 201)
        self.assertEqual(key_client.expect_closed(), 4401)

        # Permission removal closes a user socket even though the token row is intact.
        status, group = sim.groups_create({"name": "WS Team", "permissions": ["websocket:connect"]})
        self.assertEqual(status, 201, group)
        status, user = sim.users_create({"username": "wsuser", "password": "Userpass1!",
                                         "role": "user", "group_ids": [group["id"]]})
        self.assertEqual(status, 201, user)
        status, login, _ = sim.auth_login({"username": "wsuser", "password": "Userpass1!"}, "192.168.88.50")
        self.assertEqual(status, 200, login)
        user_ws = sim.auth_ws_token(f"Bearer {login['access_token']}")[1]["token"]
        user_client = self.ws(f"/api/v1/ws?token={user_ws}")
        self.assertEqual(user_client.status, 101)
        self.assertEqual(sim.groups_update(group["id"], {"permissions": ["printers:read"]})[0], 200)
        self.assertEqual(self.http("POST", "/api/v1/inventory/locations", {"name": "Shelf 4"}, token=jwt_token)[0], 201)
        self.assertEqual(user_client.expect_closed(), 4401)

        # An expired token is rejected on handshake.
        expiring = sim.auth_ws_token(f"Bearer {jwt_token}")[1]["token"]
        con = sim.db_connect()
        try:
            con.execute("UPDATE auth_ephemeral_tokens SET expires_at = '2000-01-01 00:00:00' WHERE token = ?",
                        (expiring,))
            con.commit()
        finally:
            con.close()
        self.assertEqual(self.ws(f"/api/v1/ws?token={expiring}").status, 403)

    def test_auth_toggle_closes_clients(self) -> None:
        client = self.ws()
        self.assertEqual(client.status, 101)
        self.expect_pong(client)

        # Enabling auth closes anonymous sockets (code 4401) and new handshakes need a token.
        status, body = sim.auth_setup(
            {"auth_enabled": True, "admin_username": "admin", "admin_password": ADMIN_PASSWORD})
        self.assertEqual(status, 200, body)
        self.assertEqual(client.expect_closed(), 4401)
        self.assertEqual(self.ws().status, 403)

        jwt_token = self.login()
        ws_token = sim.auth_ws_token(f"Bearer {jwt_token}")[1]["token"]
        client2 = self.ws(f"/api/v1/ws?token={ws_token}")
        self.assertEqual(client2.status, 101)
        self.expect_pong(client2)
        status, body, www = sim.auth_disable(f"Bearer {jwt_token}")
        self.assertEqual((status, www), (200, False))
        self.assertEqual(client2.expect_closed(), 4401)
        client3 = self.ws()
        self.assertEqual(client3.status, 101)
        self.expect_pong(client3)


if __name__ == "__main__":
    unittest.main()
