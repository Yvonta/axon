#!/usr/bin/env python3
"""Axon integration tests.

Spawns the real Axon binary against a Yvonta API on
http://127.0.0.1:18080 (the real C API when it is already
running there, otherwise tests/fakeapi.py, a stand-in with
the same resolve/geometry shapes) and a mock Cortex
(tests/mockcortex.py) that enforces the real Cortex
contract: API-Key auth, WAV-only STT, form-field TTS and
the WebSocket streaming STT endpoint.

Run with a Python that has websockets + fastapi + uvicorn
(the mock needs them):

    python3 tests/test_axon.py [path-to-axon-binary]

Prints one PASS/FAIL line per test; exit code 0 only if all pass.
"""
import asyncio
import json
import math
import os
import struct
import subprocess
import sys
import time
import urllib.request

import websockets

AXON_PORT = 18079
AXON2_PORT = 18081
AXON3_PORT = 18082
CORTEX_PORT = 18099
CORTEX2_PORT = 18104
AXON_URL = f"ws://127.0.0.1:{AXON_PORT}"
CORTEX_URL = f"http://127.0.0.1:{CORTEX_PORT}"
CORTEX2_URL = f"http://127.0.0.1:{CORTEX2_PORT}"
CORTEX_KEY = "axon-test-cortex-key-0123456789"
TRANSCRIPT = "Hallo wereld, dit is een test."
PARTIAL = "Hallo wereld"

FRAME = struct.Struct("<IHHII")
HELLO, BYE, CHAT, PCM, ENDSTREAM, MOVEMENT = 5, 6, 1, 2, 3, 4
WELCOME, ERROR, PRESENCE, SPEAKING = 7, 8, 9, 10

results = []


def report(name, ok, detail=""):
    results.append((name, ok))
    print(f"{'PASS' if ok else 'FAIL'}  {name}  {detail}", flush=True)


def make_frame(type_, payload=b"", serial=1, fixed=0xDEADBEEF, payloadlen=None):
    plen = len(payload) if payloadlen is None else payloadlen
    return FRAME.pack(fixed, 1, type_, serial, plen) + payload + bytes(4096 - len(payload))


def hello_payload(apikey, userid):
    return apikey.encode().ljust(128, b"\0") + userid.encode().ljust(128, b"\0")


def move_payload(inputx, inputz, heading, state=1, jump=False):
    # The jump flag is bit 0 of reserved[0] (buspackage.h);
    # without it the payload is byte-identical to before.
    return struct.pack("<fffB", inputx, inputz, heading, state) + (
        b"\x01\0\0" if jump else b"\0\0\0")


def pcm_payload(amplitude, samples=320):
    return struct.pack(f"<{samples}h", *([amplitude] * samples))


class Client:
    def __init__(self, name, url=AXON_URL):
        self.name = name
        self.url = url
        self.messages = []  # (type, payload bytes)
        self.timed = []  # (monotonic time, type, payload bytes)
        self.positions = {}  # participant -> (x, y, z, speed), kept live
        self.ws = None
        self.task = None
        self.serial = 0
        self.participant = None

    async def connect(self):
        self.ws = await websockets.connect(self.url, max_size=2 ** 22)
        self.task = asyncio.create_task(self._reader())

    async def _reader(self):
        try:
            async for raw in self.ws:
                if len(raw) < 16:
                    continue
                _fixed, _ver, typ, _serial, plen = FRAME.unpack(raw[:16])
                payload = raw[16:16 + plen]
                self.messages.append((typ, payload))
                self.timed.append((time.monotonic(), typ, payload))
                if typ == MOVEMENT:
                    self._track(payload)
        except Exception:
            pass

    def _track(self, payload):
        if len(payload) < 4:
            return
        (count,) = struct.unpack_from("<I", payload, 0)
        off = 4
        for _ in range(count):
            if off + 32 > len(payload):
                break
            part, x, y, z, _h, speed, _a, _s, _r, _res = struct.unpack_from("<IffffffBBH", payload, off)
            self.positions[part] = (x, y, z, speed)
            off += 32

    async def send(self, type_, payload=b""):
        self.serial += 1
        await self.ws.send(make_frame(type_, payload, serial=self.serial))

    async def send_raw(self, data):
        await self.ws.send(data)

    async def hello(self, apikey, userid):
        await self.send(HELLO, hello_payload(apikey, userid))

    def of_type(self, type_):
        return [p for (t, p) in self.messages if t == type_]

    def json_of(self, type_):
        out = []
        for p in self.of_type(type_):
            try:
                out.append(json.loads(p.decode("utf-8")))
            except Exception:
                pass
        return out

    async def wait_for(self, type_, timeout=6.0, pred=None):
        start = time.time()
        seen = 0
        while time.time() - start < timeout:
            msgs = self.of_type(type_)
            while seen < len(msgs):
                payload = msgs[seen]
                seen += 1
                if pred is None or pred(payload):
                    return payload
            await asyncio.sleep(0.02)
        return None

    def states(self):
        """Latest nearby-update entries: {participant: (x,y,z,speed)}."""
        return dict(self.positions)

    async def wait_position(self, participant, timeout=6.0):
        start = time.time()
        while time.time() - start < timeout:
            st = self.states()
            if participant in st:
                return st[participant]
            await asyncio.sleep(0.05)
        return None

    async def close(self, abrupt=False):
        try:
            if abrupt:
                await self.ws.close()
            else:
                await self.ws.close()
        except Exception:
            pass
        if self.task:
            self.task.cancel()


async def move_to(mover, observer, target, timeout=25.0):
    """Steer `mover` to target (x,z) using positions seen by `observer`."""
    tx, tz = target
    start = time.time()
    while time.time() - start < timeout:
        pos = observer.states().get(mover.participant)
        if pos is None:
            await asyncio.sleep(0.1)
            continue
        x, _y, z, _s = pos
        dx, dz = tx - x, tz - z
        dist = math.hypot(dx, dz)
        if dist < 0.45:
            await mover.send(MOVEMENT, move_payload(0, 0, 0, 0))
            return True
        heading = math.atan2(dx, -dz)
        await mover.send(MOVEMENT, move_payload(0, 1, heading, 2))
        await asyncio.sleep(0.15)
    await mover.send(MOVEMENT, move_payload(0, 0, 0, 0))
    return False


def cortex_stats(url=CORTEX_URL):
    with urllib.request.urlopen(url + "/stats", timeout=3) as r:
        return json.loads(r.read().decode())


def cortex_reset(url=CORTEX_URL):
    req = urllib.request.Request(url + "/reset", data=b"", method="POST")
    urllib.request.urlopen(req, timeout=3).read()


async def main():
    fixtures = json.load(open("/tmp/apitest/fixtures.json"))
    globals()["FIX"] = fixtures
    apikey = fixtures["apikey"]
    henk_token = fixtures["human_userid_token"]
    karel_token = fixtures["clone_userid_token"]
    bep_token = fixtures["bep_userid_token"]
    cas_token = fixtures["cas_userid_token"]

    henk = Client("henk")
    karel = Client("karel")
    bep = Client("bep")
    cas = Client("cas")

    # ---- (a) hello + resolve + presence -------------------------------
    await henk.connect()
    await henk.hello(apikey, henk_token)
    welcome = await henk.wait_for(WELCOME, timeout=8)
    ok = welcome is not None
    if ok:
        w = json.loads(welcome.decode())
        henk.participant = w["participant"]
        ok = w.get("worldid") == fixtures["worldid"] and w.get("type") == "user"
    report("(a) hello henk -> welcome via real API userresolve", ok)

    await karel.connect()
    await karel.hello(apikey, karel_token)
    welcome = await karel.wait_for(WELCOME, timeout=8)
    ok = welcome is not None
    if ok:
        w = json.loads(welcome.decode())
        karel.participant = w["participant"]
        ok = w.get("type") == "clone"
    report("(a) hello clone karel -> welcome", ok)

    presence = await henk.wait_for(PRESENCE, timeout=5,
                                   pred=lambda p: b'"joined":true' in p and
                                   json.loads(p.decode()).get("participant") == karel.participant)
    report("(a) henk receives presence join for karel", presence is not None)

    pos = await henk.wait_position(karel.participant, timeout=5)
    report("(a) henk sees karel in nearby state update", pos is not None, f"pos={pos}")

    # bad userid is refused with an error package
    bad = Client("bad")
    await bad.connect()
    await bad.hello(apikey, "deadbeef" * 8)
    err = await bad.wait_for(ERROR, timeout=8)
    report("(a) invalid userid refused with error package", err is not None)
    await bad.close()

    # ---- (b) movement: authoritative, capped --------------------------
    before = await karel.wait_position(henk.participant, timeout=5)
    await henk.send(MOVEMENT, move_payload(0, 1, 0.0, 2))  # run towards -z
    await asyncio.sleep(1.2)
    during = karel.states().get(henk.participant)
    await henk.send(MOVEMENT, move_payload(0, 0, 0.0, 0))
    await asyncio.sleep(1.0)  # decel from 4.5 m/s at 8 m/s^2 takes ~0.6 s
    after = karel.states().get(henk.participant)
    ok = (before and during and after
          and during[2] < before[2] - 1.5          # moved -z by > 1.5 m
          and during[3] <= 4.51                    # never above run cap
          and after[3] < 0.2)                      # decelerates to stop
    report("(b) movement intent integrated with speed cap", bool(ok),
           f"before={before} during={during} after={after}")

    # ---- (c) PCM gain + room isolation --------------------------------
    await bep.connect()
    await bep.hello(apikey, bep_token)
    w = await bep.wait_for(WELCOME, timeout=8)
    bep.participant = json.loads(w.decode())["participant"] if w else None
    await cas.connect()
    await cas.hello(apikey, cas_token)
    w = await cas.wait_for(WELCOME, timeout=8)
    cas.participant = json.loads(w.decode())["participant"] if w else None

    ok1 = await move_to(henk, karel, (-1.0, 0.0))   # living room
    ok2 = await move_to(cas, karel, (1.0, 0.0))     # kitchen, 2 m away
    report("(c) reposition henk (living) and cas (kitchen)", ok1 and ok2,
           f"henk={karel.states().get(henk.participant)} cas={karel.states().get(cas.participant)}")

    for c in (bep, cas, karel):
        c.messages.clear()
    await henk.send(PCM, pcm_payload(10000))
    await asyncio.sleep(0.8)

    bep_pcm = bep.of_type(PCM)
    cas_pcm = cas.of_type(PCM)
    gain_ok = False
    header_ok = False
    if bep_pcm:
        payload = bep_pcm[0]
        part, _seq = struct.unpack_from("<II", payload, 0)
        header_ok = part == henk.participant
        samples = struct.unpack_from(f"<{(len(payload) - 8) // 2}h", payload, 8)
        peak = max(abs(s) for s in samples)
        gain_ok = 400 < peak < 1200  # ~12.6 m -> gain ~0.073 -> ~730
    report("(c) pcm reaches bep outdoors with distance gain applied", gain_ok)
    report("(c) pcm carries speaker header", header_ok)
    report("(c) pcm does NOT cross hard room boundary to cas (2 m, other room)",
           len(cas_pcm) == 0, f"cas_pcm={len(cas_pcm)}")

    # ---- (d) bye and abrupt disconnect clean up -----------------------
    henk.messages.clear()
    await bep.send(BYE, b"")
    leave = await henk.wait_for(PRESENCE, timeout=5,
                                pred=lambda p: json.loads(p.decode()).get("participant") == bep.participant
                                and json.loads(p.decode()).get("joined") is False)
    report("(d) bye -> presence leave broadcast", leave is not None)
    await bep.close()

    henk.messages.clear()
    await cas.close(abrupt=True)
    leave = await henk.wait_for(PRESENCE, timeout=5,
                                pred=lambda p: json.loads(p.decode()).get("participant") == cas.participant
                                and json.loads(p.decode()).get("joined") is False)
    report("(d) abrupt disconnect -> presence leave broadcast", leave is not None)

    # ---- (e) hostile input --------------------------------------------
    evil = Client("evil")
    await evil.connect()
    await evil.send_raw(make_frame(PCM, b"\x00" * 64, payloadlen=0xFFFFF000))  # lying payloadlen
    await evil.send_raw(make_frame(CHAT, b"hi", fixed=0x12345678))             # bad magic
    await evil.send(HELLO, b"short")                                           # hello wrong size
    await evil.send(PCM, pcm_payload(1000))                                    # package before hello
    await asyncio.sleep(0.5)
    await evil.hello(apikey, henk_token.replace("a", "b", 1))                  # wrong token
    err = await evil.wait_for(ERROR, timeout=8)
    alive = err is not None
    # server still healthy: a fresh valid hello works (use bep's token)
    good = Client("good")
    await good.connect()
    await good.hello(apikey, bep_token)
    w = await good.wait_for(WELCOME, timeout=8)
    report("(e) hostile frames rejected, server still responsive", alive and w is not None)
    await evil.close()
    await good.close()

    # ---- (f) shared speech via mock Cortex ----------------------------
    # Fresh henk connection first: his STT stream must open
    # after the stats reset so the start message (with the
    # configured language) is part of this test's traffic.
    await henk.close()
    henk = Client("henk")
    await henk.connect()
    await henk.hello(apikey, henk_token)
    w = await henk.wait_for(WELCOME, timeout=10)
    henk.participant = json.loads(w.decode())["participant"] if w else None
    await move_to(henk, karel, (-5, 0))
    cortex_reset()
    henk.messages.clear()
    karel.messages.clear()
    # henk speaks ~0.6 s of PCM: the streaming STT path must
    # deliver a partial while he speaks, then exactly one
    # final transcript at endstream - with no POST to the
    # per-segment endpoint, and the configured language told
    # to Cortex in the stream's start message.
    for _ in range(30):
        await henk.send(PCM, pcm_payload(5000))
        await asyncio.sleep(0.01)
    partial = await karel.wait_for(CHAT, timeout=10,
                                   pred=lambda p: p[8:] == PARTIAL.encode())
    report("(f) streaming stt -> partial transcript to clone while speaking",
           partial is not None)
    await henk.send(ENDSTREAM, b"")
    final = await karel.wait_for(CHAT, timeout=10,
                                 pred=lambda p: p[8:] == TRANSCRIPT.encode())
    await asyncio.sleep(0.5)
    finals = [p for p in karel.of_type(CHAT) if p[8:] == TRANSCRIPT.encode()]
    stats = cortex_stats()
    report("(f) endstream -> exactly one final transcript, streamed (no POST)",
           final is not None and len(finals) == 1 and stats["stt"] == 0
           and stats["stream_finals"] == 1
           and stats["laststreamlanguage"] == "nl",
           f"finals={len(finals)} stt_posts={stats['stt']} "
           f"stream_finals={stats['stream_finals']} lang={stats['laststreamlanguage']}")

    # clone text -> TTS once, human in hearing set hears PCM
    cortex_reset()
    henk.messages.clear()
    await karel.send(CHAT, "Hallo Henk, hoe gaat het.".encode())
    await karel.send(ENDSTREAM, b"")
    pcm = await henk.wait_for(PCM, timeout=10)
    await asyncio.sleep(0.5)
    stats = cortex_stats()
    header_ok = False
    if pcm:
        part, _seq = struct.unpack_from("<II", pcm, 0)
        header_ok = part == karel.participant
    lasttts = stats.get("lasttts") or {}
    report("(f) clone text -> tts once (form fields pcm/16000), human hears pcm",
           pcm is not None and stats["tts"] == 1 and header_ok
           and lasttts.get("format") == "pcm"
           and lasttts.get("sample_rate") == 16000,
           f"tts_calls={stats['tts']} lasttts={lasttts}")

    # move henk far away (>20 m, unobstructed straight line west):
    # clone text must NOT trigger TTS now
    arrived = await move_to(henk, karel, (-30.0, 12.0))
    hpos = karel.states().get(henk.participant)
    far = arrived and hpos and math.hypot(hpos[0] - (-5.0), hpos[2] - 12.0) > 21.0
    report("(f) henk moved out of hearing range", bool(far), f"henk={hpos}")
    cortex_reset()
    await karel.send(CHAT, "Nog een zin zonder mens in de buurt.".encode())
    await karel.send(ENDSTREAM, b"")
    await asyncio.sleep(1.2)
    stats = cortex_stats()
    report("(f) clone text with no human in hearing set -> no tts",
           stats["tts"] == 0, f"tts_calls={stats['tts']}")

    await henk.close()
    await karel.close()

    # ---- (g) no cortexapikey: Cortex refuses, no transcript -----------
    # A second Axon without the key. Hello/resolve (Yvonta API)
    # is unaffected, but every Cortex call gets a 401 (stream
    # handshake included), so the clone hears nothing.
    before = cortex_stats()["unauthorized"]
    axon2 = spawn_axon(AXON2_PORT, cortexbase=CORTEX_URL, cortexkey=None)
    try:
        henk2 = Client("henk2", url=f"ws://127.0.0.1:{AXON2_PORT}")
        karel2 = Client("karel2", url=f"ws://127.0.0.1:{AXON2_PORT}")
        await henk2.connect()
        await karel2.connect()
        await henk2.hello(FIX["apikey"], FIX["human_userid_token"])
        await karel2.hello(FIX["apikey"], FIX["clone_userid_token"])
        w1 = await henk2.wait_for(WELCOME, timeout=10)
        await karel2.wait_for(WELCOME, timeout=10)
        await move_to(henk2, karel2, (-5, 0))
        for _ in range(30):
            await henk2.send(PCM, pcm_payload(5000))
            await asyncio.sleep(0.01)
        await henk2.send(ENDSTREAM, b"")
        heard = await karel2.wait_for(CHAT, timeout=3,
                                      pred=lambda p: TRANSCRIPT.encode() in p)
        unauth = cortex_stats()["unauthorized"] - before
        report("(g) no cortexapikey -> hello ok, cortex refuses, no transcript",
               w1 is not None and heard is None and unauth >= 1,
               f"unauthorized={unauth}")
        await henk2.close()
        await karel2.close()
    finally:
        axon2.terminate()

    # ---- (h) streaming refused -> per-segment POST fallback -----------
    # A third Axon against a mock Cortex whose streaming
    # endpoint does not exist: the final transcript must
    # still arrive, via the one-shot POST endpoint, with the
    # configured language as a form field.
    cortex_reset(CORTEX2_URL)
    axon3 = spawn_axon(AXON3_PORT, cortexbase=CORTEX2_URL, cortexkey=CORTEX_KEY)
    try:
        henk3 = Client("henk3", url=f"ws://127.0.0.1:{AXON3_PORT}")
        karel3 = Client("karel3", url=f"ws://127.0.0.1:{AXON3_PORT}")
        await henk3.connect()
        await karel3.connect()
        await henk3.hello(FIX["apikey"], FIX["human_userid_token"])
        await karel3.hello(FIX["apikey"], FIX["clone_userid_token"])
        await henk3.wait_for(WELCOME, timeout=10)
        await karel3.wait_for(WELCOME, timeout=10)
        await move_to(henk3, karel3, (-5, 0))
        for _ in range(30):
            await henk3.send(PCM, pcm_payload(5000))
            await asyncio.sleep(0.01)
        await henk3.send(ENDSTREAM, b"")
        got = await karel3.wait_for(CHAT, timeout=10,
                                    pred=lambda p: p[8:] == TRANSCRIPT.encode())
        stats = cortex_stats(CORTEX2_URL)
        report("(h) no streaming endpoint -> fallback POST delivers the final",
               got is not None and stats["stt"] == 1
               and stats["laststtlanguage"] == "nl",
               f"stt_posts={stats['stt']} lang={stats['laststtlanguage']}")
        await henk3.close()
        await karel3.close()
    finally:
        axon3.terminate()

    # ---- (i) realtime TTS pacing --------------------------------------
    # Since 2026-12-25 Axon must NOT blast a clone's whole
    # sentence to listeners in one burst: PCM is played out
    # at 50 Hz, so speaking presence is truthful in time.
    # The mock answers a "PACE<seconds>:" text with that
    # many seconds of ramp PCM whose chunk k is the constant
    # sample value 2000 + 100*k.
    def pcm_from(client, participant):
        out = []
        for (t, typ, payload) in client.timed:
            if typ != PCM or len(payload) < 10:
                continue
            part, seq = struct.unpack_from("<II", payload, 0)
            if part != participant:
                continue
            samples = struct.unpack_from(f"<{(len(payload) - 8) // 2}h", payload, 8)
            out.append((t, seq, max(samples)))
        return out

    def speaking_events(client, participant):
        out = []
        for (t, typ, payload) in client.timed:
            if typ != SPEAKING:
                continue
            try:
                msg = json.loads(payload.decode())
            except Exception:
                continue
            if msg.get("participant") == participant:
                out.append((t, bool(msg.get("speaking"))))
        return out

    def endstream_times(client, participant):
        out = []
        for (t, typ, payload) in client.timed:
            if typ != ENDSTREAM or len(payload) < 8:
                continue
            part, _seq = struct.unpack_from("<II", payload, 0)
            if part == participant:
                out.append(t)
        return out

    def chunk_index(peak, gain):
        return round(((peak / gain) - 2000) / 100)

    cortex_reset()
    henk = Client("henk")
    bep = Client("bep")
    cas = Client("cas")
    karel = Client("karel")
    for client, token in ((henk, henk_token), (bep, bep_token), (karel, karel_token)):
        await client.connect()
        await client.hello(apikey, token)
        w = await client.wait_for(WELCOME, timeout=10)
        client.participant = json.loads(w.decode())["participant"] if w else None
    # karel (clone) sits at (-5, 0); henk joins him in the
    # same room, bep stays near her spawn outdoors. move_to
    # steers at run speed on 10 Hz positions, so henk
    # overshoots and coasts to a stop - let him settle for
    # a second so his distance (and gain) is constant
    # during the utterances below.
    await move_to(henk, karel, (-5.0, 2.0))
    await asyncio.sleep(1.0)
    henk.timed.clear()
    bep.timed.clear()

    await karel.send(CHAT, "PACE2.5: een lange zin om de pacing te testen".encode())
    await karel.send(ENDSTREAM, b"")
    await asyncio.sleep(4.0)

    hp = pcm_from(henk, karel.participant)
    bp = pcm_from(bep, karel.participant)
    span = hp[-1][0] - hp[0][0] if len(hp) >= 2 else 0.0
    in_first_second = sum(1 for (t, _s, _p) in hp if t <= hp[0][0] + 1.0) if hp else 0
    seqs_ok = all(hp[i + 1][1] > hp[i][1] for i in range(len(hp) - 1))
    report("(i) tts pcm paced at realtime: 125 chunks over ~2.5 s, no burst",
           len(hp) == 125 and 2.2 <= span <= 3.4 and 35 <= in_first_second <= 70 and seqs_ok,
           f"chunks={len(hp)} span={span:.2f}s in_first_second={in_first_second}")

    spk = speaking_events(henk, karel.participant)
    ends = endstream_times(henk, karel.participant)
    on = [t for (t, s) in spk if s]
    off = [t for (t, s) in spk if not s]
    ok = bool(hp and on and off and ends
              and hp[0][0] - 0.3 <= on[0] <= hp[0][0] + 0.3
              and hp[-1][0] - 0.05 <= off[-1] <= hp[-1][0] + 1.5
              and hp[-1][0] - 0.05 <= ends[-1] <= hp[-1][0] + 1.5)
    report("(i) speaking and endstream bracket the real playback", ok,
           f"on={on[0] if on else None} first={hp[0][0] if hp else None} "
           f"last={hp[-1][0] if hp else None} off={off[-1] if off else None} "
           f"end={ends[-1] if ends else None}")

    # Expected gains come from the positions the server
    # itself broadcasts (karel never moves from (-5, 0, 0);
    # personal-space separation can shift a listener a
    # little off his spawn point, so do not assume spawns).
    def gain_to_karel(observer, participant):
        x, y, z, _speed = observer.positions[participant]
        d = math.dist((x, y, z), (-5.0, 0.0, 0.0))
        return 1.0 / (1.0 + d)

    g_henk = gain_to_karel(karel, henk.participant)
    g_bep = gain_to_karel(karel, bep.participant)
    h_idx = [chunk_index(p, g_henk) for (_t, _s, p) in hp]
    b_idx = [chunk_index(p, g_bep) for (_t, _s, p) in bp]
    ratio = hp[60][2] / bp[60][2] if len(hp) > 60 and len(bp) > 60 else None
    expected = g_henk / g_bep
    ok = bool(len(bp) == 125 and h_idx == list(range(125)) and b_idx == list(range(125))
              and abs(bp[0][0] - hp[0][0]) <= 0.3
              and abs(bp[-1][0] - hp[-1][0]) <= 0.3
              and ratio is not None and abs(ratio - expected) <= 0.25 * expected)
    report("(i) two listeners at different distances: same pacing, own gain", ok,
           f"bep_chunks={len(bp)} gain_ratio={ratio} expected={expected:.2f}")

    # cas connects and hellos 1.2 s into a 3 s sentence: he
    # must join at the playback cursor, not at the start,
    # and still hear the end of the sentence.
    henk.timed.clear()
    await karel.send(CHAT, "PACE3: nog een lange zin voor de late luisteraar".encode())
    await karel.send(ENDSTREAM, b"")
    await asyncio.sleep(1.2)
    await cas.connect()
    await cas.hello(apikey, cas_token)
    w = await cas.wait_for(WELCOME, timeout=10)
    cas.participant = json.loads(w.decode())["participant"] if w else None
    await asyncio.sleep(3.4)
    cp = pcm_from(cas, karel.participant)
    hp3 = pcm_from(henk, karel.participant)
    g_cas = gain_to_karel(karel, cas.participant)
    first_idx = chunk_index(cp[0][2], g_cas) if cp else -1
    last_idx = chunk_index(cp[-1][2], g_cas) if cp else -1
    ok = bool(len(hp3) == 150 and cp and first_idx >= 25
              and last_idx == 149 and len(cp) < 120
              and endstream_times(cas, karel.participant))
    report("(i) mid-sentence joiner starts at the cursor, hears the end", ok,
           f"cas_chunks={len(cp)} first_idx={first_idx} last_idx={last_idx} henk_chunks={len(hp3)}")
    await cas.close()

    # barge-in: henk speaks while karel's sentence is
    # playing out; the paced queue must flush at once.
    henk.timed.clear()
    await karel.send(CHAT, "PACE3: een zin die Henk halverwege onderbreekt".encode())
    await karel.send(ENDSTREAM, b"")
    start = time.time()
    while time.time() - start < 5:
        if len(pcm_from(henk, karel.participant)) >= 20:
            break
        await asyncio.sleep(0.02)
    t_barge = time.monotonic()
    for _ in range(5):
        await henk.send(PCM, pcm_payload(5000))
        await asyncio.sleep(0.01)
    await asyncio.sleep(1.2)
    hp4 = pcm_from(henk, karel.participant)
    late = [t for (t, _s, _p) in hp4 if t > t_barge + 0.5]
    offs = [t for (t, s) in speaking_events(henk, karel.participant)
            if not s and t >= t_barge - 0.1]
    report("(i) barge-in flushes the paced queue at once",
           bool(hp4) and len(hp4) < 100 and not late and bool(offs),
           f"chunks={len(hp4)} late={len(late)} speaking_off={bool(offs)}")

    await henk.close()
    await bep.close()
    await karel.close()

    # ---- (j) server physics: blocks and a y axis ----------------------
    # Since 2026-12-26 Axon compiles the map's `objects`
    # into collision boxes and runs the same physics the
    # Subworlds client predicts with: gravity, jumping via
    # the intent's jump flag, landing on block tops. The
    # fixture world carries a wall box at x=15 (z -3..3), a
    # 1.2 m crate at (20, -10), a sphere at (28, -25) and a
    # mesh cube at (24, 25), all clear of the older paths.
    # cas watches from a vantage point within the 30 m
    # nearby radius of everything below.
    henk = Client("henk")
    cas = Client("cas")
    val = Client("val")
    val_token = fixtures["val_userid_token"]
    for client, token in ((henk, henk_token), (cas, cas_token)):
        await client.connect()
        await client.hello(apikey, token)
        w = await client.wait_for(WELCOME, timeout=10)
        client.participant = json.loads(w.decode())["participant"] if w else None
    await move_to(cas, henk, (12.0, -2.0))

    # spawn settling: val's resolve spawn hangs at y=4;
    # the observer must first see her up there, then on
    # the ground at the spawn's x/z.
    await val.connect()
    await val.hello(apikey, val_token)
    w = await val.wait_for(WELCOME, timeout=10)
    val.participant = json.loads(w.decode())["participant"] if w else None
    high = -1.0
    vpos = None
    start = time.time()
    while time.time() - start < 5.0:
        st = cas.states().get(val.participant)
        if st:
            if time.time() - start < 2.0:
                high = max(high, st[1])
            vpos = st
        await asyncio.sleep(0.03)
    ok = (high > 3.0 and vpos and abs(vpos[1]) < 0.06
          and abs(vpos[0] - 30.0) < 0.7 and abs(vpos[2] - 20.0) < 0.7)
    report("(j) spawn at y=4 settles under gravity, seen by an observer", bool(ok),
           f"high={high:.2f} settled={vpos}")
    await val.close()

    # wall stop: run east through the door gap into the
    # physwall block; the body must rest at its west face
    # (x = 14.8 - 0.3 = 14.5), not pass through.
    await move_to(henk, cas, (0.0, 0.0))
    for _ in range(40):
        await henk.send(MOVEMENT, move_payload(0, 1, math.pi / 2, 2))
        await asyncio.sleep(0.15)
    await henk.send(MOVEMENT, move_payload(0, 0, 0.0, 0))
    await asyncio.sleep(0.8)
    hpos = cas.states().get(henk.participant)
    ok = hpos and 13.5 < hpos[0] < 14.65 and abs(hpos[2]) < 1.5 and abs(hpos[1]) < 0.06
    report("(j) block wall stops the runner at its face", bool(ok), f"henk={hpos}")

    # crate: slide south along the wall, approach the
    # crate's south face, then jump against it until the
    # observer sees him land on top (py = 1.2).
    await move_to(henk, cas, (14.5, -6.0))
    await move_to(henk, cas, (20.0, -8.55))
    landed = False
    start = time.time()
    while time.time() - start < 8.0:
        st = cas.states().get(henk.participant)
        if st and st[1] > 1.0:
            landed = True
            break
        if st:
            heading = math.atan2(20.0 - st[0], st[2] + 10.0)
        else:
            heading = 0.0
        await henk.send(MOVEMENT, move_payload(0, 1, heading, 2, jump=True))
        await asyncio.sleep(0.2)
    for _ in range(3):
        await henk.send(MOVEMENT, move_payload(0, 0, 0.0, 0))
        await asyncio.sleep(0.05)
    await asyncio.sleep(1.2)
    hpos = cas.states().get(henk.participant)
    ok = (landed and hpos and abs(hpos[1] - 1.2) < 0.2
          and abs(hpos[0] - 20.0) < 1.3 and abs(hpos[2] + 10.0) < 1.3)
    report("(j) jump onto the crate: observer receives the block-top height", bool(ok),
           f"henk={hpos}")

    # falling off: walk south off the crate's edge; the
    # height must return to the ground.
    await move_to(henk, cas, (20.0, -13.5), timeout=20)
    await asyncio.sleep(0.5)
    hpos = cas.states().get(henk.participant)
    ok = hpos and abs(hpos[1]) < 0.06
    report("(j) walking off the edge falls back to the ground", bool(ok), f"henk={hpos}")

    # jump apex: one flagged intent from standstill; the
    # sampled heights must peak in the physics band
    # (v^2/2g = 1.33 m, sampled coarsely).
    await henk.send(MOVEMENT, move_payload(0, 0, 0.0, 1, jump=True))
    peak = 0.0
    start = time.time()
    while time.time() - start < 1.5:
        st = cas.states().get(henk.participant)
        if st:
            peak = max(peak, st[1])
        await asyncio.sleep(0.03)
    hpos = cas.states().get(henk.participant)
    ok = 1.05 <= peak <= 1.55 and hpos and abs(hpos[1]) < 0.06
    report("(j) one jump flag -> one arc, apex in the 1.2-1.45 m band", bool(ok),
           f"peak={peak:.2f} settled={hpos}")

    # sphere: the ball blocks by its radius box; the
    # runner rests ~1.3 m from its centre.
    await move_to(henk, cas, (28.0, -25.0), timeout=12)
    await henk.send(MOVEMENT, move_payload(0, 0, 0.0, 0))
    await asyncio.sleep(0.8)
    hpos = cas.states().get(henk.participant)
    dist = math.hypot(hpos[0] - 28.0, hpos[2] + 25.0) if hpos else -1
    ok = hpos and 1.0 <= dist <= 1.75 and abs(hpos[1]) < 0.06
    report("(j) sphere blocks by its radius box", bool(ok), f"henk={hpos} dist={dist:.2f}")

    await henk.close()
    await cas.close()

    failed = [n for (n, ok) in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    return 0 if not failed else 1


def wait_port(port, timeout=10):
    import socket
    start = time.time()
    while time.time() - start < timeout:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def port_open(port):
    import socket
    s = socket.socket()
    s.settimeout(0.3)
    try:
        return s.connect_ex(("127.0.0.1", port)) == 0
    finally:
        s.close()


BINARY = None


def spawn_axon(port, cortexbase, cortexkey):
    env = dict(os.environ)
    env["AXON_PORT"] = str(port)
    env["AXON_APIBASEURL"] = "http://127.0.0.1:18080"
    env["AXON_CORTEXBASEURL"] = cortexbase
    env["AXON_STTLANGUAGE"] = "nl"
    if cortexkey:
        env["AXON_CORTEXAPIKEY"] = cortexkey
    proc = subprocess.Popen([os.path.abspath(BINARY)], env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wait_port(port)
    return proc


if __name__ == "__main__":
    BINARY = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(__file__), "..", "build", "axon")

    procs = []
    if not port_open(18080):
        procs.append(subprocess.Popen(
            [sys.executable, os.path.join(os.path.dirname(__file__), "fakeapi.py"), "18080"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        wait_port(18080)

    mock_env = dict(os.environ)
    mock_env["MOCKCORTEX_APIKEY"] = CORTEX_KEY
    cortex = subprocess.Popen(
        [sys.executable, os.path.join(os.path.dirname(__file__), "mockcortex.py"), str(CORTEX_PORT)],
        env=mock_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    procs.append(cortex)
    mock2_env = dict(mock_env)
    mock2_env["MOCKCORTEX_NOSTREAM"] = "1"
    procs.append(subprocess.Popen(
        [sys.executable, os.path.join(os.path.dirname(__file__), "mockcortex.py"), str(CORTEX2_PORT)],
        env=mock2_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))

    env = dict(os.environ)
    env["AXON_PORT"] = str(AXON_PORT)
    env["AXON_APIBASEURL"] = "http://127.0.0.1:18080"
    env["AXON_CORTEXBASEURL"] = CORTEX_URL
    env["AXON_CORTEXAPIKEY"] = CORTEX_KEY
    env["AXON_STTLANGUAGE"] = "nl"
    axon = subprocess.Popen([os.path.abspath(BINARY)], env=env,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        if not wait_port(CORTEX_PORT) or not wait_port(CORTEX2_PORT) or not wait_port(AXON_PORT):
            print("servers did not start")
            sys.exit(2)
        code = asyncio.run(main())
    finally:
        axon.terminate()
        for proc in procs:
            proc.terminate()
        try:
            out = axon.communicate(timeout=5)[0].decode(errors="replace")
            tail = "\n".join(out.splitlines()[-15:])
            print("\n--- axon log tail ---\n" + tail)
        except Exception:
            axon.kill()
    sys.exit(code)
