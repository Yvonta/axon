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

#define MAP_MAXROOMS 512
#define MAP_MAXWALLS 4096
#define MAP_MAXDOORS 1024
#define MAP_MAXZONES 256
#define MAP_MAXSPAWNS 128
#define MAP_MAXPOINTS 256
#define MAP_CELLSIZE 2.0f

#define MAP_AUDIO_HARD 0
#define MAP_AUDIO_SOFT 1
#define MAP_AUDIO_NONE 2

#define MAP_SHAPE_BOX 0
#define MAP_SHAPE_CIRCLE 1
#define MAP_SHAPE_POLYGON 2

typedef struct
{
  char key[64];
  char name[128];
  int shape;
  float minx, miny, minz;
  float maxx, maxy, maxz;
  float centerx, centery, centerz;
  float radius;
  float points[MAP_MAXPOINTS * 2];
  int pointcount;
  int priority;
  int audio;
  float area;
} MAPROOM;

typedef struct
{
  char key[64];
  float x1, z1, x2, z2;
  float thickness;
  float ymin, ymax;
  BOOL blocksmovement;
  BOOL blocksaudio;
} MAPWALL;

typedef struct
{
  char key[64];
  int rooma; /* room index, -1 = outdoors */
  int roomb; /* room index, -1 = outdoors */
  float x, z;
  float width;
  float audioleak;
  BOOL passable;
  BOOL defaultopen;
} MAPDOOR;

typedef struct
{
  char key[64];
  int shape;
  float minx, miny, minz;
  float maxx, maxy, maxz;
  float centerx, centery, centerz;
  float radius;
  float points[MAP_MAXPOINTS * 2];
  int pointcount;
  float hearingradius; /* 0 = no override */
} MAPZONE;

typedef struct
{
  char key[64];
  float x, y, z;
  float heading;
  char kind[16];
} MAPSPAWN;

/* One compiled map version (design 7.6): the world's
   presence/audio geometry from the Yvonta API, compiled to
   flat arrays plus a uniform spatial grid over the XZ bounds
   indexing rooms and walls by the cells their AABB touches.
   Room indices here are 0-based; on the wire and in the
   reality, room 0 means outdoors, so wire room = index + 1. */
typedef struct
{
  long long worldid;
  long long version;
  char hash[65];
  float boundsminx, boundsminy, boundsminz;
  float boundsmaxx, boundsmaxy, boundsmaxz;
  MAPROOM *rooms;
  int roomcount;
  MAPWALL *walls;
  int wallcount;
  MAPDOOR *doors;
  int doorcount;
  MAPZONE *zones;
  int zonecount;
  MAPSPAWN *spawns;
  int spawncount;
  int gridx;
  int gridz;
  int *gridroomstart;
  int *gridroomitems;
  int gridroomcount;
  int *gridwallstart;
  int *gridwallitems;
  int gridwallcount;
} MAP;

MAP *MAP_CREATE();
/* Parse + validate + compile one geometry JSON document
   (the canonical form the Yvonta API stores). Defensive:
   counts within the datamodel limits, finite numbers, known
   format version. Returns FALSE and logs on any problem. */
BOOL MAP_LOADJSON(MAP *v, const char *json, long long worldid, long long version, const char *hash);
void MAP_DESTROY(MAP *v);
/* Room index at a position, or -1 for outdoors. Overlap rule:
   highest priority, then smallest area. */
int MAP_ROOMAT(MAP *v, float x, float y, float z);
int MAP_ZONEAT(MAP *v, float x, float y, float z);
/* Move from (fromx,fromz) to (tox,toz) with a participant
   radius: bounds clamp + wall sliding. Outputs the corrected
   position. */
void MAP_COLLIDE(MAP *v, float fromx, float fromz, float tox, float toz, float radius, float *outx, float *outz);
/* Spawn lookup: exact kind first ("user"/"clone"/"visitor"),
   then "default". Returns FALSE when the map has no spawn. */
BOOL MAP_SPAWN(MAP *v, const char *kind, float *x, float *y, float *z, float *heading);
/* TRUE when two positions in these rooms can hear each other
   at all: same room, both outdoors, or an open door with
   audioleak > 0 between the two rooms. Distance is the
   caller's part. */
BOOL MAP_AUDIOCONNECT(MAP *v, int rooma, int roomb);
int MAP_ROOMBYKEY(MAP *v, const char *key);
/* SHA-256 (hex) over the canonical form of a geometry
   document - keys sorted, fixed number formatting - exactly
   the Yvonta API's geometryhash, so Axon can verify a fetched
   map against the hash user resolve returned (design 7.6). */
BOOL MAP_GEOMETRYHASH(const char *json, char *outhex, int outhexsize);
