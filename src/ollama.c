#include "ollama.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <curl/curl.h>

#define OLLAMADEFAULTURL   "http://localhost:11434"
#define OLLAMADEFAULTMODEL "gemma3"

/* Internal dynamic string buffer for building JSON payloads and responses */
typedef struct OLLAMASTRBUF {
    char *data;
    size_t len;
    size_t cap;
} OLLAMASTRBUF;

/* Internal context passed to libcurl's write callback */
typedef struct OLLAMASTREAMCTX {
    OLLAMASTRBUF linebuf;
    OLLAMASTRBUF fullresponse;
    OLLAMA_STREAMCALLBACK callback;
    void *userdata;
    int parseerror;
} OLLAMASTREAMCTX;

/* --- Internal Helper Functions --- */

static char *OLLAMA_STRDUP(const char *s)
{
    if (s == NULL) return NULL;
    size_t len = strlen(s) + 1;
    char *copy = (char *)malloc(len);
    if (copy != NULL) {
        memcpy(copy, s, len);
    }
    return copy;
}

static int OLLAMA_STRBUFINIT(OLLAMASTRBUF *sb, size_t initialcap)
{
    sb->cap = (initialcap > 0) ? initialcap : 256;
    sb->data = (char *)malloc(sb->cap);
    if (sb->data == NULL) {
        sb->len = 0;
        sb->cap = 0;
        return -1;
    }
    sb->data[0] = '\0';
    sb->len = 0;
    return 0;
}

static void OLLAMA_STRBUFFREE(OLLAMASTRBUF *sb)
{
    if (sb->data != NULL) {
        free(sb->data);
        sb->data = NULL;
    }
    sb->len = 0;
    sb->cap = 0;
}

static int OLLAMA_STRBUFAPPEND(OLLAMASTRBUF *sb, const char *str, size_t n)
{
    if (n == 0) return 0;
    if (sb->len + n + 1 > sb->cap) {
        size_t newcap = sb->cap * 2;
        while (newcap < sb->len + n + 1) {
            newcap *= 2;
        }
        char *newdata = (char *)realloc(sb->data, newcap);
        if (newdata == NULL) return -1;
        sb->data = newdata;
        sb->cap = newcap;
    }
    memcpy(sb->data + sb->len, str, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

static int OLLAMA_STRBUFAPPENDSTR(OLLAMASTRBUF *sb, const char *str)
{
    if (str == NULL) return 0;
    return OLLAMA_STRBUFAPPEND(sb, str, strlen(str));
}

/* Appends a JSON-escaped string (including surrounding quotes) to sb */
static int OLLAMA_JSONAPPENDESCAPED(OLLAMASTRBUF *sb, const char *str)
{
    if (OLLAMA_STRBUFAPPEND(sb, "\"", 1) != 0) return -1;
    if (str != NULL) {
        for (const char *p = str; *p != '\0'; p++) {
            unsigned char c = (unsigned char)*p;
            switch (c) {
                case '\"': if (OLLAMA_STRBUFAPPEND(sb, "\\\"", 2) != 0) return -1; break;
                case '\\': if (OLLAMA_STRBUFAPPEND(sb, "\\\\", 2) != 0) return -1; break;
                case '\b': if (OLLAMA_STRBUFAPPEND(sb, "\\b", 2) != 0) return -1; break;
                case '\f': if (OLLAMA_STRBUFAPPEND(sb, "\\f", 2) != 0) return -1; break;
                case '\n': if (OLLAMA_STRBUFAPPEND(sb, "\\n", 2) != 0) return -1; break;
                case '\r': if (OLLAMA_STRBUFAPPEND(sb, "\\r", 2) != 0) return -1; break;
                case '\t': if (OLLAMA_STRBUFAPPEND(sb, "\\t", 2) != 0) return -1; break;
                default:
                    if (c < 0x20) {
                        char esc[7];
                        snprintf(esc, sizeof(esc), "\\u%04x", c);
                        if (OLLAMA_STRBUFAPPEND(sb, esc, 6) != 0) return -1;
                    } else {
                        if (OLLAMA_STRBUFAPPEND(sb, (const char *)p, 1) != 0) return -1;
                    }
                    break;
            }
        }
    }
    return OLLAMA_STRBUFAPPEND(sb, "\"", 1);
}

/* Extracts the unescaped string value of "content":"..." from a single Ollama NDJSON line */
static char *OLLAMA_EXTRACTCONTENT(const char *jsonline)
{
    const char *key = "\"content\"";
    const char *pos = strstr(jsonline, key);
    if (pos == NULL) return NULL;

    pos += strlen(key);
    while (*pos == ' ' || *pos == '\t' || *pos == ':') {
        pos++;
    }
    if (*pos != '\"') return NULL;
    pos++; /* Skip opening quote */

    OLLAMASTRBUF out;
    if (OLLAMA_STRBUFINIT(&out, 128) != 0) return NULL;

    while (*pos != '\0' && *pos != '\"') {
        if (*pos == '\\') {
            pos++;
            if (*pos == '\0') break;
            switch (*pos) {
                case '\"': OLLAMA_STRBUFAPPEND(&out, "\"", 1); break;
                case '\\': OLLAMA_STRBUFAPPEND(&out, "\\", 1); break;
                case '/':  OLLAMA_STRBUFAPPEND(&out, "/", 1); break;
                case 'b':  OLLAMA_STRBUFAPPEND(&out, "\b", 1); break;
                case 'f':  OLLAMA_STRBUFAPPEND(&out, "\f", 1); break;
                case 'n':  OLLAMA_STRBUFAPPEND(&out, "\n", 1); break;
                case 'r':  OLLAMA_STRBUFAPPEND(&out, "\r", 1); break;
                case 't':  OLLAMA_STRBUFAPPEND(&out, "\t", 1); break;
                case 'u': {
                    unsigned int codepoint = 0;
                    if (sscanf(pos + 1, "%4x", &codepoint) == 1) {
                        char utf8[4];
                        if (codepoint <= 0x7F) {
                            utf8[0] = (char)codepoint;
                            OLLAMA_STRBUFAPPEND(&out, utf8, 1);
                        } else if (codepoint <= 0x7FF) {
                            utf8[0] = (char)(0xC0 | ((codepoint >> 6) & 0x1F));
                            utf8[1] = (char)(0x80 | (codepoint & 0x3F));
                            OLLAMA_STRBUFAPPEND(&out, utf8, 2);
                        } else {
                            utf8[0] = (char)(0xE0 | ((codepoint >> 12) & 0x0F));
                            utf8[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
                            utf8[2] = (char)(0x80 | (codepoint & 0x3F));
                            OLLAMA_STRBUFAPPEND(&out, utf8, 3);
                        }
                        pos += 4;
                    }
                    break;
                }
                default:
                    OLLAMA_STRBUFAPPEND(&out, pos, 1);
                    break;
            }
        } else {
            OLLAMA_STRBUFAPPEND(&out, pos, 1);
        }
        pos++;
    }

    return out.data; /* Caller owns and must free() */
}

static void OLLAMA_FREEMESSAGE(void *data)
{
    OLLAMAMESSAGE *msg = (OLLAMAMESSAGE *)data;
    if (msg == NULL) return;
    if (msg->role != NULL) free(msg->role);
    if (msg->content != NULL) free(msg->content);
    free(msg);
}

static size_t OLLAMA_COUNTHISTORY(LINKEDLIST *list)
{
    size_t count = 0;
    if (list == NULL) return 0;
    LINKEDLIST_RESET(list);
    while (LINKEDLIST_WALK(list)) {
        count++;
    }
    LINKEDLIST_RESET(list);
    return count;
}

/* libcurl write callback to process NDJSON streaming lines */
static size_t OLLAMA_CURLWRITECB(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    size_t total = size * nmemb;
    OLLAMASTREAMCTX *ctx = (OLLAMASTREAMCTX *)userdata;

    if (OLLAMA_STRBUFAPPEND(&ctx->linebuf, ptr, total) != 0) {
        ctx->parseerror = 1;
        return 0;
    }

    char *newline = NULL;
    while ((newline = strchr(ctx->linebuf.data, '\n')) != NULL) {
        *newline = '\0';
        if (ctx->linebuf.data[0] != '\0') {
            char *chunk = OLLAMA_EXTRACTCONTENT(ctx->linebuf.data);
            if (chunk != NULL) {
                if (chunk[0] != '\0') {
                    OLLAMA_STRBUFAPPENDSTR(&ctx->fullresponse, chunk);
                    if (ctx->callback != NULL) {
                        ctx->callback(chunk, ctx->userdata);
                    }
                }
                free(chunk);
            }
        }

        size_t consumed = (size_t)(newline - ctx->linebuf.data) + 1;
        size_t remaining = ctx->linebuf.len - consumed;
        memmove(ctx->linebuf.data, newline + 1, remaining + 1);
        ctx->linebuf.len = remaining;
    }

    return total;
}

/* Serializes the OLLAMA struct and its linked-list history into a JSON request body */
static char *OLLAMA_BUILDPAYLOAD(OLLAMA *client)
{
    OLLAMASTRBUF json;
    if (OLLAMA_STRBUFINIT(&json, 1024) != 0) return NULL;

    OLLAMA_STRBUFAPPENDSTR(&json, "{\"model\":");
    OLLAMA_JSONAPPENDESCAPED(&json, client->model);
    OLLAMA_STRBUFAPPENDSTR(&json, ",\"stream\":true,\"messages\":[");

    /*
     * Note: LINKEDLIST_INSERT prepends new items to the head (newest first).
     * We build a temporary reversed list using LINKEDLIST_INSERT so we walk
     * messages in chronological order (oldest -> newest) without relying on
     * LINKEDLIST_REVERT's signature mismatch in linkedlist.c.
     */
    LINKEDLIST *chrono = LINKEDLIST_CREATE();
    if (chrono != NULL) {
        LINKEDLIST_RESET(client->history);
        while (LINKEDLIST_WALK(client->history)) {
            void *msg = LINKEDLIST_GET(client->history);
            LINKEDLIST_INSERT(chrono, msg);
        }
        LINKEDLIST_RESET(client->history);

        int first = 1;
        LINKEDLIST_RESET(chrono);
        while (LINKEDLIST_WALK(chrono)) {
            OLLAMAMESSAGE *msg = (OLLAMAMESSAGE *)LINKEDLIST_GET(chrono);
            if (msg == NULL || msg->role == NULL || msg->content == NULL) continue;

            if (!first) {
                OLLAMA_STRBUFAPPENDSTR(&json, ",");
            }
            first = 0;

            OLLAMA_STRBUFAPPENDSTR(&json, "{\"role\":");
            OLLAMA_JSONAPPENDESCAPED(&json, msg->role);
            OLLAMA_STRBUFAPPENDSTR(&json, ",\"content\":");
            OLLAMA_JSONAPPENDESCAPED(&json, msg->content);
            OLLAMA_STRBUFAPPENDSTR(&json, "}");
        }

        /* Pass NULL so we only free the temporary wrapper nodes, not the messages */
        LINKEDLIST_FREE(chrono, NULL);
    }

    OLLAMA_STRBUFAPPENDSTR(&json, "]}");
    return json.data;
}

/* --- Public API Functions --- */

OLLAMA *OLLAMA_CREATE(const char *baseurl, const char *model, size_t maxhistory)
{
    OLLAMA *client = (OLLAMA *)malloc(sizeof(OLLAMA));
    if (client == NULL) return NULL;

    client->baseurl = OLLAMA_STRDUP(baseurl != NULL ? baseurl : OLLAMADEFAULTURL);
    client->model = OLLAMA_STRDUP(model != NULL ? model : OLLAMADEFAULTMODEL);
    client->history = LINKEDLIST_CREATE();
    client->maxhistory = maxhistory;

    if (client->baseurl == NULL || client->model == NULL || client->history == NULL) {
        OLLAMA_DESTROY(client);
        return NULL;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    return client;
}

void OLLAMA_DESTROY(OLLAMA *client)
{
    if (client == NULL) return;

    if (client->history != NULL) {
        LINKEDLIST_FREE(client->history, OLLAMA_FREEMESSAGE);
        client->history = NULL;
    }

    if (client->baseurl != NULL) {
        free(client->baseurl);
        client->baseurl = NULL;
    }

    if (client->model != NULL) {
        free(client->model);
        client->model = NULL;
    }

    free(client);
}

int OLLAMA_ADDHISTORY(OLLAMA *client, const char *role, const char *content)
{
    if (client == NULL || client->history == NULL || role == NULL || content == NULL) {
        return -1;
    }

    OLLAMAMESSAGE *msg = (OLLAMAMESSAGE *)malloc(sizeof(OLLAMAMESSAGE));
    if (msg == NULL) return -1;

    msg->role = OLLAMA_STRDUP(role);
    msg->content = OLLAMA_STRDUP(content);
    if (msg->role == NULL || msg->content == NULL) {
        OLLAMA_FREEMESSAGE(msg);
        return -1;
    }

    LINKEDLIST_INSERT(client->history, msg);

    /* Enforce max_history cap using LINKEDLIST_POPOLDEST */
    if (client->maxhistory > 0) {
        while (OLLAMA_COUNTHISTORY(client->history) > client->maxhistory) {
            OLLAMAMESSAGE *oldest = (OLLAMAMESSAGE *)LINKEDLIST_POPOLDEST(client->history);
            if (oldest != NULL) {
                OLLAMA_FREEMESSAGE(oldest);
            } else {
                break;
            }
        }
    }

    return 0;
}

void OLLAMA_CLEARHISTORY(OLLAMA *client)
{
    if (client == NULL || client->history == NULL) return;

    LINKEDLIST_FREE(client->history, OLLAMA_FREEMESSAGE);
    client->history = LINKEDLIST_CREATE();
}

int OLLAMA_CHATSTREAM(OLLAMA *client, const char *prompt, OLLAMA_STREAMCALLBACK callback, void *userdata)
{
    if (client == NULL || prompt == NULL) return -1;

    /* 1. Store user message in linked list history */
    if (OLLAMA_ADDHISTORY(client, "user", prompt) != 0) {
        return -1;
    }

    /* 2. Build JSON payload containing full conversation history */
    char *payload = OLLAMA_BUILDPAYLOAD(client);
    if (payload == NULL) return -1;

    /* 3. Construct endpoint URL */
    size_t urllen = strlen(client->baseurl) + strlen("/api/chat") + 1;
    char *endpoint = (char *)malloc(urllen);
    if (endpoint == NULL) {
        free(payload);
        return -1;
    }
    snprintf(endpoint, urllen, "%s/api/chat", client->baseurl);

    /* 4. Prepare libcurl request and streaming context */
    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        free(endpoint);
        free(payload);
        return -1;
    }

    OLLAMASTREAMCTX ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.callback = callback;
    ctx.userdata = userdata;

    if (OLLAMA_STRBUFINIT(&ctx.linebuf, 512) != 0 ||
        OLLAMA_STRBUFINIT(&ctx.fullresponse, 1024) != 0) {
        OLLAMA_STRBUFFREE(&ctx.linebuf);
        OLLAMA_STRBUFFREE(&ctx.fullresponse);
        curl_easy_cleanup(curl);
        free(endpoint);
        free(payload);
        return -1;
    }

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, OLLAMA_CURLWRITECB);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

    CURLcode res = curl_easy_perform(curl);
    long httpcode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpcode);

    int status = 0;
    if (res != CURLE_OK || ctx.parseerror != 0 || httpcode < 200 || httpcode >= 300) {
        status = -1;
    } else if (ctx.fullresponse.data != NULL && ctx.fullresponse.len > 0) {
        /* 5. Append assistant's complete streamed reply to history */
        if (OLLAMA_ADDHISTORY(client, "assistant", ctx.fullresponse.data) != 0) {
            status = -1;
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    OLLAMA_STRBUFFREE(&ctx.linebuf);
    OLLAMA_STRBUFFREE(&ctx.fullresponse);
    free(endpoint);
    free(payload);

    return status;
}
