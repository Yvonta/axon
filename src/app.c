#include "app.h"

#include <math.h>
#include <unistd.h>
#include <cjson/cJSON.h>

static double APP_NOW()
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static BOOL APP_SESSIONALIVE(APP *v, WSSESSION *session)
{
  if(!v->ws || !v->ws->sm || !session)
  {
    return FALSE;
  }
  for(int i = 0; i < WSSESSIONMANAGER_MAXSESSIONS; i++)
  {
    if(v->ws->sm->sessions[i] == session)
    {
      return TRUE;
    }
  }
  return FALSE;
}

static void APP_CLOSESESSION(WSSESSION *session)
{
  session->closeafterflush = TRUE;
  lws_callback_on_writable(session->wsi);
}

static void APP_SENDJSON(APP *v, WSSESSION *session, uint16_t type, cJSON *json)
{
  char *text = cJSON_PrintUnformatted(json);
  if(!text)
  {
    return;
  }
  size_t len = strlen(text);
  if(len > BUSPACKAGE_MAXPAYLOAD)
  {
    len = BUSPACKAGE_MAXPAYLOAD;
  }
  BUSPACKAGE bp;
  BUSPACKAGE_INIT(&bp, type, ++v->serial, text, (uint32_t)len);
  WEBSOCKETSERVER_QUEUE(v->ws, session, &bp);
  free(text);
}

static void APP_ERRORCLOSE(APP *v, WSSESSION *session, int code, const char *message)
{
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "code", code);
  cJSON_AddStringToObject(json, "message", message);
  APP_SENDJSON(v, session, BUSPACKAGEMT_ERROR, json);
  cJSON_Delete(json);
  APP_CLOSESESSION(session);
}

static void APP_VIOLATION(APP *v, WSSESSION *session, const char *what)
{
  session->violations++;
  E("protocol violation (%s) from participant %u, count %d", what, session->participant, session->violations);
  if(session->violations > 10)
  {
    APP_CLOSESESSION(session);
  }
  (void)v;
}

static void APP_SENDCHAT(APP *v, WSSESSION *listener, WSSESSION *speaker, const char *text, int textlen, uint32_t sequence)
{
  uint8_t payload[BUSPACKAGE_MAXPAYLOAD];
  BUSPACKAGESPEAKERHEADER header;
  header.participant = speaker->participant;
  header.sequence = sequence;
  memcpy(payload, &header, sizeof(header));
  int max = BUSPACKAGE_MAXPAYLOAD - (int)sizeof(header);
  if(textlen > max)
  {
    textlen = max;
  }
  memcpy(payload + sizeof(header), text, (size_t)textlen);
  BUSPACKAGE bp;
  BUSPACKAGE_INIT(&bp, BUSPACKAGEMT_CHAT, ++v->serial, payload, (uint32_t)(sizeof(header) + textlen));
  WEBSOCKETSERVER_QUEUE(v->ws, listener, &bp);
}

/* Send PCM to one listener with this listener's distance gain
   applied, chunked to the payload limit. The per-speaker
   sequence advances per frame, shared by all listeners. */
static void APP_SENDPCM(APP *v, WSSESSION *listener, WSSESSION *speaker, const int16_t *pcm, int samples, float gain)
{
  int maxsamples = (BUSPACKAGE_MAXPAYLOAD - (int)sizeof(BUSPACKAGESPEAKERHEADER)) / 2;
  int offset = 0;
  while(offset < samples)
  {
    int chunk = samples - offset;
    if(chunk > maxsamples)
    {
      chunk = maxsamples;
    }
    uint8_t payload[BUSPACKAGE_MAXPAYLOAD];
    BUSPACKAGESPEAKERHEADER header;
    header.participant = speaker->participant;
    header.sequence = speaker->pcmsequence++;
    memcpy(payload, &header, sizeof(header));
    int16_t *out = (int16_t *)(payload + sizeof(header));
    for(int i = 0; i < chunk; i++)
    {
      float value = (float)pcm[offset + i] * gain;
      if(value > 32767.0f) value = 32767.0f;
      if(value < -32768.0f) value = -32768.0f;
      out[i] = (int16_t)lrintf(value);
    }
    BUSPACKAGE bp;
    BUSPACKAGE_INIT(&bp, BUSPACKAGEMT_PCM, ++v->serial, payload, (uint32_t)(sizeof(header) + chunk * 2));
    WEBSOCKETSERVER_QUEUE(v->ws, listener, &bp);
    offset += chunk;
  }
}

static void APP_SENDENDSTREAM(APP *v, WSSESSION *listener, WSSESSION *speaker, BOOL withheader)
{
  BUSPACKAGE bp;
  if(withheader)
  {
    BUSPACKAGESPEAKERHEADER header;
    header.participant = speaker->participant;
    header.sequence = speaker->pcmsequence;
    BUSPACKAGE_INIT(&bp, BUSPACKAGEMT_ENDSTREAM, ++v->serial, &header, sizeof(header));
  }
  else
  {
    BUSPACKAGE_INIT(&bp, BUSPACKAGEMT_ENDSTREAM, ++v->serial, NULL, 0);
  }
  WEBSOCKETSERVER_QUEUE(v->ws, listener, &bp);
}

/* Speaking-state changes ride a type 10 control message to
   the see-but-not-hear nearby set (design 7.4). */
static void APP_BROADCASTSPEAKING(APP *v, WSSESSION *session)
{
  REALITY *reality = session->reality;
  if(!reality)
  {
    return;
  }
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "participant", session->participant);
  cJSON_AddBoolToObject(json, "speaking", session->speaking);
  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == session)
    {
      continue;
    }
    if(REALITY_DISTANCE(reality, session, peer) <= reality->rules.nearbyradius)
    {
      APP_SENDJSON(v, peer, BUSPACKAGEMT_SPEAKING, json);
    }
  }
  cJSON_Delete(json);
}

static void APP_SENDPRESENCE(APP *v, WSSESSION *session, BOOL joined)
{
  REALITY *reality = session->reality;
  if(!reality)
  {
    return;
  }
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "participant", session->participant);
  cJSON_AddStringToObject(json, "type", session->type);
  cJSON_AddStringToObject(json, "name", session->name);
  cJSON_AddBoolToObject(json, "joined", joined);
  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == session)
    {
      continue;
    }
    if(REALITY_DISTANCE(reality, session, peer) <= reality->rules.nearbyradius)
    {
      APP_SENDJSON(v, peer, BUSPACKAGEMT_PRESENCE, json);
    }
  }
  cJSON_Delete(json);
}

/* How many other participants are currently audible-speaking
   to this listener (the nearest-4 cap, design 7.3, is enforced
   as: a fifth simultaneous speaker is not relayed). */
static int APP_OTHERSPEAKERS(APP *v, REALITY *reality, WSSESSION *speaker, WSSESSION *listener)
{
  int count = 0;
  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == speaker || peer == listener || !peer->speaking)
    {
      continue;
    }
    if(REALITY_CANHEAR(reality, peer, listener, NULL))
    {
      count++;
    }
  }
  (void)v;
  return count;
}

static int APP_REALITYINDEX(APP *v, REALITY *reality)
{
  for(int i = 0; i < v->realitycount; i++)
  {
    if(v->realities[i] == reality)
    {
      return i;
    }
  }
  return -1;
}

/* Find the reality for a world, creating it on first use.
   worldid 0 always gets a fresh private reality. */
static REALITY *APP_GETREALITY(APP *v, long long worldid)
{
  if(worldid != 0)
  {
    for(int i = 0; i < v->realitycount; i++)
    {
      if(v->realities[i]->worldid == worldid)
      {
        return v->realities[i];
      }
    }
  }
  if(v->realitycount >= APP_MAXREALITIES)
  {
    return NULL;
  }
  REALITY *reality = REALITY_CREATE(worldid);
  if(!reality)
  {
    return NULL;
  }
  v->realities[v->realitycount] = reality;
  v->mapversions[v->realitycount] = 0;
  v->maphashes[v->realitycount][0] = '\0';
  v->pendingversions[v->realitycount] = 0;
  v->pendinghashes[v->realitycount][0] = '\0';
  v->realitycount++;
  return reality;
}

/* Report a clone's accumulated speech usage to the API
   (usagereport, requestid-idempotent; the maintainer of the
   clone's apikey pays). Only delivered speech was counted. */
static void APP_FLUSHUSAGE(APP *v, WSSESSION *session)
{
  if(!WSSESSION_ISCLONE(session))
  {
    return;
  }
  long long sttseconds = 0, ttschars = 0;
  SPEECH_TAKEUSAGE(v->speech, session, &sttseconds, &ttschars);
  char requestid[64];
  if(sttseconds > 0)
  {
    snprintf(requestid, sizeof(requestid), "axon-%lld-%lld", (long long)getpid(), ++v->usagecounter);
    YVONTAAPI_USAGEREPORT(v->api, session->apikey, session->userid, requestid, "stt", "cortex", sttseconds, session->dbid);
  }
  if(ttschars > 0)
  {
    snprintf(requestid, sizeof(requestid), "axon-%lld-%lld", (long long)getpid(), ++v->usagecounter);
    YVONTAAPI_USAGEREPORT(v->api, session->apikey, session->userid, requestid, "tts", "cortex", ttschars, session->dbid);
  }
}

/* --- Realtime TTS playback (pacing) -----------------------
   One synthesised sentence of clone speech, queued for
   paced delivery. APP_ONTTS enqueues; APP_PACEPLAYBACK
   plays out. */
typedef struct appplaysegment
{
  int16_t *pcm;
  int samples;
  int cursor;
  BOOL utteranceend;
  struct appplaysegment *next;
} APPPLAYSEGMENT;

static int APP_PLAYBACKINDEX(APP *v, WSSESSION *session, BOOL create)
{
  int freeindex = -1;
  for(int i = 0; i < APP_MAXPLAYBACK; i++)
  {
    if(v->playback[i].session == session)
    {
      return i;
    }
    if(!v->playback[i].session && freeindex < 0)
    {
      freeindex = i;
    }
  }
  if(create && freeindex >= 0)
  {
    memset(&v->playback[freeindex], 0, sizeof(v->playback[freeindex]));
    v->playback[freeindex].session = session;
    return freeindex;
  }
  return -1;
}

static BOOL APP_PLAYBACKACTIVE(APP *v, WSSESSION *session)
{
  int index = APP_PLAYBACKINDEX(v, session, FALSE);
  if(index < 0)
  {
    return FALSE;
  }
  return v->playback[index].head != NULL || v->playback[index].started;
}

static void APP_CLEARPLAYBACK(APP *v, int index)
{
  APPPLAYSEGMENT *segment = (APPPLAYSEGMENT *)v->playback[index].head;
  while(segment)
  {
    APPPLAYSEGMENT *next = segment->next;
    free(segment->pcm);
    free(segment);
    segment = next;
  }
  WSSESSION *session = v->playback[index].session;
  memset(&v->playback[index], 0, sizeof(v->playback[index]));
  v->playback[index].session = session;
}

/* The utterance's audio has fully played out: relay the
   endstream to the current hearers (with speaker header,
   as APP_ENDSTREAM relays it when there is no pacing
   backlog), end the speaking state and report the usage.
   Runs once per registered endstream. */
static void APP_FINISHPLAYBACK(APP *v, int index)
{
  WSSESSION *clone = v->playback[index].session;
  if(v->playback[index].endstreams > 0)
  {
    v->playback[index].endstreams--;
  }
  if(v->playback[index].finaldrained > 0)
  {
    v->playback[index].finaldrained--;
  }
  if(!clone)
  {
    v->playback[index].started = FALSE;
    return;
  }

  REALITY *reality = clone->reality;
  if(reality)
  {
    for(int i = 0; i < reality->participantcount; i++)
    {
      WSSESSION *peer = reality->participants[i];
      if(peer != clone && REALITY_CANHEAR(reality, clone, peer, NULL))
      {
        APP_SENDENDSTREAM(v, peer, clone, TRUE);
      }
    }
  }

  if(clone->speaking && !v->playback[index].head)
  {
    clone->speaking = FALSE;
    APP_BROADCASTSPEAKING(v, clone);
  }
  APP_FLUSHUSAGE(v, clone);
  if(!v->playback[index].head)
  {
    v->playback[index].started = FALSE;
  }
}

/* Drop a clone's whole paced queue at once (barge-in, leave):
   no tail drips out afterwards. When audio had already
   started and its close is still owed, the hearers get the
   endstream now so their per-speaker stream closes cleanly. */
static void APP_DROPPLAYBACK(APP *v, WSSESSION *session, BOOL notify)
{
  int index = APP_PLAYBACKINDEX(v, session, FALSE);
  if(index < 0)
  {
    return;
  }
  BOOL owed = v->playback[index].started &&
    (v->playback[index].head || v->playback[index].endstreams > 0 ||
     v->playback[index].finaldrained > 0);
  REALITY *reality = session->reality;
  APP_CLEARPLAYBACK(v, index);
  v->playback[index].session = NULL;
  if(notify && owed && reality)
  {
    for(int i = 0; i < reality->participantcount; i++)
    {
      WSSESSION *peer = reality->participants[i];
      if(peer != session && REALITY_CANHEAR(reality, session, peer, NULL))
      {
        APP_SENDENDSTREAM(v, peer, session, TRUE);
      }
    }
  }
}

/* Take ownership of one synthesised sentence (the caller
   NULLs its pointer) and queue it for paced playback. */
static void APP_ENQUEUEPCM(APP *v, WSSESSION *clone, int16_t *pcm, int samples, BOOL utteranceend)
{
  int index = APP_PLAYBACKINDEX(v, clone, TRUE);
  if(index < 0)
  {
    free(pcm);
    return;
  }
  APPPLAYSEGMENT *segment = malloc(sizeof(APPPLAYSEGMENT));
  if(!segment)
  {
    free(pcm);
    return;
  }
  memset(segment, 0, sizeof(APPPLAYSEGMENT));
  segment->pcm = pcm;
  segment->samples = samples;
  segment->utteranceend = utteranceend;

  if(!v->playback[index].head)
  {
    /* Idle or gapped queue: (re)start the cadence at now
       rather than bursting to catch up a stale deadline -
       a synthesis gap stays a gap in the audio. */
    v->playback[index].nextat = APP_NOW();
  }
  if(v->playback[index].tail)
  {
    ((APPPLAYSEGMENT *)v->playback[index].tail)->next = segment;
  }
  else
  {
    v->playback[index].head = segment;
  }
  v->playback[index].tail = segment;
}

/* Play out every clone's queue at 50 Hz: per due 20 ms
   slice, each current hearer gets the next 320 samples
   with his own distance gain at this moment (positions
   move while a sentence plays). Listeners who come into
   hearing range mid-sentence join at the cursor; the
   speaking state starts with the first chunk and the
   utterance close (endstream relay, speaking-off, usage)
   lands when the last chunk has gone out. */
static void APP_PACEPLAYBACK(APP *v, double now)
{
  for(int index = 0; index < APP_MAXPLAYBACK; index++)
  {
    if(!v->playback[index].session)
    {
      continue;
    }
    WSSESSION *clone = v->playback[index].session;

    while(v->playback[index].head && now >= v->playback[index].nextat)
    {
      APPPLAYSEGMENT *segment = (APPPLAYSEGMENT *)v->playback[index].head;
      int chunk = segment->samples - segment->cursor;
      if(chunk > APP_PACECHUNKSAMPLES)
      {
        chunk = APP_PACECHUNKSAMPLES;
      }

      if(!v->playback[index].started)
      {
        v->playback[index].started = TRUE;
        if(!clone->speaking)
        {
          clone->speaking = TRUE;
          APP_BROADCASTSPEAKING(v, clone);
        }
      }

      REALITY *reality = clone->reality;
      if(reality)
      {
        for(int i = 0; i < reality->participantcount; i++)
        {
          WSSESSION *peer = reality->participants[i];
          if(peer == clone || WSSESSION_ISCLONE(peer))
          {
            continue;
          }
          float gain = 0;
          if(REALITY_CANHEAR(reality, clone, peer, &gain))
          {
            APP_SENDPCM(v, peer, clone, segment->pcm + segment->cursor, chunk, gain);
          }
        }
      }

      segment->cursor += chunk;
      v->playback[index].nextat += APP_PACETICKSECONDS;
      v->playback[index].lastchunkat = now;
      clone->lastvoiceat = now;

      if(segment->cursor >= segment->samples)
      {
        v->playback[index].head = segment->next;
        if(!v->playback[index].head)
        {
          v->playback[index].tail = NULL;
        }
        if(segment->utteranceend)
        {
          v->playback[index].finaldrained++;
        }
        free(segment->pcm);
        free(segment);
      }
    }

    if(v->playback[index].endstreams > 0 && !v->playback[index].head)
    {
      BOOL due = v->playback[index].finaldrained > 0;
      if(!due && v->playback[index].started &&
         now - v->playback[index].lastchunkat > 2.0)
      {
        /* Playing, closed, but the final sentence never
           arrived (its synthesis failed): close anyway. */
        E("tts playback of participant %u closed without its final sentence", clone->participant);
        due = TRUE;
      }
      if(!due && !v->playback[index].started &&
         v->playback[index].endstreamat > 0 &&
         now - v->playback[index].endstreamat > 2.0)
      {
        /* Nothing was ever synthesised for this utterance:
           close it as the unpaced path would have. */
        due = TRUE;
      }
      if(due)
      {
        APP_FINISHPLAYBACK(v, index);
      }
    }

    if(!v->playback[index].head && v->playback[index].endstreams == 0)
    {
      /* Fully drained with no close pending: the slot is
         idle (also discards a finaldrained whose close a
         forced finish already consumed). */
      v->playback[index].started = FALSE;
      v->playback[index].finaldrained = 0;
    }
  }
}

/* Flush, leave the reality, free speech state. Used by bye,
   by disconnect and by forced closes alike - a disconnect
   without bye is equivalent (design 5.2). */
static void APP_LEAVE(APP *v, WSSESSION *session)
{
  if(session->authenticated && WSSESSION_ISCLONE(session))
  {
    APP_FLUSHUSAGE(v, session);
  }
  SPEECH_FORGET(v->speech, session);
  APP_DROPPLAYBACK(v, session, TRUE);

  REALITY *reality = session->reality;
  if(reality)
  {
    APP_SENDPRESENCE(v, session, FALSE);
    REALITY_REMOVE(reality, session);
  }
  session->authenticated = FALSE;
  session->speaking = FALSE;
  session->ttsopen = FALSE;
  session->ttsenabled = FALSE;
  session->sttclone = NULL;
}

static void APP_HELLO(APP *v, WSSESSION *session, BUSPACKAGE *bp)
{
  if(session->authenticated || session->resolving)
  {
    APP_VIOLATION(v, session, "second hello");
    return;
  }

  double now = APP_NOW();
  if(now - v->hellowindowstart > 60.0)
  {
    v->hellowindowstart = now;
    v->hellofailures = 0;
  }
  if(v->hellofailures >= 20)
  {
    APP_ERRORCLOSE(v, session, 429, "too many failed logins");
    return;
  }

  BUSPACKAGEHELLO *hello = (BUSPACKAGEHELLO *)bp->payload;
  char apikey[129];
  char userid[129];
  memcpy(apikey, hello->apikey, 128);
  apikey[128] = '\0';
  memcpy(userid, hello->userid, 128);
  userid[128] = '\0';

  if(strlen(apikey) < 8 || strlen(userid) < 8)
  {
    v->hellofailures++;
    APP_ERRORCLOSE(v, session, 400, "hello rejected");
    return;
  }

  size_t keylen = strlen(apikey);
  if(keylen > sizeof(session->apikey) - 1)
  {
    keylen = sizeof(session->apikey) - 1;
  }
  memcpy(session->apikey, apikey, keylen);
  session->apikey[keylen] = '\0';
  size_t userlen = strlen(userid);
  if(userlen > sizeof(session->userid) - 1)
  {
    userlen = sizeof(session->userid) - 1;
  }
  memcpy(session->userid, userid, userlen);
  session->userid[userlen] = '\0';
  session->resolving = TRUE;
  if(!YVONTAAPI_RESOLVE(v->api, session, session->apikey, session->userid))
  {
    session->resolving = FALSE;
    APP_ERRORCLOSE(v, session, 503, "user resolve unavailable");
  }
}

static void APP_ONRESOLVE(APP *v, YVONTAAPIDONE *done)
{
  WSSESSION *session = (WSSESSION *)done->tag;
  if(!APP_SESSIONALIVE(v, session) || !session->resolving)
  {
    return;
  }
  session->resolving = FALSE;

  if(!done->ok)
  {
    if(done->code == 401 || done->code == 403)
    {
      v->hellofailures++;
    }
    E("user resolve refused (code %d)", done->code);
    APP_ERRORCLOSE(v, session, done->code > 0 ? done->code : 502, "user resolve refused");
    return;
  }

  YVONTAAPIRESOLVE *r = &done->resolve;
  REALITY *reality = APP_GETREALITY(v, r->worldid);
  if(!reality)
  {
    APP_ERRORCLOSE(v, session, 503, "no reality available");
    return;
  }

  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer != session && peer->authenticated && peer->dbid == r->id)
    {
      E("duplicate hello for one user refused");
      APP_ERRORCLOSE(v, session, 409, "already connected");
      return;
    }
  }

  session->dbid = r->id;
  snprintf(session->type, sizeof(session->type), "%s", r->type);
  snprintf(session->name, sizeof(session->name), "%s", r->name);
  snprintf(session->sessionid, sizeof(session->sessionid), "%s", r->sessionid);
  session->maintainerid = r->maintainerid;
  session->worldid = r->worldid;
  session->canspeak = r->canspeak;
  session->canmove = r->canmove;
  snprintf(session->voiceid, sizeof(session->voiceid), "%s", r->voiceid);
  snprintf(session->voicesampleref, sizeof(session->voicesampleref), "%s", r->voicesampleref);
  snprintf(session->consentcloud, sizeof(session->consentcloud), "%s", r->consentcloud);
  session->authenticated = TRUE;

  if(!REALITY_ADD(reality, session))
  {
    session->authenticated = FALSE;
    APP_ERRORCLOSE(v, session, 503, "world is full");
    return;
  }
  REALITY_SPAWN(reality, session, r->spawnpresent, r->spawnx, r->spawny, r->spawnz, r->spawnheading);
  session->lastnearbyhash = 0;

  int ri = APP_REALITYINDEX(v, reality);
  if(ri >= 0 && r->worldid != 0 && r->mapversion > 0 && r->mapversion != v->mapversions[ri] && !reality->maploading)
  {
    snprintf(v->pendinghashes[ri], sizeof(v->pendinghashes[ri]), "%s", r->maphash);
    v->pendingversions[ri] = r->mapversion;
    if(YVONTAAPI_FETCHMAP(v->api, reality, session->apikey, r->worldid, r->mapversion, v->maphashes[ri]))
    {
      reality->maploading = TRUE;
    }
  }

  cJSON *json = cJSON_CreateObject();
  cJSON_AddStringToObject(json, "server", "axon");
  cJSON_AddNumberToObject(json, "participant", session->participant);
  cJSON_AddNumberToObject(json, "id", (double)session->dbid);
  cJSON_AddStringToObject(json, "type", session->type);
  cJSON_AddStringToObject(json, "name", session->name);
  cJSON_AddNumberToObject(json, "worldid", (double)session->worldid);
  cJSON_AddNumberToObject(json, "mapversion", (double)r->mapversion);
  cJSON_AddBoolToObject(json, "canspeak", session->canspeak);
  cJSON_AddBoolToObject(json, "canmove", session->canmove);
  cJSON_AddNumberToObject(json, "tickrate", 10);
  cJSON *spawn = cJSON_AddObjectToObject(json, "spawn");
  cJSON_AddNumberToObject(spawn, "x", session->px);
  cJSON_AddNumberToObject(spawn, "y", session->py);
  cJSON_AddNumberToObject(spawn, "z", session->pz);
  cJSON_AddNumberToObject(spawn, "heading", session->heading);
  APP_SENDJSON(v, session, BUSPACKAGEMT_WELCOME, json);
  cJSON_Delete(json);

  APP_SENDPRESENCE(v, session, TRUE);
  E("participant %u joined world %lld", session->participant, session->worldid);
}

static void APP_ONMAP(APP *v, YVONTAAPIDONE *done)
{
  REALITY *reality = (REALITY *)done->tag;
  int ri = APP_REALITYINDEX(v, reality);
  if(ri < 0)
  {
    free(done->geometry);
    return;
  }
  reality->maploading = FALSE;

  if(!done->ok)
  {
    E("map fetch for world %lld failed (code %d); running bounds-only", reality->worldid, done->code);
    free(done->geometry);
    return;
  }
  if(done->notmodified)
  {
    v->mapversions[ri] = v->pendingversions[ri];
    memcpy(v->maphashes[ri], v->pendinghashes[ri], sizeof(v->maphashes[ri]));
    return;
  }
  if(!done->geometry)
  {
    return;
  }

  /* Verify before trusting: the canonical SHA-256 of the
     fetched geometry must match the hash the API reported
     and the hash user resolve announced (design 7.6). */
  char computed[65];
  BOOL verified = MAP_GEOMETRYHASH(done->geometry, computed, sizeof(computed));
  if(verified && done->geometryhash[0] && strcmp(computed, done->geometryhash) != 0)
  {
    verified = FALSE;
  }
  if(verified && v->pendinghashes[ri][0] && strcmp(computed, v->pendinghashes[ri]) != 0)
  {
    verified = FALSE;
  }
  if(!verified)
  {
    E("map hash mismatch for world %lld; map not loaded", reality->worldid);
    free(done->geometry);
    return;
  }

  MAP *map = MAP_CREATE();
  if(map && MAP_LOADJSON(map, done->geometry, reality->worldid, v->pendingversions[ri], computed))
  {
    if(reality->map)
    {
      MAP_DESTROY(reality->map);
    }
    reality->map = map;
    v->mapversions[ri] = v->pendingversions[ri];
    snprintf(v->maphashes[ri], sizeof(v->maphashes[ri]), "%s", computed);
    for(int i = 0; i < reality->participantcount; i++)
    {
      reality->participants[i]->lastnearbyhash = 0;
    }
    E("map v%lld loaded for world %lld", v->mapversions[ri], reality->worldid);
  }
  else
  {
    if(map)
    {
      MAP_DESTROY(map);
    }
    E("map for world %lld did not compile; running bounds-only", reality->worldid);
  }
  free(done->geometry);
}

static void APP_PCMFROMHUMAN(APP *v, WSSESSION *session, BUSPACKAGE *bp)
{
  if(!session->canspeak)
  {
    return;
  }
  REALITY *reality = session->reality;
  if(!reality)
  {
    return;
  }

  session->lastvoiceat = APP_NOW();
  if(!session->speaking)
  {
    session->speaking = TRUE;
    APP_BROADCASTSPEAKING(v, session);
  }

  const int16_t *pcm = (const int16_t *)bp->payload;
  int samples = (int)bp->payloadlen / 2;

  BOOL needstt = v->subtitles;
  WSSESSION *firstclone = NULL;

  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == session)
    {
      continue;
    }
    float gain = 0;
    if(!REALITY_CANHEAR(reality, session, peer, &gain))
    {
      continue;
    }
    if(WSSESSION_ISCLONE(peer))
    {
      needstt = TRUE;
      if(!firstclone)
      {
        firstclone = peer;
      }
      /* Barge-in (design 7.4): a human who can be heard by a
         clone whose TTS is playing stops that TTS at once.
         SPEECH_TTSACTIVE covers the open utterance; paced
         playback already on its way out is covered by
         APP_PLAYBACKACTIVE - the paced queue is flushed in
         the same instant, so no tail drips out. */
      if(SPEECH_TTSACTIVE(v->speech, peer) || APP_PLAYBACKACTIVE(v, peer))
      {
        SPEECH_STOPTTS(v->speech, peer);
        APP_DROPPLAYBACK(v, peer, TRUE);
        APP_SENDENDSTREAM(v, peer, session, FALSE);
        peer->ttsenabled = FALSE;
        if(peer->speaking)
        {
          peer->speaking = FALSE;
          APP_BROADCASTSPEAKING(v, peer);
        }
      }
    }
    else
    {
      if(APP_OTHERSPEAKERS(v, reality, session, peer) < 4)
      {
        APP_SENDPCM(v, peer, session, pcm, samples, gain);
      }
    }
  }

  if(needstt)
  {
    if(firstclone && !session->sttclone)
    {
      session->sttclone = firstclone;
    }
    SPEECH_PCMIN(v->speech, session, pcm, samples);
  }
}

static void APP_CHATFROMHUMAN(APP *v, WSSESSION *session, BUSPACKAGE *bp)
{
  if(!session->canspeak)
  {
    return;
  }
  REALITY *reality = session->reality;
  if(!reality)
  {
    return;
  }
  uint32_t sequence = session->chatsequence++;
  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == session)
    {
      continue;
    }
    if(REALITY_CANHEAR(reality, session, peer, NULL))
    {
      APP_SENDCHAT(v, peer, session, (const char *)bp->payload, (int)bp->payloadlen, sequence);
    }
  }
}

static void APP_CHATFROMCLONE(APP *v, WSSESSION *session, BUSPACKAGE *bp)
{
  if(!session->canspeak)
  {
    return;
  }
  REALITY *reality = session->reality;
  if(!reality)
  {
    return;
  }

  char text[BUSPACKAGE_MAXPAYLOAD + 1];
  int textlen = (int)bp->payloadlen;
  memcpy(text, bp->payload, (size_t)textlen);
  text[textlen] = '\0';

  if(!session->ttsopen)
  {
    /* Utterance start: TTS for this utterance only when a
       human is in the hearing set right now (design 7.4). */
    session->ttsopen = TRUE;
    session->ttsenabled = FALSE;
    for(int i = 0; i < reality->participantcount; i++)
    {
      WSSESSION *peer = reality->participants[i];
      if(peer != session && !WSSESSION_ISCLONE(peer) && REALITY_CANHEAR(reality, session, peer, NULL))
      {
        session->ttsenabled = TRUE;
      }
    }
    session->lastvoiceat = APP_NOW();
    if(!session->ttsenabled && !session->speaking)
    {
      /* No audio will be made for this utterance, so the
         speaking state brackets the text stream as before.
         With TTS enabled it must bracket the real playback
         instead: APP_PACEPLAYBACK sets it when the first
         chunk goes out. */
      session->speaking = TRUE;
      APP_BROADCASTSPEAKING(v, session);
    }
  }

  uint32_t sequence = session->chatsequence++;
  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == session)
    {
      continue;
    }
    if(REALITY_CANHEAR(reality, session, peer, NULL))
    {
      APP_SENDCHAT(v, peer, session, text, textlen, sequence);
    }
  }

  if(session->ttsenabled)
  {
    SPEECH_SAYTEXT(v->speech, session, text, FALSE);
  }
}

static void APP_ENDSTREAM(APP *v, WSSESSION *session)
{
  REALITY *reality = session->reality;
  BOOL wasclone = WSSESSION_ISCLONE(session);
  BOOL ttswasenabled = session->ttsenabled;
  BOOL deferclose = FALSE;

  if(!wasclone)
  {
    SPEECH_ENDUTTERANCE(v->speech, session);
  }
  else if(session->ttsopen)
  {
    if(session->ttsenabled)
    {
      SPEECH_SAYTEXT(v->speech, session, "", TRUE);
    }
    session->ttsopen = FALSE;
    session->ttsenabled = FALSE;

    if(ttswasenabled)
    {
      /* With pacing, this utterance's audio may still be
         synthesising or playing out for seconds after its
         text ended. The endstream relay and the
         speaking-off therefore move to the moment the
         paced playback drains (APP_FINISHPLAYBACK);
         register the close here. If the final sentence
         already drained before this endstream arrived,
         finish immediately. */
      int index = APP_PLAYBACKINDEX(v, session, TRUE);
      if(index >= 0)
      {
        v->playback[index].endstreams++;
        v->playback[index].endstreamat = APP_NOW();
        deferclose = TRUE;
        if(v->playback[index].finaldrained > 0 && !v->playback[index].head)
        {
          APP_FINISHPLAYBACK(v, index);
        }
      }
    }
  }

  if(reality && !deferclose)
  {
    for(int i = 0; i < reality->participantcount; i++)
    {
      WSSESSION *peer = reality->participants[i];
      if(peer == session)
      {
        continue;
      }
      if(REALITY_CANHEAR(reality, session, peer, NULL))
      {
        APP_SENDENDSTREAM(v, peer, session, TRUE);
      }
    }
  }

  /* A clone whose TTS is still playing stays "speaking" until
     the last paced chunk has gone out (playback finish);
     a deferred close skips this block entirely. */
  if(!deferclose && session->speaking && !(wasclone && ttswasenabled && SPEECH_TTSACTIVE(v->speech, session)))
  {
    session->speaking = FALSE;
    APP_BROADCASTSPEAKING(v, session);
  }
}

static void APP_ONTEXT(APP *v, SPEECHDONE *done)
{
  WSSESSION *speaker = done->session;
  if(!APP_SESSIONALIVE(v, speaker) || !speaker->reality)
  {
    return;
  }
  REALITY *reality = speaker->reality;
  uint32_t sequence = speaker->chatsequence++;
  int textlen = (int)strlen(done->text);

  for(int i = 0; i < reality->participantcount; i++)
  {
    WSSESSION *peer = reality->participants[i];
    if(peer == speaker)
    {
      continue;
    }
    if(!REALITY_CANHEAR(reality, speaker, peer, NULL))
    {
      continue;
    }
    /* Partials stream to clones (Brains) as they arrive;
       humans get the final transcript as subtitles. */
    if(WSSESSION_ISCLONE(peer) || done->final)
    {
      APP_SENDCHAT(v, peer, speaker, done->text, textlen, sequence);
    }
  }

  if(done->final)
  {
    WSSESSION *clone = speaker->sttclone;
    if(clone && APP_SESSIONALIVE(v, clone) && clone->reality == reality)
    {
      SPEECH_CREDITSTT(v->speech, clone, done->seconds);
      APP_FLUSHUSAGE(v, clone);
    }
    speaker->sttclone = NULL;
  }
}

static void APP_ONTTS(APP *v, SPEECHDONE *done)
{
  WSSESSION *clone = done->session;
  if(!APP_SESSIONALIVE(v, clone) || !clone->reality)
  {
    return;
  }

  /* Realtime pacing (2026-12-25): the sentence is NOT
     blasted to listeners in one burst anymore. It queues
     for APP_PACEPLAYBACK, which plays it out at 50 Hz;
     speaking state, endstream relay and the usage flush
     all move to the playback's real end. Ownership of
     done->pcm passes to the playback queue. */
  APP_ENQUEUEPCM(v, clone, done->pcm, done->samples, done->utteranceend);
  done->pcm = NULL;
}

APP *APP_CREATE(const char *apibase, const char *cortexbase, const char *cortexapikey, const char *sttlanguage, BOOL subtitles)
{
  APP *v = malloc(sizeof(APP));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(APP));
  v->subtitles = subtitles;
  v->lasttick = APP_NOW();
  v->hellowindowstart = v->lasttick;

  v->api = YVONTAAPI_CREATE(apibase);
  if(!v->api)
  {
    free(v);
    return NULL;
  }
  v->speech = SPEECH_CREATE(cortexbase, cortexapikey, sttlanguage);
  if(!v->speech)
  {
    YVONTAAPI_DESTROY(v->api);
    free(v);
    return NULL;
  }
  return v;
}

void APP_DESTROY(APP *v)
{
  if(!v)
  {
    return;
  }
  for(int i = 0; i < APP_MAXPLAYBACK; i++)
  {
    if(v->playback[i].session)
    {
      APP_CLEARPLAYBACK(v, i);
    }
  }
  for(int i = 0; i < v->realitycount; i++)
  {
    REALITY_DESTROY(v->realities[i]);
  }
  SPEECH_DESTROY(v->speech);
  YVONTAAPI_DESTROY(v->api);
  free(v);
}

void APP_DATA(APP *v, WEBSOCKETSERVER *ws, WSSESSION *session, BUSPACKAGE *bp)
{
  v->ws = ws;

  if(!BUSPACKAGE_VALIDATE(bp))
  {
    APP_VIOLATION(v, session, "invalid package");
    return;
  }

  if(bp->type == BUSPACKAGEMT_HELLO)
  {
    APP_HELLO(v, session, bp);
    return;
  }

  if(!session->authenticated)
  {
    APP_VIOLATION(v, session, "package before hello");
    return;
  }

  switch(bp->type)
  {
    case BUSPACKAGEMT_BYE:
      APP_LEAVE(v, session);
      APP_CLOSESESSION(session);
      break;

    case BUSPACKAGEMT_MOVEMENT:
    {
      if(session->canmove && bp->payloadlen == sizeof(BUSPACKAGEMOVEINPUT))
      {
        BUSPACKAGEMOVEINPUT *input = (BUSPACKAGEMOVEINPUT *)bp->payload;
        float inputx = input->inputx;
        float inputz = input->inputz;
        if(inputx < -1.0f) inputx = -1.0f;
        if(inputx > 1.0f) inputx = 1.0f;
        if(inputz < -1.0f) inputz = -1.0f;
        if(inputz > 1.0f) inputz = 1.0f;
        session->inputx = inputx;
        session->inputz = inputz;
        session->inputheading = input->heading;
        session->inputstate = input->state;
        /* The jump flag latches until the tick consumes
           it: a following intent without the flag must
           not clear a press the tick has not seen yet.
           Senders that predate the flag zero reserved
           and simply never jump. */
        if(input->reserved[0] & BUSPACKAGEINPUTFLAG_JUMP)
        {
          session->inputjump = TRUE;
        }
      }
      break;
    }

    case BUSPACKAGEMT_PCM:
      if(WSSESSION_ISCLONE(session))
      {
        /* Brains normally sends no PCM (design 7.4); clone
           speech arrives as text and is synthesised here. */
        APP_VIOLATION(v, session, "pcm from clone");
      }
      else
      {
        APP_PCMFROMHUMAN(v, session, bp);
      }
      break;

    case BUSPACKAGEMT_CHAT:
      if(WSSESSION_ISCLONE(session))
      {
        APP_CHATFROMCLONE(v, session, bp);
      }
      else
      {
        APP_CHATFROMHUMAN(v, session, bp);
      }
      break;

    case BUSPACKAGEMT_ENDSTREAM:
      APP_ENDSTREAM(v, session);
      break;

    case BUSPACKAGEMT_PING:
    {
      BUSPACKAGE pong;
      BUSPACKAGE_INIT(&pong, BUSPACKAGEMT_PONG, ++v->serial, NULL, 0);
      WEBSOCKETSERVER_QUEUE(v->ws, session, &pong);
      break;
    }

    case BUSPACKAGEMT_RECORDING:
      /* Accepted and ignored: recording is a client-side
         concern in this design. */
      break;

    default:
      APP_VIOLATION(v, session, "unexpected package type");
      break;
  }
}

void APP_CLOSED(APP *v, WSSESSION *session)
{
  if(session->reality || session->authenticated)
  {
    APP_LEAVE(v, session);
  }
  else
  {
    SPEECH_FORGET(v->speech, session);
  }
}

void APP_TICK(APP *v, WEBSOCKETSERVER *ws)
{
  v->ws = ws;

  YVONTAAPIDONE apidone;
  while(YVONTAAPI_POLL(v->api, &apidone))
  {
    if(apidone.kind == YVONTAAPIDONE_RESOLVE)
    {
      APP_ONRESOLVE(v, &apidone);
    }
    else if(apidone.kind == YVONTAAPIDONE_MAP)
    {
      APP_ONMAP(v, &apidone);
    }
    else if(apidone.kind == YVONTAAPIDONE_USAGE)
    {
      if(!apidone.ok)
      {
        E("usage report failed (code %d)", apidone.code);
      }
      free(apidone.geometry);
    }
  }

  SPEECHDONE speechdone;
  while(SPEECH_POLL(v->speech, &speechdone))
  {
    if(speechdone.kind == SPEECHDONE_TEXT && speechdone.text)
    {
      APP_ONTEXT(v, &speechdone);
    }
    else if(speechdone.kind == SPEECHDONE_PCM && speechdone.pcm)
    {
      APP_ONTTS(v, &speechdone);
    }
    free(speechdone.text);
    free(speechdone.pcm);
  }

  double now = APP_NOW();

  /* Paced TTS playback runs on every loop pass (the loop
     wakes at least every ~10 ms via the websocket service),
     not on the 10 Hz reality gate below. */
  APP_PACEPLAYBACK(v, now);

  if(now - v->lasttick < (double)REALITY_TICKSECONDS)
  {
    return;
  }
  float dt = (float)(now - v->lasttick);
  v->lasttick = now;

  for(int r = 0; r < v->realitycount; r++)
  {
    REALITY *reality = v->realities[r];
    REALITY_TICK(reality, dt);

    for(int i = 0; i < reality->participantcount; i++)
    {
      WSSESSION *session = reality->participants[i];

      BUSPACKAGE bp;
      REALITY_NEARBYUPDATE(reality, session, &bp, ++v->serial);
      uint64_t hash = 1469598103934665603ULL;
      for(uint32_t b = 0; b < bp.payloadlen; b++)
      {
        hash ^= bp.payload[b];
        hash *= 1099511628211ULL;
      }
      if(hash != session->lastnearbyhash)
      {
        session->lastnearbyhash = hash;
        WEBSOCKETSERVER_QUEUE(v->ws, session, &bp);
      }

      if(session->speaking && now - session->lastvoiceat > 2.0 && !SPEECH_TTSACTIVE(v->speech, session) && !APP_PLAYBACKACTIVE(v, session))
      {
        session->speaking = FALSE;
        APP_BROADCASTSPEAKING(v, session);
      }
    }
  }
}
