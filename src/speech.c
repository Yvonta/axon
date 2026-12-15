#include "speech.h"

#include <curl/curl.h>
#include <cjson/cJSON.h>

#define SPEECH_PARTIALSAMPLES 24000 /* 1.5 s of audio */
#define SPEECH_MAXUTTERANCE (SPEECH_SAMPLERATE * 60)

typedef struct speechjob
{
  int kind; /* SPEECHDONE_TEXT = STT, SPEECHDONE_PCM = TTS */
  WSSESSION *session;
  int16_t *pcm;
  int samples;
  BOOL final;
  int utterance;
  char *text;
  char voiceid[128];
  int generation;
  struct speechjob *next;
} SPEECHJOB;

typedef struct speechdoneitem
{
  SPEECHDONE done;
  struct speechdoneitem *next;
} SPEECHDONEITEM;

static int SPEECH_FINDSPEAKER(SPEECH *v, WSSESSION *session)
{
  for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
  {
    if(v->speakers[i].session == session)
    {
      return i;
    }
  }
  for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
  {
    if(v->speakers[i].session == NULL)
    {
      v->speakers[i].session = session;
      return i;
    }
  }
  return -1;
}

static int SPEECH_FINDCLONE(SPEECH *v, WSSESSION *session)
{
  for(int i = 0; i < SPEECH_MAXCLONES; i++)
  {
    if(v->clones[i].session == session)
    {
      return i;
    }
  }
  for(int i = 0; i < SPEECH_MAXCLONES; i++)
  {
    if(v->clones[i].session == NULL)
    {
      v->clones[i].session = session;
      return i;
    }
  }
  return -1;
}

static void SPEECH_PUSHJOB(SPEECH *v, SPEECHJOB *job)
{
  pthread_mutex_lock(&v->mutex);
  job->next = NULL;
  if(v->jobtail)
  {
    ((SPEECHJOB *)v->jobtail)->next = job;
  }
  else
  {
    v->jobhead = job;
  }
  v->jobtail = job;
  pthread_cond_signal(&v->cond);
  pthread_mutex_unlock(&v->mutex);
}

static void SPEECH_PUSHDONE(SPEECH *v, SPEECHDONE *done)
{
  SPEECHDONEITEM *item = malloc(sizeof(SPEECHDONEITEM));
  if(!item)
  {
    free(done->text);
    free(done->pcm);
    return;
  }
  item->done = *done;
  item->next = NULL;

  pthread_mutex_lock(&v->mutex);
  if(v->donetail)
  {
    ((SPEECHDONEITEM *)v->donetail)->next = item;
  }
  else
  {
    v->donehead = item;
  }
  v->donetail = item;
  pthread_mutex_unlock(&v->mutex);
}

/* Is this session still known to the speech module? Workers
   check before posting a result for a session that may have
   left (SPEECH_FORGET clears the state). */
static BOOL SPEECH_KNOWN(SPEECH *v, WSSESSION *session, BOOL clone)
{
  BOOL known = FALSE;
  pthread_mutex_lock(&v->mutex);
  if(clone)
  {
    for(int i = 0; i < SPEECH_MAXCLONES; i++)
    {
      if(v->clones[i].session == session) known = TRUE;
    }
  }
  else
  {
    for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
    {
      if(v->speakers[i].session == session) known = TRUE;
    }
  }
  pthread_mutex_unlock(&v->mutex);
  return known;
}

typedef struct
{
  char *data;
  size_t len;
  size_t cap;
  long status;
} SPEECHRESPONSE;

static size_t SPEECH_WRITECALLBACK(void *contents, size_t size, size_t nmemb, void *userp)
{
  size_t realsize = size * nmemb;
  SPEECHRESPONSE *response = (SPEECHRESPONSE *)userp;

  if(response->len + realsize + 1 > response->cap)
  {
    size_t newcap = (response->len + realsize + 1) * 2 + 1024;
    char *newdata = realloc(response->data, newcap);
    if(!newdata)
    {
      return 0;
    }
    response->data = newdata;
    response->cap = newcap;
  }
  memcpy(response->data + response->len, contents, realsize);
  response->len += realsize;
  response->data[response->len] = '\0';
  return realsize;
}

/* Build a WAV (PCM s16le mono 16000) around samples. */
static unsigned char *SPEECH_MAKEWAV(const int16_t *pcm, int samples, size_t *outlen)
{
  size_t datalen = (size_t)samples * 2;
  unsigned char *wav = malloc(44 + datalen);
  if(!wav)
  {
    return NULL;
  }
  memcpy(wav, "RIFF", 4);
  uint32_t chunksize = (uint32_t)(36 + datalen);
  memcpy(wav + 4, &chunksize, 4);
  memcpy(wav + 8, "WAVEfmt ", 8);
  uint32_t sub1 = 16;
  memcpy(wav + 16, &sub1, 4);
  uint16_t audioformat = 1, channels = 1, bits = 16;
  uint32_t samplerate = SPEECH_SAMPLERATE, byterate = SPEECH_SAMPLERATE * 2;
  uint16_t blockalign = 2;
  memcpy(wav + 20, &audioformat, 2);
  memcpy(wav + 22, &channels, 2);
  memcpy(wav + 24, &samplerate, 4);
  memcpy(wav + 28, &byterate, 4);
  memcpy(wav + 32, &blockalign, 2);
  memcpy(wav + 34, &bits, 2);
  memcpy(wav + 36, "data", 4);
  uint32_t sub2 = (uint32_t)datalen;
  memcpy(wav + 40, &sub2, 4);
  memcpy(wav + 44, pcm, datalen);
  *outlen = 44 + datalen;
  return wav;
}

/* Whisper-shaped STT on Cortex: multipart WAV upload,
   {"text": ...} back. Returns a malloc'd text or NULL. */
static char *SPEECH_DOSTT(SPEECH *v, const int16_t *pcm, int samples)
{
  size_t wavlen = 0;
  unsigned char *wav = SPEECH_MAKEWAV(pcm, samples, &wavlen);
  if(!wav)
  {
    return NULL;
  }

  char url[600];
  snprintf(url, sizeof(url), "%s/v1/audio/transcriptions", v->cortexbase);

  SPEECHRESPONSE response;
  memset(&response, 0, sizeof(response));

  CURL *curl = curl_easy_init();
  if(!curl)
  {
    free(wav);
    return NULL;
  }

  curl_mime *mime = curl_mime_init(curl);
  curl_mimepart *part = curl_mime_addpart(mime);
  curl_mime_name(part, "file");
  curl_mime_data(part, (const char *)wav, wavlen);
  curl_mime_filename(part, "audio.wav");
  curl_mime_type(part, "audio/wav");
  part = curl_mime_addpart(mime);
  curl_mime_name(part, "model");
  curl_mime_data(part, "whisper-1", CURL_ZERO_TERMINATED);

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SPEECH_WRITECALLBACK);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);

  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  curl_mime_free(mime);
  curl_easy_cleanup(curl);
  free(wav);

  if(rc != CURLE_OK || response.status != 200 || !response.data)
  {
    free(response.data);
    return NULL;
  }

  char *text = NULL;
  cJSON *json = cJSON_Parse(response.data);
  if(json)
  {
    cJSON *textitem = cJSON_GetObjectItemCaseSensitive(json, "text");
    if(textitem && cJSON_IsString(textitem))
    {
      text = strdup(textitem->valuestring);
    }
    cJSON_Delete(json);
  }
  free(response.data);
  return text;
}

/* Chatterbox TTS on Cortex: JSON {text, voice} in, raw PCM
   16000 s16le out (a WAV body is accepted too and unwrapped). */
static int16_t *SPEECH_DOTTS(SPEECH *v, const char *text, const char *voiceid, int *outsamples)
{
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "text", text);
  if(voiceid && voiceid[0])
  {
    cJSON_AddStringToObject(root, "voice", voiceid);
  }
  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if(!body)
  {
    return NULL;
  }

  char url[600];
  snprintf(url, sizeof(url), "%s/api/v1/tts/stream", v->cortexbase);

  SPEECHRESPONSE response;
  memset(&response, 0, sizeof(response));

  CURL *curl = curl_easy_init();
  if(!curl)
  {
    free(body);
    return NULL;
  }

  struct curl_slist *headers = NULL;
  headers = curl_slist_append(headers, "Content-Type: application/json");

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SPEECH_WRITECALLBACK);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);

  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  free(body);

  if(rc != CURLE_OK || response.status != 200 || !response.data || response.len < 2)
  {
    free(response.data);
    return NULL;
  }

  unsigned char *data = (unsigned char *)response.data;
  size_t offset = 0;
  size_t datalen = response.len;
  if(datalen > 44 && memcmp(data, "RIFF", 4) == 0)
  {
    /* Find the data chunk and use only its payload. */
    size_t pos = 12;
    while(pos + 8 <= datalen)
    {
      uint32_t chunklen;
      memcpy(&chunklen, data + pos + 4, 4);
      if(memcmp(data + pos, "data", 4) == 0)
      {
        offset = pos + 8;
        datalen = chunklen <= datalen - offset ? chunklen : datalen - offset;
        break;
      }
      pos += 8 + chunklen;
    }
  }

  int samples = (int)(datalen / 2);
  int16_t *pcm = malloc(sizeof(int16_t) * (samples > 0 ? samples : 1));
  if(!pcm)
  {
    free(response.data);
    return NULL;
  }
  memcpy(pcm, data + offset, (size_t)samples * 2);
  free(response.data);

  *outsamples = samples;
  return pcm;
}

static void *SPEECH_WORKER(void *arg)
{
  SPEECH *v = (SPEECH *)arg;

  for(;;)
  {
    pthread_mutex_lock(&v->mutex);
    while(!v->jobhead && !v->workerstop)
    {
      pthread_cond_wait(&v->cond, &v->mutex);
    }
    if(v->workerstop && !v->jobhead)
    {
      pthread_mutex_unlock(&v->mutex);
      break;
    }
    SPEECHJOB *job = (SPEECHJOB *)v->jobhead;
    v->jobhead = job->next;
    if(!v->jobhead)
    {
      v->jobtail = NULL;
    }
    pthread_mutex_unlock(&v->mutex);

    if(job->kind == SPEECHDONE_TEXT)
    {
      char *text = SPEECH_DOSTT(v, job->pcm, job->samples);
      if(!job->final)
      {
        pthread_mutex_lock(&v->mutex);
        for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
        {
          if(v->speakers[i].session == job->session)
          {
            v->speakers[i].partialinflight = FALSE;
          }
        }
        pthread_mutex_unlock(&v->mutex);
      }
      if(text && SPEECH_KNOWN(v, job->session, FALSE))
      {
        SPEECHDONE done;
        memset(&done, 0, sizeof(done));
        done.kind = SPEECHDONE_TEXT;
        done.session = job->session;
        done.text = text;
        done.final = job->final;
        done.seconds = (double)job->samples / SPEECH_SAMPLERATE;
        SPEECH_PUSHDONE(v, &done);
        text = NULL;
      }
      free(text);
    }
    else if(job->kind == SPEECHDONE_PCM)
    {
      int samples = 0;
      int16_t *pcm = SPEECH_DOTTS(v, job->text, job->voiceid, &samples);
      BOOL current = FALSE;
      pthread_mutex_lock(&v->mutex);
      int index = SPEECH_FINDCLONE(v, job->session);
      if(index >= 0 && v->clones[index].generation == job->generation)
      {
        current = TRUE;
      }
      pthread_mutex_unlock(&v->mutex);

      if(pcm && current && SPEECH_KNOWN(v, job->session, TRUE))
      {
        SPEECHDONE done;
        memset(&done, 0, sizeof(done));
        done.kind = SPEECHDONE_PCM;
        done.session = job->session;
        done.pcm = pcm;
        done.samples = samples;
        done.sentenceend = TRUE;
        done.utteranceend = job->final;
        SPEECH_PUSHDONE(v, &done);
        pcm = NULL;
      }
      free(pcm);
    }

    free(job->pcm);
    free(job->text);
    free(job);
  }

  return NULL;
}

SPEECH *SPEECH_CREATE(const char *cortexbase)
{
  SPEECH *v = malloc(sizeof(SPEECH));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(SPEECH));
  if(cortexbase)
  {
    snprintf(v->cortexbase, sizeof(v->cortexbase), "%s", cortexbase);
    size_t len = strlen(v->cortexbase);
    if(len > 0 && v->cortexbase[len - 1] == '/')
    {
      v->cortexbase[len - 1] = '\0';
    }
  }
  v->enabled = v->cortexbase[0] != '\0';

  pthread_mutex_init(&v->mutex, NULL);
  pthread_cond_init(&v->cond, NULL);

  if(v->enabled)
  {
    if(pthread_create(&v->worker, NULL, SPEECH_WORKER, v) != 0)
    {
      free(v);
      return NULL;
    }
  }
  else
  {
    E("speech: no Cortex base url configured (cortexbaseurl); speech conversion disabled, text-only degradation");
  }

  return v;
}

void SPEECH_DESTROY(SPEECH *v)
{
  if(!v)
  {
    return;
  }

  if(v->enabled)
  {
    pthread_mutex_lock(&v->mutex);
    v->workerstop = TRUE;
    pthread_cond_signal(&v->cond);
    pthread_mutex_unlock(&v->mutex);
    pthread_join(v->worker, NULL);
  }

  SPEECHJOB *job = (SPEECHJOB *)v->jobhead;
  while(job)
  {
    SPEECHJOB *next = job->next;
    free(job->pcm);
    free(job->text);
    free(job);
    job = next;
  }
  SPEECHDONEITEM *item = (SPEECHDONEITEM *)v->donehead;
  while(item)
  {
    SPEECHDONEITEM *next = item->next;
    free(item->done.text);
    free(item->done.pcm);
    free(item);
    item = next;
  }
  for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
  {
    free(v->speakers[i].buffer);
  }

  pthread_mutex_destroy(&v->mutex);
  pthread_cond_destroy(&v->cond);
  free(v);
}

void SPEECH_PCMIN(SPEECH *v, WSSESSION *session, const int16_t *pcm, int samples)
{
  if(!v || !v->enabled || !session || !pcm || samples <= 0)
  {
    return;
  }

  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDSPEAKER(v, session);
  if(index < 0)
  {
    pthread_mutex_unlock(&v->mutex);
    return;
  }

  if(v->speakers[index].samples + (size_t)samples > v->speakers[index].cap)
  {
    size_t newcap = (v->speakers[index].samples + (size_t)samples) * 2 + 4096;
    if(newcap > SPEECH_MAXUTTERANCE)
    {
      newcap = SPEECH_MAXUTTERANCE;
    }
    if(v->speakers[index].samples + (size_t)samples > newcap)
    {
      /* Utterance at the cap: drop the audio, the endstream
         final will transcribe what is buffered. */
      pthread_mutex_unlock(&v->mutex);
      return;
    }
    int16_t *newbuffer = realloc(v->speakers[index].buffer, sizeof(int16_t) * newcap);
    if(!newbuffer)
    {
      pthread_mutex_unlock(&v->mutex);
      return;
    }
    v->speakers[index].buffer = newbuffer;
    v->speakers[index].cap = newcap;
  }

  memcpy(v->speakers[index].buffer + v->speakers[index].samples, pcm, sizeof(int16_t) * (size_t)samples);
  v->speakers[index].samples += (size_t)samples;
  v->speakers[index].active = TRUE;

  BOOL needpartial = !v->speakers[index].partialinflight &&
                     (v->speakers[index].samples - v->speakers[index].lastpartialsamples) >= SPEECH_PARTIALSAMPLES;
  int utterance = v->speakers[index].utterance;
  size_t buffersamples = v->speakers[index].samples;
  int16_t *copy = NULL;
  if(needpartial)
  {
    copy = malloc(sizeof(int16_t) * buffersamples);
    if(copy)
    {
      memcpy(copy, v->speakers[index].buffer, sizeof(int16_t) * buffersamples);
      v->speakers[index].partialinflight = TRUE;
      v->speakers[index].lastpartialsamples = buffersamples;
    }
  }
  pthread_mutex_unlock(&v->mutex);

  if(copy)
  {
    SPEECHJOB *job = malloc(sizeof(SPEECHJOB));
    if(!job)
    {
      free(copy);
      return;
    }
    memset(job, 0, sizeof(SPEECHJOB));
    job->kind = SPEECHDONE_TEXT;
    job->session = session;
    job->pcm = copy;
    job->samples = (int)buffersamples;
    job->final = FALSE;
    job->utterance = utterance;
    SPEECH_PUSHJOB(v, job);
  }
}

void SPEECH_ENDUTTERANCE(SPEECH *v, WSSESSION *session)
{
  if(!v || !session)
  {
    return;
  }

  int16_t *copy = NULL;
  int samples = 0;
  int utterance = 0;

  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDSPEAKER(v, session);
  if(index >= 0 && v->speakers[index].samples > 0)
  {
    samples = (int)v->speakers[index].samples;
    utterance = v->speakers[index].utterance;
    copy = malloc(sizeof(int16_t) * (size_t)samples);
    if(copy)
    {
      memcpy(copy, v->speakers[index].buffer, sizeof(int16_t) * (size_t)samples);
    }
    v->speakers[index].samples = 0;
    v->speakers[index].lastpartialsamples = 0;
    v->speakers[index].active = FALSE;
    v->speakers[index].utterance++;
  }
  pthread_mutex_unlock(&v->mutex);

  if(!v->enabled)
  {
    free(copy);
    return;
  }
  if(!copy)
  {
    return;
  }

  SPEECHJOB *job = malloc(sizeof(SPEECHJOB));
  if(!job)
  {
    free(copy);
    return;
  }
  memset(job, 0, sizeof(SPEECHJOB));
  job->kind = SPEECHDONE_TEXT;
  job->session = session;
  job->pcm = copy;
  job->samples = samples;
  job->final = TRUE;
  job->utterance = utterance;
  SPEECH_PUSHJOB(v, job);
}

static void SPEECH_QUEUESENTENCE(SPEECH *v, WSSESSION *session, const char *sentence, BOOL last, int generation)
{
  SPEECHJOB *job = malloc(sizeof(SPEECHJOB));
  if(!job)
  {
    return;
  }
  memset(job, 0, sizeof(SPEECHJOB));
  job->kind = SPEECHDONE_PCM;
  job->session = session;
  job->text = strdup(sentence);
  job->final = last;
  job->generation = generation;
  snprintf(job->voiceid, sizeof(job->voiceid), "%s", session->voiceid);

  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  if(index >= 0)
  {
    v->clones[index].ttschars += (long long)strlen(sentence);
  }
  pthread_mutex_unlock(&v->mutex);

  SPEECH_PUSHJOB(v, job);
}

void SPEECH_SAYTEXT(SPEECH *v, WSSESSION *session, const char *text, BOOL utteranceend)
{
  if(!v || !v->enabled || !session || !text)
  {
    return;
  }

  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  if(index < 0)
  {
    pthread_mutex_unlock(&v->mutex);
    return;
  }
  v->clones[index].active = TRUE;
  int generation = v->clones[index].generation;

  size_t current = strlen(v->clones[index].pending);
  size_t add = strlen(text);
  if(current + add >= sizeof(v->clones[index].pending))
  {
    add = sizeof(v->clones[index].pending) - current - 1;
  }
  memcpy(v->clones[index].pending + current, text, add);
  v->clones[index].pending[current + add] = '\0';

  /* Split off complete sentences (. ! ? followed by space or
     end); the remainder stays pending for the next chunk. */
  char sentences[16][1024];
  int sentencecount = 0;
  char *pending = v->clones[index].pending;
  for(;;)
  {
    char *cut = NULL;
    for(char *p = pending; *p; p++)
    {
      if((*p == '.' || *p == '!' || *p == '?') && (p[1] == ' ' || p[1] == '\0'))
      {
        cut = p;
        break;
      }
    }
    if(!cut || sentencecount >= 16)
    {
      break;
    }
    size_t len = (size_t)(cut - pending) + 1;
    if(len >= sizeof(sentences[0]))
    {
      len = sizeof(sentences[0]) - 1;
    }
    memcpy(sentences[sentencecount], pending, len);
    sentences[sentencecount][len] = '\0';
    sentencecount++;
    char *rest = pending + (cut - pending) + 1;
    while(*rest == ' ')
    {
      rest++;
    }
    memmove(pending, rest, strlen(rest) + 1);
  }

  char tail[1024];
  tail[0] = '\0';
  BOOL hastail = FALSE;
  if(utteranceend && pending[0])
  {
    size_t taillen = strlen(pending);
    if(taillen > sizeof(tail) - 1)
    {
      taillen = sizeof(tail) - 1;
    }
    memcpy(tail, pending, taillen);
    tail[taillen] = '\0';
    pending[0] = '\0';
    hastail = TRUE;
    v->clones[index].active = FALSE;
  }
  pthread_mutex_unlock(&v->mutex);

  for(int i = 0; i < sentencecount; i++)
  {
    BOOL last = utteranceend && !hastail && i == sentencecount - 1;
    SPEECH_QUEUESENTENCE(v, session, sentences[i], last, generation);
  }
  if(hastail)
  {
    SPEECH_QUEUESENTENCE(v, session, tail, TRUE, generation);
  }
  if(utteranceend && sentencecount == 0 && !hastail)
  {
    /* An utterance with no text at all still closes cleanly:
       nothing to synthesise. */
  }
}

void SPEECH_STOPTTS(SPEECH *v, WSSESSION *session)
{
  if(!v || !session)
  {
    return;
  }

  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  if(index >= 0)
  {
    v->clones[index].generation++;
    v->clones[index].pending[0] = '\0';
    v->clones[index].active = FALSE;
  }

  /* Drop this clone's undistributed PCM results. */
  SPEECHDONEITEM **link = (SPEECHDONEITEM **)&v->donehead;
  SPEECHDONEITEM *item = (SPEECHDONEITEM *)v->donehead;
  SPEECHDONEITEM *last = NULL;
  while(item)
  {
    SPEECHDONEITEM *next = item->next;
    if(item->done.kind == SPEECHDONE_PCM && item->done.session == session)
    {
      *link = next;
      free(item->done.pcm);
      free(item->done.text);
      free(item);
    }
    else
    {
      link = &item->next;
      last = item;
    }
    item = next;
  }
  v->donetail = last;
  pthread_mutex_unlock(&v->mutex);
}

BOOL SPEECH_TTSACTIVE(SPEECH *v, WSSESSION *session)
{
  if(!v || !session)
  {
    return FALSE;
  }
  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  BOOL active = index >= 0 && v->clones[index].active;
  pthread_mutex_unlock(&v->mutex);
  return active;
}

void SPEECH_CREDITSTT(SPEECH *v, WSSESSION *session, double seconds)
{
  if(!v || !session || seconds <= 0)
  {
    return;
  }
  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  if(index >= 0)
  {
    v->clones[index].sttseconds += (long long)(seconds + 0.5);
  }
  pthread_mutex_unlock(&v->mutex);
}

void SPEECH_TAKEUSAGE(SPEECH *v, WSSESSION *session, long long *sttseconds, long long *ttschars)
{
  *sttseconds = 0;
  *ttschars = 0;
  if(!v || !session)
  {
    return;
  }
  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  if(index >= 0)
  {
    *sttseconds = v->clones[index].sttseconds;
    *ttschars = v->clones[index].ttschars;
    v->clones[index].sttseconds = 0;
    v->clones[index].ttschars = 0;
  }
  pthread_mutex_unlock(&v->mutex);
}

void SPEECH_FORGET(SPEECH *v, WSSESSION *session)
{
  if(!v || !session)
  {
    return;
  }

  SPEECH_STOPTTS(v, session);

  pthread_mutex_lock(&v->mutex);
  int sindex = SPEECH_FINDSPEAKER(v, session);
  if(sindex >= 0 && v->speakers[sindex].session == session)
  {
    free(v->speakers[sindex].buffer);
    memset(&v->speakers[sindex], 0, sizeof(v->speakers[sindex]));
  }
  int cindex = SPEECH_FINDCLONE(v, session);
  if(cindex >= 0 && v->clones[cindex].session == session)
  {
    memset(&v->clones[cindex], 0, sizeof(v->clones[cindex]));
  }

  /* Drop queued (not yet distributed) results for it too. */
  SPEECHDONEITEM **link = (SPEECHDONEITEM **)&v->donehead;
  SPEECHDONEITEM *item = (SPEECHDONEITEM *)v->donehead;
  SPEECHDONEITEM *last = NULL;
  while(item)
  {
    SPEECHDONEITEM *next = item->next;
    if(item->done.session == session)
    {
      *link = next;
      free(item->done.text);
      free(item->done.pcm);
      free(item);
    }
    else
    {
      link = &item->next;
      last = item;
    }
    item = next;
  }
  v->donetail = last;
  pthread_mutex_unlock(&v->mutex);
}

BOOL SPEECH_POLL(SPEECH *v, SPEECHDONE *done)
{
  if(!v || !done)
  {
    return FALSE;
  }

  pthread_mutex_lock(&v->mutex);
  SPEECHDONEITEM *item = (SPEECHDONEITEM *)v->donehead;
  if(item)
  {
    v->donehead = item->next;
    if(!v->donehead)
    {
      v->donetail = NULL;
    }
  }
  pthread_mutex_unlock(&v->mutex);

  if(!item)
  {
    return FALSE;
  }

  *done = item->done;
  free(item);
  return TRUE;
}
