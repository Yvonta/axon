#pragma once

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <libwebsockets.h>

#include "buspackage.h"
#include "packagering.h"

#define RB_FRAMES 256

struct reality;

/* One connected participant (user client or clone brain).
   Identity comes from the Yvonta API user resolve at hello;
   movement state is authoritative and lives here (design
   sections 5.1 and 7.2). Credentials (apikey/userid) are held
   only for the session's duration - for resolve and Axon's
   speech-usage reports - are never logged, and are wiped in
   WSSESSION_DESTROY. */
typedef struct wssession
{
  struct lws *wsi;
  BUSPACKAGE bp;
  PACKAGERING *rb;
  BUSPACKAGE *storage;
  size_t receivedbytes;

  /* Identity, filled by a successful user resolve. */
  BOOL authenticated;
  BOOL resolving;
  uint32_t participant;
  long long dbid;
  char type[16];
  char name[128];
  char sessionid[65];
  char apikey[128];
  char userid[128];
  long long maintainerid;
  long long worldid;
  BOOL canspeak;
  BOOL canmove;
  char voiceid[128];
  char voicesampleref[512];
  char consentcloud[32];

  struct reality *reality;

  /* Authoritative movement state (design 7.2). */
  float px;
  float py;
  float pz;
  float heading;
  float vx;
  float vz;
  /* Vertical physics state (2026-12-26): py is the body's
     feet; vy and onground are the physics module's state
     for it, integrated in REALITY_TICK. */
  float vy;
  BOOL onground;
  float speed;
  float acceleration;
  float inputx;
  float inputz;
  float inputheading;
  uint8_t inputstate;
  /* Jump flag from the latest movement intent
     (BUSPACKAGEINPUTFLAG_JUMP): set on receipt, consumed
     and cleared by the next reality tick. */
  BOOL inputjump;
  uint8_t state;
  int roomindex; /* -1 = outdoors/no room */

  /* Voice state. */
  BOOL speaking;
  double lastvoiceat;
  /* Clone utterance state for the TTS gate (app module):
     ttsopen while the clone's current utterance is open,
     ttsenabled when a human was in the hearing set at
     utterance start (design 7.4). */
  BOOL ttsopen;
  BOOL ttsenabled;
  /* The clone this human's current utterance is transcribed
     for (STT metering attribution), or NULL. */
  struct wssession *sttclone;
  uint32_t pcmsequence;
  uint32_t chatsequence;

  /* Protocol hygiene. */
  int violations;
  uint32_t lastserial;
  BOOL serialseen;
  BOOL closeafterflush;
  uint64_t lastnearbyhash;
} WSSESSION;


WSSESSION *WSSESSION_CREATE(struct lws *wsi);
void WSSESSION_DESTROY(WSSESSION *v);
/* Queue a package for sending, with the design's backpressure
   policy: when the ring is full, movement updates drop first,
   then voice (oldest first); control and chat are kept
   longest. Returns TRUE when the package was queued. */
BOOL WSSESSION_QUEUE(WSSESSION *v, BUSPACKAGE *bp);
BOOL WSSESSION_ISCLONE(WSSESSION *v);
