#include "yvontaapi.h"

#include <curl/curl.h>
#include <cjson/cJSON.h>

typedef struct yvontaapijob
{
  int kind;
  void *tag;
  char apikey[128];
  char userid[128];
  long long worldid;
  long long version;
  char knownhash[65];
  char requestid[65];
  char stage[16];
  char route[16];
  long long units;
  long long cloneid;
  struct yvontaapijob *next;
} YVONTAAPIJOB;

typedef struct yvontaapidoneitem
{
  YVONTAAPIDONE done;
  struct yvontaapidoneitem *next;
} YVONTAAPIDONEITEM;

typedef struct
{
  char *data;
  size_t len;
  size_t cap;
  long status;
} YVONTAAPIRESPONSE;

static size_t YVONTAAPI_WRITECALLBACK(void *contents, size_t size, size_t nmemb, void *userp)
{
  size_t realsize = size * nmemb;
  YVONTAAPIRESPONSE *response = (YVONTAAPIRESPONSE *)userp;

  if(response->len + realsize + 1 > response->cap)
  {
    size_t newcap = (response->len + realsize + 1) * 2;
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

/* One HTTP request on the worker thread. Returns a malloc'd
   body (or NULL) and the HTTP status via response->status. */
static char *YVONTAAPI_HTTP(YVONTAAPI *v, const char *url, const char *apikey, const char *body, const char *etag, long *status)
{
  YVONTAAPIRESPONSE response;
  memset(&response, 0, sizeof(response));

  CURL *curl = curl_easy_init();
  if(!curl)
  {
    *status = 0;
    return NULL;
  }

  struct curl_slist *headers = NULL;
  char tokenheader[192];
  snprintf(tokenheader, sizeof(tokenheader), "Api-Token: %s", apikey);
  headers = curl_slist_append(headers, tokenheader);
  headers = curl_slist_append(headers, "Content-Type: application/json");
  if(etag && etag[0])
  {
    char etagheader[128];
    snprintf(etagheader, sizeof(etagheader), "If-None-Match: %s", etag);
    headers = curl_slist_append(headers, etagheader);
  }

  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, YVONTAAPI_WRITECALLBACK);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
  if(body)
  {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
  }

  CURLcode rc = curl_easy_perform(curl);
  if(rc == CURLE_OK)
  {
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  }

  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);

  (void)v;
  *status = response.status;
  return response.data;
}

/* Call one JSON-RPC method. On success *data holds the result
   data object (caller cJSON_Delete's the returned root).
   The API's double convention applies: a JSON-RPC error and
   result.code both mean failure. */
static cJSON *YVONTAAPI_CALL(YVONTAAPI *v, const char *apikey, const char *method, cJSON *params, int *code, char *message, int messagesize)
{
  *code = 0;
  message[0] = '\0';

  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "jsonrpc", "2.0");
  cJSON_AddNumberToObject(root, "id", 1);
  cJSON_AddStringToObject(root, "method", method);
  cJSON_AddItemToObject(root, "params", params);
  char *body = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if(!body)
  {
    *code = -1;
    snprintf(message, messagesize, "out of memory");
    return NULL;
  }

  char url[600];
  snprintf(url, sizeof(url), "%s/appapi/v2", v->baseurl);

  long status = 0;
  char *answer = YVONTAAPI_HTTP(v, url, apikey, body, NULL, &status);
  free(body);
  if(!answer)
  {
    *code = -1;
    snprintf(message, messagesize, "api unreachable");
    return NULL;
  }
  if(status != 200)
  {
    *code = -1;
    snprintf(message, messagesize, "api http %ld", status);
    free(answer);
    return NULL;
  }

  cJSON *json = cJSON_Parse(answer);
  free(answer);
  if(!json)
  {
    *code = -1;
    snprintf(message, messagesize, "api answer is not json");
    return NULL;
  }

  cJSON *error = cJSON_GetObjectItemCaseSensitive(json, "error");
  if(error && !cJSON_IsNull(error))
  {
    cJSON *errormessage = cJSON_GetObjectItemCaseSensitive(error, "message");
    *code = -2;
    snprintf(message, messagesize, "%s", (errormessage && cJSON_IsString(errormessage)) ? errormessage->valuestring : "api error");
    cJSON_Delete(json);
    return NULL;
  }

  cJSON *result = cJSON_GetObjectItemCaseSensitive(json, "result");
  if(!result)
  {
    *code = -2;
    snprintf(message, messagesize, "api answer has no result");
    cJSON_Delete(json);
    return NULL;
  }

  cJSON *resultcode = cJSON_GetObjectItemCaseSensitive(result, "code");
  cJSON *resultmessage = cJSON_GetObjectItemCaseSensitive(result, "message");
  if(!resultcode || !cJSON_IsNumber(resultcode) || resultcode->valueint != 0)
  {
    *code = resultcode ? resultcode->valueint : -2;
    snprintf(message, messagesize, "%s", (resultmessage && cJSON_IsString(resultmessage)) ? resultmessage->valuestring : "api refused");
    cJSON_Delete(json);
    return NULL;
  }

  return json;
}

static void YVONTAAPI_COPYSTRING(char *dst, int dstsize, cJSON *object, const char *name)
{
  cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
  if(item && cJSON_IsString(item))
  {
    snprintf(dst, dstsize, "%s", item->valuestring);
  }
}

static long long YVONTAAPI_GETNUMBER(cJSON *object, const char *name)
{
  cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
  if(item && cJSON_IsNumber(item))
  {
    return (long long)item->valuedouble;
  }
  return 0;
}

static void YVONTAAPI_DORESOLVE(YVONTAAPI *v, YVONTAAPIJOB *job, YVONTAAPIDONE *done)
{
  cJSON *params = cJSON_CreateObject();
  cJSON_AddStringToObject(params, "userid", job->userid);

  int code = 0;
  char message[256];
  cJSON *json = YVONTAAPI_CALL(v, job->apikey, "userresolve", params, &code, message, (int)sizeof(message));

  done->kind = YVONTAAPIDONE_RESOLVE;
  done->tag = job->tag;
  if(!json)
  {
    done->ok = FALSE;
    done->code = code;
    snprintf(done->message, sizeof(done->message), "%s", message);
    return;
  }

  cJSON *result = cJSON_GetObjectItemCaseSensitive(json, "result");
  cJSON *data = cJSON_GetObjectItemCaseSensitive(result, "data");
  YVONTAAPIRESOLVE *resolve = &done->resolve;
  if(data)
  {
    YVONTAAPI_COPYSTRING(resolve->sessionid, (int)sizeof(resolve->sessionid), data, "sessionid");
    resolve->id = YVONTAAPI_GETNUMBER(data, "id");
    YVONTAAPI_COPYSTRING(resolve->type, (int)sizeof(resolve->type), data, "type");
    YVONTAAPI_COPYSTRING(resolve->name, (int)sizeof(resolve->name), data, "name");
    resolve->maintainerid = YVONTAAPI_GETNUMBER(data, "maintainerid");
    resolve->worldid = YVONTAAPI_GETNUMBER(data, "worldid");
    resolve->mapversion = YVONTAAPI_GETNUMBER(data, "mapversion");
    YVONTAAPI_COPYSTRING(resolve->maphash, (int)sizeof(resolve->maphash), data, "maphash");

    cJSON *canspeak = cJSON_GetObjectItemCaseSensitive(data, "canspeak");
    cJSON *canmove = cJSON_GetObjectItemCaseSensitive(data, "canmove");
    resolve->canspeak = cJSON_IsTrue(canspeak) ? TRUE : FALSE;
    resolve->canmove = cJSON_IsTrue(canmove) ? TRUE : FALSE;

    cJSON *spawn = cJSON_GetObjectItemCaseSensitive(data, "spawn");
    if(spawn && cJSON_IsObject(spawn))
    {
      resolve->spawnpresent = TRUE;
      resolve->spawnx = (float)YVONTAAPI_GETNUMBER(spawn, "x");
      resolve->spawny = (float)YVONTAAPI_GETNUMBER(spawn, "y");
      resolve->spawnz = (float)YVONTAAPI_GETNUMBER(spawn, "z");
      resolve->spawnheading = (float)YVONTAAPI_GETNUMBER(spawn, "heading");
    }

    YVONTAAPI_COPYSTRING(resolve->voiceid, (int)sizeof(resolve->voiceid), data, "voiceid");
    YVONTAAPI_COPYSTRING(resolve->voicesampleref, (int)sizeof(resolve->voicesampleref), data, "voicesampleref");
    YVONTAAPI_COPYSTRING(resolve->consentcloud, (int)sizeof(resolve->consentcloud), data, "consentcloud");
  }

  done->ok = TRUE;
  cJSON_Delete(json);
}

static void YVONTAAPI_DOMAP(YVONTAAPI *v, YVONTAAPIJOB *job, YVONTAAPIDONE *done)
{
  char url[700];
  if(job->version > 0)
  {
    snprintf(url, sizeof(url), "%s/v1/worlds/%lld/map/geometry?version=%lld", v->baseurl, job->worldid, job->version);
  }
  else
  {
    snprintf(url, sizeof(url), "%s/v1/worlds/%lld/map/geometry", v->baseurl, job->worldid);
  }

  long status = 0;
  char *answer = YVONTAAPI_HTTP(v, url, job->apikey, NULL, job->knownhash, &status);

  done->kind = YVONTAAPIDONE_MAP;
  done->tag = job->tag;
  if(status == 304)
  {
    done->ok = TRUE;
    done->notmodified = TRUE;
    free(answer);
    return;
  }
  if(!answer || status != 200)
  {
    done->ok = FALSE;
    done->code = (int)status;
    snprintf(done->message, sizeof(done->message), "map fetch http %ld", status);
    free(answer);
    return;
  }

  done->ok = TRUE;
  done->geometry = answer;
}

static void YVONTAAPI_DOUSAGE(YVONTAAPI *v, YVONTAAPIJOB *job, YVONTAAPIDONE *done)
{
  cJSON *params = cJSON_CreateObject();
  cJSON_AddStringToObject(params, "userid", job->userid);
  cJSON_AddStringToObject(params, "requestid", job->requestid);
  cJSON_AddStringToObject(params, "stage", job->stage);
  cJSON_AddStringToObject(params, "route", job->route);
  cJSON_AddNumberToObject(params, "units", (double)job->units);
  if(job->cloneid > 0)
  {
    cJSON_AddNumberToObject(params, "cloneid", (double)job->cloneid);
  }

  char reportedat[32];
  time_t now = time(NULL);
  struct tm tminfo;
  localtime_r(&now, &tminfo);
  strftime(reportedat, sizeof(reportedat), "%Y-%m-%d %H:%M:%S", &tminfo);
  cJSON_AddStringToObject(params, "reportedat", reportedat);

  int code = 0;
  char message[256];
  cJSON *json = YVONTAAPI_CALL(v, job->apikey, "usagereport", params, &code, message, (int)sizeof(message));

  done->kind = YVONTAAPIDONE_USAGE;
  done->tag = job->tag;
  done->ok = json != NULL;
  done->code = code;
  snprintf(done->message, sizeof(done->message), "%s", message);
  if(json)
  {
    cJSON_Delete(json);
  }
}

static void YVONTAAPI_PUSHJOB(YVONTAAPI *v, YVONTAAPIJOB *job)
{
  pthread_mutex_lock(&v->mutex);
  job->next = NULL;
  if(v->jobtail)
  {
    ((YVONTAAPIJOB *)v->jobtail)->next = job;
  }
  else
  {
    v->jobhead = job;
  }
  v->jobtail = job;
  pthread_cond_signal(&v->cond);
  pthread_mutex_unlock(&v->mutex);
}

static void YVONTAAPI_PUSHDONE(YVONTAAPI *v, YVONTAAPIDONE *done)
{
  YVONTAAPIDONEITEM *item = malloc(sizeof(YVONTAAPIDONEITEM));
  if(!item)
  {
    free(done->geometry);
    return;
  }
  item->done = *done;
  item->next = NULL;

  pthread_mutex_lock(&v->mutex);
  if(v->donetail)
  {
    ((YVONTAAPIDONEITEM *)v->donetail)->next = item;
  }
  else
  {
    v->donehead = item;
  }
  v->donetail = item;
  pthread_mutex_unlock(&v->mutex);
}

static void *YVONTAAPI_WORKER(void *arg)
{
  YVONTAAPI *v = (YVONTAAPI *)arg;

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
    YVONTAAPIJOB *job = (YVONTAAPIJOB *)v->jobhead;
    v->jobhead = job->next;
    if(!v->jobhead)
    {
      v->jobtail = NULL;
    }
    pthread_mutex_unlock(&v->mutex);

    YVONTAAPIDONE done;
    memset(&done, 0, sizeof(done));

    if(job->kind == YVONTAAPIDONE_RESOLVE)
    {
      YVONTAAPI_DORESOLVE(v, job, &done);
    }
    else if(job->kind == YVONTAAPIDONE_MAP)
    {
      YVONTAAPI_DOMAP(v, job, &done);
    }
    else if(job->kind == YVONTAAPIDONE_USAGE)
    {
      YVONTAAPI_DOUSAGE(v, job, &done);
    }

    /* Credentials never stay in a finished job struct. */
    memset(job->apikey, 0, sizeof(job->apikey));
    memset(job->userid, 0, sizeof(job->userid));
    free(job);

    YVONTAAPI_PUSHDONE(v, &done);
  }

  return NULL;
}

YVONTAAPI *YVONTAAPI_CREATE(const char *baseurl)
{
  YVONTAAPI *v = malloc(sizeof(YVONTAAPI));
  if(!v)
  {
    return NULL;
  }
  memset(v, 0, sizeof(YVONTAAPI));
  snprintf(v->baseurl, sizeof(v->baseurl), "%s", baseurl ? baseurl : "https://yvonta.net");

  /* Strip one trailing slash, the paths below add their own. */
  size_t len = strlen(v->baseurl);
  if(len > 0 && v->baseurl[len - 1] == '/')
  {
    v->baseurl[len - 1] = '\0';
  }

  pthread_mutex_init(&v->mutex, NULL);
  pthread_cond_init(&v->cond, NULL);

  curl_global_init(CURL_GLOBAL_DEFAULT);

  if(pthread_create(&v->worker, NULL, YVONTAAPI_WORKER, v) != 0)
  {
    free(v);
    return NULL;
  }

  return v;
}

void YVONTAAPI_DESTROY(YVONTAAPI *v)
{
  if(!v)
  {
    return;
  }

  pthread_mutex_lock(&v->mutex);
  v->workerstop = TRUE;
  pthread_cond_signal(&v->cond);
  pthread_mutex_unlock(&v->mutex);
  pthread_join(v->worker, NULL);

  YVONTAAPIJOB *job = (YVONTAAPIJOB *)v->jobhead;
  while(job)
  {
    YVONTAAPIJOB *next = job->next;
    free(job);
    job = next;
  }
  YVONTAAPIDONEITEM *item = (YVONTAAPIDONEITEM *)v->donehead;
  while(item)
  {
    YVONTAAPIDONEITEM *next = item->next;
    free(item->done.geometry);
    free(item);
    item = next;
  }

  pthread_mutex_destroy(&v->mutex);
  pthread_cond_destroy(&v->cond);
  free(v);
}

BOOL YVONTAAPI_RESOLVE(YVONTAAPI *v, void *tag, const char *apikey, const char *userid)
{
  if(!v || !apikey || !userid)
  {
    return FALSE;
  }

  YVONTAAPIJOB *job = malloc(sizeof(YVONTAAPIJOB));
  if(!job)
  {
    return FALSE;
  }
  memset(job, 0, sizeof(YVONTAAPIJOB));
  job->kind = YVONTAAPIDONE_RESOLVE;
  job->tag = tag;
  snprintf(job->apikey, sizeof(job->apikey), "%s", apikey);
  snprintf(job->userid, sizeof(job->userid), "%s", userid);

  YVONTAAPI_PUSHJOB(v, job);
  return TRUE;
}

BOOL YVONTAAPI_FETCHMAP(YVONTAAPI *v, void *tag, const char *apikey, long long worldid, long long version, const char *knownhash)
{
  if(!v || !apikey || worldid <= 0)
  {
    return FALSE;
  }

  YVONTAAPIJOB *job = malloc(sizeof(YVONTAAPIJOB));
  if(!job)
  {
    return FALSE;
  }
  memset(job, 0, sizeof(YVONTAAPIJOB));
  job->kind = YVONTAAPIDONE_MAP;
  job->tag = tag;
  snprintf(job->apikey, sizeof(job->apikey), "%s", apikey);
  job->worldid = worldid;
  job->version = version;
  if(knownhash)
  {
    snprintf(job->knownhash, sizeof(job->knownhash), "%s", knownhash);
  }

  YVONTAAPI_PUSHJOB(v, job);
  return TRUE;
}

BOOL YVONTAAPI_USAGEREPORT(YVONTAAPI *v, const char *apikey, const char *userid, const char *requestid, const char *stage, const char *route, long long units, long long cloneid)
{
  if(!v || !apikey || !userid || !requestid || !stage || !route || units <= 0)
  {
    return FALSE;
  }

  YVONTAAPIJOB *job = malloc(sizeof(YVONTAAPIJOB));
  if(!job)
  {
    return FALSE;
  }
  memset(job, 0, sizeof(YVONTAAPIJOB));
  job->kind = YVONTAAPIDONE_USAGE;
  snprintf(job->apikey, sizeof(job->apikey), "%s", apikey);
  snprintf(job->userid, sizeof(job->userid), "%s", userid);
  snprintf(job->requestid, sizeof(job->requestid), "%s", requestid);
  snprintf(job->stage, sizeof(job->stage), "%s", stage);
  snprintf(job->route, sizeof(job->route), "%s", route);
  job->units = units;
  job->cloneid = cloneid;

  YVONTAAPI_PUSHJOB(v, job);
  return TRUE;
}

BOOL YVONTAAPI_POLL(YVONTAAPI *v, YVONTAAPIDONE *done)
{
  if(!v || !done)
  {
    return FALSE;
  }

  pthread_mutex_lock(&v->mutex);
  YVONTAAPIDONEITEM *item = (YVONTAAPIDONEITEM *)v->donehead;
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
