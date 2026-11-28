"""A small obs-websocket 5 client on Python's standard library only, for
Studio Mixer's vendor requests (so Auto EQ needs nothing installed).

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import socket
import struct
import threading
import uuid

VENDOR = "studio-mixer"


class ObsError(RuntimeError):
    pass


class Obs:
    def __init__(self, host: str = "localhost", port: int = 4455, password: str | None = None,
                 timeout: float = 10.0):
        # One request at a time: a run's heartbeat thread (runs.py) shares this connection with the main thread.
        self._lock = threading.RLock()
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self._buf = b""
        self._handshake(host, port)
        hello = self._recv_json()
        if hello.get("op") != 0:
            raise ObsError("not an obs-websocket server")
        identify = {"rpcVersion": 1, "eventSubscriptions": 0}
        auth = hello["d"].get("authentication")
        if auth:
            if not password:
                raise ObsError("OBS asks for a password: pass --password or set OBS_WEBSOCKET_PASSWORD")
            secret = base64.b64encode(hashlib.sha256((password + auth["salt"]).encode()).digest())
            identify["authentication"] = base64.b64encode(
                hashlib.sha256(secret + auth["challenge"].encode()).digest()).decode()
        self._send_json({"op": 1, "d": identify})
        ok = self._recv_json()
        if ok.get("op") != 2:
            raise ObsError("OBS refused the connection (wrong password?)")

    # ------------------------------------------------------------ requests

    def call(self, request_type: str, data: dict | None = None) -> dict:
        with self._lock:
            return self._call(request_type, data)

    def _call(self, request_type: str, data: dict | None) -> dict:
        rid = uuid.uuid4().hex
        self._send_json({"op": 6, "d": {"requestType": request_type, "requestId": rid,
                                        "requestData": data or {}}})
        while True:
            msg = self._recv_json()
            if msg.get("op") == 7 and msg["d"].get("requestId") == rid:
                status = msg["d"]["requestStatus"]
                if not status.get("result"):
                    raise ObsError(f"{request_type}: {status.get('comment') or status.get('code')}")
                return msg["d"].get("responseData") or {}

    def mixer(self, request_type: str, data: dict | None = None) -> dict:
        """A Studio Mixer request; raises when the mixer says it failed."""
        res = self.call("CallVendorRequest", {"vendorName": VENDOR, "requestType": request_type,
                                              "requestData": data or {}})
        out = res.get("responseData") or {}
        if out.get("ok") is False:
            raise ObsError(f"{request_type}: {out.get('error', 'failed')}")
        return second_lead_as_lead(out)

    def close(self) -> None:
        try:
            self._send_frame(0x8, b"")
        except OSError:
            pass
        self.sock.close()

    # ------------------------------------------------------------ websocket

    def _handshake(self, host: str, port: int) -> None:
        key = base64.b64encode(os.urandom(16)).decode()
        req = (f"GET / HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
               f"Sec-WebSocket-Protocol: obswebsocket.json\r\n\r\n")
        self.sock.sendall(req.encode())
        while b"\r\n\r\n" not in self._buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ObsError("the connection closed during the handshake")
            self._buf += chunk
        head, self._buf = self._buf.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n", 1)[0]:
            raise ObsError("obs-websocket refused the upgrade")
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        if accept not in head:
            raise ObsError("bad websocket handshake")

    def _read(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ObsError("OBS closed the connection")
            self._buf += chunk
        out, self._buf = self._buf[:n], self._buf[n:]
        return out

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        head = bytes([0x80 | opcode])
        n = len(payload)
        if n < 126:
            head += bytes([0x80 | n])
        elif n < 65536:
            head += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            head += bytes([0x80 | 127]) + struct.pack(">Q", n)
        mask = os.urandom(4)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(head + mask + masked)

    def _send_json(self, obj: dict) -> None:
        self._send_frame(0x1, json.dumps(obj).encode())

    def _recv_json(self) -> dict:
        data = b""
        while True:
            b0, b1 = self._read(2)
            fin, opcode = b0 & 0x80, b0 & 0x0F
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._read(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._read(8))[0]
            mask = self._read(4) if b1 & 0x80 else None
            payload = self._read(n)
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            if opcode == 0x9:  # ping
                self._send_frame(0xA, payload)
                continue
            if opcode == 0x8:
                raise ObsError("OBS closed the connection")
            if opcode in (0x0, 0x1, 0x2):
                data += payload
                if fin:
                    return json.loads(data.decode("utf-8"))


def second_lead_as_lead(obj):
    """The desk's "Second lead" label (owner, 2026-11-27), as every tool here sees it: a Lead vocal with
    `second_lead: true`. Its tone, rack, reverb and pan are the lead's; only the runner places it just under the main
    lead (copilot.py, mixprofile.SECOND_LEAD). One place, so no tool meets a role it doesn't know."""
    if isinstance(obj, dict):
        if obj.get("role") == "second-lead":
            obj["role"] = "lead-vocal"
            obj["second_lead"] = True
        for v in obj.values():
            if isinstance(v, (dict, list)):
                second_lead_as_lead(v)
    elif isinstance(obj, list):
        for v in obj:
            if isinstance(v, (dict, list)):
                second_lead_as_lead(v)
    return obj
