#pragma once

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <libwebsockets.h>

#include "config.h"
#include "commons.h"
#include "log.h"
#include "wssession.h"

#define SPEECH_MAXSPEAKERS 32
#define SPEECH_MAXCLONES 32
#define SPEECH_SAMPLERATE 16000

#define SPEECHDONE_NONE 0
#define SPEECHDONE_TEXT 1
#define SPEECHDONE_PCM 2

/* One finished speech job, handed to the main loop by
   SPEECH_POLL. text/pcm are malloc'd; the caller frees them.
   session is a pointer only - the caller must check it still
   belongs to a live session before dereferencing it. */
typedef struct
{
  int kind;
  WSSESSION *session;
  char *text;
  BOOL final;
  double seconds;
  int16_t *pcm;
  int samples;
  BOOL sentenceend;
  BOOL utteranceend;
} SPEECHDONE;

/* The shared speech layer (design 7.4, decided 2026-12-14
   option B): Axon owns and directs STT/TTS and calls Cortex
   as the shared speech service for the heavy Whisper /
   Chatterbox work. STT runs once per human speaker utterance
   (per speaker, before any mixing); TTS runs once per clone
   utterance and voice, never per listener. All HTTP runs on
   this module's worker thread; the main loop polls results,
   so conversion never blocks a reality tick. No persona lives
   here; the only credential is Cortex's own API key, from
   config, sent as the "API-Key" header Cortex requires and
   never logged.
   STT normally streams: Cortex's WebSocket endpoint
   /v1/audio/transcriptions/stream (added to Cortex
   2026-12-15) takes PCM chunks and answers with partial
   transcripts while the human is still speaking, then a
   final at the end of the utterance. If no stream can be
   opened, the fallback is Cortex's original one-request-
   per-file endpoint: the utterance is buffered whole and
   transcribed once at its endstream (per-segment
   transcript, no partials). */
typedef struct
{
  char cortexbase[512];
  char cortexapikey[512];
  char sttlanguage[16];
  BOOL enabled;
  pthread_t worker;
  pthread_t sttworker;
  BOOL workerstop;
  void *streams; /* SPEECHSTREAM[SPEECH_MAXSPEAKERS], speech.c-owned */
  struct lws_context *streamcontext; /* client context for the STT streams */
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  void *jobhead;
  void *jobtail;
  void *donehead;
  void *donetail;

  /* Per-human-speaker STT collection state. */
  struct
  {
    WSSESSION *session;
    int16_t *buffer;
    size_t samples;
    size_t cap;
    BOOL active;
    int utterance;
    /* Streaming STT: audio waiting for the STT thread to
       forward, plus the stream bookkeeping for the open
       utterance. fallbackpcm holds the ended segment while
       the stream owes us its final transcript. */
    int16_t *queue;
    size_t queuesamples;
    size_t queuecap;
    BOOL streamfailed;
    BOOL endrequested;
    int segmentsamples;
    int streamgeneration;
    int16_t *fallbackpcm;
    int fallbacksamples;
  } speakers[SPEECH_MAXSPEAKERS];

  /* Per-clone TTS state. */
  struct
  {
    WSSESSION *session;
    char pending[8192];
    int generation;
    BOOL active;
    long long ttschars;
    long long sttseconds;
    /* Voice sample for Cortex voice cloning, fetched once
       per voicesampleref by the worker and cached here. */
    char voiceref[512];
    unsigned char *voicebytes;
    size_t voicelen;
    BOOL voicetried;
  } clones[SPEECH_MAXCLONES];
} SPEECH;

SPEECH *SPEECH_CREATE(const char *cortexbase, const char *cortexapikey, const char *sttlanguage);
void SPEECH_DESTROY(SPEECH *v);
/* Human PCM arrived and conversion is needed: collect it for
   this speaker's open utterance and queue it for the
   streaming STT thread, which forwards it to Cortex while
   the human is still speaking. The same audio is buffered
   whole as the fallback for the per-segment endpoint. */
void SPEECH_PCMIN(SPEECH *v, WSSESSION *session, const int16_t *pcm, int samples);
/* The human's endstream: close the utterance and transcribe
   the final text. */
void SPEECH_ENDUTTERANCE(SPEECH *v, WSSESSION *session);
/* Clone text for TTS (the caller already decided a human was
   in the hearing set at utterance start). Text is split into
   sentences; synthesis runs sentence by sentence. Pass
   utteranceend TRUE with the clone's endstream to flush. */
void SPEECH_SAYTEXT(SPEECH *v, WSSESSION *session, const char *text, BOOL utteranceend);
/* Barge-in: stop this clone's TTS now - queued sentences and
   undistributed results are dropped. */
void SPEECH_STOPTTS(SPEECH *v, WSSESSION *session);
BOOL SPEECH_TTSACTIVE(SPEECH *v, WSSESSION *session);
/* Credit transcribed seconds to a clone's usage counters
   (STT is metered once per utterance, against one clone of
   the hearing context - the caller picks it). */
void SPEECH_CREDITSTT(SPEECH *v, WSSESSION *session, double seconds);
/* Take (and reset) a clone's accumulated usage counters. */
void SPEECH_TAKEUSAGE(SPEECH *v, WSSESSION *session, long long *sttseconds, long long *ttschars);
/* Drop every state and pending result for a session that is
   leaving. Call before the session is destroyed. */
void SPEECH_FORGET(SPEECH *v, WSSESSION *session);
/* Pop one finished job. Returns FALSE when empty. */
BOOL SPEECH_POLL(SPEECH *v, SPEECHDONE *done);
