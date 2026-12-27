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

## 2026-12-15 (evening) - Cortex connection fixed: API key, real TTS shape, streaming STT

Dirk, testing on a bigger GPU machine, reported that Axon did not
connect properly with Cortex, that there was nowhere in Axon's
config to enter a Cortex token, and that speech-to-text went
wrong (he suspected Cortex STT could not stream). He also asked
why his STT quality was poor (words missed entirely) and whether
the language could be pinned. The Cortex repo
(github.com/Yvonta/cortex) was cloned read-only and read; the
diagnosis, all confirmed in Cortex's code:

1. **Auth.** Cortex requires the header `API-Key: <key>` on
   every endpoint (global FastAPI dependency in cortex.py;
   the key is Cortex's `API_KEY` environment variable, 401
   without it). Axon sent no key anywhere and had no config
   key for one - every live Cortex call was refused. Dirk's
   first suspicion was correct.
2. **STT was not streaming.** Cortex only had
   `POST /v1/audio/transcriptions` (one uploaded file per
   request, JSON `{text}` back). Axon faked partials by
   re-posting the whole buffer every 1.5 s. Dirk's second
   suspicion was correct too.
3. **TTS shape was wrong.** Axon posted JSON
   `{text, voice}`; Cortex's `/api/v1/tts/stream` takes form
   fields and defaults to mp3. It needs `format=pcm` +
   `sample_rate=16000` to return the raw PCM Axon works in,
   and voice cloning takes the sample as a `voice_file`
   upload, not a voice-id string.
4. **STT quality.** Cortex hardcoded openai-whisper's
   `base` model, left the language to per-request
   auto-detection and decoded with the defaults (greedy) -
   a weak model for Dutch plus a weak setup; missed words
   are the expected outcome. Fixed on the Cortex side (see
   the Cortex tree delivered alongside): model configurable
   via `WHISPER_MODEL` with default `large-v3`, finals
   decoded with beam_size 5, an energy silence gate so
   silence is never transcribed (openai-whisper has no VAD
   filter; hallucinated text on silence is the known
   failure), and a new streaming endpoint that transcribes
   a growing utterance buffer instead of tiny chunks.

Changes in Axon:

- New config keys, loaded the shared way (defaults ->
  axon.conf -> AXON_ env): `cortexapikey` (sent as the
  `API-Key` header on every Cortex call, HTTP and the
  WebSocket handshake; never logged; empty = no header) and
  `sttlanguage` (empty = Whisper auto-detect; sent in the
  stream's start message and as the segment request's
  `language` form field). Per-user language (from
  userresolve or the hello) is the natural follow-up and is
  deliberately NOT built here - it needs a design decision.
- STT now streams for real: one persistent WebSocket per
  human speaker to Cortex's new
  `/v1/audio/transcriptions/stream`, run by the STT thread;
  partials are delivered as non-final text while the human
  is still speaking, the final transcript (metered on the
  segment length) at endstream. The client side is
  libwebsockets, NOT libcurl: the libcurl in common distro
  builds exports curl_ws_* but has no ws:// protocol
  compiled in (verified on Ubuntu's 8.5.0). Two lws details
  worth remembering: the connect-info userdata arrives as
  the callback's `user` argument (lws_get_opaque_user_data
  stays NULL for client connections), and lws_service with
  timeout 0 waits for the next lws-scheduled event (up to
  ~30 s) - the STT thread therefore services with a bounded
  10 ms and PCMIN/ENDUTTERANCE wake it with
  lws_cancel_service. The stream context also sets
  http_proxy_address="" so an http_proxy environment
  variable can never hijack the Cortex connection.
- Fallback kept and automatic: if the stream cannot be
  opened or dies (or its final does not arrive within
  15 s), the speaker's parked segment goes out through the
  original per-segment POST endpoint (WAV upload) and later
  utterances use that path until a fresh utterance retries
  the stream.
- TTS rewritten to the real contract: multipart form
  (text, format=pcm, sample_rate=16000), the clone's voice
  sample fetched once per voicesampleref (URL or file path,
  cached per clone) and uploaded as voice_file; without a
  usable sample Cortex's default voice speaks. The PCM
  answer is used as-is (a WAV body is still unwrapped
  defensively).
- tests/mockcortex.py now enforces the real contract
  (FastAPI: API-Key required and counted, STT only as a WAV
  upload, TTS only as form fields with format=pcm and
  sample_rate=16000 - JSON gets a 422 - plus the WebSocket
  streaming endpoint, removable via MOCKCORTEX_NOSTREAM=1).
  tests/fakeapi.py is a small stand-in Yvonta API
  (userresolve + map geometry, same shapes as the real one)
  used only when no real API is listening on 18080.

Verification:
- Release and ASan builds: -Wall -Wextra, zero warnings.
- Suite: 20/20 on both builds - the original checks
  (hello/resolve, presence, movement caps, room isolation,
  bye/disconnect, hostile frames) plus the speech checks:
  partial transcript while speaking, exactly one streamed
  final with no segment POST, stream start carries the
  configured language (nl), TTS once with form fields
  pcm/16000, no TTS without a human in the hearing set,
  (g) an Axon without cortexapikey gets hello but no
  transcript (Cortex refuses, unauthorized counted), and
  (h) with the streaming endpoint absent the fallback POST
  still delivers the final, language field included.
- Environment note: this run used tests/fakeapi.py as the
  API - MariaDB and the C API's runtime libraries were not
  available on this VM at the time. The resolve/geometry
  contract Axon consumes did not change in this round; the
  original 17/17 against the real API stands above. Live
  Cortex on Dirk's GPU machine (real Whisper/Chatterbox)
  is not testable from here.

## 2026-12-25 - Realtime TTS pacing

Named by Dirk: a clone's whole TTS sentence used to be
distributed to listeners in one burst the moment Cortex
returned it. The Subworlds client had to grow a 30-second
playback ring to survive that (its step 2.1/2.2), and the
speaking flag was true at instants when no audio was
actually playing anymore. Axon now delivers clone PCM at
playback speed, like a real audio stream.

Implementation (all in app.c/app.h; the wire format, the
speech module and the human relay path are untouched):

- `APP_ONTTS` no longer distributes. It enqueues the
  synthesised sentence into a per-clone playback queue
  (`APP.playback[]` in the APP struct, one slot per clone;
  segments are the file-local `APPPLAYSEGMENT`: raw PCM,
  sample count, play cursor, utterance-end flag) and takes
  ownership of the PCM buffer.
- `APP_PACEPLAYBACK` runs from `APP_TICK` on every main-
  loop pass - after the API and speech completion polls,
  before the 10 Hz reality gate - so the loop's existing
  ~10 ms wake cadence drives a 50 Hz play-out without a
  new thread or a busy-wait. Per due 20 ms slice it sends
  the next 320 samples to every current hearer (humans
  only, as before) with that listener's gain at that
  moment, under the existing speaker header and the
  existing per-speaker sequence. An idle or gapped queue
  restarts its cadence at "now": a slow synthesis stays a
  pause in the audio, never a catch-up burst.
- Speaking/endstream semantics moved to the playback:
  speaking turns on at the first chunk out and off when
  the last chunk has been delivered; the per-speaker
  endstream relay and the usage flush happen in
  `APP_FINISHPLAYBACK` at the same moment. A clone's
  endstream (text side) now only *registers* the close
  (`endstreams`/`endstreamat`); the pace step pairs it
  with the drain of the final sentence (`finaldrained`)
  in whichever order they arrive. Two bounded fallbacks
  close an utterance whose final sentence never arrives
  (synthesis failure): 2 s after the last chunk, or 2 s
  after the endstream if nothing was ever synthesised.
- Barge-in: the trigger is now `SPEECH_TTSACTIVE ||
  APP_PLAYBACKACTIVE` - TTSACTIVE drops once the
  utterance text is flushed, which is exactly when most
  playback happens - and the stop also drops the paced
  queue in the same instant (`APP_DROPPLAYBACK`), with
  the speaker endstream to the hearers so their streams
  close. Leaving does the same. Known window, unchanged
  from before: a barge-in that lands after the text
  closed but before the first sentence returns from
  Cortex has nothing queued to flush; that sentence is
  paced out when it arrives (before this change it
  arrived as one whole burst instead).
- Metering deliberately unchanged: TTS is counted in
  `SPEECH_QUEUESENTENCE` as characters submitted for
  synthesis and reported at utterance close. A sentence
  barged in on halfway was counted in full before (the
  burst had already gone out) and is counted in full
  now; pacing changes delivery timing, not accounting.
- With TTS enabled, `APP_CHATFROMCLONE` no longer raises
  speaking at utterance start (the pace step does, at
  the first chunk); without TTS it still brackets the
  text stream as before.

Tests: suite section (i), same style as the rest. The
mock Cortex answers a `PACE<seconds>:` text with that
many seconds of ramp PCM whose 20 ms chunk k is the
constant sample value 2000 + 100*k, so a receiver can
identify exactly which slice each package holds; the
client harness gained a timestamped package log. Checks:
(i) 125 chunks for a 2.5 s sentence, span 2.50 s, ~48
chunks in the first second, sequences increasing;
speaking-on within a millisecond of the first chunk and
speaking-off + endstream at the last chunk; two
listeners at different distances receive the identical
chunk sequence with their own gains (ratio 5.87 measured
vs 5.87 expected from the server-broadcast positions -
move_to overshoot and personal-space separation make
spawn positions unreliable, so the test measures);
a listener who hellos 1.2 s into a 3 s sentence starts
at chunk 59, hears chunk 149 and the endstream; a
barge-in after 20 chunks stops the stream (21 chunks
total, none after the barge, speaking-off received).

Verification:
- Release and ASan/UBSan builds: -Wall -Wextra, zero
  warnings.
- Suite: 25/25 on both builds (20 pre-existing + 5 new
  pacing checks).
- Environment note: as in the previous entry, the suite
  ran against tests/fakeapi.py and the mock Cortex on
  this VM. What only Dirk's live stack can prove: real
  Chatterbox sentence lengths arriving whole at a client
  with a small playback buffer, speaking presence
  feeling truthful in a live conversation, and the
  barge-in feel against real synthesis latency.

## 2026-12-26 - Dirk's static-libcurl link fix adopted
The CMakeLists.txt in Yvonta/axon carries Dirk's own
fix for the static-libcurl link failure (extra finds
for ssl, crypto, argon2 and nghttp2, plus nghttp2/ssl/
crypto and z on the link line; his commits "Update
CMakeLists.txt" + "z"). That version is adopted here
verbatim, replacing a pkg-config-pattern edit made the
same day before his repo was checked - his fixes must
not be overwritten by delivered trees again. Also
adopted from his repo: .gitignore and build.sh.
  One adaptation was needed: his NGHTTP2_LIB find has no
  REQUIRED, so on a machine without the nghttp2 dev
  library the variable stays NOTFOUND and putting it on
  the link line is a hard CMake error (hit on the build
  VM). It is now linked only when found; on Dirk's
  machine, where it is found, the link line is unchanged.

## 2026-12-26 - Server-side physics: Axon learns the blocks and a y axis
Commissioned by Dirk the same evening the Subworlds
client got its local physics (step 8). Until now the
broadcast position was flat: REALITY_TICK integrated
intent in 2D against the geometry half and py never
changed after spawn, so other participants saw you at
spawn height, unblocked by blocks, while your own
client stood on the roof.

Built:
- map.c/map.h: MAP_LOADJSON now also compiles the
  document's `objects` array into MAPBLOCK AABBs (box
  exact; sphere by radius box; mesh by the true vertex
  bbox), with acceptance rules mirroring the client's
  worldmap.c - same mesh caps (8192 vertices / 24576
  indices), same skip-on-bad-entry log line, cap 4096
  blocks. A non-array `objects` logs once and loads
  without blocks (the one deliberate deviation from
  the client, which fails the whole document: Axon's
  geometry is authoritative and has no fallback map).
  New MAP.groundy: the lowest `floors` y, else the
  bounds minimum y. MAP_GEOMETRYHASH is untouched -
  it canonicalises the document as given, objects
  included, exactly as before. No API change: the
  geometry endpoint already returned the whole
  document, objects included.
- physics.c/physics.h (new): a port of the client's
  physics module with identical logic and constants
  (half extent 0.3, height 1.8, gravity 24, jump
  velocity 8 -> apex 1.33 m, step-up 0.5, fall cap
  40, substep 0.1 m). The headers of both copies say
  the numbers must stay in sync.
- reality.c: per tick the map blocks are converted
  once into a PHYSICSBOX scratch array; per participant
  the intent integration is unchanged, MAP_COLLIDE (or
  the bounds clamp) corrects the wished displacement
  first as before, and PHYSICS_STEP resolves the rest
  against the blocks and runs y - gravity, landing on
  floors and block tops, step-up, push-out. Spawn sets
  vy = 0 / onground = FALSE: py starts at the spawn's
  y and settles. Room derivation reads the settled py.
  REALITY_DISTANCE: no code change - it was already
  3D (dy included); the decision is to KEEP it 3D, now
  that py moves, so hearing/nearby hear height too.
  Documented at the function.
- The jump flag: BUSPACKAGEINPUTFLAG_JUMP (0x01) in
  BUSPACKAGEMOVEINPUT.reserved[0] - validation never
  inspected reserved, so the byte is free. app.c's
  MOVEMENT handler latches it onto the session
  (set-only, inside the canmove gate); REALITY_TICK
  consumes and clears it. Old clients send 0 and never
  jump; old servers ignore the byte. The Subworlds
  client latches its Space press and sets the flag in
  the next intent (WEBSOCKETCLIENT_SENDMOVEMENT gained
  a jump parameter). Brains needed no change:
  BRAIN_SENDINTENT memsets the intent (reserved stays
  0, clones never jump) and clone movement flows
  through the same handler and tick.
- Scripted movers stay client-side, documented in
  physics.h and the README: Axon collides at static
  map positions; the door's script offset is the one
  remaining divergence, until server-side scripts.

Tests: the fixture geometry (identical in fakeapi.py
and seed_fixtures.py) gained four objects placed clear
of every older path (wall box at x=15, crate 1.2 m at
(20,-10), sphere at (28,-25), mesh cube at (24,25))
and a fifth participant, Val, whose resolve spawn
hangs at (30, 4, 20) (a keyed clone spawn in the real
seed). New suite section (j), six checks: spawn
settling seen by an observer (saw y=3.76, settled
exactly (30, 0, 20)); wall stop at x=14.50 (the face
14.8 minus half extent 0.3, exact); jump onto the
crate with the observer receiving py=1.20 standing;
falling off the edge back to 0; one jump flag -> one
arc, sampled apex 1.15 inside the 1.05-1.55 band
around the true 1.33; sphere stop at distance 1.30
(radius 1 + half extent, exact). Suite: 31/31 on
Release AND on ASan/UBSan, zero warnings both builds
(25 pre-existing, pacing included, + 6 new). The
Subworlds suite stays green after the intent change
(311 baseline checks + 4 new jump-flag payload checks
= 315).

Environment note: this VM had lost its libwebsockets/
libcurl dev packages and the Python test deps since
the tree was last built here; they were reinstalled
from the local apt cache / a venv to run the suite -
an environment repair, not a tree change. What only
Dirk's machines can prove: two clients watching each
other stand on blocks and jump, clones walking under
the new physics in a live world, and the server jump
arc's feel against the client's own.
