#include "reality.h"

#include <math.h>

REALITY *REALITY_CREATE(long long worldid)
{
  REALITY *v = malloc(sizeof(REALITY));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(REALITY));
  v->worldid = worldid;
  v->nextparticipant = 1;
  REALITY_SETRULESDEFAULT(v);
  return v;
}

void REALITY_DESTROY(REALITY *v)
{
  if(!v)
  {
    return;
  }
  if(v->map)
  {
    MAP_DESTROY(v->map);
    v->map = NULL;
  }
  free(v);
}

void REALITY_SETRULESDEFAULT(REALITY *v)
{
  /* Decided starting values (2026-12-14): 30 m nearby,
     20 m hearing, gain = clamp(1/(1+d),0,1). */
  v->rules.nearbyradius = 30.0f;
  v->rules.hearingradius = 20.0f;
  v->rules.walkspeed = 1.6f;
  v->rules.runspeed = 4.5f;
  v->rules.maxacceleration = 8.0f;
  v->rules.personalspace = 0.8f;
  v->rules.boundsminx = -40.0f;
  v->rules.boundsminz = -30.0f;
  v->rules.boundsmaxx = 40.0f;
  v->rules.boundsmaxz = 30.0f;
  v->rules.maxparticipants = REALITY_MAXPARTICIPANTS;
}

BOOL REALITY_ADD(REALITY *v, WSSESSION *session)
{
  if(!v || !session)
  {
    return FALSE;
  }
  if(v->participantcount >= v->rules.maxparticipants)
  {
    return FALSE;
  }
  for(int i = 0; i < v->participantcount; i++)
  {
    if(v->participants[i] == session)
    {
      return TRUE;
    }
  }

  session->participant = v->nextparticipant++;
  v->participants[v->participantcount++] = session;
  session->reality = v;
  return TRUE;
}

void REALITY_REMOVE(REALITY *v, WSSESSION *session)
{
  if(!v || !session)
  {
    return;
  }
  for(int i = 0; i < v->participantcount; i++)
  {
    if(v->participants[i] == session)
    {
      v->participants[i] = v->participants[v->participantcount - 1];
      v->participantcount--;
      session->reality = NULL;
      return;
    }
  }
}

WSSESSION *REALITY_FINDBYPARTICIPANT(REALITY *v, uint32_t participant)
{
  if(!v)
  {
    return NULL;
  }
  for(int i = 0; i < v->participantcount; i++)
  {
    if(v->participants[i]->participant == participant)
    {
      return v->participants[i];
    }
  }
  return NULL;
}

void REALITY_SPAWN(REALITY *v, WSSESSION *session, BOOL resolvehas, float x, float y, float z, float heading)
{
  float sx = 0, sy = 0, sz = 0, sheading = 0;
  BOOL found = FALSE;

  if(resolvehas)
  {
    sx = x;
    sy = y;
    sz = z;
    sheading = heading;
    found = TRUE;
  }
  else if(v->map)
  {
    const char *kind = WSSESSION_ISCLONE(session) ? "clone" : "user";
    found = MAP_SPAWN(v->map, kind, &sx, &sy, &sz, &sheading);
  }

  if(!found)
  {
    if(v->map)
    {
      sx = (v->map->boundsminx + v->map->boundsmaxx) * 0.5f;
      sz = (v->map->boundsminz + v->map->boundsmaxz) * 0.5f;
    }
    else
    {
      sx = (v->rules.boundsminx + v->rules.boundsmaxx) * 0.5f;
      sz = (v->rules.boundsminz + v->rules.boundsmaxz) * 0.5f;
    }
    sy = 0;
    sheading = 0;
  }

  session->px = sx;
  session->py = sy;
  session->pz = sz;
  session->heading = sheading;
  session->inputheading = sheading;
  session->vx = 0;
  session->vz = 0;
  session->speed = 0;
  session->acceleration = 0;
  session->roomindex = v->map ? MAP_ROOMAT(v->map, sx, sy, sz) : -1;
}

void REALITY_TICK(REALITY *v, float dt)
{
  if(!v || dt <= 0)
  {
    return;
  }

  for(int i = 0; i < v->participantcount; i++)
  {
    WSSESSION *session = v->participants[i];
    if(!session->canmove)
    {
      session->inputx = 0;
      session->inputz = 0;
    }

    /* Intent -> target velocity. Heading 0 faces -z,
       positive clockwise from above (datamodel 3.5):
       forward = (sin h, -cos h), right = (cos h, sin h). */
    float inputx = session->inputx;
    float inputz = session->inputz;
    float magnitude = sqrtf(inputx * inputx + inputz * inputz);
    if(magnitude > 1.0f)
    {
      inputx /= magnitude;
      inputz /= magnitude;
      magnitude = 1.0f;
    }

    float maxspeed = (session->inputstate == BUSPACKAGESTATE_RUN) ? v->rules.runspeed : v->rules.walkspeed;
    float targetspeed = magnitude * maxspeed;
    float forwardx = sinf(session->inputheading);
    float forwardz = -cosf(session->inputheading);
    float rightx = cosf(session->inputheading);
    float rightz = sinf(session->inputheading);
    float dirx = rightx * inputx + forwardx * inputz;
    float dirz = rightz * inputx + forwardz * inputz;
    float dirlen = sqrtf(dirx * dirx + dirz * dirz);
    if(dirlen > 0.0001f)
    {
      dirx /= dirlen;
      dirz /= dirlen;
    }
    float targetvx = dirx * targetspeed;
    float targetvz = dirz * targetspeed;

    /* Accelerate toward the target velocity, capped. */
    float dvx = targetvx - session->vx;
    float dvz = targetvz - session->vz;
    float dv = sqrtf(dvx * dvx + dvz * dvz);
    float maxdv = v->rules.maxacceleration * dt;
    if(dv > maxdv && dv > 0.0001f)
    {
      dvx *= maxdv / dv;
      dvz *= maxdv / dv;
      dv = maxdv;
    }
    session->acceleration = dv / dt;
    session->vx += dvx;
    session->vz += dvz;
    session->speed = sqrtf(session->vx * session->vx + session->vz * session->vz);
    session->heading = session->inputheading;

    float fromx = session->px;
    float fromz = session->pz;
    float tox = session->px + session->vx * dt;
    float toz = session->pz + session->vz * dt;

    if(v->map)
    {
      float outx, outz;
      MAP_COLLIDE(v->map, fromx, fromz, tox, toz, 0.3f, &outx, &outz);
      session->px = outx;
      session->pz = outz;
    }
    else
    {
      /* Bounds-only fallback (design 7.6). */
      if(tox < v->rules.boundsminx + 0.3f) tox = v->rules.boundsminx + 0.3f;
      if(tox > v->rules.boundsmaxx - 0.3f) tox = v->rules.boundsmaxx - 0.3f;
      if(toz < v->rules.boundsminz + 0.3f) toz = v->rules.boundsminz + 0.3f;
      if(toz > v->rules.boundsmaxz - 0.3f) toz = v->rules.boundsmaxz - 0.3f;
      session->px = tox;
      session->pz = toz;
    }

    /* Animation state: requested state, with walk derived
       from actual movement when the participant asked idle. */
    if(session->inputstate != BUSPACKAGESTATE_IDLE)
    {
      session->state = session->inputstate;
    }
    else if(session->speed > 0.1f)
    {
      session->state = BUSPACKAGESTATE_WALK;
    }
    else
    {
      session->state = BUSPACKAGESTATE_IDLE;
    }

    session->roomindex = v->map ? MAP_ROOMAT(v->map, session->px, session->py, session->pz) : -1;
  }

  /* Personal space: a gentle push apart, never a teleport. */
  for(int i = 0; i < v->participantcount; i++)
  {
    for(int j = i + 1; j < v->participantcount; j++)
    {
      WSSESSION *a = v->participants[i];
      WSSESSION *b = v->participants[j];
      float dx = b->px - a->px;
      float dz = b->pz - a->pz;
      float d2 = dx * dx + dz * dz;
      float space = v->rules.personalspace;
      if(d2 > 0.0001f && d2 < space * space)
      {
        float d = sqrtf(d2);
        float push = (space - d) * 0.5f / d;
        a->px -= dx * push;
        a->pz -= dz * push;
        b->px += dx * push;
        b->pz += dz * push;
      }
    }
  }
}

float REALITY_DISTANCE(REALITY *v, WSSESSION *a, WSSESSION *b)
{
  (void)v;
  float dx = b->px - a->px;
  float dy = b->py - a->py;
  float dz = b->pz - a->pz;
  return sqrtf(dx * dx + dy * dy + dz * dz);
}

BOOL REALITY_CANHEAR(REALITY *v, WSSESSION *speaker, WSSESSION *listener, float *gain)
{
  if(!v || !speaker || !listener || speaker == listener)
  {
    return FALSE;
  }

  float distance = REALITY_DISTANCE(v, speaker, listener);

  /* A zone at the listener may override the hearing radius. */
  float radius = v->rules.hearingradius;
  if(v->map)
  {
    int zone = MAP_ZONEAT(v->map, listener->px, listener->py, listener->pz);
    if(zone >= 0 && v->map->zones[zone].hearingradius > 0)
    {
      radius = v->map->zones[zone].hearingradius;
    }
  }
  if(distance > radius)
  {
    return FALSE;
  }

  int rooma = speaker->roomindex;
  int roomb = listener->roomindex;
  if(rooma != roomb)
  {
    BOOL connected = FALSE;
    if(v->map)
    {
      int audioa = rooma >= 0 ? v->map->rooms[rooma].audio : MAP_AUDIO_NONE;
      int audiob = roomb >= 0 ? v->map->rooms[roomb].audio : MAP_AUDIO_NONE;
      if(audioa == MAP_AUDIO_NONE || audiob == MAP_AUDIO_NONE)
      {
        /* A "none" room is a label only: no isolation. */
        connected = TRUE;
      }
      else
      {
        connected = MAP_AUDIOCONNECT(v->map, rooma, roomb);
      }
    }
    if(!connected)
    {
      return FALSE;
    }
  }

  if(gain)
  {
    float g = 1.0f / (1.0f + distance);
    if(g < 0.0f) g = 0.0f;
    if(g > 1.0f) g = 1.0f;
    /* Soft room boundary: one extra halving when the two are
       in different soft rooms. */
    if(v->map && rooma != roomb && rooma >= 0 && roomb >= 0 &&
       (v->map->rooms[rooma].audio == MAP_AUDIO_SOFT || v->map->rooms[roomb].audio == MAP_AUDIO_SOFT))
    {
      g *= 0.5f;
    }
    *gain = g;
  }
  return TRUE;
}

int REALITY_NEARBYUPDATE(REALITY *v, WSSESSION *session, BUSPACKAGE *bp, uint32_t serial)
{
  /* Collect peers within the nearby radius, nearest first,
     capped so the package fits the 4096-byte payload. */
  WSSESSION *peers[REALITY_MAXPARTICIPANTS];
  float distances[REALITY_MAXPARTICIPANTS];
  int count = 0;

  for(int i = 0; i < v->participantcount; i++)
  {
    WSSESSION *peer = v->participants[i];
    if(peer == session)
    {
      continue;
    }
    float distance = REALITY_DISTANCE(v, session, peer);
    if(distance > v->rules.nearbyradius)
    {
      continue;
    }
    int pos = count;
    while(pos > 0 && distances[pos - 1] > distance)
    {
      peers[pos] = peers[pos - 1];
      distances[pos] = distances[pos - 1];
      pos--;
    }
    peers[pos] = peer;
    distances[pos] = distance;
    count++;
  }

  int maxstates = (BUSPACKAGE_MAXPAYLOAD - 4) / (int)sizeof(BUSPACKAGEMOVESTATE);
  if(count > maxstates)
  {
    count = maxstates;
  }

  uint8_t payload[BUSPACKAGE_MAXPAYLOAD];
  uint32_t written = (uint32_t)count;
  memcpy(payload, &written, 4);
  BUSPACKAGEMOVESTATE *states = (BUSPACKAGEMOVESTATE *)(payload + 4);
  for(int i = 0; i < count; i++)
  {
    WSSESSION *peer = peers[i];
    states[i].participant = peer->participant;
    states[i].px = peer->px;
    states[i].py = peer->py;
    states[i].pz = peer->pz;
    states[i].heading = peer->heading;
    states[i].speed = peer->speed;
    states[i].acceleration = peer->acceleration;
    states[i].state = peer->state;
    states[i].room = (uint8_t)(peer->roomindex + 1);
    states[i].reserved = 0;
  }

  BUSPACKAGE_INIT(bp, BUSPACKAGEMT_MOVEMENT, serial, payload, 4 + (uint32_t)count * (uint32_t)sizeof(BUSPACKAGEMOVESTATE));
  return count;
}
