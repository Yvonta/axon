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
