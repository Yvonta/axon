#!/usr/bin/env python3
"""Mock Cortex for Axon tests - enforces the REAL Cortex contract.

Mirrors ~/workspace/cortex/cortex.py as of 2026-12-15:
  - Every speech endpoint requires the header
    "API-Key: <key>"; the expected key comes from the
    MOCKCORTEX_APIKEY environment variable. Missing/wrong
    key -> 401 (WebSocket: close 1008), counted in stats.
  - POST /v1/audio/transcriptions: multipart with a "file"
    upload that must be a WAV (name + RIFF header), optional
    "language" form field. Answers the real JSON shape
    {filename, detected_language, text, segments}.
  - POST /api/v1/tts/stream: multipart FORM fields (a JSON
    body is a 422, like FastAPI), requires format=pcm and
    sample_rate=16000 to answer; returns raw s16le PCM.
  - WS /v1/audio/transcriptions/stream: PCM chunks in,
    {"type":"partial"} after the first audible chunk,
    {"type":"final","language":...} on {"event":"end"}.
    MOCKCORTEX_NOSTREAM=1 removes the route (Axon must fall
    back to the POST endpoint).
  - Test tooling: a TTS text starting with "PACE<seconds>:"
    answers that many seconds of ramp PCM (chunk k of
    320 samples is the constant 2000 + 100*k) instead of
    the default 0.5 s sine, for the pacing tests.

GET /stats and POST /reset are test tooling (no auth).
Run with a Python that has fastapi + uvicorn + websockets:

    python3 tests/mockcortex.py [port]     (default 18099)
"""
import json
import math
import os
import re
import struct
import sys

from fastapi import (Depends, FastAPI, File, Form, HTTPException, Request,
                     Security, UploadFile, WebSocket)
from fastapi.responses import Response
from fastapi.security import APIKeyHeader

TRANSCRIPT = "Hallo wereld, dit is een test."
PARTIAL = "Hallo wereld"
EXPECTED_KEY = os.environ.get("MOCKCORTEX_APIKEY", "")
NOSTREAM = os.environ.get("MOCKCORTEX_NOSTREAM", "") == "1"

stats = {"stt": 0, "tts": 0, "unauthorized": 0,
         "stream_partials": 0, "stream_finals": 0,
         "lasttts": None, "laststtlanguage": None,
         "laststreamlanguage": None}

app = FastAPI()
key_header = APIKeyHeader(name="API-Key", auto_error=False)


async def require_key(key: str = Security(key_header)):
    if not EXPECTED_KEY or key != EXPECTED_KEY:
        stats["unauthorized"] += 1
        raise HTTPException(status_code=401, detail="Invalid or missing API Key")
    return key


def make_pcm(seconds=0.5, freq=440.0, amplitude=8000):
    n = int(16000 * seconds)
    out = bytearray()
    for i in range(n):
        v = int(amplitude * math.sin(2 * math.pi * freq * i / 16000))
        out += struct.pack("<h", v)
    return bytes(out)


PACE_RE = re.compile(r"^PACE([0-9]+(?:\.[0-9]+)?):")


def make_ramp_pcm(seconds):
    """PCM for the pacing tests: every 20 ms chunk is a
    constant sample value carrying its own chunk index
    (2000 + 100*k), so a receiver can tell exactly which
    slice of the sentence a package holds - proving
    realtime delivery and mid-sentence joins."""
    n = int(16000 * seconds)
    out = bytearray()
    for i in range(n):
        v = 2000 + 100 * (i // 320)
        if v > 30000:
            v = 30000
        out += struct.pack("<h", v)
    return bytes(out)


@app.get("/stats")
def get_stats():
    return stats


@app.post("/reset")
def post_reset():
    for key in ("stt", "tts", "unauthorized", "stream_partials", "stream_finals"):
        stats[key] = 0
    stats["lasttts"] = None
    stats["laststtlanguage"] = None
    stats["laststreamlanguage"] = None
    return {"ok": True}


@app.post("/v1/audio/transcriptions", dependencies=[Depends(require_key)])
async def transcribe(file: UploadFile = File(...),
                     language: str = Form(None)):
    content = await file.read()
    if not (file.filename or "").endswith(".wav") or not content.startswith(b"RIFF"):
        raise HTTPException(status_code=422, detail="file must be a WAV upload")
    stats["stt"] += 1
    stats["laststtlanguage"] = language
    return {"filename": file.filename,
            "detected_language": language or "en",
            "text": TRANSCRIPT, "segments": []}


@app.post("/api/v1/tts/stream", dependencies=[Depends(require_key)])
async def tts(text: str = Form(...), format: str = Form("mp3"),
              sample_rate: int = Form(None), language_id: str = Form("en"),
              voice_file: UploadFile = File(None)):
    if format != "pcm" or sample_rate != 16000:
        raise HTTPException(
            status_code=422,
            detail="mock answers only format=pcm with sample_rate=16000")
    stats["tts"] += 1
    stats["lasttts"] = {"text": text, "format": format,
                        "sample_rate": sample_rate,
                        "language_id": language_id,
                        "voice": bool(voice_file and voice_file.filename)}
    pace = PACE_RE.match(text or "")
    if pace:
        return Response(make_ramp_pcm(float(pace.group(1))),
                        media_type="audio/L16; rate=16000; channels=1")
    return Response(make_pcm(), media_type="audio/L16; rate=16000; channels=1")


if not NOSTREAM:
    @app.websocket("/v1/audio/transcriptions/stream")
    async def stream(websocket: WebSocket):
        if not EXPECTED_KEY or websocket.headers.get("api-key") != EXPECTED_KEY:
            stats["unauthorized"] += 1
            await websocket.close(code=1008)
            return
        await websocket.accept()
        language = None
        heard = 0
        partial_sent = False
        try:
            while True:
                message = await websocket.receive()
                if message["type"] == "websocket.disconnect":
                    break
                if message.get("bytes"):
                    heard += len(message["bytes"])
                    if not partial_sent and heard >= 9600:  # ~0.3 s
                        partial_sent = True
                        stats["stream_partials"] += 1
                        await websocket.send_text(json.dumps(
                            {"type": "partial", "text": PARTIAL}))
                elif message.get("text"):
                    control = json.loads(message["text"])
                    if control.get("event") == "start":
                        language = control.get("language")
                        stats["laststreamlanguage"] = language
                    elif control.get("event") == "end":
                        stats["stream_finals"] += 1
                        await websocket.send_text(json.dumps(
                            {"type": "final", "text": TRANSCRIPT,
                             "language": language or "en"}))
                        heard = 0
                        partial_sent = False
        except Exception:
            pass


if __name__ == "__main__":
    import uvicorn
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18099
    uvicorn.run(app, host="127.0.0.1", port=port, log_level="info")
