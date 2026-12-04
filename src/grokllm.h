#ifndef GROKLLM_H
#define GROKLLM_H

#include <stddef.h>
#include <pthread.h>
#include <curl/curl.h>

#include "config.h"
#include "commons.h"
#include "linkedlist.h"
#include "log.h"


typedef void (*grok_token_cb)(const char *token, void *userdata);
typedef void (*grok_sentence_cb)(const char *sentence, void *userdata);
typedef void (*grok_complete_cb)(const char *full_text, void *userdata);

typedef struct grok_request_t grok_request_t;

typedef struct GROKLLM {
    char *base_url;
    char *api_key;
    char *model;
    float temperature;
    size_t maxhistory;
    LINKEDLIST *history;
    size_t message_count;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int active_streams;

    /* Tick-driven non-blocking stream state */
    int stream_active;
    int still_running;
    int got_easy_res;
    CURL *curl;
    CURLM *multi;
    struct curl_slist *headers;
    char *endpoint;
    char *auth_hdr;
    char *json_body;
    CURLcode easy_res;
    grok_request_t *active_req;
} GROKLLM;

GROKLLM *GROKLLM_CREATE(const char *base_url, const char *api_key, const char *model, size_t maxhistory);
int GROKLLM_ADDHISTORY(GROKLLM *v, const char *role, const char *content);
void GROKLLM_CLEARHISTORY(GROKLLM *v);
void GROKLLM_DESTROY(GROKLLM *v);

/* Pass non-NULL userprompt to start a stream; pass NULL on ticks to advance */
int GROKLLM_CHATSTREAM(
    GROKLLM *v,
    const char *userprompt,
    grok_token_cb ontoken,
    grok_sentence_cb onsentence,
    grok_complete_cb oncomplete,
    void *userdata
);

#endif /* GROKLLM_H */
