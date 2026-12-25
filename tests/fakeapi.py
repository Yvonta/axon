#!/usr/bin/env python3
"""Stand-in Yvonta API for Axon tests.

Replicates ONLY the surface Axon calls, with the shapes the
real API produces (read from the Yvonta API source):
  POST /appapi/v2  methods userresolve + usagereport
  GET  /v1/worlds/{id}/map/geometry

It exists so the Axon suite can run where the real stack
(MariaDB + the C API) is unavailable. It is a test double,
not a replacement: the suite's original 17/17 was earned
against the real API (see BUILDLOG), and seed_fixtures.py
remains the way to seed the real one. This double writes
the same /tmp/apitest/fixtures.json shape the tests read.

    python3 tests/fakeapi.py [port]     (default 18080)
"""
import hashlib
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

APIKEY = "fakeapi-testkey-0123456789abcdef"
WORLDID = 1

USERS = {
    # userid token -> resolve data
    "henk-token-0123456789abcdef": {
        "id": 2, "type": "user", "name": "Henk Human",
        "spawn": {"x": -5, "y": 0, "z": 12, "heading": 3.14159},
    },
    "bep-token-0123456789abcdef0": {
        "id": 3, "type": "user", "name": "Bep",
        "spawn": {"x": -5, "y": 0, "z": 12, "heading": 3.14159},
    },
    "cas-token-0123456789abcdef0": {
        "id": 4, "type": "user", "name": "Cas",
        "spawn": {"x": -5, "y": 0, "z": 12, "heading": 3.14159},
    },
    "karel-token-0123456789abcde": {
        "id": 5, "type": "clone", "name": "Kloon Karel",
        "spawn": {"x": -5, "y": 0, "z": 0, "heading": 1.5708},
        "voiceid": "karel-voice", "voicesampleref": "voices/karel.wav",
        "consentcloud": "ownhardwareonly",
    },
}

# The fixture world geometry, identical to seed_fixtures.py.
GEOMETRY = {
    "format": 1,
    "bounds": {"min": [-40, 0, -30], "max": [40, 6, 30]},
    "floors": [{"key": "ground", "y": 0}],
    "rooms": [
        {"key": "living", "name": "Living room", "shape": "box",
         "min": [-10, 0, -8], "max": [0, 3, 8], "floor": "ground", "audio": "hard", "priority": 0},
        {"key": "kitchen", "name": "Kitchen", "shape": "box",
         "min": [0, 0, -8], "max": [10, 3, 8], "floor": "ground", "audio": "hard", "priority": 0},
    ],
    "walls": [
        {"key": "w1", "x1": 0, "z1": -8, "x2": 0, "z2": -1, "ymin": 0, "ymax": 3,
         "thickness": 0.2, "floor": "ground", "blocksmovement": True, "blocksaudio": True},
        {"key": "w2", "x1": 0, "z1": 1, "x2": 0, "z2": 8, "ymin": 0, "ymax": 3,
         "thickness": 0.2, "floor": "ground", "blocksmovement": True, "blocksaudio": True},
    ],
    "doors": [
        {"key": "d1", "x": 0, "z": 0, "width": 2, "rooma": "living", "roomb": "kitchen",
         "floor": "ground", "defaultopen": False, "audioleak": 0, "passable": True},
    ],
    "zones": [],
    "walkable": [],
    "spawns": [
        {"key": "entry", "kind": "default", "x": -5, "y": 0, "z": 12, "heading": 3.14159, "floor": "ground"},
        {"key": "clonehome", "kind": "clone", "x": -5, "y": 0, "z": 0, "heading": 1.5708, "floor": "ground"},
    ],
}

FIXTURES = {
    "worldid": WORLDID,
    "cloneid": 5,
    "human_dbid": 2,
    "human_userid_token": "henk-token-0123456789abcdef",
    "clone_userid_token": "karel-token-0123456789abcde",
    "apikey": APIKEY,
    "bep_dbid": 3,
    "bep_userid_token": "bep-token-0123456789abcdef0",
    "cas_dbid": 4,
    "cas_userid_token": "cas-token-0123456789abcdef0",
}


def result(code, message, data):
    return {"jsonrpc": "2.0",
            "result": {"code": code, "message": message, "data": data},
            "error": None, "id": 1}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def _json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.startswith(f"/v1/worlds/{WORLDID}/map/geometry"):
            if self.headers.get("Api-Token") != APIKEY:
                return self._json(403, {"error": "bad api token"})
            return self._json(200, GEOMETRY)
        return self._json(404, {"error": "not found"})

    def do_POST(self):
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        if not self.path.startswith("/appapi/v2"):
            return self._json(404, {"error": "not found"})
        if self.headers.get("Api-Token") != APIKEY:
            return self._json(200, result(1002, "invalid api token", None))
        try:
            call = json.loads(body.decode())
        except Exception:
            return self._json(400, {"error": "bad json"})
        method = call.get("method")
        params = call.get("params") or {}
        if method == "userresolve":
            user = USERS.get(params.get("userid"))
            if not user:
                return self._json(200, result(1404, "userid not found", None))
            data = {
                "sessionid": hashlib.sha256(
                    ("sess" + params["userid"]).encode()).hexdigest(),
                "id": user["id"], "type": user["type"], "name": user["name"],
                "maintainerid": 1, "worldid": WORLDID, "mapversion": 1,
                "maphash": "", "canspeak": True, "canmove": True,
                "spawn": user["spawn"],
            }
            for key in ("voiceid", "voicesampleref", "consentcloud"):
                if key in user:
                    data[key] = user[key]
            return self._json(200, result(0, "ok", data))
        if method == "usagereport":
            return self._json(200, result(0, "ok", {"recorded": True}))
        return self._json(200, result(1001, "unknown method", None))


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
    os.makedirs("/tmp/apitest", exist_ok=True)
    with open("/tmp/apitest/fixtures.json", "w") as f:
        json.dump(FIXTURES, f, indent=1)
    print(f"fakeapi on {port}, fixtures written", flush=True)
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
