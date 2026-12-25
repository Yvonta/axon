#pragma once

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <libwebsockets.h>

#include "config.h"
#include "commons.h"
#include "log.h"
#include "buspackage.h"
#include "websocketserver.h"
#include "yvontaapi.h"
#include "speech.h"
#include "reality.h"

#define APP_MAXREALITIES 16
#define APP_MAXPLAYBACK SPEECH_MAXCLONES
/* Realtime TTS pacing: one chunk of 320 samples (20 ms at
   16000 Hz) per 20 ms of wall clock, per speaking clone. */
#define APP_PACETICKSECONDS 0.02
#define APP_PACECHUNKSAMPLES 320

/* The Axon application: protocol dispatch, hello/resolve
   orchestration, presence, the PCM relay with spatial gain,
   the shared-speech direction (STT/TTS once per hearing set)
   and usage reporting. Axon holds no AI of its own (design
   sections 4, 5 and 7); intelligence lives in Brains, speech
   conversion in Cortex, records in the Yvonta API. */
typedef struct
{
  WEBSOCKETSERVER *ws;
  YVONTAAPI *api;
  SPEECH *speech;
  REALITY *realities[APP_MAXREALITIES];
  long long mapversions[APP_MAXREALITIES];
  char maphashes[APP_MAXREALITIES][65];
  long long pendingversions[APP_MAXREALITIES];
  char pendinghashes[APP_MAXREALITIES][65];
  int realitycount;
  uint32_t serial;
  double lasttick;
  int hellofailures;
  double hellowindowstart;
  BOOL subtitles;
  long long usagecounter;
  /* Per-clone realtime TTS playback queues (pacing, added
     2026-12-25): a synthesised sentence used to be blasted
     to listeners in one burst; now its PCM waits here and
     APP_PACEPLAYBACK (app.c) plays it out at 50 Hz, so a
     clone is audibly speaking for exactly the sentence's
     real duration. Segments are APPPLAYSEGMENT (app.c).
     endstreams/finaldrained pair a clone's endstream with
     the drain of its final sentence, in whichever order
     they arrive, so the endstream relay and the
     speaking-off happen when the last chunk has gone out,
     not when the text ended. */
  struct
  {
    WSSESSION *session;
    void *head; /* APPPLAYSEGMENT */
    void *tail; /* APPPLAYSEGMENT */
    double nextat;
    double lastchunkat;
    double endstreamat;
    BOOL started;
    int endstreams;
    int finaldrained;
  } playback[APP_MAXPLAYBACK];
} APP;

APP *APP_CREATE(const char *apibase, const char *cortexbase, const char *cortexapikey, const char *sttlanguage, BOOL subtitles);
void APP_DESTROY(APP *v);
/* One received package from the websocket layer. */
void APP_DATA(APP *v, WEBSOCKETSERVER *ws, WSSESSION *session, BUSPACKAGE *bp);
/* The websocket layer is about to destroy this session. */
void APP_CLOSED(APP *v, WSSESSION *session);
/* Per-loop work: drain API and speech completions, run the
   10 Hz reality ticks, send changed nearby updates. */
void APP_TICK(APP *v, WEBSOCKETSERVER *ws);
