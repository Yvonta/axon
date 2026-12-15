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

/* The answer of one user resolve (design 5.1): permission plus
   id/type/name/world, spawn, speak/move permissions - and for
   clones voiceid/voicesampleref/consentcloud. Never persona,
   never memories, never balance. Data struct, not a class. */
typedef struct
{
  BOOL ok;
  int code;
  char message[256];
  char sessionid[65];
  long long id;
  char type[16];
  char name[128];
  long long maintainerid;
  long long worldid;
  long long mapversion;
  char maphash[65];
  BOOL canspeak;
  BOOL canmove;
  BOOL spawnpresent;
  float spawnx;
  float spawny;
  float spawnz;
  float spawnheading;
  char voiceid[128];
  char voicesampleref[512];
  char consentcloud[32];
} YVONTAAPIRESOLVE;

#define YVONTAAPIDONE_NONE 0
#define YVONTAAPIDONE_RESOLVE 1
#define YVONTAAPIDONE_MAP 2
#define YVONTAAPIDONE_USAGE 3

/* One finished worker job, handed to the main loop by
   YVONTAAPI_POLL. geometry is malloc'd; the caller frees it. */
typedef struct
{
  int kind;
  void *tag;
  BOOL ok;
  int code;
  char message[256];
  YVONTAAPIRESOLVE resolve;
  char *geometry;
  char geometryhash[65];
  BOOL notmodified;
} YVONTAAPIDONE;

/* Gateway client to the Yvonta API: auth/context forwarding
   only (user resolve, world map geometry fetch, Axon's own
   speech-usage reports). HTTP runs on one worker thread; the
   main loop polls completions, so no API call ever blocks a
   reality tick and no lock is held across a call. */
typedef struct
{
  char baseurl[512];
  pthread_t worker;
  BOOL workerstop;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  void *jobhead;
  void *jobtail;
  void *donehead;
  void *donetail;
  long long requestcounter;
} YVONTAAPI;

YVONTAAPI *YVONTAAPI_CREATE(const char *baseurl);
void YVONTAAPI_DESTROY(YVONTAAPI *v);
/* Enqueue a user resolve for a hello. tag is the caller's
   session pointer, handed back in the completion. */
BOOL YVONTAAPI_RESOLVE(YVONTAAPI *v, void *tag, const char *apikey, const char *userid);
/* Enqueue a map geometry fetch (version 0 = latest published).
   knownhash may be "" - it is sent as If-None-Match. */
BOOL YVONTAAPI_FETCHMAP(YVONTAAPI *v, void *tag, const char *apikey, long long worldid, long long version, const char *knownhash);
/* Enqueue a speech-usage report (fire and forget; the result
   is only logged). Units: stt = seconds, tts = characters. */
BOOL YVONTAAPI_USAGEREPORT(YVONTAAPI *v, const char *apikey, const char *userid, const char *requestid, const char *stage, const char *route, long long units, long long cloneid);
/* Pop one completion. Returns FALSE when the queue is empty. */
BOOL YVONTAAPI_POLL(YVONTAAPI *v, YVONTAAPIDONE *done);
