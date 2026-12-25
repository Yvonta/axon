# Axon

Axon is Yvonta's realtime **voice-communication server** — and nothing
more. It holds no AI of its own: no LLM, no persona, no memories.
Participants (human clients such as Aura, and clone brains from the
Brains project) connect over WebSocket, and Axon provides presence,
authoritative movement, rooms with hard audio boundaries, spatial
voice relay, and shared speech conversion directed once per hearing
set.

- **Identity and records** live in the **Yvonta API**. At hello, Axon
  forwards the client's `apikey` + `userid` to the API's `userresolve`
  and receives a connection-scoped session context: id/type/name,
  world, spawn, speak/move permissions — and for clones a voice id and
  cloud-speech consent. Persona, memories and balance never reach Axon.
- **Speech conversion** is executed by **Cortex** (Whisper STT /
  Chatterbox TTS), called by Axon as the shared speech service. Each
  human speaker is transcribed once; clone text is synthesised once per
  utterance and voice, only when a human is in the hearing set at
  utterance start. Grok/ElevenLabs are not part of Axon.
- **Cortex contract** (verified against the Cortex repo 2026-12-15):
  every Cortex call carries the header `API-Key: <cortexapikey>`
  (Cortex's `API_KEY` env var; no header when no key is configured).
  STT streams over a WebSocket (`/v1/audio/transcriptions/stream`,
  PCM chunks in, partial/final transcripts out); if the stream cannot
  be opened, Axon falls back to Cortex's per-segment file endpoint
  (`POST /v1/audio/transcriptions`, WAV upload). TTS is
  `POST /api/v1/tts/stream` with form fields (`text`, `format=pcm`,
  `sample_rate=16000`, the clone's voice sample as `voice_file` when
  available) and returns raw PCM 16000 mono. The STT language is the
  `sttlanguage` config key (empty = Whisper auto-detect), sent in the
  stream's start message and as the segment request's `language`
  field.
- **Metering**: Axon reports its STT/TTS usage to the Yvonta API via
  `usagereport` (idempotent on `requestid`). Only actually delivered
  speech is counted.

Built per the Axon design document and the decisions of 2026-12-14
(including the shared-speech amendment). See `BUILDLOG.md` for the
build/test record and the design ambiguities resolved during the
build.

## Build

Dependencies (Debian/Ubuntu packages): `libwebsockets-dev`,
`libcurl4-openssl-dev`, `libcjson-dev`, a C11 compiler, CMake ≥ 3.16.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The build uses `-Wall -Wextra`; zero warnings is the bar.
For a sanitizer build: add `-DAXON_ASAN=ON`.

## Run

Configuration works the same way as the Yvonta API's: built-in
defaults first, then a `key=value` config file, then
`AXON_<KEY>` environment variables on top — see
`axon.conf.example`. Minimum:

```sh
./build/axon --config axon.conf
```

(Without `--config`, `AXON_CONFIG` and then a plain `axon.conf`
in the working directory are tried; a missing file just means
defaults plus environment.)

Axon listens on port **8079** (key `port`). Without
`certpath`/`keypath` it serves plain `ws://` and logs a
development warning; use TLS in production (built-in or via a reverse
proxy). Without `cortexbaseurl`, speech conversion is disabled
and everything degrades to text. Set `cortexapikey` to the same
value as Cortex's `API_KEY` environment variable when Cortex has
one configured; set `sttlanguage` (e.g. `nl`) to pin the STT
language, or leave it empty for Whisper's auto-detection.

## Protocol

One binary WebSocket message = one **buspackage** frame (4112 bytes,
shared byte-for-byte with Aura/EgoLink/Brains):

| Offset | Field      | Type  |
|-------:|------------|-------|
| 0      | fixed      | u32, `0xDEADBEEF` |
| 4      | version    | u16, `1` |
| 6      | type       | u16   |
| 8      | serial     | u32   |
| 12     | payloadlen | u32, ≤ 4096 |
| 16     | payload    | bytes |

Types: `1` chat/text, `2` PCM (16000 Hz mono s16), `3` endstream,
`4` movement, `5` hello, `6` bye, `7` welcome (JSON), `8` error (JSON),
`9` presence (JSON), `10` speaking (JSON), `11` state, `12` ping,
`13` pong, `14` recording.

- **Hello (5)** must be the first package: payload exactly 256 bytes,
  `apikey[128]` + `userid[128]` (NUL-padded). Axon resolves it against
  the Yvonta API; invalid or revoked userids are refused with an error
  package and a close. Repeated failed logins are rate-limited.
- **Movement (4)**: clients send *intent* only
  (`BUSPACKAGEMOVEINPUT`: strafe/forward −1..1, desired heading,
  requested state). Axon integrates authoritatively at 10 Hz with
  speed/acceleration caps, map collision and room derivation, and
  sends nearby updates (type 4, `BUSPACKAGEMOVESTATE` entries,
  nearest-first, 30 m radius) when they change.
- **Voice**: PCM is relayed per speaker (never mixed), with a fixed
  8-byte speaker header (`participant`, `sequence`) and per-recipient
  distance gain `clamp(1/(1+d), 0, 1)`. Hearing set: same room (or both
  outdoors / door-connected) **and** within 20 m; rooms are hard audio
  boundaries. At most 4 simultaneous speakers are relayed to one
  listener. A human speaking within a clone's hearing set barges in:
  that clone's TTS stops immediately and the clone receives an
  endstream.
- **Bye (6)** (empty payload): flush usage, leave, close. A disconnect
  without bye is equivalent.

### Realtime TTS pacing (2026-12-25)

A clone's synthesised sentence used to be distributed to listeners in
one burst the moment Cortex returned it: a five-second sentence
arrived in a single instant, clients needed seconds of playback
buffer to smooth it out (the Subworlds client went to a 30-second
ring), and "speaking" presence was a lie in time — the audio was
already over at the client before the speaking flag cleared.

Now synthesised PCM waits in a per-clone playback queue in `app.c`
(`APP_ENQUEUEPCM` / `APP_PACEPLAYBACK`) and is played out at
realtime: `APP_TICK` runs the pace step on every main-loop pass —
after the speech-completion poll, before the 10 Hz reality gate —
and each due 20 ms slice (320 samples) goes to every current hearer
with *that* listener's gain at that moment, under the existing
8-byte speaker header and per-speaker sequence. Consequences:

- **Speaking brackets the real playback.** The speaking flag turns
  on when the first chunk goes out and off when the last chunk has
  been delivered, followed by the per-speaker endstream relay —
  exactly the moment the old code sent them at synthesis time.
  Clones (and clients) can now tell who is *actually* talking.
- **Joiners start at the cursor.** A listener who comes into
  hearing range mid-sentence hears it from the current playback
  position, not from the start; a listener who leaves stops
  receiving. Positions and rooms are re-evaluated per chunk, so
  walking toward a speaking clone makes him louder mid-sentence.
- **Barge-in flushes the queue.** The stop that already existed
  (human speech in a clone's hearing set) now also drops the
  paced queue in the same instant — no tail drips out afterwards,
  and the hearers get the speaker endstream so their per-speaker
  stream closes cleanly.
- **Metering is unchanged.** `usagereport` still counts TTS by
  the characters submitted for synthesis (`SPEECH_QUEUESENTENCE`),
  reported when the utterance closes. Pacing changes *when*
  audio is delivered, never *what* is counted: a sentence that
  is barged in on halfway was already counted in full before
  this change (the old burst had also already "delivered" it),
  and it still is.
- **The wire format is unchanged** — same framing, header and
  subprotocol; existing clients work as before, just fed at
  realtime. Once this is live-proven, clients can shrink their
  per-speaker playback buffers back to a small jitter buffer;
  the client change itself is a separate step, not part of this
  one.

One honest corner: barge-in can only stop audio that has reached
Axon. If a human barges in after the clone's text stream closed
but before the first synthesised sentence has come back from
Cortex, there is nothing queued yet to flush; the sentence is
then paced out when it arrives. That window existed before this
change too (the burst simply arrived whole) and is unchanged.

All client input is validated server-side (frame magic/version,
per-type payload rules, finite movement floats); violations are
counted and repeat offenders are disconnected. Credentials are never
logged.

## Layout

| Module | Role |
|---|---|
| `buspackage` | wire format + validation |
| `websocketserver`, `wssession`, `wssessionmanager`, `packagering` | WebSocket transport, per-session send rings with drop policy |
| `yvontaapi` | gateway client to the Yvonta API (resolve, map fetch, usage reports) on a worker thread |
| `map` | world map geometry: compile, rooms/walls/doors/zones, collision, canonical SHA-256 |
| `reality` | one live world: authoritative movement, nearby and hearing sets |
| `speech` | shared STT/TTS direction via Cortex on a worker thread |
| `app` | protocol dispatch and orchestration |
| `config` | runtime configuration: defaults, `key=value` file, `AXON_*` environment override (same way as the Yvonta API) |
| `main` | process entry, log |

## Tests

`tests/` contains a Python mock Cortex that enforces the real Cortex
contract (API-Key auth, WAV-only STT, form-field TTS, the streaming
WebSocket endpoint) and a mock-client test suite (two-client
hello/presence, movement caps, PCM room isolation, bye and abrupt
disconnect, hostile payloads, the streaming speech path, the no-key
refusal, the per-segment fallback and the realtime TTS pacing:
section (i) has the mock Cortex answer a `PACE<seconds>:` text with
that many seconds of ramp PCM whose 20 ms chunks carry their own
index, and asserts realtime chunk spacing, speaking/endstream
bracketing, per-listener gains, mid-sentence joins and the
barge-in flush). The suite talks to a Yvonta
API on 127.0.0.1:18080 — the real C API when it is already running
there, otherwise `tests/fakeapi.py`, a stand-in with the same
resolve/geometry shapes (the full stack needs MariaDB; the original
17/17 was earned against the real API, see BUILDLOG.md). Run it with
a Python that has `websockets`, `fastapi` and `uvicorn` installed:

```sh
python3 tests/test_axon.py build/axon
```
