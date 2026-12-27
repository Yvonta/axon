#!/usr/bin/env python3
"""Seed a local Yvonta API with the Axon test fixtures and write
/tmp/apitest/fixtures.json (used by tests/test_axon.py).

Prerequisites (see the Yvonta API README):
  - MariaDB up with the project schema applied
  - a maintainer and its first Api-Token created by hand:
        yvontaapi --config yvontaapi.conf --create-maintainer <email> <password> <name>
        yvontaapi --config yvontaapi.conf --create-apitoken <email> testapp
  - the API server running on http://127.0.0.1:18080

Set APIKEY / maintainer credentials below from the CLI output,
then run this script. One fixture-only step is direct SQL at
the end: in the API's model `users.worldid` is a participant's
current world, and v1 has no RPC to set it for plain users, so
the fixture sets it in the database (the clone's world is set
the same way for symmetry).
"""
import json
import urllib.request
import urllib.error
import http.cookiejar

BASE = "http://127.0.0.1:18080"
APIKEY = "de0b22dc44f14213fef2f5cc94281d639e0add133eef29ece809f04d11815f9a"
MAINTAINER_EMAIL = "dirk@example.com"
MAINTAINER_PASSWORD = "test-password-1"

cj = http.cookiejar.CookieJar()
opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(cj))


def rpc(method, params):
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode()
    req = urllib.request.Request(BASE + "/appapi/v2", data=body,
                                 headers={"Content-Type": "application/json", "Api-Token": APIKEY})
    with opener.open(req, timeout=15) as r:
        out = json.loads(r.read().decode())
    if out.get("error"):
        raise RuntimeError(f"{method} -> {out['error']}")
    result = out["result"]
    if result.get("code") != 0:
        raise RuntimeError(f"{method} -> code {result.get('code')}: {result.get('message')}")
    return result["data"]


def rest(method, path, body=None, headers=None):
    h = {"Api-Token": APIKEY, "Content-Type": "application/json"}
    if headers:
        h.update(headers)
    data = body.encode() if isinstance(body, str) else body
    req = urllib.request.Request(BASE + path, data=data, headers=h, method=method)
    try:
        with opener.open(req, timeout=15) as r:
            return r.status, r.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


rpc("login", {"email": MAINTAINER_EMAIL, "password": MAINTAINER_PASSWORD})

users = {}
for name, email in [("Henk Human", "henk@example.com"),
                    ("Bep", "bep@example.com"),
                    ("Cas", "cas@example.com")]:
    users[name] = rpc("register", {"email": email, "password": "test-password-1",
                                   "name": name, "type": "user"})["userid"]

# register() switches the session cookie to the new user; log
# the maintainer back in before owner-scoped calls.
rpc("login", {"email": MAINTAINER_EMAIL, "password": MAINTAINER_PASSWORD})

clone = rpc("clonecreate", {"name": "Kloon Karel", "voiceid": "karel-voice",
                            "voicesampleref": "voices/karel.wav",
                            "consentcloud": "ownhardwareonly"})
cloneid = clone["clone"]["id"]

# A second clone whose name keys the high spawn in the
# geometry below: the API's per-clone spawn choice lands
# her at (30, 4, 20), so the physics tests can watch a
# spawn settle under gravity.
val = rpc("clonecreate", {"name": "Val", "voiceid": "val-voice",
                          "voicesampleref": "voices/val.wav",
                          "consentcloud": "ownhardwareonly"})
valid = val["clone"]["id"]

worldid = rpc("worldcreate", {"name": "Testhuis"})["world"]["id"]
for target in [users["Henk Human"], users["Bep"], users["Cas"], cloneid, valid]:
    rpc("worldmemberadd", {"worldid": worldid, "userid": target, "role": "member"})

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
        {"key": "Val", "kind": "clone", "x": 30, "y": 4, "z": 20, "heading": 0, "floor": "ground"},
    ],
    # The scene half (since 2026-12-26 Axon compiles these
    # into collision boxes too). Placed clear of every path
    # the older sections walk: a wall, a jumpable crate, a
    # sphere and a mesh cube, all in the open east half.
    "objects": [
        {"id": "physwall", "type": "box", "position": [15, 1.5, 0], "size": [0.4, 3, 6]},
        {"id": "crate", "type": "box", "position": [20, 0.6, -10], "size": [2, 1.2, 2]},
        {"id": "physball", "type": "sphere", "position": [28, 1, -25], "size": [1]},
        {"id": "physcube", "type": "mesh", "position": [24, 0.5, 25],
         "vertices": [-0.5, -0.5, -0.5, 0.5, -0.5, -0.5, 0.5, 0.5, -0.5, -0.5, 0.5, -0.5,
                      -0.5, -0.5, 0.5, 0.5, -0.5, 0.5, 0.5, 0.5, 0.5, -0.5, 0.5, 0.5],
         "indices": [0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
                     3, 2, 6, 3, 6, 7, 0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2]},
    ],
}
print("put draft:", rest("PUT", f"/v1/worlds/{worldid}/map/draft",
                         json.dumps(GEOMETRY), {"If-Match": "0"}))
print("publish:", rest("POST", f"/v1/worlds/{worldid}/map/publish", "{}"))

tokens = {}
for label, target in [("human", users["Henk Human"]), ("bep", users["Bep"]),
                      ("cas", users["Cas"]), ("clone", cloneid), ("val", valid)]:
    tokens[label] = rpc("useridissue", {"targetid": target})["userid"]

print(f"""
Fixture rows created. One direct-SQL step remains (see docstring):

  UPDATE users SET worldid = {worldid} WHERE id IN ({users['Henk Human']}, {users['Bep']}, {users['Cas']}, {cloneid}, {valid});
""")

fixtures = {
    "worldid": worldid,
    "cloneid": cloneid,
    "human_dbid": users["Henk Human"],
    "human_userid_token": tokens["human"],
    "clone_userid_token": tokens["clone"],
    "apikey": APIKEY,
    "bep_dbid": users["Bep"],
    "bep_userid_token": tokens["bep"],
    "cas_dbid": users["Cas"],
    "cas_userid_token": tokens["cas"],
    "val_dbid": valid,
    "val_userid_token": tokens["val"],
}
with open("/tmp/apitest/fixtures.json", "w") as f:
    json.dump(fixtures, f, indent=1)
print("fixtures written to /tmp/apitest/fixtures.json")
