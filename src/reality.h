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
#include "wssession.h"
#include "map.h"
#include "physics.h"

#define REALITY_MAXPARTICIPANTS 128
#define REALITY_TICKSECONDS 0.1f

/* World rules, presence/audio subset (design 7.1). Every
   field has the decided default; world records refine them
   when the API can serve rules to Axon. */
typedef struct
{
  float nearbyradius;   /* 30 m, decided 2026-12-14 */
  float hearingradius;  /* 20 m, decided 2026-12-14 */
  float walkspeed;      /* m/s */
  float runspeed;       /* m/s */
  float maxacceleration;/* m/s^2 */
  float personalspace;  /* m */
  float boundsminx, boundsminz;
  float boundsmaxx, boundsmaxz;
  int maxparticipants;
} REALITYRULES;

/* One live world instance (design 4): authoritative movement
   state, rooms, nearby sets and hearing sets for its
   participants. Sessions are owned by the session manager;
   the reality only references them. */
typedef struct reality
{
  long long worldid;
  MAP *map;
  BOOL maploading;
  REALITYRULES rules;
  WSSESSION *participants[REALITY_MAXPARTICIPANTS];
  int participantcount;
  uint32_t nextparticipant;
  double lasttick;
  /* Scratch for the tick's conversion of the map's
     block AABBs into physics boxes, grown on demand. */
  PHYSICSBOX *tickboxes;
  int tickboxcapacity;
} REALITY;

REALITY *REALITY_CREATE(long long worldid);
void REALITY_DESTROY(REALITY *v);
void REALITY_SETRULESDEFAULT(REALITY *v);
BOOL REALITY_ADD(REALITY *v, WSSESSION *session);
void REALITY_REMOVE(REALITY *v, WSSESSION *session);
WSSESSION *REALITY_FINDBYPARTICIPANT(REALITY *v, uint32_t participant);
/* Spawn position for a joining participant: the resolve
   spawn when the API gave one, else the map spawn for the
   participant kind, else the bounds centre. */
void REALITY_SPAWN(REALITY *v, WSSESSION *session, BOOL resolvehas, float x, float y, float z, float heading);
/* One 10 Hz simulation step: integrate intent, collide
   with the geometry and the blocks, run the y physics
   (gravity, jumping, landing), recompute rooms. Sending
   updates is the caller's work. */
void REALITY_TICK(REALITY *v, float dt);
float REALITY_DISTANCE(REALITY *v, WSSESSION *a, WSSESSION *b);
/* Hearing set physics (design 7.3): same room (or both
   outdoors, or a connecting door/zone rule) and within the
   hearing radius. On TRUE, *gain receives the per-recipient
   distance gain clamp(1/(1+d),0,1). */
BOOL REALITY_CANHEAR(REALITY *v, WSSESSION *speaker, WSSESSION *listener, float *gain);
/* Build the nearby update for one participant into bp
   (type MOVEMENT). Returns the peer count written. */
int REALITY_NEARBYUPDATE(REALITY *v, WSSESSION *session, BUSPACKAGE *bp, uint32_t serial);
