#include "speech.h"

#include <curl/curl.h>
#include <cjson/cJSON.h>
#include <poll.h>
#include <unistd.h>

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
  char voicesampleref[512];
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

/* Cortex requires the header "API-Key: <key>" on every call
   (its FastAPI app has a global key check, 401 without it).
   The key comes from config and is never logged. When no key
   is configured, no header is sent (a keyless Cortex on a
   trusted local network, and the test double, still work). */
static struct curl_slist *SPEECH_HEADERS(SPEECH *v, struct curl_slist *headers)
{
  if(v->cortexapikey[0])
  {
    char line[600];
    snprintf(line, sizeof(line), "API-Key: %s", v->cortexapikey);
    headers = curl_slist_append(headers, line);
  }
  return headers;
}

typedef struct
{
  unsigned char *data;
  size_t len;
  size_t cap;
} SPEECHBYTES;

static size_t SPEECH_BYTECALLBACK(void *contents, size_t size, size_t nmemb, void *userp)
{
  size_t realsize = size * nmemb;
  SPEECHBYTES *bytes = (SPEECHBYTES *)userp;

  if(bytes->len + realsize > bytes->cap)
  {
    size_t newcap = (bytes->len + realsize) * 2 + 1024;
    unsigned char *newdata = realloc(bytes->data, newcap);
    if(!newdata)
    {
      return 0;
    }
    bytes->data = newdata;
    bytes->cap = newcap;
  }
  memcpy(bytes->data + bytes->len, contents, realsize);
  bytes->len += realsize;
  return realsize;
}

/* Fetch a clone's voice sample once: the voicesampleref from
   user resolve is either an http(s) URL or a file path on
   this machine. Returns malloc'd bytes or NULL (the clone
   then speaks with Cortex's default voice). */
static unsigned char *SPEECH_FETCHSAMPLE(const char *ref, size_t *outlen)
{
  *outlen = 0;
  if(strncmp(ref, "http://", 7) == 0 || strncmp(ref, "https://", 8) == 0)
  {
    SPEECHBYTES bytes;
    memset(&bytes, 0, sizeof(bytes));
    CURL *curl = curl_easy_init();
    if(!curl)
    {
      return NULL;
    }
    curl_easy_setopt(curl, CURLOPT_URL, ref);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SPEECH_BYTECALLBACK);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if(rc != CURLE_OK || status != 200 || bytes.len == 0)
    {
      free(bytes.data);
      return NULL;
    }
    *outlen = bytes.len;
    return bytes.data;
  }

  FILE *file = fopen(ref, "rb");
  if(!file)
  {
    return NULL;
  }
  SPEECHBYTES bytes;
  memset(&bytes, 0, sizeof(bytes));
  unsigned char chunk[8192];
  size_t read;
  while((read = fread(chunk, 1, sizeof(chunk), file)) > 0)
  {
    if(bytes.len + read > bytes.cap)
    {
      size_t newcap = (bytes.len + read) * 2 + 1024;
      unsigned char *newdata = realloc(bytes.data, newcap);
      if(!newdata)
      {
        fclose(file);
        free(bytes.data);
        return NULL;
      }
      bytes.data = newdata;
      bytes.cap = newcap;
    }
    memcpy(bytes.data + bytes.len, chunk, read);
    bytes.len += read;
  }
  fclose(file);
  if(bytes.len == 0)
  {
    free(bytes.data);
    return NULL;
  }
  *outlen = bytes.len;
  return bytes.data;
}

/* The clone's cached voice sample, fetched on first use.
   Worker-thread only; the cache lives in the clone state. */
static unsigned char *SPEECH_VOICESAMPLE(SPEECH *v, WSSESSION *session, const char *ref, size_t *outlen, char *filename, int filename_size)
{
  *outlen = 0;
  filename[0] = '\0';
  if(!ref || !ref[0])
  {
    return NULL;
  }

  pthread_mutex_lock(&v->mutex);
  int index = SPEECH_FINDCLONE(v, session);
  if(index < 0)
  {
    pthread_mutex_unlock(&v->mutex);
    return NULL;
  }
  if(strcmp(v->clones[index].voiceref, ref) != 0)
  {
    free(v->clones[index].voicebytes);
    v->clones[index].voicebytes = NULL;
    v->clones[index].voicelen = 0;
    v->clones[index].voicetried = FALSE;
    snprintf(v->clones[index].voiceref, sizeof(v->clones[index].voiceref), "%s", ref);
  }
  BOOL tried = v->clones[index].voicetried;
  unsigned char *cached = v->clones[index].voicebytes;
  size_t cachedlen = v->clones[index].voicelen;
  pthread_mutex_unlock(&v->mutex);

  if(!tried)
  {
    size_t len = 0;
    unsigned char *bytes = SPEECH_FETCHSAMPLE(ref, &len);
    pthread_mutex_lock(&v->mutex);
    index = SPEECH_FINDCLONE(v, session);
    if(index >= 0 && strcmp(v->clones[index].voiceref, ref) == 0)
    {
      v->clones[index].voicebytes = bytes;
      v->clones[index].voicelen = len;
      v->clones[index].voicetried = TRUE;
      cached = bytes;
      cachedlen = len;
    }
    else
    {
      free(bytes);
      cached = NULL;
      cachedlen = 0;
    }
    pthread_mutex_unlock(&v->mutex);
  }

  if(!cached || cachedlen == 0)
  {
    return NULL;
  }

  /* Cortex stores the upload under its filename's suffix;
     keep a plausible audio suffix from the ref. */
  const char *ext = strrchr(ref, '.');
  if(!ext || strlen(ext) > 8 ||
     (strcmp(ext, ".wav") != 0 && strcmp(ext, ".mp3") != 0 &&
      strcmp(ext, ".ogg") != 0 && strcmp(ext, ".flac") != 0))
  {
    ext = ".wav";
  }
  snprintf(filename, (size_t)filename_size, "voice%s", ext);

  unsigned char *copy = malloc(cachedlen);
  if(!copy)
  {
    return NULL;
  }
  memcpy(copy, cached, cachedlen);
  *outlen = cachedlen;
  return copy;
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

/* Whisper STT on Cortex: POST /v1/audio/transcriptions with
   one uploaded audio file (multipart field "file"), JSON
   {"text": ...} back. Cortex transcribes whole files only -
   there is no streaming variant - so the caller buffers a
   full speech segment and this runs once per segment. The
   WAV wrap is required: Whisper reads the file by its
   container, raw PCM has no header to read. Returns a
   malloc'd text or NULL. */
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
  if(v->sttlanguage[0])
  {
    part = curl_mime_addpart(mime);
    curl_mime_name(part, "language");
    curl_mime_data(part, v->sttlanguage, CURL_ZERO_TERMINATED);
  }

  struct curl_slist *headers = SPEECH_HEADERS(v, NULL);

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SPEECH_WRITECALLBACK);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);

  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  curl_mime_free(mime);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  free(wav);

  if(rc != CURLE_OK || response.status != 200 || !response.data)
  {
    E("speech: cortex STT failed (curl %d, http %ld)", (int)rc, response.status);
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

/* Chatterbox TTS on Cortex: POST /api/v1/tts/stream takes
   multipart form fields, not JSON - text (required), format,
   sample_rate, language_id and an optional voice_file upload
   for voice cloning. With format=pcm and sample_rate=16000
   the streamed body is raw s16le mono at 16000 Hz, exactly
   Axon's wire format, so no conversion is needed here (a WAV
   body is still accepted and unwrapped, defensively). The
   clone's voice comes from its voicesampleref: the sample is
   fetched once and uploaded as voice_file; without a usable
   sample Cortex synthesises its default voice. */
static int16_t *SPEECH_DOTTS(SPEECH *v, SPEECHJOB *job, int *outsamples)
{
  char url[600];
  snprintf(url, sizeof(url), "%s/api/v1/tts/stream", v->cortexbase);

  SPEECHRESPONSE response;
  memset(&response, 0, sizeof(response));

  CURL *curl = curl_easy_init();
  if(!curl)
  {
    return NULL;
  }

  char voicefilename[32];
  size_t voicelen = 0;
  unsigned char *voicebytes = SPEECH_VOICESAMPLE(v, job->session, job->voicesampleref,
                                                 &voicelen, voicefilename, (int)sizeof(voicefilename));

  curl_mime *mime = curl_mime_init(curl);
  curl_mimepart *part = curl_mime_addpart(mime);
  curl_mime_name(part, "text");
  curl_mime_data(part, job->text, CURL_ZERO_TERMINATED);
  part = curl_mime_addpart(mime);
  curl_mime_name(part, "format");
  curl_mime_data(part, "pcm", CURL_ZERO_TERMINATED);
  part = curl_mime_addpart(mime);
  curl_mime_name(part, "sample_rate");
  curl_mime_data(part, "16000", CURL_ZERO_TERMINATED);
  if(voicebytes)
  {
    part = curl_mime_addpart(mime);
    curl_mime_name(part, "voice_file");
    curl_mime_data(part, (const char *)voicebytes, voicelen);
    curl_mime_filename(part, voicefilename);
    curl_mime_type(part, "audio/wav");
  }

  struct curl_slist *headers = SPEECH_HEADERS(v, NULL);

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, SPEECH_WRITECALLBACK);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);

  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  curl_mime_free(mime);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  free(voicebytes);

  if(rc != CURLE_OK || response.status != 200 || !response.data || response.len < 2)
  {
    E("speech: cortex TTS failed (curl %d, http %ld)", (int)rc, response.status);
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
      int16_t *pcm = SPEECH_DOTTS(v, job, &samples);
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

/* --- Streaming STT ------------------------------------------------
   One persistent WebSocket per human speaker to Cortex's
   /v1/audio/transcriptions/stream, run by this module's STT
   thread so a long stream never blocks the TTS/segment jobs
   on the main worker. The client side is libwebsockets -
   Axon already links it for its own server - because the
   libcurl in common distro builds has no WebSocket protocol
   compiled in (curl_ws_* exists, ws:// does not). The
   thread forwards the speaker's queued PCM, turns
   {"type":"partial"} messages into non-final text results
   and {"type":"final"} into the utterance's final
   transcript. Any failure (connect, send, receive, error
   frame, final timeout) marks the speaker streamfailed:
   a parked segment goes out as a normal job for the
   per-segment POST endpoint, and later utterances take
   that path directly until a fresh utterance retries the
   stream (SPEECH_PCMIN resets the flag). */

typedef struct speechout
{
  char *data; /* LWS_PRE headroom included */
  int len;
  BOOL text;
  struct speechout *next;
} SPEECHOUT;

typedef struct
{
  struct lws *wsi;
  SPEECH *owner;
  int index;
  WSSESSION *session;
  int generation;
  BOOL connecting;
  BOOL open;
  BOOL failed;
  BOOL endsent;
  double connectat;
  double endat;
  SPEECHOUT *outhead;
  SPEECHOUT *outtail;
  char recvbuffer[16384];
  size_t recvlen;
} SPEECHSTREAM;

static double SPEECH_NOW(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static void SPEECH_OUTPUSH(SPEECHSTREAM *stream, const void *data, int len, BOOL text)
{
  SPEECHOUT *item = malloc(sizeof(SPEECHOUT));
  if(!item)
  {
    return;
  }
  item->data = malloc((size_t)len + LWS_PRE + 1);
  if(!item->data)
  {
    free(item);
    return;
  }
  memcpy(item->data + LWS_PRE, data, (size_t)len);
  item->data[LWS_PRE + len] = '\0';
  item->len = len;
  item->text = text;
  item->next = NULL;
  if(stream->outtail)
  {
    stream->outtail->next = item;
  }
  else
  {
    stream->outhead = item;
  }
  stream->outtail = item;
}

static void SPEECH_OUTCLEAR(SPEECHSTREAM *stream)
{
  SPEECHOUT *item = stream->outhead;
  while(item)
  {
    SPEECHOUT *next = item->next;
    free(item->data);
    free(item);
    item = next;
  }
  stream->outhead = NULL;
  stream->outtail = NULL;
}

/* The stream is unusable. Marks the speaker streamfailed
   and, when an ended segment is parked waiting for its
   final, pushes that segment as a normal STT job so the
   per-segment POST endpoint delivers the transcript. */
static void SPEECH_STREAMFAIL(SPEECH *v, int index, SPEECHSTREAM *stream)
{
  E("speech: cortex STT stream failed for speaker %d, falling back to per-segment STT", index);

  int16_t *fallback = NULL;
  int fallbacksamples = 0;
  WSSESSION *session = NULL;
  int utterance = 0;

  pthread_mutex_lock(&v->mutex);
  if(v->speakers[index].session)
  {
    v->speakers[index].streamfailed = TRUE;
    session = v->speakers[index].session;
    utterance = v->speakers[index].utterance;
    if(v->speakers[index].endrequested && v->speakers[index].fallbackpcm)
    {
      fallback = v->speakers[index].fallbackpcm;
      fallbacksamples = v->speakers[index].fallbacksamples;
      v->speakers[index].fallbackpcm = NULL;
      v->speakers[index].fallbacksamples = 0;
      v->speakers[index].endrequested = FALSE;
    }
  }
  pthread_mutex_unlock(&v->mutex);

  if(fallback && session)
  {
    SPEECHJOB *job = malloc(sizeof(SPEECHJOB));
    if(job)
    {
      memset(job, 0, sizeof(SPEECHJOB));
      job->kind = SPEECHDONE_TEXT;
      job->session = session;
      job->pcm = fallback;
      job->samples = fallbacksamples;
      job->final = TRUE;
      job->utterance = utterance;
      SPEECH_PUSHJOB(v, job);
      fallback = NULL;
    }
  }
  free(fallback);

  if(stream)
  {
    stream->failed = TRUE;
    if(stream->wsi)
    {
      /* The writable callback closes the connection. */
      lws_callback_on_writable(stream->wsi);
    }
  }
}

static void SPEECH_STREAMMESSAGE(SPEECH *v, SPEECHSTREAM *stream, char *message)
{
  cJSON *json = cJSON_Parse(message);
  if(!json)
  {
    return;
  }
  const char *type = "";
  const char *text = "";
  cJSON *item = cJSON_GetObjectItemCaseSensitive(json, "type");
  if(item && cJSON_IsString(item))
  {
    type = item->valuestring;
  }
  item = cJSON_GetObjectItemCaseSensitive(json, "text");
  if(item && cJSON_IsString(item))
  {
    text = item->valuestring;
  }
  BOOL iserror = strcmp(type, "error") == 0;
  BOOL ispartial = strcmp(type, "partial") == 0;
  BOOL isfinal = strcmp(type, "final") == 0;
  char *copy = (ispartial || isfinal) && text[0] ? strdup(text) : NULL;
  cJSON_Delete(json);

  int index = stream->index;
  WSSESSION *session = stream->session;

  if(iserror)
  {
    SPEECH_STREAMFAIL(v, index, stream);
    return;
  }
  if(!copy)
  {
    if(isfinal)
    {
      /* An empty final still closes the utterance: drop
         the parked segment, there is nothing to deliver. */
      pthread_mutex_lock(&v->mutex);
      if(v->speakers[index].session == session)
      {
        free(v->speakers[index].fallbackpcm);
        v->speakers[index].fallbackpcm = NULL;
        v->speakers[index].fallbacksamples = 0;
        v->speakers[index].endrequested = FALSE;
      }
      pthread_mutex_unlock(&v->mutex);
      stream->endsent = FALSE;
    }
    return;
  }

  SPEECHDONE done;
  memset(&done, 0, sizeof(done));
  done.kind = SPEECHDONE_TEXT;
  done.session = session;
  done.text = copy;
  done.final = isfinal;
  if(isfinal)
  {
    pthread_mutex_lock(&v->mutex);
    if(v->speakers[index].session == session)
    {
      done.seconds = (double)v->speakers[index].segmentsamples / SPEECH_SAMPLERATE;
      free(v->speakers[index].fallbackpcm);
      v->speakers[index].fallbackpcm = NULL;
      v->speakers[index].fallbacksamples = 0;
      v->speakers[index].endrequested = FALSE;
    }
    pthread_mutex_unlock(&v->mutex);
    stream->endsent = FALSE;
  }
  SPEECH_PUSHDONE(v, &done);
}

/* libwebsockets client callback for the Cortex STT streams.
   Runs in the STT thread (the only thread that services the
   client context). The SPEECHSTREAM rides along as the
   connect info's userdata, which libwebsockets hands to
   every callback for the connection as its user argument. */
static int SPEECH_STREAMCALLBACK(struct lws *wsi, enum lws_callback_reasons reason,
                                 void *user, void *in, size_t len)
{
  SPEECHSTREAM *stream = (SPEECHSTREAM *)user;
  if(!stream)
  {
    return 0;
  }
  SPEECH *v = stream->owner;

  switch(reason)
  {
    case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER:
    {
      unsigned char **p = (unsigned char **)in;
      unsigned char *end = *p + len;
      if(v->cortexapikey[0])
      {
        if(lws_add_http_header_by_name(wsi, (const unsigned char *)"API-Key:",
                                       (const unsigned char *)v->cortexapikey,
                                       (int)strlen(v->cortexapikey), p, end))
        {
          return -1;
        }
      }
      break;
    }
    case LWS_CALLBACK_CLIENT_ESTABLISHED:
    {
      stream->connecting = FALSE;
      stream->open = TRUE;
      if(v->sttlanguage[0])
      {
        /* The caller's language for this stream; without
           it Whisper auto-detects on the Cortex side. */
        char start[96];
        int startlen = snprintf(start, sizeof(start),
                                "{\"event\":\"start\",\"language\":\"%s\"}",
                                v->sttlanguage);
        SPEECH_OUTPUSH(stream, start, startlen, TRUE);
      }
      lws_callback_on_writable(wsi);
      break;
    }
    case LWS_CALLBACK_CLIENT_WRITEABLE:
    {
      if(stream->failed)
      {
        return -1;
      }
      while(stream->outhead)
      {
        SPEECHOUT *out = stream->outhead;
        int written = lws_write(wsi, (unsigned char *)out->data + LWS_PRE,
                                (size_t)out->len,
                                out->text ? LWS_WRITE_TEXT : LWS_WRITE_BINARY);
        if(written < 0)
        {
          stream->failed = TRUE;
          return -1;
        }
        stream->outhead = out->next;
        if(!stream->outhead)
        {
          stream->outtail = NULL;
        }
        free(out->data);
        free(out);
      }
      break;
    }
    case LWS_CALLBACK_CLIENT_RECEIVE:
    {
      if(len > 0)
      {
        size_t room = sizeof(stream->recvbuffer) - 1 - stream->recvlen;
        size_t take = len < room ? len : room;
        memcpy(stream->recvbuffer + stream->recvlen, in, take);
        stream->recvlen += take;
        stream->recvbuffer[stream->recvlen] = '\0';
      }
      if(lws_is_final_fragment(wsi))
      {
        if(stream->recvlen > 0)
        {
          SPEECH_STREAMMESSAGE(v, stream, stream->recvbuffer);
        }
        stream->recvlen = 0;
      }
      break;
    }
    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
    case LWS_CALLBACK_CLIENT_CLOSED:
    {
      BOOL wasactive = stream->open || stream->connecting;
      stream->wsi = NULL;
      stream->open = FALSE;
      stream->connecting = FALSE;
      if(wasactive && !stream->failed)
      {
        stream->failed = TRUE;
        /* The worker notices the flag and does the
           fallback bookkeeping. */
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

static const struct lws_protocols SPEECH_STREAMPROTOCOLS[] = {
  {"axon-cortex-stt", SPEECH_STREAMCALLBACK, 0, 0, 0, NULL, 0},
  {NULL, NULL, 0, 0, 0, NULL, 0}
};

/* Split cortexbase (http://host[:port] / https://...) into
   the pieces a WebSocket client connect needs. */
static BOOL SPEECH_STREAMTARGET(SPEECH *v, char *host, int hostsize, int *port, BOOL *usessl)
{
  const char *p = v->cortexbase;
  *usessl = FALSE;
  if(strncmp(p, "http://", 7) == 0)
  {
    p += 7;
  }
  else if(strncmp(p, "https://", 8) == 0)
  {
    p += 8;
    *usessl = TRUE;
  }
  const char *slash = strchr(p, '/');
  const char *colon = strchr(p, ':');
  size_t hostlen;
  if(colon && (!slash || colon < slash))
  {
    hostlen = (size_t)(colon - p);
    *port = atoi(colon + 1);
  }
  else
  {
    hostlen = slash ? (size_t)(slash - p) : strlen(p);
    *port = *usessl ? 443 : 80;
  }
  if(hostlen == 0 || hostlen >= (size_t)hostsize)
  {
    return FALSE;
  }
  memcpy(host, p, hostlen);
  host[hostlen] = '\0';
  return TRUE;
}

static BOOL SPEECH_STREAMCONNECT(SPEECH *v, SPEECHSTREAM *stream, int index, WSSESSION *session, int generation)
{
  char host[256];
  int port = 80;
  BOOL usessl = FALSE;
  if(!v->streamcontext || !SPEECH_STREAMTARGET(v, host, (int)sizeof(host), &port, &usessl))
  {
    return FALSE;
  }

  SPEECH_OUTCLEAR(stream);
  stream->owner = v;
  stream->index = index;
  stream->session = session;
  stream->generation = generation;
  stream->failed = FALSE;
  stream->endsent = FALSE;
  stream->recvlen = 0;

  struct lws_client_connect_info info;
  memset(&info, 0, sizeof(info));
  info.context = v->streamcontext;
  info.address = host;
  info.port = port;
  info.path = "/v1/audio/transcriptions/stream";
  info.host = host;
  info.origin = host;
  info.protocol = SPEECH_STREAMPROTOCOLS[0].name;
  info.userdata = stream;
  if(usessl)
  {
    info.ssl_connection = LCCSCF_USE_SSL;
  }
  stream->wsi = lws_client_connect_via_info(&info);
  if(!stream->wsi)
  {
    return FALSE;
  }
  stream->connecting = TRUE;
  stream->connectat = SPEECH_NOW();
  return TRUE;
}

static void *SPEECH_STTWORKER(void *arg)
{
  SPEECH *v = (SPEECH *)arg;
  SPEECHSTREAM *streams = (SPEECHSTREAM *)v->streams;

  for(;;)
  {
    pthread_mutex_lock(&v->mutex);
    BOOL stopping = v->workerstop;
    pthread_mutex_unlock(&v->mutex);
    if(stopping)
    {
      break;
    }

    BOOL busy = FALSE;
    for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
    {
      pthread_mutex_lock(&v->mutex);
      WSSESSION *session = v->speakers[i].session;
      int generation = v->speakers[i].streamgeneration;
      BOOL streamfailed = v->speakers[i].streamfailed;
      BOOL endrequested = v->speakers[i].endrequested;
      BOOL hasaudio = v->speakers[i].queuesamples > 0;
      pthread_mutex_unlock(&v->mutex);

      SPEECHSTREAM *stream = &streams[i];

      if(stream->session && (stream->session != session || stream->generation != generation))
      {
        /* Session ended or was replaced (SPEECH_FORGET):
           drop the stream without fallback bookkeeping -
           the speaker state is already gone. */
        if(stream->wsi)
        {
          stream->failed = TRUE;
          lws_callback_on_writable(stream->wsi);
        }
        SPEECH_OUTCLEAR(stream);
        stream->session = NULL;
        stream->wsi = NULL;
        stream->open = FALSE;
        stream->connecting = FALSE;
        stream->failed = FALSE;
        stream->endsent = FALSE;
      }
      if(!session)
      {
        continue;
      }

      if(stream->failed && stream->session == session)
      {
        /* The callback (or a timeout below) marked it:
           do the fallback bookkeeping once. */
        SPEECH_STREAMFAIL(v, i, stream);
        SPEECH_OUTCLEAR(stream);
        stream->session = NULL;
        stream->endsent = FALSE;
        continue;
      }
      if(streamfailed)
      {
        /* This speaker is on the POST path; make sure no
           stream lingers for it. */
        if(stream->wsi)
        {
          stream->failed = TRUE;
          lws_callback_on_writable(stream->wsi);
          stream->session = NULL;
          SPEECH_OUTCLEAR(stream);
        }
        continue;
      }
      if(!hasaudio && !endrequested)
      {
        continue;
      }
      busy = TRUE;

      if(!stream->session)
      {
        if(!SPEECH_STREAMCONNECT(v, stream, i, session, generation))
        {
          SPEECH_STREAMFAIL(v, i, NULL);
          continue;
        }
      }
      if(stream->connecting && SPEECH_NOW() - stream->connectat > 5.0)
      {
        E("speech: cortex STT stream connect timed out for speaker %d", i);
        SPEECH_STREAMFAIL(v, i, stream);
        SPEECH_OUTCLEAR(stream);
        stream->session = NULL;
        stream->connecting = FALSE;
        continue;
      }
      if(!stream->open)
      {
        continue;
      }

      /* Move the speaker's queued audio into the stream. */
      for(;;)
      {
        int16_t *chunk = NULL;
        int chunklen = 0;
        pthread_mutex_lock(&v->mutex);
        if(v->speakers[i].session == session && v->speakers[i].queuesamples > 0)
        {
          chunklen = (int)v->speakers[i].queuesamples;
          chunk = malloc(sizeof(int16_t) * (size_t)chunklen);
          if(chunk)
          {
            memcpy(chunk, v->speakers[i].queue, sizeof(int16_t) * (size_t)chunklen);
            v->speakers[i].queuesamples = 0;
          }
        }
        pthread_mutex_unlock(&v->mutex);
        if(!chunk)
        {
          break;
        }
        SPEECH_OUTPUSH(stream, chunk, chunklen * 2, FALSE);
        free(chunk);
      }

      if(endrequested && !stream->endsent)
      {
        static const char endmsg[] = "{\"event\":\"end\"}";
        SPEECH_OUTPUSH(stream, endmsg, (int)sizeof(endmsg) - 1, TRUE);
        stream->endsent = TRUE;
        stream->endat = SPEECH_NOW();
      }
      if(stream->endsent && SPEECH_NOW() - stream->endat > 15.0)
      {
        E("speech: cortex STT stream final timed out for speaker %d", i);
        SPEECH_STREAMFAIL(v, i, stream);
        SPEECH_OUTCLEAR(stream);
        stream->session = NULL;
        stream->endsent = FALSE;
        continue;
      }
      if(stream->outhead)
      {
        lws_callback_on_writable(stream->wsi);
      }
    }

    (void)busy;
    if(v->streamcontext)
    {
      /* Always a bounded wait: lws_service with a timeout
         of 0 waits for the next libwebsockets-scheduled
         event instead (up to ~30 s), which would stall the
         stream. PCMIN/ENDUTTERANCE wake the service early
         with lws_cancel_service when new audio or an
         end-of-utterance lands. */
      lws_service(v->streamcontext, 10);
    }
    else
    {
      usleep(10000);
    }
  }

  for(int i = 0; i < SPEECH_MAXSPEAKERS; i++)
  {
    SPEECH_OUTCLEAR(&streams[i]);
  }
  return NULL;
}

SPEECH *SPEECH_CREATE(const char *cortexbase, const char *cortexapikey, const char *sttlanguage)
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
  if(cortexapikey)
  {
    snprintf(v->cortexapikey, sizeof(v->cortexapikey), "%s", cortexapikey);
  }
  if(sttlanguage)
  {
    snprintf(v->sttlanguage, sizeof(v->sttlanguage), "%s", sttlanguage);
  }
  v->enabled = v->cortexbase[0] != '\0';

  pthread_mutex_init(&v->mutex, NULL);
  pthread_cond_init(&v->cond, NULL);

  v->streams = calloc(SPEECH_MAXSPEAKERS, sizeof(SPEECHSTREAM));
  if(!v->streams)
  {
    free(v);
    return NULL;
  }

  if(v->enabled)
  {
    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.protocols = SPEECH_STREAMPROTOCOLS;
    info.gid = -1;
    info.uid = -1;
    /* Never proxy the Cortex connection: Cortex is a local
       or LAN service, and an http_proxy setting in the
       environment must not hijack it. */
    info.http_proxy_address = "";
    v->streamcontext = lws_create_context(&info);
    if(!v->streamcontext)
    {
      E("speech: could not create the STT stream context; streaming unavailable, per-segment STT still works");
    }
    if(pthread_create(&v->worker, NULL, SPEECH_WORKER, v) != 0)
    {
      if(v->streamcontext)
      {
        lws_context_destroy(v->streamcontext);
      }
      free(v->streams);
      free(v);
      return NULL;
    }
    if(pthread_create(&v->sttworker, NULL, SPEECH_STTWORKER, v) != 0)
    {
      pthread_mutex_lock(&v->mutex);
      v->workerstop = TRUE;
      pthread_cond_signal(&v->cond);
      pthread_mutex_unlock(&v->mutex);
      pthread_join(v->worker, NULL);
      if(v->streamcontext)
      {
        lws_context_destroy(v->streamcontext);
      }
      free(v->streams);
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
    pthread_join(v->sttworker, NULL);
  }
  if(v->streamcontext)
  {
    lws_context_destroy(v->streamcontext);
    v->streamcontext = NULL;
  }
  free(v->streams);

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
    free(v->speakers[i].queue);
    free(v->speakers[i].fallbackpcm);
  }
  for(int i = 0; i < SPEECH_MAXCLONES; i++)
  {
    free(v->clones[i].voicebytes);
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

  if(v->speakers[index].samples == 0 && !v->speakers[index].endrequested)
  {
    /* A fresh utterance gets a fresh chance at streaming,
       even if the previous one fell back. */
    v->speakers[index].streamfailed = FALSE;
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

  /* The same audio also queues for the streaming STT thread,
     which forwards it to Cortex while the human is still
     speaking (partials). The segment buffer above stays the
     fallback: if no stream could be opened, ENDUTTERANCE
     sends the whole segment in one POST instead. */
  if(v->speakers[index].queuesamples + (size_t)samples > v->speakers[index].queuecap)
  {
    size_t newcap = (v->speakers[index].queuesamples + (size_t)samples) * 2 + 4096;
    if(newcap > SPEECH_MAXUTTERANCE)
    {
      newcap = SPEECH_MAXUTTERANCE;
    }
    if(v->speakers[index].queuesamples + (size_t)samples <= newcap)
    {
      int16_t *newqueue = realloc(v->speakers[index].queue, sizeof(int16_t) * newcap);
      if(newqueue)
      {
        v->speakers[index].queue = newqueue;
        v->speakers[index].queuecap = newcap;
      }
    }
  }
  if(v->speakers[index].queuesamples + (size_t)samples <= v->speakers[index].queuecap)
  {
    memcpy(v->speakers[index].queue + v->speakers[index].queuesamples, pcm, sizeof(int16_t) * (size_t)samples);
    v->speakers[index].queuesamples += (size_t)samples;
  }
  pthread_mutex_unlock(&v->mutex);

  if(v->streamcontext)
  {
    lws_cancel_service(v->streamcontext);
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
  BOOL usestream = FALSE;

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
    v->speakers[index].active = FALSE;
    v->speakers[index].utterance++;
    v->speakers[index].segmentsamples = samples;

    if(v->enabled && !v->speakers[index].streamfailed && copy)
    {
      /* The stream path owes us the final transcript. Park
         the segment with the STT thread: it either delivers
         the streamed final, or - on stream failure or
         timeout - pushes this copy as a fallback job for
         the per-segment endpoint. */
      free(v->speakers[index].fallbackpcm);
      v->speakers[index].fallbackpcm = copy;
      v->speakers[index].fallbacksamples = samples;
      v->speakers[index].endrequested = TRUE;
      copy = NULL;
      usestream = TRUE;
    }
  }
  pthread_mutex_unlock(&v->mutex);

  if(usestream)
  {
    if(v->streamcontext)
    {
      lws_cancel_service(v->streamcontext);
    }
    return;
  }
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
  snprintf(job->voicesampleref, sizeof(job->voicesampleref), "%s", session->voicesampleref);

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
    free(v->speakers[sindex].queue);
    free(v->speakers[sindex].fallbackpcm);
    int generation = v->speakers[sindex].streamgeneration + 1;
    memset(&v->speakers[sindex], 0, sizeof(v->speakers[sindex]));
    v->speakers[sindex].streamgeneration = generation;
  }
  int cindex = SPEECH_FINDCLONE(v, session);
  if(cindex >= 0 && v->clones[cindex].session == session)
  {
    free(v->clones[cindex].voicebytes);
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
