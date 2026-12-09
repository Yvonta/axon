#pragma once

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <curl/curl.h>

#include "config.h"
#include "commons.h"
#include "linkedlist.h"
#include "log.h"

#define OLLAMADEFAULTURL   "http://localhost:11434"
#define OLLAMADEFAULTMODEL "llama3.2"

/**
 * Callback invoked for each streamed token/chunk received from Ollama.
 *
 * @param chunk     Null-terminated string containing the new text chunk.
 * @param user_data Optional user context passed to OLLAMA_CHAT_STREAM.
 */
typedef void (*OLLAMATOKENCALLBACK)(const char *token, void *userdata);
typedef void (*OLLAMASENTENCECALLBACK)(const char *sentence, void *userdata);
typedef void (*OLLAMACOMPLETECALLBACK)(const char *full_text, void *userdata);


/* Internal dynamic string buffer with a non-moving read offset */
typedef struct OLLAMASTRBUF {
    char *data;
    size_t len;
    size_t pos;
    size_t cap;
} OLLAMASTRBUF;

/* Internal context passed to libcurl's write callback */
typedef struct OLLAMASTREAMCTX {
    OLLAMASTRBUF linebuf;
    OLLAMASTRBUF sentencebuf;
    OLLAMASTRBUF fullresponse;
    OLLAMATOKENCALLBACK tokencallback;
    OLLAMASENTENCECALLBACK sentencecallback;
    OLLAMACOMPLETECALLBACK completecallback;
    void *userdata;
    int parseerror;
} OLLAMASTREAMCTX;

/* Active non-blocking stream state stored on OLLAMA client */
typedef struct OLLAMA {
    char             *baseurl;
    char             *model;
    LINKEDLIST       *history;
    size_t            maxhistory;
    char             *key;

    int               stream_active;
    int               still_running;
    int               got_easy_res;
    CURL             *curl;
    CURLM            *multi;
    struct curl_slist *headers;
    char             *payload;
    char             *endpoint;
    CURLcode          easy_res;
    OLLAMASTREAMCTX   ctx;
} OLLAMA;


/**
 * Represents a single chat message in the Ollama conversation history.
 */
typedef struct OLLAMAMESSAGE {
    char *role;     /* "system", "user", or "assistant" */
    char *content;  /* Message text */
} OLLAMAMESSAGE;

/**
 * Allocates and initializes a new OLLAMA client instance.
 *
 * @param base_url    Ollama server URL (pass NULL for "http://localhost:11434").
 * @param model       Model name (pass NULL for "gemma3").
 * @param max_history Maximum number of messages to retain in history (0 for unlimited).
 * @return            Pointer to a new OLLAMA struct, or NULL on allocation failure.
 */
OLLAMA *OLLAMA_CREATE(const char *baseurl, const char *key, const char *model, size_t max_history);

/**
 * Frees all conversation history, internal strings, and the OLLAMA struct itself.
 *
 * @param client Pointer to the OLLAMA instance to destroy.
 */
void OLLAMA_DESTROY(OLLAMA *client);

/**
 * Adds a message to the client's in-memory history.
 *
 * @param client  Pointer to the OLLAMA instance.
 * @param role    Role string ("system", "user", "assistant").
 * @param content Message text.
 * @return        0 on success, -1 on error.
 */
int OLLAMA_ADDHISTORY(OLLAMA *client, const char *role, const char *content);

/**
 * Clears all messages from the client's in-memory history without destroying the client.
 *
 * @param client Pointer to the OLLAMA instance.
 */
void OLLAMA_CLEARHISTORY(OLLAMA *client);

/**
 * Sends a user prompt to Ollama's /api/chat endpoint with streaming enabled,
 * invokes the callback as chunks arrive, and appends both the user prompt and
 * the full assistant response to the in-memory linked list history.
 *
 * @param client    Pointer to the OLLAMA instance.
 * @param prompt    User prompt text.
 * @param callback  Optional callback invoked for every streamed token chunk.
 * @param user_data Optional pointer passed through to the callback.
 * @return          0 on success, -1 on failure.
 */
int OLLAMA_CHATSTREAM(
  OLLAMA *client, 
  const char *prompt, 
  OLLAMATOKENCALLBACK,
  OLLAMASENTENCECALLBACK,
  OLLAMACOMPLETECALLBACK,
  void *userdata
);

