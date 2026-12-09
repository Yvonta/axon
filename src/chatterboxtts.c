/*
 * chatterboxtts.c - see chatterboxtts.h
 *
 * Design:
 *   producer thread(s) --submit--> [input queue] --> worker thread --curl-->
 *   Chatterbox /api/v1/tts/stream (multipart/form-data: text, format=pcm, sample_rate=16000)
 *   worker write callback --> 4096-byte blocks --> [output ring] --read--> consumer
 *
 * - Sentences are synthesized and pushed in exact submission order, one job at a time.
 * - One libcurl easy handle is reused for the lifetime of the context.
 * - CHATTERBOXTTS_READ() is non-blocking: returns immediately without waiting.
 */
#define _POSIX_C_SOURCE 200809L

#include "chatterboxtts.h"

#include <curl/curl.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Reference counted sentence                                               */
/* ------------------------------------------------------------------------ */

typedef struct {
    cb_tts_sentence_t pub;      /* must be first */
    atomic_int        refs;
    char              buf[];
} sentence_impl_t;

static sentence_impl_t *sentence_new(const char *text)
{
    size_t n = strlen(text);
    sentence_impl_t *s = malloc(sizeof *s + n + 1);
    if (!s) {
        E("sentence_new: allocation failed for length %zu", n);
        return NULL;
    }
    memcpy(s->buf, text, n + 1);
    s->pub.id       = 0;
    s->pub.text     = s->buf;
    s->pub.text_len = n;
    atomic_init(&s->refs, 1);
    return s;
}

static const cb_tts_sentence_t *sentence_ref(const cb_tts_sentence_t *p)
{
    if (p) {
        atomic_fetch_add(&((sentence_impl_t *)p)->refs, 1);
    }
    return p;
}

static void sentence_unref(const cb_tts_sentence_t *p)
{
    if (!p) return;
    sentence_impl_t *s = (sentence_impl_t *)p;
    if (atomic_fetch_sub(&s->refs, 1) == 1) {
        free(s);
    }
}

/* ------------------------------------------------------------------------ */
/* Client state                                                             */
/* ------------------------------------------------------------------------ */

typedef struct in_node {
    const cb_tts_sentence_t *s;
    struct in_node          *next;
} in_node_t;

struct chatterboxtts {
    /* config (owned copies) */
    char  *api_key, *base_url, *language_id, *voice_file, *url;
    char   sample_rate_str[16];
    bool   prewarm;
    long   connect_timeout_ms;

    pthread_mutex_t mu;
    pthread_cond_t  in_cv;           /* input queue got an item / closed / shutdown */
    pthread_cond_t  out_not_full;    /* output ring has room / cancel / shutdown    */

    pthread_t worker;
    bool      worker_started;
    bool      worker_done;

    in_node_t *in_head, *in_tail;
    bool       input_closed;
    uint64_t   next_id;

    atomic_bool          shutdown;
    atomic_uint_fast64_t generation;   /* bumped by CHATTERBOXTTS_CANCEL() / RESET() */

    CHATTERBOXTTSBLOCK *ring;
    size_t              cap, head, count;

    CURL              *curl;
    struct curl_slist *hdrs;
};

typedef struct {
    CHATTERBOXTTS           *ctx;
    uint_fast64_t            gen;
    const cb_tts_sentence_t *sent;
    uint8_t                  fill[CB_TTS_BLOCK_SIZE];
    size_t                   fill_len;
    uint32_t                 index;
    long                     http_status;
    bool                     status_checked;
    char                     errbody[96];
    size_t                   errlen;
} job_t;

static bool job_aborted(const job_t *j)
{
    return atomic_load(&j->ctx->shutdown) ||
           atomic_load(&j->ctx->generation) != j->gen;
}

static char *dupstr(const char *s) { return s ? strdup(s) : NULL; }

/* ------------------------------------------------------------------------ */
/* Output ring                                                              */
/* ------------------------------------------------------------------------ */

static bool push_block(job_t *j, const uint8_t *data, size_t size, bool last,
                       cb_tts_status_t st, const char *msg)
{
    CHATTERBOXTTS *c = j->ctx;

    pthread_mutex_lock(&c->mu);
    while (c->count == c->cap && !job_aborted(j)) {
        pthread_cond_wait(&c->out_not_full, &c->mu);
    }
    if (job_aborted(j)) {
        pthread_mutex_unlock(&c->mu);
        return false;
    }

    CHATTERBOXTTSBLOCK *b = &c->ring[(c->head + c->count) % c->cap];
    if (size) memcpy(b->data, data, size);
    b->size         = size;
    b->sentence     = sentence_ref(j->sent);
    b->index        = j->index;
    b->first        = (j->index == 0);
    b->last         = last;
    b->status       = st;
    b->http_status  = j->http_status;
    b->error_msg[0] = '\0';
    if (msg) snprintf(b->error_msg, sizeof b->error_msg, "%s", msg);

    j->index++;
    c->count++;

    pthread_mutex_unlock(&c->mu);
    return true;
}

/* ------------------------------------------------------------------------ */
/* libcurl callbacks                                                        */
/* ------------------------------------------------------------------------ */

static size_t write_cb(char *ptr, size_t sz, size_t nm, void *ud)
{
    job_t *j = ud;
    size_t n = sz * nm;

    if (job_aborted(j)) {
        return 0;
    }

    if (!j->status_checked) {
        curl_easy_getinfo(j->ctx->curl, CURLINFO_RESPONSE_CODE, &j->http_status);
        j->status_checked = true;
    }

    if (j->http_status != 200) {
        size_t room = sizeof j->errbody - 1 - j->errlen;
        size_t k = n < room ? n : room;
        memcpy(j->errbody + j->errlen, ptr, k);
        j->errlen += k;
        j->errbody[j->errlen] = '\0';
        return n;
    }

    size_t off = 0;
    while (off < n) {
        size_t take = CB_TTS_BLOCK_SIZE - j->fill_len;
        if (take > n - off) take = n - off;
        memcpy(j->fill + j->fill_len, ptr + off, take);
        j->fill_len += take;
        off += take;
        if (j->fill_len == CB_TTS_BLOCK_SIZE) {
            if (!push_block(j, j->fill, CB_TTS_BLOCK_SIZE, false, CB_TTS_OK, NULL))
                return 0;
            j->fill_len = 0;
        }
    }
    return n;
}

static int xfer_cb(void *ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)a; (void)b; (void)c; (void)d;
    return job_aborted((job_t *)ud) ? 1 : 0;
}

/* ------------------------------------------------------------------------ */
/* Worker                                                                   */
/* ------------------------------------------------------------------------ */

static void prewarm(CHATTERBOXTTS *c)
{
    curl_easy_setopt(c->curl, CURLOPT_URL, c->base_url);
    curl_easy_setopt(c->curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(c->curl, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(c->curl, CURLOPT_TIMEOUT_MS, 4000L);
    CURLcode rc = curl_easy_perform(c->curl);
    E("prewarm: curl code %d (%s)", rc, curl_easy_strerror(rc));
    curl_easy_setopt(c->curl, CURLOPT_TIMEOUT_MS, 0L);
    curl_easy_setopt(c->curl, CURLOPT_NOPROGRESS, 0L);
}

static void run_job(CHATTERBOXTTS *c, const cb_tts_sentence_t *cur, uint_fast64_t gen)
{
    job_t j;
    memset(&j, 0, sizeof j);
    j.ctx = c;
    j.gen = gen;
    j.sent = cur;

    curl_mime *mime = curl_mime_init(c->curl);
    if (!mime) {
        push_block(&j, NULL, 0, true, CB_TTS_ERR_NOMEM, "curl_mime_init failed");
        return;
    }

    curl_mimepart *part;

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "text");
    curl_mime_data(part, cur->text, cur->text_len);

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "format");
    curl_mime_data(part, "pcm", CURL_ZERO_TERMINATED);

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "sample_rate");
    curl_mime_data(part, c->sample_rate_str, CURL_ZERO_TERMINATED);

    if (c->language_id && *c->language_id) {
        part = curl_mime_addpart(mime);
        curl_mime_name(part, "language_id");
        curl_mime_data(part, c->language_id, CURL_ZERO_TERMINATED);
    }

    if (c->voice_file && *c->voice_file) {
        part = curl_mime_addpart(mime);
        curl_mime_name(part, "voice_file");
        curl_mime_filedata(part, c->voice_file);
    }

    curl_easy_setopt(c->curl, CURLOPT_URL, c->url);
    curl_easy_setopt(c->curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(c->curl, CURLOPT_WRITEDATA, &j);
    curl_easy_setopt(c->curl, CURLOPT_XFERINFODATA, &j);

    CURLcode rc = curl_easy_perform(c->curl);
    curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &j.http_status);

    curl_easy_setopt(c->curl, CURLOPT_MIMEPOST, NULL);
    curl_mime_free(mime);

    if (job_aborted(&j)) {
        return;
    }

    char msg[CB_TTS_ERROR_MSG_LEN];
    if (rc != CURLE_OK) {
        snprintf(msg, sizeof msg, "curl: %s", curl_easy_strerror(rc));
        E("run_job: %s", msg);
        push_block(&j, NULL, 0, true, CB_TTS_ERR_NETWORK, msg);
    } else if (j.http_status != 200) {
        snprintf(msg, sizeof msg, "HTTP %ld: %s", j.http_status, j.errbody);
        E("run_job: %s", msg);
        push_block(&j, NULL, 0, true, CB_TTS_ERR_HTTP, msg);
    } else {
        push_block(&j, j.fill, j.fill_len, true, CB_TTS_OK, NULL);
    }
}

static void *worker_main(void *arg)
{
    CHATTERBOXTTS *c = arg;

    if (c->prewarm) prewarm(c);

    for (;;) {
        pthread_mutex_lock(&c->mu);
        while (!atomic_load(&c->shutdown) && !c->in_head && !c->input_closed) {
            pthread_cond_wait(&c->in_cv, &c->mu);
        }

        if (atomic_load(&c->shutdown)) {
            pthread_mutex_unlock(&c->mu);
            break;
        }

        if (c->input_closed && !c->in_head) {
            c->worker_done = true;
            while (!atomic_load(&c->shutdown) && c->input_closed) {
                pthread_cond_wait(&c->in_cv, &c->mu);
            }
            if (atomic_load(&c->shutdown)) {
                pthread_mutex_unlock(&c->mu);
                break;
            }
            c->worker_done = false;
            pthread_mutex_unlock(&c->mu);
            continue;
        }

        in_node_t *n = c->in_head;
        c->in_head = n->next;
        if (!c->in_head) c->in_tail = NULL;
        const cb_tts_sentence_t *cur = n->s;
        free(n);
        uint_fast64_t gen = atomic_load(&c->generation);
        pthread_mutex_unlock(&c->mu);

        run_job(c, cur, gen);
        sentence_unref(cur);
    }

    pthread_mutex_lock(&c->mu);
    c->worker_done = true;
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Public API                                                               */
/* ------------------------------------------------------------------------ */

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;
static void curl_global_once(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

void CHATTERBOXTTS_CONFIGDEFAULTS(CHATTERBOXTTSCONFIG *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->api_key             = NULL;
    cfg->base_url            = "http://localhost";
    cfg->language_id         = "en";
    cfg->voice_file          = NULL;
    cfg->sample_rate         = CB_TTS_SAMPLE_RATE;
    cfg->prewarm             = true;
    cfg->output_queue_blocks = 64;
    cfg->connect_timeout_ms  = 5000;
}

CHATTERBOXTTS *CHATTERBOXTTS_CREATE(const CHATTERBOXTTSCONFIG *cfg)
{
    if (!cfg) {
        E("cb_tts_create: NULL configuration");
        return NULL;
    }

    const char *key = cfg->api_key ? cfg->api_key : getenv("API_KEY");
    if (!key || !*key) {
        E("cb_tts_create: missing API key");
        return NULL;
    }

    pthread_once(&g_curl_once, curl_global_once);

    CHATTERBOXTTS *c = calloc(1, sizeof *c);
    if (!c) return NULL;

    int sr = cfg->sample_rate > 0 ? cfg->sample_rate : CB_TTS_SAMPLE_RATE;
    snprintf(c->sample_rate_str, sizeof c->sample_rate_str, "%d", sr);

    c->api_key            = dupstr(key);
    c->base_url           = dupstr(cfg->base_url ? cfg->base_url : "http://localhost");
    c->language_id        = dupstr(cfg->language_id ? cfg->language_id : "en");
    c->voice_file         = cfg->voice_file ? dupstr(cfg->voice_file) : NULL;
    c->prewarm            = cfg->prewarm;
    c->connect_timeout_ms = cfg->connect_timeout_ms > 0 ? cfg->connect_timeout_ms : 5000;
    c->cap                = cfg->output_queue_blocks ? cfg->output_queue_blocks : 64;
    atomic_init(&c->shutdown, false);
    atomic_init(&c->generation, 0);

    if (!c->api_key || !c->base_url || !c->language_id ||
        (cfg->voice_file && !c->voice_file)) {
        goto fail;
    }

    c->ring = calloc(c->cap, sizeof *c->ring);
    if (!c->ring) goto fail;

    c->curl = curl_easy_init();
    if (!c->curl) {
        E("cb_tts_create: curl_easy_init failed");
        goto fail;
    }

    {
        size_t blen = strlen(c->base_url);
        while (blen > 0 && c->base_url[blen - 1] == '/') {
            c->base_url[--blen] = '\0';
        }
        size_t n = blen + 32;
        c->url = malloc(n);
        if (!c->url) goto fail;
        snprintf(c->url, n, "%s/api/v1/tts/stream", c->base_url);
    }

    {
        size_t n = strlen(c->api_key) + 16;
        char *h = malloc(n);
        if (!h) goto fail;
        snprintf(h, n, "API-Key: %s", c->api_key);
        c->hdrs = curl_slist_append(NULL, h);
        free(h);
        if (c->hdrs) c->hdrs = curl_slist_append(c->hdrs, "Expect:");
        if (!c->hdrs) goto fail;
    }

    curl_easy_setopt(c->curl, CURLOPT_HTTPHEADER, c->hdrs);
    curl_easy_setopt(c->curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(c->curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(c->curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c->curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(c->curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c->curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c->curl, CURLOPT_CONNECTTIMEOUT_MS, c->connect_timeout_ms);
    curl_easy_setopt(c->curl, CURLOPT_FORBID_REUSE, 0L);

    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->in_cv, NULL);
    pthread_cond_init(&c->out_not_full, NULL);

    if (pthread_create(&c->worker, NULL, worker_main, c) != 0) {
        E("cb_tts_create: failed to create worker thread");
        pthread_mutex_destroy(&c->mu);
        pthread_cond_destroy(&c->in_cv);
        pthread_cond_destroy(&c->out_not_full);
        goto fail;
    }
    c->worker_started = true;
    return c;

fail:
    if (c->hdrs) curl_slist_free_all(c->hdrs);
    if (c->curl) curl_easy_cleanup(c->curl);
    free(c->ring); free(c->url);
    free(c->api_key); free(c->base_url); free(c->language_id); free(c->voice_file);
    free(c);
    return NULL;
}

static void flush_queues_locked(CHATTERBOXTTS *c)
{
    for (in_node_t *n = c->in_head; n; ) {
        in_node_t *nx = n->next;
        sentence_unref(n->s);
        free(n);
        n = nx;
    }
    c->in_head = c->in_tail = NULL;

    for (size_t i = 0; i < c->count; i++)
        sentence_unref(c->ring[(c->head + i) % c->cap].sentence);
    c->head = c->count = 0;
}

void CHATTERBOXTTS_DESTROY(CHATTERBOXTTS *c)
{
    if (!c) return;

    pthread_mutex_lock(&c->mu);
    atomic_store(&c->shutdown, true);
    pthread_cond_broadcast(&c->in_cv);
    pthread_cond_broadcast(&c->out_not_full);
    pthread_mutex_unlock(&c->mu);

    if (c->worker_started) pthread_join(c->worker, NULL);

    flush_queues_locked(c);
    curl_slist_free_all(c->hdrs);
    curl_easy_cleanup(c->curl);
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->in_cv);
    pthread_cond_destroy(&c->out_not_full);
    free(c->ring); free(c->url);
    free(c->api_key); free(c->base_url); free(c->language_id); free(c->voice_file);
    free(c);
}

int CHATTERBOXTTS_SUBMIT(CHATTERBOXTTS *c, const char *text, uint64_t *out_id)
{
    if (!c || !text || !*text) return CB_TTS_ERR_INVALID;

    sentence_impl_t *s = sentence_new(text);
    in_node_t *n = malloc(sizeof *n);
    if (!s || !n) { free(s); free(n); return CB_TTS_ERR_NOMEM; }

    pthread_mutex_lock(&c->mu);
    if (c->input_closed || atomic_load(&c->shutdown)) {
        pthread_mutex_unlock(&c->mu);
        free(s); free(n);
        return CB_TTS_ERR_STATE;
    }
    s->pub.id = c->next_id++;
    n->s = &s->pub;
    n->next = NULL;
    if (c->in_tail) c->in_tail->next = n; else c->in_head = n;
    c->in_tail = n;
    if (out_id) *out_id = s->pub.id;
    pthread_cond_signal(&c->in_cv);
    pthread_mutex_unlock(&c->mu);
    return CB_TTS_OK;
}

void CHATTERBOXTTS_CLOSEINPUT(CHATTERBOXTTS *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->input_closed = true;
    pthread_cond_broadcast(&c->in_cv);
    pthread_mutex_unlock(&c->mu);
}

void CHATTERBOXTTS_RESET(CHATTERBOXTTS *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    atomic_fetch_add(&c->generation, 1);
    flush_queues_locked(c);
    c->input_closed = false;
    c->worker_done  = false;
    pthread_cond_broadcast(&c->out_not_full);
    pthread_cond_broadcast(&c->in_cv);
    pthread_mutex_unlock(&c->mu);
}

void CHATTERBOXTTS_CANCEL(CHATTERBOXTTS *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    atomic_fetch_add(&c->generation, 1);
    flush_queues_locked(c);
    pthread_cond_broadcast(&c->out_not_full);
    pthread_mutex_unlock(&c->mu);
}

/* Strictly non-blocking: never waits or sleeps; returns immediately. */
int CHATTERBOXTTS_READ(CHATTERBOXTTS *c, CHATTERBOXTTSBLOCK *out, int timeout_ms)
{
    (void)timeout_ms;
    if (!c || !out) return CB_TTS_ERR_INVALID;

    pthread_mutex_lock(&c->mu);
    if (c->count == 0) {
        int ret = (c->worker_done || atomic_load(&c->shutdown)) ? CB_TTS_CLOSED : CB_TTS_TIMEOUT;
        pthread_mutex_unlock(&c->mu);
        return ret;
    }

    *out = c->ring[c->head];
    c->head = (c->head + 1) % c->cap;
    c->count--;
    pthread_cond_signal(&c->out_not_full);
    pthread_mutex_unlock(&c->mu);
    return CB_TTS_OK;
}

void CHATTERBOXTTS_BLOCKRELREASE(CHATTERBOXTTSBLOCK *blk)
{
    if (!blk) return;
    sentence_unref(blk->sentence);
    blk->sentence = NULL;
}

const char *CHATTERBOXTTS_STRERROR(int st)
{
    switch (st) {
    case CB_TTS_OK:          return "ok";
    case CB_TTS_TIMEOUT:     return "timeout";
    case CB_TTS_CLOSED:      return "closed";
    case CB_TTS_ERR_INVALID: return "invalid argument";
    case CB_TTS_ERR_NOMEM:   return "out of memory";
    case CB_TTS_ERR_NETWORK: return "network error";
    case CB_TTS_ERR_HTTP:    return "http error";
    case CB_TTS_ERR_STATE:   return "input closed";
    default:                 return "unknown";
    }
}
