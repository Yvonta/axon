# Axon build log

Build of the new Axon (voice-communication server + shared speech
layer) per `axon-design.md`, decided state of 2026-12-14
(`yvonta-decisions-all.md` items 1–33, 45–48). Pure C11, Dirk's
style contract (design §14). Nothing pushed anywhere; the zip is
for Dirk to put in his own repository.

## Decisions taken while building (design ambiguities)

1. **Threading.** One process; the main thread runs the
   libwebsockets service loop (10 ms service timeout) and the
   10 Hz reality tick. HTTP calls (Yvonta API resolve/map/usage,
   Cortex STT/TTS) run on worker threads inside `yvontaapi` and
   `speech`; workers post completions to mutex-protected queues
   that the main loop drains every iteration. All socket writes
   happen on the main thread. No blocking call in a tick.
2. **One reality per worldid**, created on demand. `worldid`
   0/absent (private conversation) maps to a bounds-only reality
   with the decided default rules.
3. **World rules fetch.** The built Yvonta API's `worldget`
   requires a login-session user (`sessionuserid`); Axon holds
   only an Api-Token, so it cannot fetch world rules today.
   Axon therefore runs with the decided starting values
   (30 m nearby, 20 m hearing, gain `clamp(1/(1+d),0,1)`,
   walk/run caps) and takes the map geometry from the API
   (geometry GET works with the Api-Token alone: the token's
   maintainer needs a world role, which the world owner has).
   Recorded as an API-side gap, not worked around with invented
   identity.
4. **Map fetch credential.** The geometry fetch uses the
   joining participant's own `apikey` (the design's service
   Api-Token for Axon is still an open API decision,
   datamodel §3.6). The compiled map is cached per reality by
   worldid + geometry hash from user resolve; the SHA-256 of
   the fetched geometry is verified against the resolve hash
   before compiling (canonical JSON: the API stores canonical
   geometry, and its `geometryhash` is over that canonical
   form; Axon re-canonicalises with sorted keys before hashing,
   mirroring the API).
5. **Speech usage reporting identity.** `usagereport` needs a
   reporter `userid` (login token). Axon reports its speech
   usage under the *clone participant's* userid (the clone in
   whose hearing context the conversion happened), with
   `cloneid` set by the API from the reporter row. Axon holds
   the clone's apikey+userid only for the session's duration,
   never logs them, wipes them at teardown. STT units =
   seconds of human speech transcribed; TTS units = characters
   synthesised. Reports are flushed when an utterance completes
   and at clone leave, with a fresh `requestid` per report
   (`axon-<pid>-<counter>`), so retries never double-count.
6. **PCM/chat sub-header.** Server→client PCM and chat carry a
   fixed 8-byte sub-header (`BUSPACKAGESPEAKERHEADER`:
   participant id + sequence) at the start of the payload, per
   design §10 "Addressing". Client→server PCM is raw samples
   (sender is known); client→server chat is raw UTF-8 text.
7. **Barge-in signal to Brains.** When a human in the hearing
   set starts speaking while a clone's TTS is playing, Axon
   stops that clone's TTS/distribution at once and sends the
   clone an ENDSTREAM package (turn ended) — the existing
   chat/endstream semantics of §5.3, no new packet type.
8. **Speaking state.** Animation state byte travels in the
   movement state; speaking/listening transitions additionally
   ride type 10 JSON control packages (the speaking-state
   packages Brains processes arbitrate on, §8.3).
9. **Env prefix.** New config uses the `AXON_*` prefix
   (the `PERSONASERVER_*` → `AXON_*` cleanup was still open,
   decisions item 43; a new tree has nothing to stay compatible
   with). LLM/persona variables are gone entirely.
10. **Cortex endpoints.** Config `AXON_CORTEXBASEURL`; STT is
    the Whisper-shaped `POST /v1/audio/transcriptions`
    (multipart WAV upload, JSON `text` back; partials request
    the same endpoint on the audio so far), TTS is
    `POST /api/v1/tts/stream` with JSON `{text, voice}` and a
    PCM 16000 s16le response body. Both behind the `speech`
    module's config only, per design §6/§7.4 option B.

## Environment

- libwebsockets 4.3.3, cJSON, libcurl dev packages installed
  in this VM for the build.
- The real Yvonta API (`~/workspace/yvonta-api`) was built and
  run locally against a local MariaDB 10.11 with the project
  schema, seeded with: maintainer + Api-Token, three human
  users, one clone (voiceid `karel-voice`,
  consentcloud `ownhardwareonly`), one world with a published
  map (two hard-audio rooms sharing a wall with a closed door).
  Axon integration tests run against this real API.
- Cortex is not available; speech tests use a mock Cortex
  (tests/mockcortex.py) implementing the two endpoints above
  and counting calls.

11. **Service-loop cadence.** With this libwebsockets build
    (4.3.3), `lws_service` sleeps until the next socket event
    once a client is connected and idle — the caller's timeout
    does not wake it — which stalled the completion queues
    behind client traffic (a hello's WELCOME waited for the
    client's next frame, up to its 20 s ping). Fix inside
    `websocketserver`: a self-re-arming libwebsockets
    scheduled event (sul, 50 ms) keeps the service waking on a
    steady cadence; the callback does no work itself. Measured
    afterwards: WELCOME within ~50 ms of hello.

## Bugs found by the tests (and fixed)

- `speech.c`: the Cortex HTTP helpers checked
  `response.status != 200` but never stored the status
  (`curl_easy_getinfo` was missing), so every STT/TTS response
  was discarded. The mock Cortex counted the calls while Axon
  delivered nothing — the (f) tests caught it. Fixed in both
  helpers.
- Test-side only: the (b) stop assertion ignored deceleration
  physics (4.5 m/s at 8 m/s² needs ~0.6 s), and (f) steering
  used stale post-clear positions; both fixed in the suite.

## Test results (2026-12-14, final build)

Suite: `tests/test_axon.py` (mock clients over the real
buspackage protocol) against the **real local Yvonta API**
(MariaDB 10.11, seeded fixtures) and a **mock Cortex**
(`tests/mockcortex.py`). Fixture seeding is reproducible via
`tests/seed_fixtures.py` (one fixture-only step is direct SQL:
`users.worldid` is the participant's current world in the
API's model and v1 has no RPC to set it for plain users).

Release build (`-Wall -Wextra`): **17/17 passed**, zero
warnings. The same suite against an ASan/UBSan build
(`-DAXON_ASAN=ON`): **17/17 passed**, no sanitizer reports.

- (a) hello → userresolve against the real API → WELCOME for
  a human and for the clone; presence join broadcast; nearby
  state update received. Invalid userid → ERROR package +
  close. PASS
- (b) movement intent → authoritative integration: position
  moved as commanded, reported speed never above the run cap
  (4.5 m/s), decelerates to a stop after intent ends. PASS
- (c) PCM relay: reaches a listener ~12.6 m away outdoors
  with distance gain applied (peak ≈ 730 of 10000 sent,
  gain `1/(1+d)`), carries the speaker header; does NOT
  reach a participant 2 m away across a hard room boundary
  (closed door, no leak). PASS
- (d) bye and abrupt disconnect both produce the presence
  leave broadcast and clean state. PASS
- (e) hostile input — lying payloadlen (0xFFFFF000), bad
  magic, short hello, package before hello, wrong token —
  rejected without crash; server stays responsive for a
  fresh valid hello. PASS
- (f) shared speech via mock Cortex: human PCM (1.0 s) +
  endstream → exactly one transcription delivered as type-1
  text to the clone (STT called once); clone text with a
  human in the hearing set → TTS requested exactly once and
  the human receives the PCM with the clone's speaker
  header; clone text with no human in the hearing set →
  TTS not requested. PASS

Not tested (no doubles for them here): live Cortex
(Whisper/Chatterbox) interoperability — only the mock's
contract was verified; barge-in against a real long TTS
utterance (the stop path is exercised only via the mock's
short PCM); TLS/wss operation; >2 participants speaking at
once (nearest-4 cap is implemented as "a fifth simultaneous
speaker is not relayed" and was not load-tested).

## Progress

- [x] Design + decisions read; existing Axon/Aura code read.
- [x] Local MariaDB + real Yvonta API up, seeded (fixtures in
      /tmp/apitest/fixtures.json during the build).
- [x] Base modules (commons, linkedlist, log, buspackage,
      packagering)
- [x] wssession / wssessionmanager / websocketserver
- [x] yvontaapi (resolve, map fetch, usage report)
- [x] map (geometry compile, room/collide/spawn)
- [x] reality (movement integration, nearby, hearing sets)
- [x] speech (STT/TTS via Cortex, barge-in, metering counters)
- [x] app + main, CMake, config example, README
- [x] Build clean with -Wall -Wextra (Release and ASan builds)
- [x] Tests (a)–(f) with mock clients: 17/17, see above

## 2026-12-15 — Config loading aligned with the Yvonta API

Dirk: "In the yvonta api you use a diffrent way to load the
config. I want that Axon uses the same way." Only the config
mechanism changed; no behaviour change.

- New `src/config.h` / `src/config.c`: a CONFIG module in the
  API module's shape (one CONFIG struct, CONFIG_CREATE /
  CONFIG_DESTROY, lowercase static helpers). Load order is
  the API's: built-in defaults, then a key=value config file
  (# comments, whitespace trimmed), then environment override
  with AXON_<KEY> names. Keys: port, apibaseurl,
  cortexbaseurl, subtitles, certpath, keypath.
- Defaults unchanged from the env-only code: port 8079,
  apibaseurl https://yvonta.net, cortexbaseurl empty
  (text-only), subtitles 0, no cert/key (plain ws + dev
  warning). The old example file's cortex default of
  http://127.0.0.1:8000 was documentation only; the code's
  empty default wins, as before.
- `main.c`: same --config handling shape as the API's main
  (--config <path>, else AXON_CONFIG, else ./axon.conf);
  all settings read from CONFIG and passed on; the port
  range check and the subtitles==1 rule kept, so semantics
  are identical. CONFIG stays alive until app and server
  are destroyed.
- `websocketserver.c`: WEBSOCKETSERVER_CREATE takes
  certpath/keypath as parameters instead of reading
  AXON_CERTPATH/AXON_KEYPATH itself; log lines name the
  config keys now. `speech.c`: its no-Cortex log line names
  the cortexbaseurl key instead of the env var.
- The scattered getenv reads for these settings are gone
  (commons' generic COMMONS_GETENVIROMENTOR stays, now
  unused by config paths). `axon.conf.example` rewritten in
  the API's example format (key=value, precedence explained;
  certpath/keypath lines commented out so a verbatim copy
  cannot point TLS at placeholder files). README updated.
  config.c added to CMakeLists.txt.

Verification:
- Release and ASan builds: -Wall -Wextra, zero warnings.
- Existing suite re-run against the rebuilt server (real
  local Yvonta API on 18080 + mock Cortex; the harness still
  drives Axon through env vars, which now flow through
  CONFIG's env override): 17/17 passed, on both the Release
  and the ASan binary.
- Config checks: (a) --config file with port=18081 and
  apibaseurl=http://127.0.0.1:18080 -> listened on 18081,
  mock-client hello resolved (WELCOME participant=1
  world=1); (b) same file + AXON_PORT=18082 -> listened on
  18082, file port silent (env wins); (c) no file, no env
  -> default port 8079 with the plain-ws dev warning.
- Test environment note: MariaDB and the fixture rows were
  recreated from scratch (schema + seed_fixtures.py); the
  seed script's APIKEY constant was refreshed from the new
  --create-apitoken output, as that script's header intends.
